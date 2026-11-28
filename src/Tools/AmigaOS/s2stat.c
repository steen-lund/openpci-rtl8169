/* s2stat - print the diagnostic counters of openpci-rtl8169.device
 *
 * Usage: s2stat [UNIT <n>] [SER]
 *
 * Opens the device non-exclusively next to the TCP/IP stack and issues
 * S2_GETSPECIALSTATS. The driver answers this in the caller's context, so it
 * works even when the driver's unit task is stuck. SER also sends the output
 * to the serial port (through exec's debug output, like the driver's own).
 *
 * Copyright (c) 2026 Steen Lund
 * SPDX-License-Identifier: MIT (see LICENSE)
 */

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <exec/types.h>
#include <exec/io.h>
#include <exec/ports.h>
#include <devices/sana2.h>
#include <utility/tagitem.h>
#include <dos/rdargs.h>
#include <proto/exec.h>
#include <proto/dos.h>
#include <clib/debug_protos.h>

#define MAX_RECORDS 64

/* Private OpenDevice() flag of openpci-rtl8169.device: query-only open, allowed even when
 * the TCP/IP stack has the unit open exclusively. Must match the driver. */
#define OPENF_MONITOR 0x80000000UL

static const char *const task_states[] = {
    "waiting", "handling requests", "servicing card", "receiving",
    "sending"
};

/* Required by the device at open time, never called: we send no packets. */
static ULONG dummy_copy(void)
{
    return 0;
}

static struct
{
    struct Sana2SpecialStatHeader header;
    struct Sana2SpecialStatRecord records[MAX_RECORDS];
} stats;

static UBYTE printed[MAX_RECORDS];
static BOOL to_serial;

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

/* The counters by group, in the order they are printed. Looked up by name, so the driver
 * may report them in any order; anything not listed here is printed under "Other". */
static const char *const group_unit[] = {
    "TaskState", "TaskPri", "MMUInhibit", "DmaUncached", "DmaAddr", "DmaPciAddr",
    "ChipVersion", "PhyStatus", "LinkChanges", NULL };
static const char *const group_requests[] = {
    "ReadsQueued", "WritesQueued", NULL };
static const char *const group_card[] = {
    "Interrupts", "ServiceRuns", "IntSeen", "LastIntStatus", "SysErrors", "LastPciStatus",
    NULL };
static const char *const group_rx[] = {
    "RxFrames", "RxDelivered", "RxNoReader", "LastDropType", "RxRingNext", NULL };
static const char *const group_rxerr[] = {
    "RxRingFull", "RxFifoOver", "RxMissed", "RxErrors", "LastRxStatus", "GuardHits",
    "LastGuardHit", "DescAddrBad", NULL };
static const char *const group_tx[] = {
    "TxStarted", "TxDone", "TxRingFull", "TxInFlight", NULL };
static const char *const group_txerr[] = {
    "TxErrors", NULL };
static const char *const group_regs[] = {
    "XFlags", "PciCmdStatus", "ChipCmd", "IntrStatus", "IntrMask", "TxConfig", "RxConfig",
    "CPlusCmd", "TxDescAddr", "RxDescAddr", "TxDescTail", "TxTailOpts2", "TxTailAddr",
    "TxTailAddrHi", "RxDescNext", NULL };
static const char *const group_dmatest[] = {
    "PatternRuns", "PatternAddr", "WriteBacks", "BridgeReg0", "BridgeReg10", NULL };

/* Groups that only a driver built with an option fills in; the record named in 'present'
 * is non-zero when it was. */
static const struct
{
    const char *title;
    const char *const *names;
    const char *present;
    const char *absent;
} groups[] = {
    { "Unit task and card setup", group_unit,     NULL, NULL },
    { "Requests from the stack",  group_requests, NULL, NULL },
    { "Interrupts",               group_card,     NULL, NULL },
    { "Receive",                  group_rx,       NULL, NULL },
    { "Receive errors",           group_rxerr,    NULL, NULL },
    { "Transmit",                 group_tx,       NULL, NULL },
    { "Transmit errors",          group_txerr,    NULL, NULL },
    { "Card registers",           group_regs,     NULL, NULL },
    { "DMA tests",                group_dmatest,  NULL, NULL },
};

/* Index of a named record, -1 if the driver does not supply it */
static LONG find_record(const char *name)
{
    ULONG i;

    for (i = 0; i < stats.header.RecordCountSupplied; i++)
    {
        if (!strcmp((const char *)stats.records[i].String, name))
            return (LONG)i;
    }
    return -1;
}

