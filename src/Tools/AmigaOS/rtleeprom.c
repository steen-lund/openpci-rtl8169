/* rtleeprom - print, save, and carefully change the EEPROM of an RTL8169 card
 *
 * Usage: rtleeprom [UNIT <n>] [TO <file>] [WORD <n> OLD <value> NEW <value>]
 *                  [RESTORE <file>] [SER]
 *
 *   UNIT     which card, numbered as the driver's units, default 0
 *   TO       save the contents to a file, in EEPROM byte order (a backup). With WORD or
 *            RESTORE it saves them as they were before the change.
 *   WORD     change one 16-bit word: only if it holds OLD now, to NEW. Values may be
 *            given as $A001, 0xA001 or decimal. Word 0 (the signature) cannot be changed.
 *   RESTORE  write a file saved with TO back: every word that differs is rewritten
 *   SER      print to the serial port as well as to the Shell
 *
 * The card loads its configuration registers (Config0 to Config5 and others) and its
 * station address from a serial 93C46/93C56 EEPROM at reset. This talks to it through the
 * chip's EEPROM interface (the CFG9346 register in programming mode). Without WORD or
 * RESTORE it only sends read commands. Each write is followed by disabling writes again
 * and reading the word back. A change takes effect at the card's next hardware reset (a
 * cold boot). It also shows where the live Config bytes and station address are found in
 * the EEPROM.
 *
 * The network must be off (the driver must not own the card), because programming mode
 * takes the configuration registers away from normal operation while it runs.
 *
 * Copyright (c) 2026 Steen Lund
 * SPDX-License-Identifier: MIT (see LICENSE)
 */

#include <stdarg.h>
#include <stdio.h>
#include <exec/types.h>
#include <dos/dos.h>
#include <dos/rdargs.h>
#include <libraries/openpci.h>
#include <libraries/pcitags.h>
#include <utility/tagitem.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/openpci.h>
#include <clib/debug_protos.h>

#include "../../rtl8169/rtl8169.h"

struct Library *OpenPciBase;

static BOOL to_serial;

static const struct { UWORD vendor, device; } card_ids[] = {
    { 0x10EC, 0x8169 }, { 0x10EC, 0x8167 }, { 0x1186, 0x4300 },
    { 0x1186, 0x4302 }, { 0x1737, 0x1032 }, { 0x16EC, 0x0116 },
};
#define NUM_CARD_IDS (sizeof(card_ids) / sizeof(card_ids[0]))

/* CFG9346 in programming mode: the EEPROM pins */
#define EE_PROGRAM  0x80    /* EEM1:0 = 10 */
#define EE_CS       0x08
#define EE_SK       0x04
#define EE_DI       0x02
#define EE_DO       0x01

/* 93Cx6 commands: start bit 1, two opcode bits, then the address bits. EWEN and EWDS
 * take the top two address bits as part of the opcode. */
#define EE_READ     0x6     /* 1 10 + address */
#define EE_WRITE    0x5     /* 1 01 + address, then 16 data bits */
#define EE_EWEN     0x13    /* 1 00 11 + don't care: enable writes */
#define EE_EWDS     0x10    /* 1 00 00 + don't care: disable writes */

#define EE_SIGNATURE 0x8129 /* word 0 of a Realtek EEPROM */
#define MAX_WORDS   128

static volatile UBYTE *regs;
static int addr_bits;       /* 6 for a 93C46, 8 for a 93C56/66 */

/* printf() to the Shell, and with SER to the serial port too */
static void out(const char *fmt, ...)
{
    char line[160];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    fputs(line, stdout);
    if (to_serial)
        KPutStr((CONST_STRPTR)line);
}

/* Set the EEPROM pins and wait: reading the register back makes sure the write has reached
 * the card, and a few reads through the bridge take well over the EEPROM's minimum of 1 us
 * per clock phase. */
static void ee_set(UBYTE pins)
{
    volatile UBYTE dummy;
    int i;

    regs[RTL_CFG9346] = EE_PROGRAM | pins;
    for (i = 0; i < 4; i++)
        dummy = regs[RTL_CFG9346];
    (void)dummy;
}

