/* pcistat - print the PCI command and status registers of every PCI device
 *
 * Usage: pcistat [CLEAR] [DUMP] [SER]
 *
 *   CLEAR  clear the error bits in every device's status register afterwards
 *          (they are write-1-to-clear), so a later run shows only new errors
 *   DUMP   also print the first 64 bytes of each device's configuration space
 *   SER    print to the serial port as well as to the Shell
 *
 * openpci's lspci shows addresses only. This shows whether devices have seen
 * parity errors or aborted transfers, and whether bus mastering and parity
 * checking are on. It only reads configuration space, except with CLEAR.
 *
 * Copyright (c) 2026 Steen Lund
 * SPDX-License-Identifier: MIT (see LICENSE)
 */

#include <stdarg.h>
#include <stdio.h>
#include <exec/types.h>
#include <dos/rdargs.h>
#include <libraries/openpci.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <proto/openpci.h>
#include <clib/debug_protos.h>

struct Library *OpenPciBase;

static BOOL to_serial;

/* Status bits that record events; all write-1-to-clear */
#define STATUS_EVENTS 0xF900

static const struct
{
    UWORD bit;
    const char *name;
} status_bits[] = {
    { 0x8000, "detected parity error" },
    { 0x4000, "signaled system error (SERR#)" },
    { 0x2000, "received master abort" },
    { 0x1000, "received target abort" },
    { 0x0800, "signaled target abort" },
    { 0x0100, "master data parity error" },
    { 0x0080, "fast back-to-back capable" },
    { 0x0020, "66 MHz capable" },
    { 0x0010, "capability list" },
}, command_bits[] = {
    { 0x0001, "I/O" },
    { 0x0002, "memory" },
    { 0x0004, "bus master" },
    { 0x0008, "special cycles" },
    { 0x0010, "memory write and invalidate" },
    { 0x0040, "parity error response" },
    { 0x0100, "SERR# enable" },
    { 0x0200, "fast back-to-back" },
    { 0x0400, "interrupts disabled" },
};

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

static void print_device(struct pci_dev *dev, BOOL dump)
{
    UWORD command = pci_read_config_word(PCI_COMMAND, dev);
    UWORD status = pci_read_config_word(PCI_STATUS, dev);
    ULONG i;

    out("%ld:%02ld.%ld  %04lx:%04lx  class %06lx\n", 1L, (long)PCI_SLOT(dev->devfn),
        (long)PCI_FUNC(dev->devfn), (unsigned long)dev->vendor, (unsigned long)dev->device,
        (unsigned long)(pci_read_config_long(PCI_CLASS_REVISION, dev) >> 8));
    out("  command  $%04lx", (unsigned long)command);
    for (i = 0; i < sizeof(command_bits) / sizeof(command_bits[0]); i++)
        if (command & command_bits[i].bit)
            out(", %s", command_bits[i].name);
    out("\n  status   $%04lx", (unsigned long)status);
    for (i = 0; i < sizeof(status_bits) / sizeof(status_bits[0]); i++)
        if (status & status_bits[i].bit)
            out(", %s", status_bits[i].name);
    out("\n  cache line size %ld, latency timer %ld\n",
        (long)pci_read_config_byte(PCI_CACHE_LINE_SIZE, dev),
        (long)pci_read_config_byte(PCI_LATENCY_TIMER, dev));

    if (dump)
    {
        /* Longwords as openpci returns them: the register values, not the byte order */
        for (i = 0; i < 64; i += 16)
            out("  %02lx: %08lx %08lx %08lx %08lx\n", (unsigned long)i,
                (unsigned long)pci_read_config_long(i, dev),
                (unsigned long)pci_read_config_long(i + 4, dev),
                (unsigned long)pci_read_config_long(i + 8, dev),
                (unsigned long)pci_read_config_long(i + 12, dev));
    }
    out("\n");
}

int main(void)
{
    static const char template[] = "CLEAR/S,DUMP/S,SER/S";
    LONG args[3] = { 0, 0, 0 };
    struct RDArgs *rda;
    struct pci_dev *dev = NULL;
    int count = 0;

    if (!(rda = ReadArgs((STRPTR)template, args, NULL)))
    {
        PrintFault(IoErr(), (STRPTR)"pcistat");
        return 10;
    }
    to_serial = args[2] != 0;
    FreeArgs(rda);

    if (!(OpenPciBase = OpenLibrary("openpci.library", 5)))
    {
        out("pcistat: cannot open openpci.library version 5\n");
        return 20;
    }

    if (to_serial)
        out("pcistat\n\n");
    while ((dev = pci_find_device(0xFFFF, 0xFFFF, dev)))
    {
        print_device(dev, args[1] != 0);
        if (args[0])
            pci_write_config_word(PCI_STATUS, pci_read_config_word(PCI_STATUS, dev) & STATUS_EVENTS, dev);
        count++;
    }
    if (!count)
        out("No PCI devices found.\n");
    else if (args[0])
        out("Error bits cleared.\n");

    CloseLibrary(OpenPciBase);
    return 0;
}