/* Value of a named counter, 0 if the driver does not supply it */
static ULONG stat_value(const char *name)
{
    LONG i = find_record(name);

    return (i >= 0) ? stats.records[i].Count : 0;
}

static void print_record(ULONG i)
{
    const char *name = (const char *)stats.records[i].String;
    ULONG value = stats.records[i].Count;

    printed[i] = 1;
    if (!strcmp(name, "TaskState") && value < sizeof(task_states) / sizeof(task_states[0]))
        out("  %-14s %10lu  $%08lx  (%s)\n", name, (unsigned long)value, (unsigned long)value,
            task_states[value]);
    else
        out("  %-14s %10lu  $%08lx\n", name, (unsigned long)value, (unsigned long)value);
}

static void print_stats(void)
{
    ULONG g, i;
    BOOL other = FALSE;

    memset(printed, 0, sizeof(printed));
    for (g = 0; g < sizeof(groups) / sizeof(groups[0]); g++)
    {
        const char *const *n;

        if (groups[g].present && !stat_value(groups[g].present))
        {
            /* Mark them printed so they do not turn up under "Other" */
            for (n = groups[g].names; *n; n++)
            {
                LONG r = find_record(*n);
                if (r >= 0)
                    printed[r] = 1;
            }
            out("%s: %s\n\n", groups[g].title, groups[g].absent);
            continue;
        }

        out("%s\n", groups[g].title);
        for (n = groups[g].names; *n; n++)
        {
            LONG r = find_record(*n);
            if (r >= 0)
                print_record((ULONG)r);
        }
        out("\n");
    }

    for (i = 0; i < stats.header.RecordCountSupplied; i++)
    {
        if (!printed[i])
        {
            if (!other)
                out("Other\n");
            other = TRUE;
            print_record(i);
        }
    }
}

int main(void)
{
    static const char template[] = "UNIT/N,SER/S";
    static const char *const names[] = {
        "openpci-rtl8169.device",
        "Networks/openpci-rtl8169.device",
        "DEVS:Networks/openpci-rtl8169.device"
    };
    struct TagItem tags[3];
    struct MsgPort *port;
    struct IOSana2Req *req;
    LONG args[2] = { 0, 0 };
    struct RDArgs *rda;
    LONG unit = 0;
    ULONG i;
    int opened = 0, rc = 10;

    if (!(rda = ReadArgs((STRPTR)template, args, NULL)))
    {
        PrintFault(IoErr(), (STRPTR)"s2stat");
        return 10;
    }
    if (args[0])
        unit = *(LONG *)args[0];
    to_serial = args[1] != 0;
    FreeArgs(rda);

    tags[0].ti_Tag = S2_CopyToBuff;
    tags[0].ti_Data = (ULONG)dummy_copy;
    tags[1].ti_Tag = S2_CopyFromBuff;
    tags[1].ti_Data = (ULONG)dummy_copy;
    tags[2].ti_Tag = TAG_END;
    tags[2].ti_Data = 0;

    if (to_serial)
        out("s2stat: openpci-rtl8169.device unit %ld\n\n", (long)unit);
    if (!(port = CreateMsgPort()))
        return 20;

    if ((req = (struct IOSana2Req *)CreateIORequest(port, sizeof(struct IOSana2Req))))
    {
        for (i = 0; i < 3 && !opened; i++)
        {
            req->ios2_BufferManagement = tags;
            if (OpenDevice((STRPTR)names[i], unit, (struct IORequest *)req, OPENF_MONITOR) == 0)
                opened = 1;
        }

        if (opened)
        {
            stats.header.RecordCountMax = MAX_RECORDS;
            req->ios2_Req.io_Command = S2_GETSPECIALSTATS;
            req->ios2_StatData = &stats;

            if (DoIO((struct IORequest *)req) == 0)
            {
                print_stats();
                rc = 0;
            }
            else
                out("S2_GETSPECIALSTATS failed: error %ld, wire error %lu\n",
                       (long)req->ios2_Req.io_Error, (unsigned long)req->ios2_WireError);

            CloseDevice((struct IORequest *)req);
        }
        else
            out("Cannot open openpci-rtl8169.device unit %ld\n", (long)unit);

        DeleteIORequest((struct IORequest *)req);
    }
    DeleteMsgPort(port);
    return rc;
}