/* Select the EEPROM and clock out 'bits' bits of 'value', MSB first. CS stays high. */
static void ee_send(ULONG value, int bits)
{
    int i;

    ee_set(0);
    ee_set(EE_CS);
    for (i = bits - 1; i >= 0; i--)
    {
        UBYTE di = (value & (1UL << i)) ? EE_DI : 0;

        ee_set(EE_CS | di);
        ee_set(EE_CS | di | EE_SK);
    }
    ee_set(EE_CS);
}

/* Read one 16-bit word. The EEPROM's leading dummy 0 comes with the last address bit, so
 * the next 16 clocks give the data, MSB first. */
static UWORD ee_read_word(UWORD addr, int abits)
{
    UWORD value = 0;
    int i;

    ee_send(((ULONG)EE_READ << abits) | addr, abits + 3);
    for (i = 0; i < 16; i++)
    {
        ee_set(EE_CS | EE_SK);
        value = (value << 1) | ((regs[RTL_CFG9346] & EE_DO) ? 1 : 0);
        ee_set(EE_CS);
    }
    ee_set(0);
    return value;
}

/* Enable or disable writes: EWEN/EWDS with don't-care bits filling the address */
static void ee_write_enable(BOOL enable)
{
    ee_send((ULONG)(enable ? EE_EWEN : EE_EWDS) << (addr_bits - 2), addr_bits + 3);
    ee_set(0);
}

/* Write one word (writes must be enabled) and wait until the EEPROM has stored it: after
 * deselecting, selecting it again makes DO show busy (0) or ready (1). A write takes up to
 * 10 ms; allow 5 ticks of 20 ms. */
static BOOL ee_write_word(UWORD addr, UWORD value)
{
    int i, tries;

    ee_send(((ULONG)EE_WRITE << addr_bits) | addr, addr_bits + 3);
    for (i = 15; i >= 0; i--)
    {
        UBYTE di = (value & (1U << i)) ? EE_DI : 0;

        ee_set(EE_CS | di);
        ee_set(EE_CS | di | EE_SK);
    }
    ee_set(0);              /* deselecting starts the write */
    ee_set(EE_CS);
    for (tries = 0; tries < 5 && !(regs[RTL_CFG9346] & EE_DO); tries++)
        Delay(1);
    ee_set(0);
    return tries < 5;
}

/* Write 'value' to 'addr' and check it by reading it back */
static BOOL change_word(UWORD addr, UWORD value)
{
    BOOL done;
    UWORD check;

    ee_write_enable(TRUE);
    done = ee_write_word(addr, value);
    ee_write_enable(FALSE);
    check = ee_read_word(addr, addr_bits);
    if (!done)
        out("  word %ld: the EEPROM did not finish writing\n", (long)addr);
    else if (check != value)
        out("  word %ld: wrote $%04lx, reads back $%04lx\n", (long)addr,
            (unsigned long)value, (unsigned long)check);
    else
        out("  word %ld: $%04lx written and verified\n", (long)addr, (unsigned long)value);
    return done && check == value;
}

/* $A001, 0xA001 or decimal */
static BOOL parse_number(const char *s, ULONG *value)
{
    ULONG v = 0;
    int base = 10, digits = 0;

    if (*s == '$')
        base = 16, s++;
    else if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X'))
        base = 16, s += 2;
    for (; *s; s++, digits++)
    {
        int d;

        if (*s >= '0' && *s <= '9')
            d = *s - '0';
        else if (base == 16 && *s >= 'a' && *s <= 'f')
            d = *s - 'a' + 10;
        else if (base == 16 && *s >= 'A' && *s <= 'F')
            d = *s - 'A' + 10;
        else
            return FALSE;
        v = v * base + d;
    }
    *value = v;
    return digits > 0;
}

/* The card's register window, as the driver picks it: the first memory BAR, else I/O */
static volatile UBYTE *find_registers(struct pci_dev *dev)
{
    struct TagItem tags[19];
    ULONG addr[6], size[6], flags[6];
    int i, io = -1, mem = -1;

    for (i = 0; i < 6; i++)
    {
        addr[i] = size[i] = flags[i] = 0;
        tags[3 * i].ti_Tag = PRM_MemoryAddr0 + i;      tags[3 * i].ti_Data = (ULONG)&addr[i];
        tags[3 * i + 1].ti_Tag = PRM_MemorySize0 + i;  tags[3 * i + 1].ti_Data = (ULONG)&size[i];
        tags[3 * i + 2].ti_Tag = PRM_MemoryFlags0 + i; tags[3 * i + 2].ti_Data = (ULONG)&flags[i];
    }
    tags[18].ti_Tag = TAG_END;
    tags[18].ti_Data = 0;
    GetBoardAttrsA(dev, tags);

    for (i = 0; i < 6; i++)
    {
        if (!addr[i] || size[i] < RTL_REGS_SIZE)
            continue;
        if (flags[i] & PCI_BASE_ADDRESS_SPACE_IO)
        {
            if (io < 0)
                io = i;
        }
        else if (mem < 0)
            mem = i;
    }
    if (mem < 0)
        mem = io;
    return (mem < 0) ? NULL : (volatile UBYTE *)addr[mem];
}

/* Print the EEPROM byte offsets holding 'value', as a list after 'label' */
static void show_matches(const UBYTE *bytes, int count, const char *label, UBYTE value)
{
    int i, found = 0;

    out("  %-12s $%02lx at", label, (unsigned long)value);
    for (i = 0; i < count; i++)
    {
        if (bytes[i] == value)
        {
            out(" $%02lx", (unsigned long)i);
            found++;
        }
    }
    out(found ? "\n" : " (not found)\n");
}

static void words_to_bytes(const UWORD *words, UBYTE *bytes, int count)
{
    int i;

    for (i = 0; i < count; i++)
    {
        bytes[2 * i] = words[i] & 0xFF;
        bytes[2 * i + 1] = words[i] >> 8;
    }
}

static void read_all(UWORD *words, int count)
{
    int i;

    for (i = 0; i < count; i++)
        words[i] = ee_read_word(i, addr_bits);
}

/* Load a file saved with TO: 2 bytes per word, low byte first, Realtek signature first */
static int load_backup(const char *name, UWORD *words, int count)
{
    UBYTE bytes[2 * MAX_WORDS + 1];
    BPTR fh = Open((STRPTR)name, MODE_OLDFILE);
    LONG len;
    int i;

    if (!fh)
    {
        out("rtleeprom: cannot open %s\n", name);
        return 0;
    }
    len = Read(fh, bytes, sizeof(bytes));
    Close(fh);
    if (len != 2 * count)
    {
        out("rtleeprom: %s holds %ld bytes; this EEPROM has %ld\n", name, (long)len,
            (long)(2 * count));
        return 0;
    }
    for (i = 0; i < count; i++)
        words[i] = bytes[2 * i] | (bytes[2 * i + 1] << 8);
    if (words[0] != EE_SIGNATURE)
    {
        out("rtleeprom: %s does not start with the Realtek signature\n", name);
        return 0;
    }
    return count;
}

int main(void)
{
    static const char template[] = "UNIT/N,TO/K,WORD/K/N,OLD/K,NEW/K,RESTORE/K,SER/S";
    enum { A_UNIT, A_TO, A_WORD, A_OLD, A_NEW, A_RESTORE, A_SER, A_COUNT };
    LONG args[A_COUNT] = { 0 };
    struct RDArgs *rda;
    struct pci_dev *dev = NULL;
    struct TagItem tags[3];
    ULONG vendor, device, owner, old_value = 0, new_value = 0;
    UWORD words[MAX_WORDS], backup[MAX_WORDS];
    UBYTE bytes[2 * MAX_WORDS], live[6], mac[6];
    char file[256] = "", restore[256] = "";
    LONG unit = 0, found = -1, word = -1;
    int count, i, rc = 0, changed = 0, failed = 0;

    if (!(rda = ReadArgs((STRPTR)template, args, NULL)))
    {
        PrintFault(IoErr(), (STRPTR)"rtleeprom");
        return 10;
    }
    if (args[A_UNIT])
        unit = *(LONG *)args[A_UNIT];
    if (args[A_TO])
        snprintf(file, sizeof(file), "%s", (const char *)args[A_TO]);
    if (args[A_RESTORE])
        snprintf(restore, sizeof(restore), "%s", (const char *)args[A_RESTORE]);
    if (args[A_WORD])
    {
        word = *(LONG *)args[A_WORD];
        if (!args[A_OLD] || !args[A_NEW] ||
            !parse_number((const char *)args[A_OLD], &old_value) ||
            !parse_number((const char *)args[A_NEW], &new_value) ||
            old_value > 0xFFFF || new_value > 0xFFFF)
        {
            FreeArgs(rda);
            printf("rtleeprom: WORD needs OLD and NEW, 16-bit values such as $A101\n");
            return 10;
        }
    }
    to_serial = args[A_SER] != 0;
    FreeArgs(rda);
    if (word >= 0 && restore[0])
    {
        printf("rtleeprom: give either WORD or RESTORE\n");
        return 10;
    }
    if (word == 0)
    {
        printf("rtleeprom: word 0 is the signature and is not changed\n");
        return 10;
    }

    if (!(OpenPciBase = OpenLibrary("openpci.library", 5)))
    {
        out("rtleeprom: cannot open openpci.library version 5\n");
        return 20;
    }

    while ((dev = pci_find_device(0xFFFF, 0xFFFF, dev)))
    {
        vendor = device = 0;
        tags[0].ti_Tag = PRM_Vendor;  tags[0].ti_Data = (ULONG)&vendor;
        tags[1].ti_Tag = PRM_Device;  tags[1].ti_Data = (ULONG)&device;
        tags[2].ti_Tag = TAG_END;     tags[2].ti_Data = 0;
        GetBoardAttrsA(dev, tags);
        for (i = 0; i < (int)NUM_CARD_IDS; i++)
            if (card_ids[i].vendor == vendor && card_ids[i].device == device)
                break;
        if (i < (int)NUM_CARD_IDS && ++found == unit)
            break;
    }
    if (!dev)
    {
        out("rtleeprom: no RTL8169 card for unit %ld\n", (long)unit);
        CloseLibrary(OpenPciBase);
        return 10;
    }

    owner = 0;
    tags[0].ti_Tag = PRM_BoardOwner;  tags[0].ti_Data = (ULONG)&owner;
    tags[1].ti_Tag = TAG_END;         tags[1].ti_Data = 0;
    GetBoardAttrsA(dev, tags);
    if (owner)
    {
        out("rtleeprom: the card is in use by a driver. Stop the network first\n"
            "(for Roadshow: NetShutdown, then Avail FLUSH).\n");
        CloseLibrary(OpenPciBase);
        return 10;
    }
    if (!(regs = find_registers(dev)))
    {
        out("rtleeprom: no register window found\n");
        CloseLibrary(OpenPciBase);
        return 10;
    }

    /* Claim the card while programming mode is on, so the driver cannot start meanwhile */
    tags[0].ti_Tag = PRM_BoardOwner;  tags[0].ti_Data = (ULONG)FindTask(NULL);
    SetBoardAttrsA(dev, tags);

    for (i = 0; i < 6; i++)
    {
        live[i] = regs[RTL_CONFIG0 + i];
        mac[i] = regs[RTL_MAC0 + i];
    }

    out("rtleeprom: unit %ld, %04lx:%04lx, registers at $%08lx\n", (long)unit,
        (unsigned long)vendor, (unsigned long)device, (unsigned long)regs);

    /* 93C46: 6 address bits, 64 words; 93C56/66: 8 address bits. Word 0 tells which. */
    if (ee_read_word(0, 6) == EE_SIGNATURE)
        addr_bits = 6;
    else if (ee_read_word(0, 8) == EE_SIGNATURE)
        addr_bits = 8;
    if (addr_bits)
    {
        count = (addr_bits == 8) ? MAX_WORDS : 64;
        out("EEPROM: 93C%s, %ld words\n", addr_bits == 6 ? "46" : "56/66", (long)count);
    }
    else
    {
        addr_bits = 6;
        count = 64;
        out("EEPROM: no Realtek signature ($8129) in word 0, read as 93C46 anyway.\n"
            "The card may have no EEPROM, or the read failed.\n");
        rc = 5;
    }
    read_all(words, count);

    if (file[0])
    {
        BPTR fh = Open((STRPTR)file, MODE_NEWFILE);

        words_to_bytes(words, bytes, count);
        if (fh && Write(fh, bytes, 2 * count) == 2 * count)
            out("Saved %ld bytes to %s\n", (long)(2 * count), file);
        else
        {
            out("rtleeprom: could not write %s; nothing changed\n", file);
            word = -1;
            restore[0] = 0;
            rc = 10;
        }
        if (fh)
            Close(fh);
    }

    /* Changes. RESTORE also works without a signature in the EEPROM, to repair one. */
    if (word >= 0)
    {
        if (rc)
            out("rtleeprom: not changing an EEPROM that could not be identified\n");
        else if (word >= count)
            out("rtleeprom: word %ld is beyond the EEPROM's %ld words\n", (long)word,
                (long)count);
        else if (words[word] != old_value)
            out("rtleeprom: word %ld holds $%04lx, not $%04lx; nothing changed\n", (long)word,
                (unsigned long)words[word], (unsigned long)old_value);
        else
        {
            out("\nChanging word %ld from $%04lx to $%04lx:\n", (long)word,
                (unsigned long)old_value, (unsigned long)new_value);
            changed = 1;
            failed = !change_word(word, new_value);
        }
        if (!changed)
            rc = 10;
    }
    else if (restore[0])
    {
        if (load_backup(restore, backup, count))
        {
            out("\nRestoring from %s:\n", restore);
            for (i = 0; i < count; i++)
            {
                if (words[i] != backup[i])
                {
                    changed++;
                    failed += !change_word(i, backup[i]);
                }
            }
            if (!changed)
                out("  nothing to do: the EEPROM matches the file\n");
        }
        else
            rc = 10;
    }
    if (changed)
    {
        read_all(words, count);
        rc = 0;
    }
    regs[RTL_CFG9346] = CFG9346_LOCK;   /* back to normal operation */

    tags[0].ti_Tag = PRM_BoardOwner;  tags[0].ti_Data = 0;
    SetBoardAttrsA(dev, tags);

    out("\n");
    for (i = 0; i < count; i += 8)
        out("  %02lx: %04lx %04lx %04lx %04lx %04lx %04lx %04lx %04lx\n",
            (unsigned long)(2 * i), (unsigned long)words[i], (unsigned long)words[i + 1],
            (unsigned long)words[i + 2], (unsigned long)words[i + 3],
            (unsigned long)words[i + 4], (unsigned long)words[i + 5],
            (unsigned long)words[i + 6], (unsigned long)words[i + 7]);

    words_to_bytes(words, bytes, count);
    out("\nLive registers and the byte offsets where the EEPROM holds the same value:\n");
    show_matches(bytes, 2 * count, "Config0", live[0]);
    show_matches(bytes, 2 * count, "Config1", live[1]);
    show_matches(bytes, 2 * count, "Config2", live[2]);
    show_matches(bytes, 2 * count, "Config3", live[3]);
    show_matches(bytes, 2 * count, "Config4", live[4]);
    show_matches(bytes, 2 * count, "Config5", live[5]);
    out("  Station address %02lx:%02lx:%02lx:%02lx:%02lx:%02lx at", (unsigned long)mac[0],
        (unsigned long)mac[1], (unsigned long)mac[2], (unsigned long)mac[3],
        (unsigned long)mac[4], (unsigned long)mac[5]);
    for (found = -1, i = 0; i + 6 <= 2 * count; i++)
    {
        int j;

        for (j = 0; j < 6 && bytes[i + j] == mac[j]; j++)
            ;
        if (j == 6)
        {
            found = i;
            break;
        }
    }
    if (found >= 0)
        out(" $%02lx\n", (unsigned long)found);
    else
        out(" (not found)\n");

    if (changed)
    {
        if (failed)
        {
            out("\n%ld of %ld word(s) did not verify. Run RESTORE with the backup.\n",
                (long)failed, (long)changed);
            rc = 20;
        }
        else
            out("\n%ld word(s) changed. The card loads them at its next hardware reset:\n"
                "switch the computer off and on again.\n", (long)changed);
    }

    CloseLibrary(OpenPciBase);
    return rc;
}
