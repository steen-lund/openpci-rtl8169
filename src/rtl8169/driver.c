/*
 * openpci-rtl8169.device - SANA-II driver for RTL8169 PCI Gigabit Ethernet cards via openpci.library
 *
 * Copyright (c) 2026 Steen Lund
 * SPDX-License-Identifier: MIT (see LICENSE)
 */

/// includes and defines

// ignore that STRPTR is unsigned char *, but all string literals are char *
#pragma GCC diagnostic ignored "-Wpointer-sign"

#define __NOLIBBASE__

#include <proto/exec.h>
#include <proto/utility.h>
#include <proto/dos.h>
#include <proto/openpci.h>
#include <proto/timer.h>
#include <exec/execbase.h>
#include <exec/libraries.h>
#include <exec/resident.h>
#include <exec/memory.h>
#include <exec/interrupts.h>
#include <devices/sana2.h>
#include <devices/newstyle.h>
#include <dos/dostags.h>
#include <libraries/pcitags.h>
#include <utility/tagitem.h>
#include <libraries/openpci.h>

#include "rev.h"
#include "rtl8169.h"

/* mmu.library, see is_cache_inhibited() */
#include <proto/mmu.h>
#include <mmu/context.h>

/* Picasso96API.library, only for the XF_VRAM test, see AllocVram() */
#include <proto/Picasso96.h>
#include <proto/intuition.h>
#include <proto/graphics.h>
#include <intuition/screens.h>

/* Descriptor rings. Sizes must be powers of two. Every descriptor has its own buffer of    */
/* BUF_SIZE bytes, all in one block of DMA memory from openpci (see AllocRings()).          */
#define RX_RING     32
#define TX_RING     16
#define BUF_SIZE    1536    /* one full frame plus CRC, a multiple of 16 (cache lines) */
#define RING_ALIGN  256     /* the card requires 256-byte aligned rings */
_Static_assert((RX_RING & (RX_RING - 1)) == 0 && (TX_RING & (TX_RING - 1)) == 0, "ring sizes");
_Static_assert(BUF_SIZE >= ETHER_MAX_FRAME + ETHER_CRC_LEN && (BUF_SIZE & 15) == 0, "buffer size");

/* Guard bytes, which the card must never write: GUARD_TAIL bytes at the end of every     */
/* receive buffer (a frame with CRC is at most 1518 bytes) and DMA_GUARD bytes after the    */
/* last buffer. CheckGuards() reports on serial when they change.                           */
#define GUARD_FILL  0xA5
#define GUARD_TAIL  16
#define DMA_GUARD   256
_Static_assert(BUF_SIZE - GUARD_TAIL >= ETHER_MAX_FRAME + ETHER_CRC_LEN, "guard overlaps frames");

#define DMA_SIZE    (RING_ALIGN + (RX_RING + TX_RING) * (sizeof(struct RtlDesc) + BUF_SIZE) + DMA_GUARD)

/* PCI burst sizes for the card's DMA, see TXCFG_DMA_SHIFT: 6 = 1024 bytes. Smaller bursts  */
/* may help a bridge that has trouble with long ones.                                        */
#define TX_DMA_BURST 6
#define RX_DMA_BURST 6

/* Experiments for bring-up, without rebuilding: SetEnv openpci-rtl8169.flags <n>, then */
/* restart the network. Read when a unit starts; s2stat shows them as XFlags.              */
#define XFLAGS_VAR      "openpci-rtl8169.flags"
#define XF_NOMULRW      0x01    /* do not let the card use PCI read multiple / line commands */
#define XF_SMALLBURST   0x02    /* PCI bursts of 256 bytes instead of 1024 */
#define XF_NODESCSWAP   0x04    /* store descriptors big-endian (a bridge that swaps DMA data) */
#define XF_NOPHYRESTART 0x08    /* leave the PHY alone: no autonegotiation restart */
#define XF_TXONLY       0x10    /* receive off: the card only reads host memory (DMA test) */
#define XF_RXNODESC     0x20    /* receive on, but no receive descriptor given to the card, so */
                                /* it writes no frames to host memory (DMA test)                */
#define XF_SCAN         0x40    /* on S2_GETSPECIALSTATS, search RAM for the transmit write-back */
                                /* that did not arrive, see ScanForWriteBack() (DMA test)        */
#define XF_FORCESYNC    0x80    /* flush the data cache around DMA memory even if mmu.library    */
                                /* reports it cache-inhibited                                     */
#define XF_ONERX        0x100   /* give the card a single receive descriptor and accept only     */
                                /* frames to our own address: it writes one frame, which the     */
                                /* driver leaves alone for XF_SCAN to search for (DMA test)       */
#define XF_VRAM         0x200   /* rings and buffers in graphics card memory, from a P96 bitmap,  */
                                /* instead of openpci's DMA memory (DMA test), see AllocVram()    */
#define XF_BRIDGEREG    0x400   /* S2_GETSPECIALSTATS reads the G-Rex bridge registers at         */
                                /* GREX_BRIDGE (from NetBSD's p5pbreg.h, meaning unknown)         */
#define XF_CHIPMEM      0x800   /* rings and buffers in chip RAM (below 2 MB) instead (DMA test,  */
                                /* do bridge writes to low addresses arrive?), see AllocLowMem()  */
#define XF_MBFAST       0x1000  /* the same in fast RAM below $08000000, such as the A4000's      */
                                /* motherboard RAM at $07xxxxxx                                   */
#define XF_LATENCY      0x2000  /* set the PCI latency timer to 64, as Linux's pci_set_master()   */
                                /* does; openpci leaves it at 0 on the G-Rex (DMA test)           */

/* XF_SCAN looks for this in received frames: 4 bytes, repeated, as "ping -p a55a1234" sends */
#define SCAN_PATTERN    0xA55A1234
#define SCAN_MINRUN     8       /* longwords in a row that make a match */

/* G-Rex bridge registers, from NetBSD (sys/arch/amiga/pci/p5pbreg.h): 0 is said to hold a */
/* big-endian mode bit (0x02), 0x10 perhaps an interrupt enable. Only read, never written.  */
#define GREX_BRIDGE     0xFFFE0000

/* Interrupts the driver handles */
#define INTMASK     (INT_SYSERR | INT_LINKCHG | INT_RXDESCUNAVAIL | INT_RXFIFOOVER | \
                     INT_TXERR | INT_TXOK | INT_RXERR | INT_RXOK)

/* Cards of the RTL8169 family, and boards built on it under other vendors' IDs */
static const struct { UWORD vendor, device; } CardIDs[] =
{
    { 0x10EC, 0x8169 },     /* Realtek RTL8169/8110 */
    { 0x10EC, 0x8167 },     /* Realtek RTL8169SC/8110SC */
    { 0x1186, 0x4300 },     /* D-Link DGE-528T */
    { 0x1186, 0x4302 },     /* D-Link DGE-530T rev C */
    { 0x1737, 0x1032 },     /* Linksys EG1032 v3 */
    { 0x16EC, 0x0116 },     /* U.S. Robotics USR997902 */
};
#define NUM_CARD_IDS (sizeof(CardIDs) / sizeof(CardIDs[0]))

/* Units 0 to MAX_UNITS-1, one card each. The unit number is one digit of DEV_UNITNAME   */
/* (rev.h), the name of the unit's task, port and interrupt server.                        */
#define MAX_UNITS        4
#define UNIT_DIGIT       (sizeof(DEV_UNITNAME) - 3)   /* the 'x' before the closing ')' */
_Static_assert(MAX_UNITS <= 10, "unit names have room for one digit");

// Unit flags.

#define UF_CONFIGURED   0x01
#define UF_ONLINE       0x02
#define UF_PROMISCUOUS  0x04
#define UF_EXCLUSIVE    0x08    /* opened with SANA2OPF_MINE */

/* Private OpenDevice() flag for diagnostic tools (s2stat): open the unit for queries only. */
/* Such an open is allowed next to an exclusive opener, gets no buffer management and may   */
/* not read or write packets, so it cannot take anything away from the exclusive opener.    */
#define OPENF_MONITOR   0x80000000

// Macro for registerized parameters (used in some OS functions).

#define reg(a) __asm(#a)

// Macro for declaring local libraries bases.

#define USE(a) struct Library *a = dd->dd_##a;
#define USE_U(a) struct Library *a = ud->ud_##a;

// Debug output to the serial port, only in a PDEBUG build. Never per packet: serial output
// takes far longer than a packet.

#include <clib/debug_protos.h>

#if PDEBUG
#define DBG(a) KPrintF(a "\n")
#define DBG1(a, b) KPrintF(a "\n", (LONG)(b))
#define DBG2(a, b, c) KPrintF(a "\n", (LONG)(b), (LONG)(c))
#else
#define DBG(a)
#define DBG1(a, b)
#define DBG2(a, b, c)
#endif

/* Serial output for one-time initialisation messages, in every build */
#define INIT_DBG(a) KPrintF(a "\n")
#define INIT_DBG1(a, b) KPrintF(a "\n", (LONG)(b))
#define INIT_DBG2(a, b, c) KPrintF(a "\n", (LONG)(b), (LONG)(c))
#define INIT_DBG3(a, b, c, d) KPrintF(a "\n", (LONG)(b), (LONG)(c), (LONG)(d))

///
/// register and descriptor access

/* The card is little-endian. The PCI bridges keep byte lanes as they are, so a 16- or     */
/* 32-bit access from the big-endian CPU sees the bytes reversed: swap them. Byte accesses  */
/* need nothing. The same holds for descriptors, which the card reads and writes by DMA.    */

static inline UWORD le16(UWORD x)
{
    return (UWORD)((x << 8) | (x >> 8));
}

static inline ULONG le32(ULONG x)
{
    return (x << 24) | ((x & 0xFF00) << 8) | ((x >> 8) & 0xFF00) | (x >> 24);
}

#define R8(o)       (ud->ud_Regs[o])
#define R16(o)      le16(*(volatile UWORD *)(ud->ud_Regs + (o)))
#define R32(o)      le32(*(volatile ULONG *)(ud->ud_Regs + (o)))
#define W8(o, v)    (ud->ud_Regs[o] = (v))
#define W16(o, v)   (*(volatile UWORD *)(ud->ud_Regs + (o)) = le16(v))
#define W32(o, v)   (*(volatile ULONG *)(ud->ud_Regs + (o)) = le32(v))

/* Descriptor fields: little-endian, unless XF_NODESCSWAP says the bridge swaps DMA data */
#define DESC32(x)   ((ud->ud_XFlags & XF_NODESCSWAP) ? (ULONG)(x) : le32(x))

///
/// diagnostics

/* Diagnostic counters and state, readable at any time with S2_GETSPECIALSTATS (see the   */
/* s2stat tool). They are copied in the caller's context, so they can be read even when    */
/* the unit task is stuck - DG_TASKSTATE then tells where.                                 */

enum
{
    /* Unit task and card setup */
    DG_TASKSTATE,     /* what the unit task is doing, TS_* */
    DG_TASKPRI,       /* priority of the unit task */
    DG_MMUINHIBIT,    /* 1 if mmu.library reports the card registers mapped cache-inhibited */
    DG_DMAUNCACHED,   /* 1 if mmu.library reports the DMA memory cache-inhibited */
    DG_DMAADDR,       /* logical address of the receive ring, the start of the DMA memory */
    DG_DMAPCIADDR,    /* its PCI address, as the card is given it */
    DG_CHIPVERSION,   /* chip version bits of TXCONFIG */
    DG_PHYSTATUS,     /* PHY status register when last read: link, speed, duplex */
    DG_LINKCHANGES,   /* link change interrupts */

    /* Requests from the stack */
    DG_READSQUEUED,   /* CMD_READ requests received */
    DG_WRITESQUEUED,  /* CMD_WRITE/S2_BROADCAST requests received */

    /* Interrupts */
    DG_INTERRUPTS,    /* interrupts claimed by IntCode() */
    DG_SERVICERUNS,   /* ServiceCard() calls */
    DG_INTSEEN,       /* all interrupt status bits ever seen */
    DG_LASTINTSTATUS, /* last non-zero interrupt status seen by ServiceCard() */
    DG_SYSERRORS,     /* PCI bus errors reported by the card */

    /* Receive */
    DG_RXFRAMES,      /* descriptors handed back by the card */
    DG_RXDELIVERED,   /* received frames handed to a pending CMD_READ */
    DG_RXNOREADER,    /* received frames dropped: no pending CMD_READ for the packet type */
    DG_LASTDROPTYPE,  /* packet type of the last frame dropped that way */
    DG_RXRINGNEXT,    /* driver's position in the receive ring */

    /* Receive errors */
    DG_RXRINGFULL,    /* times the card found no free receive descriptor */
    DG_RXFIFOOVER,    /* receive FIFO overflows */
    DG_RXMISSED,      /* card tally: frames the card could not store */
    DG_RXERRORS,      /* frames the card handed back marked bad (CRC, runt, too long) */
    DG_LASTRXSTATUS,  /* the receive status of the last such frame */
    DG_GUARDHITS,     /* guard bytes the card overwrote: it wrote outside the frame buffers */
    DG_LASTGUARDHIT,  /* offset in the DMA block of the last one, see CheckGuards() */
    DG_DESCADDRBAD,   /* receive descriptors handed back with a changed buffer address */

    /* Transmit */
    DG_TXSTARTED,     /* frames handed to the card */
    DG_TXDONE,        /* frames the card reported sent */
    DG_TXRINGFULL,    /* times writes waited because every transmit descriptor was in use */
    DG_TXINFLIGHT,    /* transmit descriptors in use */

    /* Transmit errors */
    DG_TXERRORS,      /* transmit error interrupts */
    DG_LASTPCISTATUS, /* PCI status when the card last reported a bus error (SysErrors) */

    /* Card registers, read when the counters are requested */
    DG_XFLAGS,        /* experiment flags, XF_* */
    DG_PCICMDSTATUS,  /* PCI status << 16 | PCI command */
    DG_REGCHIPCMD,    /* CHIPCMD */
    DG_REGINTSTATUS,  /* INTRSTATUS */
    DG_REGINTMASK,    /* INTRMASK */
    DG_REGTXCONFIG,   /* TXCONFIG */
    DG_REGRXCONFIG,   /* RXCONFIG */
    DG_REGCPLUSCMD,   /* CPLUSCMD */
    DG_REGTXDESC,     /* TXDESC_LO: transmit ring address the card has */
    DG_REGRXDESC,     /* RXDESC_LO: receive ring address the card has */
    DG_TXDESCTAIL,    /* opts1 of the oldest transmit descriptor in use, as stored in memory */
    DG_TXTAILOPTS2,   /* ... its opts2 */
    DG_TXTAILADDR,    /* ... its addr_lo */
    DG_TXTAILADDRHI,  /* ... its addr_hi */
    DG_RXDESCNEXT,    /* opts1 of the next receive descriptor, as stored in memory */

    /* DMA tests */
    DG_PATTERNRUNS,   /* XF_SCAN: places in RAM holding SCAN_PATTERN, see ScanMemory() */
    DG_PATTERNADDR,   /* ... the address of the first */
    DG_WRITEBACKS,    /* XF_SCAN: places holding the transmit write-back that did not arrive */
    DG_BRIDGEREG0,    /* XF_BRIDGEREG: the longword at GREX_BRIDGE, see ReadBridgeRegs() */
    DG_BRIDGEREG10,   /* ... and at GREX_BRIDGE + $10 */
    DG_COUNT
};

#define TS_WAITING   0 /* in Wait() */
#define TS_PORT      1 /* handling requests */
#define TS_SERVICE   2 /* in ServiceCard() */
#define TS_RECEIVE   3 /* taking frames from the receive ring */
#define TS_SEND      4 /* filling transmit descriptors */

/* Record names, as S2_GETSPECIALSTATS reports them; s2stat groups them by these names */
static const char *const DiagNames[DG_COUNT] =
{
    [DG_TASKSTATE] = "TaskState",
    [DG_TASKPRI] = "TaskPri",
    [DG_MMUINHIBIT] = "MMUInhibit",
    [DG_DMAUNCACHED] = "DmaUncached",
    [DG_DMAADDR] = "DmaAddr",
    [DG_DMAPCIADDR] = "DmaPciAddr",
    [DG_CHIPVERSION] = "ChipVersion",
    [DG_PHYSTATUS] = "PhyStatus",
    [DG_LINKCHANGES] = "LinkChanges",
    [DG_READSQUEUED] = "ReadsQueued",
    [DG_WRITESQUEUED] = "WritesQueued",
    [DG_INTERRUPTS] = "Interrupts",
    [DG_SERVICERUNS] = "ServiceRuns",
    [DG_INTSEEN] = "IntSeen",
    [DG_LASTINTSTATUS] = "LastIntStatus",
    [DG_SYSERRORS] = "SysErrors",
    [DG_RXFRAMES] = "RxFrames",
    [DG_RXDELIVERED] = "RxDelivered",
    [DG_RXNOREADER] = "RxNoReader",
    [DG_LASTDROPTYPE] = "LastDropType",
    [DG_RXRINGNEXT] = "RxRingNext",
    [DG_RXRINGFULL] = "RxRingFull",
    [DG_RXFIFOOVER] = "RxFifoOver",
    [DG_RXMISSED] = "RxMissed",
    [DG_RXERRORS] = "RxErrors",
    [DG_LASTRXSTATUS] = "LastRxStatus",
    [DG_GUARDHITS] = "GuardHits",
    [DG_LASTGUARDHIT] = "LastGuardHit",
    [DG_DESCADDRBAD] = "DescAddrBad",
    [DG_TXSTARTED] = "TxStarted",
    [DG_TXDONE] = "TxDone",
    [DG_TXRINGFULL] = "TxRingFull",
    [DG_TXINFLIGHT] = "TxInFlight",
    [DG_TXERRORS] = "TxErrors",
    [DG_LASTPCISTATUS] = "LastPciStatus",
    [DG_XFLAGS] = "XFlags",
    [DG_PCICMDSTATUS] = "PciCmdStatus",
    [DG_REGCHIPCMD] = "ChipCmd",
    [DG_REGINTSTATUS] = "IntrStatus",
    [DG_REGINTMASK] = "IntrMask",
    [DG_REGTXCONFIG] = "TxConfig",
    [DG_REGRXCONFIG] = "RxConfig",
    [DG_REGCPLUSCMD] = "CPlusCmd",
    [DG_REGTXDESC] = "TxDescAddr",
    [DG_REGRXDESC] = "RxDescAddr",
    [DG_TXDESCTAIL] = "TxDescTail",
    [DG_TXTAILOPTS2] = "TxTailOpts2",
    [DG_TXTAILADDR] = "TxTailAddr",
    [DG_TXTAILADDRHI] = "TxTailAddrHi",
    [DG_RXDESCNEXT] = "RxDescNext",
    [DG_PATTERNRUNS] = "PatternRuns",
    [DG_PATTERNADDR] = "PatternAddr",
    [DG_WRITEBACKS] = "WriteBacks",
    [DG_BRIDGEREG0] = "BridgeReg0",
    [DG_BRIDGEREG10] = "BridgeReg10",
};

#define DIAG(n) (ud->ud_Diag[n])

/* Priority of the unit task, which does all packet work. The receive ring holds RX_RING    */
/* frames, so the task should get the CPU soon after the card's interrupt.                  */
#define UNIT_TASK_PRI      6
#define UNIT_TASK_PRI_VAR  "openpci-rtl8169.pri"

///
/// device structures

struct DevData
{
    struct Library dd_Lib;
    APTR dd_SegList;
    struct Library *dd_SysBase;
    struct Library *dd_OpenPciBase;
    struct Library *dd_UtilityBase;
    struct Library *dd_DOSBase;
    struct Library *dd_TimerBase;
    struct Library *dd_MMUBase;  /* optional, see is_cache_inhibited() */
    struct UnitData *dd_Units[MAX_UNITS];
    struct timerequest dd_Treq;
};

struct UnitData
{
    struct Message ud_Message;
    volatile UBYTE *ud_Regs;         /* the card's register window */
    struct Library *ud_SysBase;
    struct Library *ud_OpenPciBase;
    struct Library *ud_DOSBase;
    struct Library *ud_TimerBase;
    struct Library *ud_MMUBase;      /* optional, see is_cache_inhibited() */
    struct Interrupt ud_IntServer;   /* in the unit, not a separate allocation */
    UBYTE ud_IntInstalled;
    UWORD ud_IntMask;                /* interrupts enabled on the card, INTMASK or less */
    UBYTE *ud_Guard;                 /* DMA_GUARD bytes after the last buffer */
    struct Task *ud_Task;
    struct MsgPort *ud_TaskPort;
    struct MinList ud_RxQueue;
    struct SignalSemaphore ud_RxSem;
    struct MinList ud_TxQueue;
    struct SignalSemaphore ud_TxSem;
    struct pci_dev *ud_PciDev;
    struct Library *ud_P96Base;      /* XF_VRAM only, see AllocVram() */
    struct BitMap *ud_VramBitMap;    /* XF_VRAM only: the bitmap holding the DMA memory */
    struct MemHeader *ud_DmaHeader;  /* XF_MBFAST only: the memory region it came from */
    UBYTE ud_DmaChip;                /* XF_CHIPMEM only: allocated with AllocMem() */

    /* DMA memory, see AllocRings(). Logical addresses for the CPU, PCI addresses for the card */
    APTR ud_DmaMem;
    struct RtlDesc *ud_RxRing;
    struct RtlDesc *ud_TxRing;
    ULONG ud_RxRingPhys;
    ULONG ud_TxRingPhys;
    UBYTE *ud_RxBuf[RX_RING];
    UBYTE *ud_TxBuf[TX_RING];
    ULONG ud_RxBufPhys[RX_RING];
    ULONG ud_TxBufPhys[TX_RING];

    /* Ring state, unit task only */
    UWORD ud_RxNext;                 /* next receive descriptor the card hands back */
    UWORD ud_TxHead;                 /* next free transmit descriptor */
    UWORD ud_TxTail;                 /* oldest transmit descriptor in use */
    volatile UWORD ud_TxCount;       /* transmit descriptors in use; read by DevBeginIO() */

    ULONG ud_OpenCnt;
    ULONG ud_ServiceMask;
    ULONG ud_LinkBps;                /* link speed, 0 without link */
    UBYTE ud_Name[sizeof(DEV_UNITNAME)];
    UBYTE ud_EtherAddress[ETHER_ADDR_LEN];
    UBYTE ud_SoftAddress[ETHER_ADDR_LEN];
    struct Sana2DeviceStats ud_DevStats;
    ULONG ud_Diag[DG_COUNT];
    UBYTE ud_Flags;
    BYTE ud_ServiceBit;
    UBYTE ud_Unit;            /* unit number, index into dd_Units[] */
    UBYTE ud_IntMasked;       /* card interrupts masked by us; only decides IntCode()'s return value */
    UBYTE ud_RegsUncached;    /* registers mapped cache-inhibited: no cache flushes for them */
    UBYTE ud_DmaUncached;     /* DMA memory cache-inhibited: no cache flushes for it */
    UWORD ud_XFlags;          /* experiment flags, XF_* */
    UBYTE ud_ChipCmdReported; /* WatchChipCmd() has reported */
};

typedef BOOL (*BuffFunc)(register APTR to reg(a0), register APTR from reg(a1), register ULONG n reg(d0));

struct BuffFunctions
{
    BuffFunc bf_CopyTo;
    BuffFunc bf_CopyFrom;
};

///
/// prototypes

struct DevData *DevInit(register void *seglist reg(a0), register struct Library *sysb reg(a6));
LONG DevOpen(register struct IOSana2Req *req reg(a1), register LONG unit reg(d0), register LONG flags reg(d1),
             register struct DevData *dd reg(a6));
APTR DevClose(register struct IOSana2Req *req reg(a1), register struct DevData *dd reg(a6));
APTR DevExpunge(register struct DevData *dd reg(a6));
LONG DevReserved(void);
void DevBeginIO(register struct IOSana2Req *req reg(a1), register struct DevData *dd reg(a6));
ULONG DevAbortIO(register struct IOSana2Req *req reg(a1), register struct DevData *dd reg(a6));
LONG IntCode(register struct UnitData *ud reg(a1));

static void IoDone(struct UnitData *ud, struct IOSana2Req *req, LONG err, LONG werr);
static LONG OpenDeviceLibraries(struct DevData *dd);
static void CloseDeviceLibraries(struct DevData *dd);
static LONG PrepareCookie(struct IOSana2Req *req, struct DevData *dd);
static struct UnitData *OpenUnit(struct DevData *dd, LONG unit, LONG flags);
static struct UnitData *InitializeUnit(struct DevData *dd, LONG unit);
static void CloseUnit(struct DevData *dd, struct UnitData *ud);
static void ExpungeUnit(struct DevData *dd, struct UnitData *ud);

static void CmdNSDQuery(struct UnitData *ud, struct IOStdReq *req);
static void S2DeviceQuery(struct UnitData *ud, struct IOSana2Req *req);
static void S2GetStationAddress(struct UnitData *ud, struct IOSana2Req *req);
static void S2GetGlobalStats(struct UnitData *ud, struct IOSana2Req *req);
static void S2GetSpecialStats(struct UnitData *ud, struct IOSana2Req *req);

static BOOL GoOnline(struct UnitData *ud);
static void TakeOffline(struct UnitData *ud);
static void FlushQueues(struct UnitData *ud, LONG err, LONG werr);
static void UnitTask(void);

///
/// tables and constants

extern struct Resident romtag;
const UBYTE IdString[] = DEV_IDSTRING;

static const void *const FuncTable[] =
{
    DevOpen,
    DevClose,
    DevExpunge,
    DevReserved,
    DevBeginIO,
    DevAbortIO,
    (APTR)-1
};

static UWORD NSDSupported[] =
{
    CMD_READ,
    CMD_WRITE,
    CMD_FLUSH,
    S2_DEVICEQUERY,
    S2_GETSTATIONADDRESS,
    S2_CONFIGINTERFACE,
    S2_BROADCAST,
    S2_GETGLOBALSTATS,
    S2_GETSPECIALSTATS,
    S2_ONLINE,
    S2_OFFLINE,
    NSCMD_DEVICEQUERY,
    0
};

///
/// helpers

/* strcpy() replacement: the driver links without a C library */
static void StrCopy(UBYTE *dest, const UBYTE *src)
{
    while ((*dest++ = *src++))
        ;
}

/* Makes CPU writes to DMA memory visible to the card, and the card's writes visible to the */
/* CPU. CacheClearE() pushes and invalidates the lines. This is only safe because the card */
/* and the CPU never write the same cache line: descriptors and buffers are 16-byte aligned */
/* and a multiple of 16 bytes, and the CPU flushes after each of its own writes.            */
static inline void DmaSync(struct UnitData *ud, APTR addr, ULONG len)
{
    if (!ud->ud_DmaUncached)
    {
        USE_U(SysBase)
        CacheClearE(addr, len, CACRF_ClearD);
    }
}

/* Register reads and writes must not be held in the data cache. The PCI bridge software   */
/* normally maps the registers cache-inhibited; otherwise flush around accesses.           */
static inline void RegSync(struct UnitData *ud)
{
    if (!ud->ud_RegsUncached)
    {
        USE_U(SysBase)
        CacheClearE((APTR)ud->ud_Regs, RTL_REGS_SIZE, CACRF_ClearD);
    }
}

/* Asks mmu.library whether every page from addr to addr + len - 1 is mapped               */
/* cache-inhibited. Never changes the mapping. FALSE without mmu.library.                   */
static BOOL is_cache_inhibited(struct UnitData *ud, ULONG addr, ULONG len)
{
    struct Library *MMUBase = ud->ud_MMUBase;
    struct TagItem notags[1] = {{TAG_DONE, 0}};
    ULONG flags = MAPP_CACHEINHIBIT | MAPP_IO;
    ULONG last = addr + len - 1;

    if (!MMUBase)
        return FALSE;
    for (; addr < last; addr += 4096)
        flags &= GetPagePropertiesA(NULL, addr, notags);
    flags &= GetPagePropertiesA(NULL, last, notags);
    return (flags & (MAPP_CACHEINHIBIT | MAPP_IO)) != 0;
}

/* Serial output of a station address on one line, as 00:E0:4C:69:00:01 */
static void PrintEtherAddress(const char *label, const UBYTE *a)
{
    KPrintF("%s %02lx:%02lx:%02lx:%02lx:%02lx:%02lx\n", (LONG)label, (LONG)a[0], (LONG)a[1],
            (LONG)a[2], (LONG)a[3], (LONG)a[4], (LONG)a[5]);
}

///
/// DevInit()
// Called when the device is loaded into memory. Makes the library base, opens the libraries
// used by the device. Returns the device base or NULL if init failed.

struct DevData *DevInit(register APTR seglist reg(a0), register struct Library *sysb reg(a6))
{
    struct DevData *dd;
    struct Library *SysBase = sysb;

    INIT_DBG("Initializing RTL8169 device...");
    if ((dd = (struct DevData *)MakeLibrary(FuncTable, NULL, NULL, sizeof(struct DevData), 0)))
    {
        UBYTE *p;

        /* MakeLibrary() is not documented to clear the base. Everything after the Library */
        /* structure starts out 0: CloseDeviceLibraries() closes only what was opened.     */
        for (p = (UBYTE *)&dd->dd_SegList; p < (UBYTE *)(dd + 1); p++)
            *p = 0;

        dd->dd_Lib.lib_Node.ln_Type = NT_DEVICE;
        dd->dd_Lib.lib_Node.ln_Name = romtag.rt_Name;
        dd->dd_Lib.lib_Flags = LIBF_CHANGED | LIBF_SUMUSED;
        dd->dd_Lib.lib_Version = DEV_VERSION;
        dd->dd_Lib.lib_Revision = DEV_REVISION;
        dd->dd_Lib.lib_IdString = romtag.rt_IdString;
        dd->dd_Lib.lib_OpenCnt = 0;
        dd->dd_SegList = seglist;
        dd->dd_SysBase = SysBase;
        if (OpenDeviceLibraries(dd))
        {
            INIT_DBG1("Device loaded, base at $%08lx.", dd);
            AddDevice((struct Device *)dd);
            return dd;
        }
        CloseDeviceLibraries(dd);

        /* Failing init code must free the base itself (see MakeLibrary()) */
        FreeMem((UBYTE *)dd - dd->dd_Lib.lib_NegSize, dd->dd_Lib.lib_NegSize + dd->dd_Lib.lib_PosSize);
    }
    return NULL;
}

///
/// DevOpen()

LONG DevOpen(register struct IOSana2Req *req reg(a1), register LONG unit reg(d0), register LONG flags reg(d1),
             register struct DevData *dd reg(a6))
{
    struct UnitData *ud;

    DBG("DevOpen() called.");
    dd->dd_Lib.lib_OpenCnt++; // expunge protection

    if ((unit >= 0) && (unit < MAX_UNITS))
    {
        if ((ud = OpenUnit(dd, unit, flags)))
        {
            req->ios2_Req.io_Error = 0;
            req->ios2_Req.io_Message.mn_Node.ln_Type = NT_REPLYMSG;
            req->ios2_Req.io_Device = (struct Device *)dd;
            req->ios2_Req.io_Unit = (struct Unit *)ud;
            if (flags & OPENF_MONITOR)
            {
                /* Query-only open: no buffer management, see DevBeginIO() */
                req->ios2_BufferManagement = NULL;
                dd->dd_Lib.lib_Flags &= ~LIBF_DELEXP;
                return 0;
            }
            if (PrepareCookie(req, dd))
            {
                dd->dd_Lib.lib_Flags &= ~LIBF_DELEXP;
                DBG("DevOpen(): device opened successfully.");
                return 0;
            }
            DBG("PrepareCookie() failed.");
            CloseUnit(dd, ud);
        }
    }
    req->ios2_Req.io_Error = IOERR_OPENFAIL;
    req->ios2_Req.io_Device = (struct Device *)-1;
    req->ios2_Req.io_Unit = (struct Unit *)-1;
    dd->dd_Lib.lib_OpenCnt--; /* end of expunge protection */
    return IOERR_OPENFAIL;
}

///
/// DevClose()

APTR DevClose(register struct IOSana2Req *req reg(a1), register struct DevData *dd reg(a6))
{
    USE(SysBase)

    DBG("DevClose() called.");
    CloseUnit(dd, (struct UnitData *)req->ios2_Req.io_Unit);

    if (req->ios2_BufferManagement)
        FreeMem(req->ios2_BufferManagement, sizeof(struct BuffFunctions));

    if (--dd->dd_Lib.lib_OpenCnt == 0)
    {
        DBG("DevClose(): open counter reached 0.");
        if (dd->dd_Lib.lib_Flags & LIBF_DELEXP)
            return DevExpunge(dd);
    }
    return 0;
}

///
/// DevExpunge()

APTR DevExpunge(register struct DevData *dd reg(a6))
{
    USE(SysBase)
    APTR seglist;

    if (dd->dd_Lib.lib_OpenCnt)
    {
        dd->dd_Lib.lib_Flags |= LIBF_DELEXP;
        return 0;
    }
    Remove((struct Node *)dd);
    CloseDeviceLibraries(dd);
    seglist = dd->dd_SegList;
    FreeMem((APTR)dd - dd->dd_Lib.lib_NegSize, (LONG)dd->dd_Lib.lib_PosSize + (LONG)dd->dd_Lib.lib_NegSize);
    DBG("DevExpunge(): expunged.");
    return seglist;
}

///
/// DevReserved()

LONG DevReserved(void)
{
    return 0;
}

///
/// DevBeginIO()

void DevBeginIO(register struct IOSana2Req *req reg(a1), register struct DevData *dd reg(a6))
{
    USE(SysBase)
    struct UnitData *ud = (struct UnitData *)req->ios2_Req.io_Unit;
    WORD i;

    switch (req->ios2_Req.io_Command)
    {
    case NSCMD_DEVICEQUERY:
        CmdNSDQuery(ud, (struct IOStdReq *)req);
        break;
    case S2_DEVICEQUERY:
        S2DeviceQuery(ud, req);
        break;
    case S2_GETSTATIONADDRESS:
        S2GetStationAddress(ud, req);
        break;
    case S2_GETGLOBALSTATS:
        S2GetGlobalStats(ud, req);
        break;
    case S2_GETSPECIALSTATS:
        S2GetSpecialStats(ud, req);
        break;

    /* These reprogram the card, which only the unit task may touch */
    case S2_CONFIGINTERFACE:
    case S2_ONLINE:
    case S2_OFFLINE:
    case CMD_FLUSH:
        req->ios2_Req.io_Flags &= ~IOF_QUICK;
        PutMsg(ud->ud_TaskPort, &req->ios2_Req.io_Message);
        break;

    case CMD_READ:
        if (!req->ios2_BufferManagement)
        {
            /* Query-only (OPENF_MONITOR) opener */
            IoDone(ud, req, S2ERR_BAD_STATE, S2WERR_GENERIC_ERROR);
            break;
        }

        /* Queued here rather than sent to the unit task: saves two task switches per read. */
        /* The queue is protected by its semaphore; the unit task takes reads from it.      */
        req->ios2_Req.io_Flags &= ~IOF_QUICK;
        req->ios2_Req.io_Message.mn_Node.ln_Type = NT_MESSAGE;   /* see DevAbortIO() */
        DIAG(DG_READSQUEUED)++;
        ObtainSemaphore(&ud->ud_RxSem);
        AddTail((struct List *)&ud->ud_RxQueue, (struct Node *)req);
        ReleaseSemaphore(&ud->ud_RxSem);
        break;

    case S2_BROADCAST:
        for (i = 0; i < ETHER_ADDR_LEN; i++)
            req->ios2_DstAddr[i] = 0xFF;
        /* fall through */
    case CMD_WRITE:
        if (!req->ios2_BufferManagement)
        {
            /* Query-only (OPENF_MONITOR) opener */
            IoDone(ud, req, S2ERR_BAD_STATE, S2WERR_GENERIC_ERROR);
            break;
        }

        /* Queued here rather than sent to the unit task, which only needs waking if a      */
        /* transmit descriptor is free: while all are in use, the transmit-done interrupt   */
        /* will take the next frame from the queue anyway.                                  */
        /*                                                                                  */
        /* No frame is lost between the two: the unit task frees descriptors before it      */
        /* looks at the queue, and the request is queued here before the count is checked.  */
        /* UF_ONLINE is checked under the semaphore: going offline clears it before         */
        /* flushing the queue under the same semaphore.                                     */
        req->ios2_Req.io_Flags &= ~IOF_QUICK;
        req->ios2_Req.io_Message.mn_Node.ln_Type = NT_MESSAGE;   /* see DevAbortIO() */
        ObtainSemaphore(&ud->ud_TxSem);
        if (!(ud->ud_Flags & UF_ONLINE))
        {
            ReleaseSemaphore(&ud->ud_TxSem);
            IoDone(ud, req, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE);
            break;
        }
        DIAG(DG_WRITESQUEUED)++;
        AddTail((struct List *)&ud->ud_TxQueue, (struct Node *)req);
        ReleaseSemaphore(&ud->ud_TxSem);
        if (ud->ud_TxCount < TX_RING)
            Signal(ud->ud_Task, ud->ud_ServiceMask);
        break;

    /* Unimplemented but valid SANA2 commands - return not supported */
    case S2_ADDMULTICASTADDRESS:
    case S2_DELMULTICASTADDRESS:
    case S2_TRACKTYPE:
    case S2_UNTRACKTYPE:
    case S2_GETTYPESTATS:
    case S2_ONEVENT:
    case S2_READORPHAN:
        IoDone(ud, req, S2ERR_NOT_SUPPORTED, S2WERR_GENERIC_ERROR);
        break;

    default:
        DBG1("DevBeginIO(): unknown command code %ld.", req->ios2_Req.io_Command);
        IoDone(ud, req, IOERR_NOCMD, S2WERR_GENERIC_ERROR);
        break;
    }
}

///
/// DevAbortIO()

ULONG DevAbortIO(register struct IOSana2Req *req reg(a1), register struct DevData *dd reg(a6))
{
    USE(SysBase)
    struct UnitData *ud = (struct UnitData *)req->ios2_Req.io_Unit;
    struct MinList *list;
    struct MinNode *node;
    struct SignalSemaphore *sem;

    DBG2("DevAbortIO: aborting $%08lx, command %ld.", req, req->ios2_Req.io_Command);
    switch (req->ios2_Req.io_Command)
    {
    case CMD_READ:
        list = &ud->ud_RxQueue;
        sem = &ud->ud_RxSem;
        break;

    case CMD_WRITE:
    case S2_BROADCAST:
        list = &ud->ud_TxQueue;
        sem = &ud->ud_TxSem;
        break;

    default:
        return IOERR_NOCMD;
    }

    /* Only requests still in a queue can be aborted; a frame in a descriptor goes out */
    ObtainSemaphore(sem);
    for (node = list->mlh_Head; node->mln_Succ; node = node->mln_Succ)
    {
        if (node == (struct MinNode *)req)
        {
            if (((struct Message *)node)->mn_Node.ln_Type != NT_REPLYMSG)
            {
                Remove((struct Node *)node);
                req->ios2_Req.io_Error = IOERR_ABORTED;
                ReplyMsg((struct Message *)node);
            }
            break;
        }
    }
    ReleaseSemaphore(sem);
    return 0;
}

///

// AUXILIARY FUNCTIONS

/// IoDone()
// Ends an IORequest with the given error codes. Requests with IOF_QUICK cleared are replied.

static void IoDone(struct UnitData *ud, struct IOSana2Req *req, LONG err, LONG werr)
{
    USE_U(SysBase)

    req->ios2_Req.io_Error = err;
    req->ios2_WireError = werr;
    if (!(req->ios2_Req.io_Flags & IOF_QUICK))
        ReplyMsg(&req->ios2_Req.io_Message);
}

///
/// OpenDeviceLibraries()

static LONG OpenDeviceLibraries(struct DevData *dd)
{
    USE(SysBase)

    /* Version 37 (AmigaOS 2.04), as openpci.library: nothing newer is called */
    if (!(dd->dd_UtilityBase = OpenLibrary("utility.library", 37)))
        return FALSE;
    if (!(dd->dd_OpenPciBase = OpenLibrary("openpci.library", 5)))
    {
        INIT_DBG("openpci.library version 5 or newer is required");
        return FALSE;
    }
    if (!(dd->dd_DOSBase = OpenLibrary("dos.library", 37)))
        return FALSE;
    if (OpenDevice("timer.device", UNIT_MICROHZ, (struct IORequest *)&dd->dd_Treq, 0) != 0)
        return FALSE;
    dd->dd_TimerBase = (struct Library *)dd->dd_Treq.tr_node.io_Device;

    /* Optional: is_cache_inhibited() asks it how the card and the DMA memory are mapped */
    dd->dd_MMUBase = OpenLibrary("mmu.library", 39);
    if (!dd->dd_MMUBase)
        INIT_DBG("mmu.library not available - will flush caches");

    return TRUE;
}

///
/// CloseDeviceLibraries()

static void CloseDeviceLibraries(struct DevData *dd)
{
    USE(SysBase)

    if (dd->dd_DOSBase)
        CloseLibrary(dd->dd_DOSBase);
    if (dd->dd_OpenPciBase)
        CloseLibrary(dd->dd_OpenPciBase);
    if (dd->dd_UtilityBase)
        CloseLibrary(dd->dd_UtilityBase);
    if (dd->dd_TimerBase)
        CloseDevice((struct IORequest *)&dd->dd_Treq);
    if (dd->dd_MMUBase)
        CloseLibrary(dd->dd_MMUBase);
}

///
/// PrepareCookie()

static LONG PrepareCookie(struct IOSana2Req *req, struct DevData *dd)
{
    USE(SysBase)
    USE(UtilityBase)
    struct BuffFunctions *bfun;

    if (!req->ios2_BufferManagement)
        return FALSE;
    if (!(bfun = AllocMem(sizeof(struct BuffFunctions), MEMF_ANY)))
        return FALSE;

    bfun->bf_CopyFrom = (APTR)GetTagData(S2_CopyFromBuff, 0, (struct TagItem *)req->ios2_BufferManagement);
    bfun->bf_CopyTo = (APTR)GetTagData(S2_CopyToBuff, 0, (struct TagItem *)req->ios2_BufferManagement);
    if (bfun->bf_CopyFrom && bfun->bf_CopyTo)
    {
        req->ios2_BufferManagement = bfun;
        return TRUE;
    }
    FreeMem(bfun, sizeof(struct BuffFunctions));
    return FALSE;
}

///
/// RunTask()

static LONG RunTask(struct DevData *dd, struct UnitData *ud)
{
    USE(SysBase)
    USE(DOSBase)
    LONG pri = UNIT_TASK_PRI;
    UBYTE buffer[16];
    WORD i;

    /* The priority can be overridden for experiments: SetEnv openpci-rtl8169.pri <n> */
    if (GetVar(UNIT_TASK_PRI_VAR, buffer, sizeof(buffer), 0) > 0)
    {
        LONG value;

        if (StrToLong(buffer, &value) > 0 && value >= -20 && value <= 60)
            pri = value;
    }
    DIAG(DG_TASKPRI) = pri;

    if ((ud->ud_Task = (struct Task *)CreateNewProcTags(
            NP_Entry, (LONG)UnitTask,
            NP_Name, (LONG)ud->ud_Name,
            NP_Priority, pri,
            NP_StackSize, 8192,
            TAG_END)))
    {
        for (i = 0; i < 50; i++)
        {
            if (!(ud->ud_TaskPort = FindPort(ud->ud_Name)))
                Delay(1);
            else
            {
                /* Hand the unit to its task. The task keeps this message until it exits */
                /* and replies it then; KillTask() supplies the reply port.              */
                ud->ud_Message.mn_Node.ln_Type = NT_MESSAGE;
                ud->ud_Message.mn_Length = sizeof(struct UnitData);
                ud->ud_Message.mn_ReplyPort = NULL;
                PutMsg(ud->ud_TaskPort, &ud->ud_Message);
                return TRUE;
            }
        }
    }

    /* No task, or one that never opened its port: it holds no reference to the unit, so */
    /* forget it rather than have ExpungeUnit() signal it and wait for it forever.        */
    ud->ud_Task = NULL;
    return FALSE;
}

///
/// KillTask()

/* Tells the unit task to quit and waits until it has. The task replies the unit message   */
/* as its last action. The reply port is created here, by the task that is closing the     */
/* unit: a message port only wakes the task that created it, and the unit is not           */
/* necessarily closed by the task that opened it (Roadshow's NetShutdown is not).          */

static void KillTask(struct DevData *dd, struct UnitData *ud)
{
    USE(SysBase)
    USE(DOSBase)
    struct MsgPort *port;

    port = CreateMsgPort();

    /* If the task could not set itself up it has replied (without a port) and gone already. */
    /* Otherwise it only looks at the reply port when it replies, after it got the signal.   */
    Forbid();
    if (ud->ud_Message.mn_Node.ln_Type == NT_FREEMSG)
    {
        Permit();
        if (port)
            DeleteMsgPort(port);
        return;
    }
    ud->ud_Message.mn_ReplyPort = port;
    Signal(ud->ud_Task, SIGBREAKF_CTRL_C);
    Permit();

    if (port)
    {
        WaitPort(port);
        GetMsg(port);
        DeleteMsgPort(port);
    }
    else
    {
        /* No port to be had: a reply without one just marks the message as free */
        while (ud->ud_Message.mn_Node.ln_Type != NT_FREEMSG)
            Delay(1);
    }
    DBG("Task dead.");
}

///
/// ClearGlobalStats()

static void ClearGlobalStats(struct UnitData *ud)
{
    USE_U(TimerBase)

    ud->ud_DevStats.PacketsReceived = 0;
    ud->ud_DevStats.PacketsSent = 0;
    GetSysTime(&ud->ud_DevStats.LastStart);
}

///
/// OpenUnit()

static struct UnitData *OpenUnit(struct DevData *dd, LONG unit, LONG flags)
{
    struct UnitData *ud = dd->dd_Units[unit];

    /* Promiscuous mode requires exclusive access */
    if ((flags & SANA2OPF_PROM) && !(flags & SANA2OPF_MINE))
        return NULL;

    if (!ud && !(ud = InitializeUnit(dd, unit)))
        return NULL;

    /* Exclusive access: reject an exclusive open of a unit somebody else has open, and any */
    /* open of a unit somebody else holds exclusively.                                      */
    if (!(flags & OPENF_MONITOR) && ud->ud_OpenCnt &&
        ((flags & SANA2OPF_MINE) || (ud->ud_Flags & UF_EXCLUSIVE)))
        return NULL;

    if (flags & SANA2OPF_MINE)
        ud->ud_Flags |= UF_EXCLUSIVE;
    if (flags & SANA2OPF_PROM)
        ud->ud_Flags |= UF_PROMISCUOUS;

    ud->ud_OpenCnt++;
    DBG2("%s opened [%ld].", ud->ud_Name, ud->ud_OpenCnt);
    return ud;
}

///
/// CloseUnit()

static void CloseUnit(struct DevData *dd, struct UnitData *ud)
{
    DBG1("%s closed.", ud->ud_Name);
    if (!(--ud->ud_OpenCnt))
        ExpungeUnit(dd, ud);
}

///

// HARDWARE ACCESS FUNCTIONS

/// FindHardware()

/* Finds the unit-th card of the RTL8169 family on the PCI bus(es), claims it and maps its */
/* registers. Prefers the memory-mapped register window; the I/O window holds the same     */
/* registers and is used if the card has no memory BAR.                                    */

static BOOL FindHardware(struct DevData *dd, struct UnitData *ud, WORD unit)
{
    USE(OpenPciBase)
    struct pci_dev *dev = NULL;
    struct TagItem tags[19];
    ULONG vendor, device, owner;
    ULONG addr[6], size[6], flags[6];
    WORD i, found = -1, io = -1, mem = -1;

    while ((dev = pci_find_device(0xFFFF, 0xFFFF, dev)))
    {
        vendor = device = 0;
        tags[0].ti_Tag = PRM_Vendor;  tags[0].ti_Data = (ULONG)&vendor;
        tags[1].ti_Tag = PRM_Device;  tags[1].ti_Data = (ULONG)&device;
        tags[2].ti_Tag = TAG_END;     tags[2].ti_Data = 0;
        GetBoardAttrsA(dev, tags);
        for (i = 0; i < NUM_CARD_IDS; i++)
        {
            if (CardIDs[i].vendor == vendor && CardIDs[i].device == device)
                break;
        }
        if (i < NUM_CARD_IDS && ++found == unit)
            break;
    }
    if (!dev)
        return FALSE;

    /* Someone else's card? */
    owner = 0;
    tags[0].ti_Tag = PRM_BoardOwner;  tags[0].ti_Data = (ULONG)&owner;
    tags[1].ti_Tag = TAG_END;         tags[1].ti_Data = 0;
    GetBoardAttrsA(dev, tags);
    if (owner && owner != (ULONG)dd)
    {
        INIT_DBG1("Card of unit %ld is in use by another driver", unit);
        return FALSE;
    }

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
    if (mem < 0)
    {
        INIT_DBG("RTL8169: no register window found");
        return FALSE;
    }

    tags[0].ti_Tag = PRM_BoardOwner;  tags[0].ti_Data = (ULONG)dd;
    tags[1].ti_Tag = TAG_END;         tags[1].ti_Data = 0;
    SetBoardAttrsA(dev, tags);

    ud->ud_PciDev = dev;
    ud->ud_Regs = (volatile UBYTE *)addr[mem];
    KPrintF("RTL8169: unit %ld is %04lx:%04lx, registers in BAR %ld at $%08lx\n",
            (LONG)unit, vendor, device, (LONG)mem, addr[mem]);
    return TRUE;
}

///
/// ReleaseHardware()

static void ReleaseHardware(struct DevData *dd, struct UnitData *ud)
{
    USE(OpenPciBase)
    struct TagItem tags[2] = {{PRM_BoardOwner, 0}, {TAG_END, 0}};

    if (ud->ud_PciDev)
    {
        SetBoardAttrsA(ud->ud_PciDev, tags);
        ud->ud_PciDev = NULL;
    }
}

///
/// PciAddress()

/* The address under which the card reaches 'len' bytes of DMA memory at 'logical', or 0.  */
/*                                                                                          */
/* On the G-Rex, PCI cards reach CPU board memory directly, and AllocateDMAMemoryForBoard()  */
/* hands out such memory. But pci_logic_to_physic_addr() only translates addresses in the    */
/* PCI window and returns NULL for it (openpci 40.16). G-Rex drivers have always given the   */
/* card the physical 68k address of memory on the CPU board, so do that there: CachePreDMA() */
/* returns it (with mmu.library, past any remapping) and says how much of the range is       */
/* contiguous. Only on the G-Rex: on other bridges the card cannot reach host memory at all. */

static ULONG PciAddress(struct UnitData *ud, APTR logical, ULONG len)
{
    USE_U(SysBase)
    USE_U(OpenPciBase)
    ULONG phys, plen;

    if ((phys = (ULONG)pci_logic_to_physic_addr(logical, ud->ud_PciDev)))
        return phys;
    if (!(pci_bus() & (GrexA1200Bus | GrexA4000Bus)))
        return 0;

    plen = len;
    phys = (ULONG)CachePreDMA(logical, &plen, 0);
    CachePostDMA(logical, &plen, 0);
    return plen >= len ? phys : 0;
}

///
/// AllocRings()

/* Allocates the descriptor rings and every descriptor's buffer in one block of DMA memory  */
/* from openpci, which knows whether the card can reach host memory or needs memory on the */
/* PCI bus. Layout: receive ring, transmit ring (both 256-byte aligned), then the buffers.   */
/* Each part's PCI address is looked up once here, see PciAddress().                        */

/* DMA test (XF_VRAM): takes the DMA memory from graphics card memory, which is on the PCI */
/* bus, as a P96 bitmap. P96 keeps bitmaps in system RAM until it needs them on the board, */
/* so the bitmap is a friend of the Workbench screen, in its pixel format, and if it still */
/* is not on the board, it is blitted to the screen once, which makes P96 move it there.   */
/* It is locked only to learn its address: P96 blocks drawing on the board while a bitmap  */
/* is locked. P96 could move it out of graphics memory later if that ran short, so this is */
/* for testing only.                                                                        */

static BOOL VramAddress(struct UnitData *ud, struct RenderInfo *ri)
{
    struct Library *P96Base = ud->ud_P96Base;
    ULONG onboard;
    LONG lock;

    ri->Memory = NULL;
    ri->BytesPerRow = 0;
    lock = p96LockBitMap(ud->ud_VramBitMap, (UBYTE *)ri, sizeof(*ri));
    onboard = p96GetBitMapAttr(ud->ud_VramBitMap, P96BMA_ISONBOARD);
    p96UnlockBitMap(ud->ud_VramBitMap, lock);
    INIT_DBG3("RTL8169: VRAM test: bitmap memory at $%08lx, %ld bytes per row, on board %ld",
              ri->Memory, (LONG)ri->BytesPerRow, onboard);
    return onboard && ri->Memory;
}

static BOOL AllocVram(struct UnitData *ud)
{
    USE_U(SysBase)
    struct Library *P96Base, *IntuitionBase, *GfxBase;
    struct Screen *scr;
    struct BitMap *friend;
    struct RenderInfo ri;
    ULONG rows = (DMA_SIZE + 1023) / 1024, bpp, width, depth;
    RGBFTYPE format;
    BOOL ok = FALSE;

    if (!(P96Base = ud->ud_P96Base = OpenLibrary(P96NAME, 2)))
    {
        INIT_DBG("RTL8169: VRAM test: no " P96NAME);
        return FALSE;
    }
    if (!(IntuitionBase = OpenLibrary("intuition.library", 39)))
        return FALSE;
    if (!(GfxBase = OpenLibrary("graphics.library", 39)))
    {
        CloseLibrary(IntuitionBase);
        return FALSE;
    }

    if ((scr = LockPubScreen(NULL)))
    {
        friend = scr->RastPort.BitMap;
        format = p96GetBitMapAttr(friend, P96BMA_RGBFORMAT);
        bpp = p96GetBitMapAttr(friend, P96BMA_BYTESPERPIXEL);
        depth = p96GetBitMapAttr(friend, P96BMA_DEPTH);
        INIT_DBG3("RTL8169: VRAM test: Workbench screen format %ld, %ld bytes per pixel, on board %ld",
                  (LONG)format, bpp, p96GetBitMapAttr(friend, P96BMA_ISONBOARD));
        width = 1024 / (bpp ? bpp : 1);
        if (p96GetBitMapAttr(friend, P96BMA_ISP96) &&
            (ud->ud_VramBitMap = p96AllocBitMap(width, rows, depth, BMF_DISPLAYABLE, friend, format)))
        {
            if (!(ok = VramAddress(ud, &ri)))
            {
                /* Drawing it on the screen makes P96 move it to the board. The screen is */
                /* repainted over it soon enough.                                         */
                BltBitMap(ud->ud_VramBitMap, 0, 0, friend, 0, 0, 1, 1, 0xC0, 0xFF, NULL);
                WaitBlit();
                ok = VramAddress(ud, &ri);
            }
        }
        else
            INIT_DBG("RTL8169: VRAM test: no P96 bitmap");
        UnlockPubScreen(NULL, scr);
    }
    CloseLibrary(GfxBase);
    CloseLibrary(IntuitionBase);

    /* rows of 1024 bytes hold DMA_SIZE; longer rows only add a gap between them */
    if (!ok || ri.BytesPerRow < 1024)
        return FALSE;
    ud->ud_DmaMem = ri.Memory;
    return TRUE;
}

/* DMA tests (XF_CHIPMEM, XF_MBFAST): DMA memory at low addresses, from exec. If the card's */
/* writes arrive there but not in memory on the CPU board above $08000000, the bridge loses */
/* high address bits on writes. XF_MBFAST takes the first fast RAM region exec knows below  */
/* $08000000, with Allocate() on that region, since AllocMem() cannot be told where.        */

static void AllocLowMem(struct UnitData *ud)
{
    struct ExecBase *SysBase = (struct ExecBase *)ud->ud_SysBase;
    struct MemHeader *mh;

    if (ud->ud_XFlags & XF_CHIPMEM)
    {
        if ((ud->ud_DmaMem = AllocMem(DMA_SIZE, MEMF_CHIP | MEMF_PUBLIC)))
            ud->ud_DmaChip = TRUE;
        INIT_DBG1("RTL8169: chip RAM test: DMA memory at $%08lx", ud->ud_DmaMem);
        return;
    }

    Forbid();
    for (mh = (struct MemHeader *)SysBase->MemList.lh_Head; mh->mh_Node.ln_Succ;
         mh = (struct MemHeader *)mh->mh_Node.ln_Succ)
    {
        if ((mh->mh_Attributes & MEMF_FAST) && (ULONG)mh->mh_Upper <= 0x08000000 &&
            (ud->ud_DmaMem = Allocate(mh, DMA_SIZE)))
        {
            ud->ud_DmaHeader = mh;
            break;
        }
    }
    Permit();
    if (ud->ud_DmaMem)
        INIT_DBG2("RTL8169: low fast RAM test: DMA memory at $%08lx, from region at $%08lx",
                  ud->ud_DmaMem, ud->ud_DmaHeader->mh_Lower);
    else
        INIT_DBG("RTL8169: low fast RAM test: no fast RAM below $08000000 (or none free)");
}

static BOOL AllocRings(struct UnitData *ud)
{
    USE_U(SysBase)
    USE_U(OpenPciBase)
    UBYTE *p;
    ULONG phys;
    WORD i;

    /* Cache-inhibited memory saves the cache flushes; take cacheable memory if that fails */
    if (ud->ud_XFlags & XF_VRAM)
        AllocVram(ud);
    else if (ud->ud_XFlags & (XF_CHIPMEM | XF_MBFAST))
        AllocLowMem(ud);
    else
    {
        ud->ud_DmaMem = AllocateDMAMemoryForBoard(ud->ud_PciDev, DMA_SIZE, MEM_PCI | MEM_NONCACHEABLE);
        if (!ud->ud_DmaMem)
            ud->ud_DmaMem = AllocateDMAMemoryForBoard(ud->ud_PciDev, DMA_SIZE, MEM_PCI);
    }
    if (!ud->ud_DmaMem)
    {
        INIT_DBG1("RTL8169: no DMA memory (%ld bytes)", DMA_SIZE);
        return FALSE;
    }

    /* The block was ordinary, cacheable memory until now. Even if it is cache-inhibited    */
    /* from here on, the data cache may still hold valid (and dirty) lines of it, which the */
    /* CPU would go on reading, and which would later be written over what the card put     */
    /* there. Push and invalidate them before anything is written.                          */
    CacheClearE(ud->ud_DmaMem, DMA_SIZE, CACRF_ClearD);

    /* The rest of the block is cleared below; MEMF_CLEAR is not available here */
    p = (UBYTE *)(((ULONG)ud->ud_DmaMem + RING_ALIGN - 1) & ~(RING_ALIGN - 1));
    ud->ud_RxRing = (struct RtlDesc *)p;
    p += RX_RING * sizeof(struct RtlDesc);
    ud->ud_TxRing = (struct RtlDesc *)p;
    p += TX_RING * sizeof(struct RtlDesc);
    for (i = 0; i < RX_RING; i++, p += BUF_SIZE)
        ud->ud_RxBuf[i] = p;
    for (i = 0; i < TX_RING; i++, p += BUF_SIZE)
        ud->ud_TxBuf[i] = p;
    ud->ud_Guard = p;   /* DMA_GUARD bytes are left in the block after the alignment */

    ud->ud_RxRingPhys = PciAddress(ud, ud->ud_RxRing, RX_RING * sizeof(struct RtlDesc));
    ud->ud_TxRingPhys = PciAddress(ud, ud->ud_TxRing, TX_RING * sizeof(struct RtlDesc));
    phys = ud->ud_RxRingPhys && ud->ud_TxRingPhys;
    for (i = 0; i < RX_RING; i++)
    {
        ud->ud_RxBufPhys[i] = PciAddress(ud, ud->ud_RxBuf[i], BUF_SIZE);
        if (!ud->ud_RxBufPhys[i])
            phys = 0;
    }
    for (i = 0; i < TX_RING; i++)
    {
        ud->ud_TxBufPhys[i] = PciAddress(ud, ud->ud_TxBuf[i], BUF_SIZE);
        if (!ud->ud_TxBufPhys[i])
            phys = 0;
    }
    if (!phys)
    {
        INIT_DBG1("RTL8169: DMA memory at $%08lx has no PCI address", ud->ud_DmaMem);
        return FALSE;
    }

    ud->ud_DmaUncached = is_cache_inhibited(ud, (ULONG)ud->ud_DmaMem, DMA_SIZE) &&
                         !(ud->ud_XFlags & XF_FORCESYNC);
    DIAG(DG_DMAUNCACHED) = ud->ud_DmaUncached;
    DIAG(DG_DMAADDR) = (ULONG)ud->ud_RxRing;
    DIAG(DG_DMAPCIADDR) = ud->ud_RxRingPhys;
    INIT_DBG2("RTL8169: DMA memory at $%08lx, PCI address $%08lx", ud->ud_RxRing, ud->ud_RxRingPhys);
    INIT_DBG1("RTL8169: DMA memory cache-inhibited: %ld", (LONG)ud->ud_DmaUncached);
    return TRUE;
}

///
/// FreeRings()

static void FreeRings(struct UnitData *ud)
{
    USE_U(OpenPciBase)

    if (ud->ud_P96Base)
    {
        USE_U(SysBase)
        struct Library *P96Base = ud->ud_P96Base;

        if (ud->ud_VramBitMap)
            p96FreeBitMap(ud->ud_VramBitMap);
        CloseLibrary(P96Base);
        ud->ud_VramBitMap = NULL;
        ud->ud_P96Base = NULL;
        ud->ud_DmaMem = NULL;
    }
    else if (ud->ud_DmaChip || ud->ud_DmaHeader)
    {
        USE_U(SysBase)

        if (ud->ud_DmaChip)
            FreeMem(ud->ud_DmaMem, DMA_SIZE);
        else
        {
            Forbid();
            Deallocate(ud->ud_DmaHeader, ud->ud_DmaMem, DMA_SIZE);
            Permit();
        }
        ud->ud_DmaChip = FALSE;
        ud->ud_DmaHeader = NULL;
        ud->ud_DmaMem = NULL;
    }
    else if (ud->ud_DmaMem)
    {
        ReleaseDMAMemoryForBoard(ud->ud_PciDev, ud->ud_DmaMem, DMA_SIZE);
        ud->ud_DmaMem = NULL;
    }
}

///
/// InitRings()

/* Gives every receive descriptor to the card and empties the transmit ring. The card must */
/* be stopped. Unit task only (or before the task exists).                                  */

static void InitRings(struct UnitData *ud)
{
    WORD i;

    for (i = 0; i < RX_RING; i++)
    {
        struct RtlDesc *d = &ud->ud_RxRing[i];

        d->opts2 = 0;
        d->addr_lo = DESC32(ud->ud_RxBufPhys[i]);
        d->addr_hi = 0;
        if (ud->ud_XFlags & XF_ONERX)   /* a ring of one descriptor */
            d->opts1 = DESC32(i == 0 ? DESC_OWN | DESC_RINGEND | BUF_SIZE : BUF_SIZE);
        else
            d->opts1 = DESC32(((ud->ud_XFlags & XF_RXNODESC) ? 0 : DESC_OWN) |
                              (i == RX_RING - 1 ? DESC_RINGEND : 0) | BUF_SIZE);
    }
    for (i = 0; i < TX_RING; i++)
    {
        struct RtlDesc *d = &ud->ud_TxRing[i];

        d->opts2 = 0;
        d->addr_lo = DESC32(ud->ud_TxBufPhys[i]);
        d->addr_hi = 0;
        d->opts1 = DESC32(i == TX_RING - 1 ? DESC_RINGEND : 0);
    }
    DmaSync(ud, ud->ud_RxRing, (RX_RING + TX_RING) * sizeof(struct RtlDesc));
    ud->ud_RxNext = ud->ud_TxHead = ud->ud_TxTail = 0;

    for (i = 0; i < RX_RING; i++)
    {
        UBYTE *g = ud->ud_RxBuf[i] + BUF_SIZE - GUARD_TAIL;
        WORD k;

        for (k = 0; k < GUARD_TAIL; k++)
            g[k] = GUARD_FILL;
        DmaSync(ud, g, GUARD_TAIL);
    }
    {
        WORD k;

        for (k = 0; k < DMA_GUARD; k++)
            ud->ud_Guard[k] = GUARD_FILL;
        DmaSync(ud, ud->ud_Guard, DMA_GUARD);
    }
    ud->ud_TxCount = 0;
}

///
/// ChipReset()

/* Software reset: stops the card and clears its state, not the station address or the PHY */
static void ChipReset(struct UnitData *ud)
{
    ULONG i;

    W16(RTL_INTRMASK, 0);
    W8(RTL_CHIPCMD, CHIPCMD_RESET);
    RegSync(ud);
    for (i = 0; i < 100000; i++)
    {
        RegSync(ud);
        if (!(R8(RTL_CHIPCMD) & CHIPCMD_RESET))
            return;
    }
    INIT_DBG("RTL8169: reset did not complete");
}

///
/// PHY access

static BOOL PhyWrite(struct UnitData *ud, UBYTE reg, UWORD value)
{
    ULONG i;

    W32(RTL_PHYAR, PHYAR_FLAG | ((ULONG)(reg & 0x1F) << PHYAR_REG_SHIFT) | value);
    RegSync(ud);
    for (i = 0; i < 20000; i++)
    {
        RegSync(ud);
        if (!(R32(RTL_PHYAR) & PHYAR_FLAG))
            return TRUE;
    }
    return FALSE;
}

///
/// GetHwAddress()

/* The station address from the card's EEPROM, which the card loads into MAC0-5 */
static void GetHwAddress(struct UnitData *ud)
{
    WORD i;

    RegSync(ud);
    for (i = 0; i < ETHER_ADDR_LEN; i++)
        ud->ud_EtherAddress[i] = R8(RTL_MAC0 + i);
    PrintEtherAddress("RTL8169: station address", ud->ud_EtherAddress);
}

///
/// WriteHwAddress()

/* The card only takes 32-bit writes to the address registers. Needs CFG9346 unlocked. */
static void WriteHwAddress(struct UnitData *ud)
{
    const UBYTE *a = ud->ud_SoftAddress;

    W32(RTL_MAC4, (ULONG)a[4] | ((ULONG)a[5] << 8));
    W32(RTL_MAC0, (ULONG)a[0] | ((ULONG)a[1] << 8) | ((ULONG)a[2] << 16) | ((ULONG)a[3] << 24));
}

///
/// ReadLinkStatus()

static void ReadLinkStatus(struct UnitData *ud)
{
    UBYTE status;

    RegSync(ud);
    status = R8(RTL_PHYSTATUS);
    DIAG(DG_PHYSTATUS) = status;
    if (!(status & PHY_LINK))
        ud->ud_LinkBps = 0;
    else if (status & PHY_1000MF)
        ud->ud_LinkBps = 1000000000;
    else if (status & PHY_100M)
        ud->ud_LinkBps = 100000000;
    else
        ud->ud_LinkBps = 10000000;
}

///
/// WatchChipCmd()

/* Bring-up aid, debug builds only: reports on serial, once per going online, when the     */
/* card's transmitter or receiver turns off by itself, and where the driver noticed.       */
#if PDEBUG
static void WatchChipCmd(struct UnitData *ud, const char *where)
{
    UBYTE cmd;

    if (ud->ud_ChipCmdReported)
        return;
    RegSync(ud);
    cmd = R8(RTL_CHIPCMD);
    if ((cmd & CHIPCMD_TXENB) == 0 || ((cmd & CHIPCMD_RXENB) == 0 && !(ud->ud_XFlags & XF_TXONLY)))
    {
        USE_U(OpenPciBase)

        ud->ud_ChipCmdReported = TRUE;
        KPrintF("RTL8169: CHIPCMD $%02lx in %s: INTRSTATUS $%04lx, RXCONFIG $%08lx, PCI status $%04lx\n",
                (LONG)cmd, (LONG)where, (LONG)R16(RTL_INTRSTATUS), R32(RTL_RXCONFIG),
                (LONG)pci_read_config_word(PCI_STATUS, ud->ud_PciDev));
        KPrintF("RTL8169: frames sent %ld, received %ld, service runs %ld\n",
                DIAG(DG_TXSTARTED), DIAG(DG_RXFRAMES), DIAG(DG_SERVICERUNS));
    }
}
#else
#define WatchChipCmd(ud, where)
#endif

///
/// IntCode()

/* Interrupt server. It does no packet work: it only masks the card's interrupts (which   */
/* releases the PCI interrupt line) and signals the unit task. ServiceCard() in the unit   */
/* task handles the events and unmasks again. All other access to the card happens in the  */
/* unit task, so nothing needs Disable() and no semaphores are used in interrupt context.  */
/* The interrupt chain is shared, so this is also called for other devices' interrupts.    */

LONG IntCode(register struct UnitData *ud reg(a1))
{
    USE_U(SysBase)
    UWORD status;
    UBYTE was_masked;

    RegSync(ud);
    status = R16(RTL_INTRSTATUS);

    /* 0xFFFF: the card does not answer (gone, or in reset) */
    if (!(status & ud->ud_IntMask) || status == 0xFFFF)
        return 0;

    /* Always mask and signal when something is pending, so the line is released whatever  */
    /* the flag says. The flag only decides whether to claim the interrupt: when the card   */
    /* was already masked it cannot have raised this one, so let the other servers on the   */
    /* shared chain have it.                                                                */
    was_masked = ud->ud_IntMasked;
    W16(RTL_INTRMASK, 0);
    RegSync(ud);
    ud->ud_IntMasked = TRUE;
    Signal(ud->ud_Task, ud->ud_ServiceMask);
    if (was_masked)
        return 0;
    DIAG(DG_INTERRUPTS)++;
    return 1;
}

///
/// InstallInterrupt() / RemoveInterrupt()

static BOOL InstallInterrupt(struct UnitData *ud)
{
    USE_U(OpenPciBase)
    struct Interrupt *intr = &ud->ud_IntServer;

    intr->is_Node.ln_Type = NT_INTERRUPT;
    intr->is_Node.ln_Pri = 0;
    intr->is_Node.ln_Name = ud->ud_Name;
    intr->is_Data = ud;
    intr->is_Code = (APTR)IntCode;
    if (!pci_add_intserver(intr, ud->ud_PciDev))
        return FALSE;
    ud->ud_IntInstalled = TRUE;
    return TRUE;
}

static void RemoveInterrupt(struct UnitData *ud)
{
    USE_U(OpenPciBase)

    if (ud->ud_IntInstalled)
    {
        pci_rem_intserver(&ud->ud_IntServer, ud->ud_PciDev);
        ud->ud_IntInstalled = FALSE;
    }
}

///
/// SetMagicReg()

/* The RTL8110SC needs a PCI timing value in register $7C that depends on the bus clock.   */
/* Values as used by the Linux r8169 driver.                                                 */
static void SetMagicReg(struct UnitData *ud, ULONG version)
{
    BOOL pci66 = (R8(RTL_CONFIG2) & 0x01) != 0;

    if (version == 0x18000000)          /* RTL8110SCd */
        W32(0x7C, pci66 ? 0x000FFFFF : 0x000FFF00);
    else if (version == 0x98000000)     /* RTL8110SCe */
        W32(0x7C, pci66 ? 0x00FFFFFF : 0x00FFFF00);
}

///
/// GoOnline()

/* Unit task only. Resets the card, gives it the rings and the station address, and starts */
/* receive and transmit. Returns FALSE if the interrupt server could not be installed; the */
/* card is left stopped then.                                                               */

static BOOL GoOnline(struct UnitData *ud)
{
    ULONG version, burst;
    UWORD cplus;

    /* Clear PCI error bits left from before (write 1 to clear), so the PCI status in   */
    /* s2stat only shows errors from now on                                             */
    {
        USE_U(OpenPciBase)
        UWORD pcistatus = pci_read_config_word(PCI_STATUS, ud->ud_PciDev);

        DBG1("RTL8169: PCI status before going online $%04lx", pcistatus);
        pci_write_config_word(PCI_STATUS, pcistatus & PCI_STATUS_ERRBITS, ud->ud_PciDev);
    }

    ChipReset(ud);
    InitRings(ud);
    ud->ud_ChipCmdReported = FALSE;

    /* Let the PHY negotiate the link afresh; a link change interrupt reports the result.   */
    /* Done before the configuration below, as Linux does. Fiber (TBI) cards have no MII PHY. */
    RegSync(ud);
    if (!(R8(RTL_PHYSTATUS) & PHY_TBI) && !(ud->ud_XFlags & XF_NOPHYRESTART))
        PhyWrite(ud, MII_BMCR, BMCR_ANENABLE | BMCR_ANRESTART);

    RegSync(ud);
    version = R32(RTL_TXCONFIG) & TXCFG_HWVER_MASK;
    DIAG(DG_CHIPVERSION) = version;

    W8(RTL_CFG9346, CFG9346_UNLOCK);
    W8(RTL_EARLYTXTHRES, 0x3F);                     /* no early transmit: whole frame first */
    cplus = R16(RTL_CPLUSCMD) & ~(CPLUS_RXVLAN | CPLUS_RXCHKSUM | CPLUS_PCIDAC);
    if (!(ud->ud_XFlags & XF_NOMULRW))
        cplus |= CPLUS_PCIMULRW;
    if (version == 0x00800000 || version == 0x04000000)  /* RTL8169S, RTL8110S */
        cplus |= 0x4000;                            /* analog PLL, as Linux does */
    W16(RTL_CPLUSCMD, cplus);
    SetMagicReg(ud, version);
    W16(RTL_INTRMITIGATE, 0);
    W16(RTL_RXMAXSIZE, BUF_SIZE);
    W32(RTL_TXDESC_HI, 0);
    W32(RTL_TXDESC_LO, ud->ud_TxRingPhys);
    W32(RTL_RXDESC_HI, 0);
    W32(RTL_RXDESC_LO, ud->ud_RxRingPhys);
    WriteHwAddress(ud);
    W8(RTL_CFG9346, CFG9346_LOCK);

    /* The RTL8169 takes its transmit and receive configuration only while enabled */
    W8(RTL_CHIPCMD, (ud->ud_XFlags & XF_TXONLY) ? CHIPCMD_TXENB : CHIPCMD_TXENB | CHIPCMD_RXENB);
    burst = (ud->ud_XFlags & XF_SMALLBURST) ? 4 : TX_DMA_BURST;
    W32(RTL_TXCONFIG, (3UL << TXCFG_IFG_SHIFT) | (burst << TXCFG_DMA_SHIFT));
    burst = (ud->ud_XFlags & XF_SMALLBURST) ? 4 : RX_DMA_BURST;
    if (ud->ud_XFlags & XF_ONERX)       /* only frames sent to us, so the test frame gets in */
        W32(RTL_RXCONFIG, (7UL << RXCFG_FIFO_SHIFT) | (burst << RXCFG_DMA_SHIFT) | RXCFG_ACCEPT_MYPHYS);
    else
        W32(RTL_RXCONFIG, (7UL << RXCFG_FIFO_SHIFT) | (burst << RXCFG_DMA_SHIFT) |
                          RXCFG_ACCEPT_BCAST | RXCFG_ACCEPT_MCAST | RXCFG_ACCEPT_MYPHYS |
                          ((ud->ud_Flags & UF_PROMISCUOUS) ? RXCFG_ACCEPT_ALLPHYS : 0));
    W32(RTL_MAR0, 0xFFFFFFFF);                      /* all multicast frames */
    W32(RTL_MAR4, 0xFFFFFFFF);
    W32(RTL_RXMISSED, 0);
    RegSync(ud);
    DBG2("RTL8169: after enabling, CHIPCMD $%02lx, CPLUSCMD $%04lx", R8(RTL_CHIPCMD), R16(RTL_CPLUSCMD));
    DBG2("RTL8169: TXCONFIG $%08lx, RXCONFIG $%08lx", R32(RTL_TXCONFIG), R32(RTL_RXCONFIG));

    W16(RTL_INTRSTATUS, 0xFFFF);
    RegSync(ud);
    WatchChipCmd(ud, "GoOnline after clearing INTRSTATUS");
    /* DMA tests with no or one receive descriptor: "no descriptor" would be raised for     */
    /* every frame, and the frame of XF_ONERX is left for XF_SCAN                           */
    ud->ud_IntMask = (ud->ud_XFlags & (XF_RXNODESC | XF_ONERX)) ?
                     INTMASK & ~(INT_RXDESCUNAVAIL | INT_RXOK | INT_RXERR | INT_RXFIFOOVER) : INTMASK;
    ud->ud_IntMasked = FALSE;
    W16(RTL_INTRMASK, ud->ud_IntMask);
    RegSync(ud);
    WatchChipCmd(ud, "GoOnline after setting INTRMASK");

    ReadLinkStatus(ud);
    DBG2("RTL8169: online, chip version $%08lx, PHY status $%02lx", version, DIAG(DG_PHYSTATUS));
    WatchChipCmd(ud, "GoOnline");
    return TRUE;
}

///
/// GoOffline()

static void GoOffline(struct UnitData *ud)
{
    USE_U(DOSBase)

    W16(RTL_INTRMASK, 0);
    ud->ud_IntMasked = TRUE;
    W8(RTL_CHIPCMD, 0);                             /* stop receive and transmit */
    RegSync(ud);

    /* Let DMA in progress finish before the descriptors are reused (unit task only) */
    Delay(1);
    RegSync(ud);

    DIAG(DG_RXMISSED) += R32(RTL_RXMISSED) & 0xFFFFFF;
    W32(RTL_RXMISSED, 0);
    W16(RTL_INTRSTATUS, 0xFFFF);
    RegSync(ud);
}

///
/// InitializeUnit()

static struct UnitData *InitializeUnit(struct DevData *dd, LONG unit)
{
    USE(SysBase)
    USE(OpenPciBase)
    struct UnitData *ud;

    if (!(ud = AllocMem(sizeof(struct UnitData), MEMF_PUBLIC | MEMF_CLEAR)))
        return NULL;

    ud->ud_Unit = unit;
    ud->ud_SysBase = dd->dd_SysBase;
    ud->ud_OpenPciBase = dd->dd_OpenPciBase;
    ud->ud_DOSBase = dd->dd_DOSBase;
    ud->ud_TimerBase = dd->dd_TimerBase;
    ud->ud_MMUBase = dd->dd_MMUBase;
    StrCopy(ud->ud_Name, DEV_UNITNAME);
    ud->ud_Name[UNIT_DIGIT] = '0' + unit;

    ud->ud_RxQueue.mlh_Head = (struct MinNode *)&ud->ud_RxQueue.mlh_Tail;
    ud->ud_RxQueue.mlh_Tail = NULL;
    ud->ud_RxQueue.mlh_TailPred = (struct MinNode *)&ud->ud_RxQueue.mlh_Head;
    InitSemaphore(&ud->ud_RxSem);
    ud->ud_TxQueue.mlh_Head = (struct MinNode *)&ud->ud_TxQueue.mlh_Tail;
    ud->ud_TxQueue.mlh_Tail = NULL;
    ud->ud_TxQueue.mlh_TailPred = (struct MinNode *)&ud->ud_TxQueue.mlh_Head;
    InitSemaphore(&ud->ud_TxSem);

    {
        USE(DOSBase)
        UBYTE buffer[16];
        LONG value;

        if (GetVar(XFLAGS_VAR, buffer, sizeof(buffer), 0) > 0 && StrToLong(buffer, &value) > 0)
            ud->ud_XFlags = value;
        DIAG(DG_XFLAGS) = ud->ud_XFlags;
        if (ud->ud_XFlags)
            INIT_DBG1("RTL8169: experiment flags $%04lx", (LONG)ud->ud_XFlags);
    }

    if (FindHardware(dd, ud, unit))
    {
        ud->ud_RegsUncached = is_cache_inhibited(ud, (ULONG)ud->ud_Regs, RTL_REGS_SIZE);
        DIAG(DG_MMUINHIBIT) = ud->ud_RegsUncached;

        INIT_DBG2("RTL8169: PCI cache line size %ld, latency timer %ld",
                  (LONG)pci_read_config_byte(PCI_CACHE_LINE_SIZE, ud->ud_PciDev),
                  (LONG)pci_read_config_byte(PCI_LATENCY_TIMER, ud->ud_PciDev));

        /* The card fetches descriptors and frames itself */
        if (ud->ud_XFlags & XF_LATENCY)
        {
            pci_write_config_byte(PCI_LATENCY_TIMER, 64, ud->ud_PciDev);
            INIT_DBG1("RTL8169: latency timer set to %ld",
                      (LONG)pci_read_config_byte(PCI_LATENCY_TIMER, ud->ud_PciDev));
        }

        if (!pci_set_master(ud->ud_PciDev))
            INIT_DBG("RTL8169: could not enable bus mastering");
        else if (AllocRings(ud))
        {
            /* The address the card loaded from its EEPROM, before anything rewrites it */
            GetHwAddress(ud);
            ChipReset(ud);

            /* The interrupt server stays installed as long as the unit exists; the card's */
            /* interrupts are masked while it is offline. It needs the unit task, which it */
            /* signals. Installed before any configuration: on the G-Rex, calling         */
            /* pci_add_intserver() after the card was configured (in GoOnline()) reset its */
            /* CHIPCMD, TXCONFIG and RXCONFIG (openpci 40.16, seen 26.11.2026).            */
            ud->ud_IntMasked = TRUE;
            if (RunTask(dd, ud) && InstallInterrupt(ud))
            {
                dd->dd_Units[unit] = ud;
                INIT_DBG1("%s initialized.", ud->ud_Name);
                return ud;
            }
        }
    }
    ExpungeUnit(dd, ud);
    return NULL;
}

///
/// ExpungeUnit()

static void ExpungeUnit(struct DevData *dd, struct UnitData *ud)
{
    USE(SysBase)

    if (!ud)
        return;

    /* The unit task takes the card offline and returns all requests before it exits */
    DBG("ExpungeUnit(): stopping the unit task.");
    if (ud->ud_Task)
        KillTask(dd, ud);

    /* Make sure the card does not touch the DMA memory any more before it is freed */
    DBG("ExpungeUnit(): resetting the card, removing the interrupt server.");
    if (ud->ud_Regs)
        ChipReset(ud);
    RemoveInterrupt(ud);
    DBG("ExpungeUnit(): releasing DMA memory and the card.");
    FreeRings(ud);
    ReleaseHardware(dd, ud);

    /* The unit may not have got as far as being registered */
    if (dd->dd_Units[ud->ud_Unit] == ud)
        dd->dd_Units[ud->ud_Unit] = NULL;
    FreeMem(ud, sizeof(struct UnitData));
    DBG("Unit expunged.");
}

///

// IMMEDIATE DEVICE COMMANDS

/// S2DeviceQuery()

static void S2DeviceQuery(struct UnitData *ud, struct IOSana2Req *req)
{
    struct Sana2DeviceQuery *query = req->ios2_StatData;

    if (!query)
    {
        IoDone(ud, req, S2ERR_BAD_ARGUMENT, S2WERR_NULL_POINTER);
        return;
    }
    query->DevQueryFormat = 0;
    query->DeviceLevel = 0;
    if (query->SizeAvailable >= 18)
        query->AddrFieldSize = ETHER_ADDR_LEN * 8;
    if (query->SizeAvailable >= 22)
        query->MTU = ETHERMTU;
    if (query->SizeAvailable >= 26)
        query->BPS = ud->ud_LinkBps ? ud->ud_LinkBps : 1000000000;
    if (query->SizeAvailable >= 30)
        query->HardwareType = S2WireType_Ethernet;
    query->SizeSupplied = query->SizeAvailable < 30 ? query->SizeAvailable : 30;
    IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
}

///
/// S2GetStationAddress()

static void S2GetStationAddress(struct UnitData *ud, struct IOSana2Req *req)
{
    USE_U(SysBase)

    CopyMem(ud->ud_SoftAddress, req->ios2_SrcAddr, ETHER_ADDR_LEN);
    CopyMem(ud->ud_EtherAddress, req->ios2_DstAddr, ETHER_ADDR_LEN);
    IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
}

///
/// S2GetGlobalStats()

static void S2GetGlobalStats(struct UnitData *ud, struct IOSana2Req *req)
{
    USE_U(SysBase)

    if (req->ios2_StatData)
    {
        CopyMem(&ud->ud_DevStats, req->ios2_StatData, sizeof(struct Sana2DeviceStats));
        IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
    }
    else
        IoDone(ud, req, S2ERR_BAD_ARGUMENT, S2WERR_NULL_POINTER);
}

///
/// ScanMemory()

/* DMA tests (XF_SCAN), run in the caller's (s2stat's) context; they take a few seconds and */
/* print on serial. They search all RAM exec knows (plus the DMA memory, if it is graphics  */
/* memory) for writes of the card that did not arrive where they should:                    */
/*                                                                                           */
/* - SCAN_PATTERN in a received frame (XF_ONERX, "ping -p a55a1234"): any run of at least    */
/*   SCAN_MINRUN longwords holding it, in either byte order and any phase. Found in receive  */
/*   buffer 0, the frame arrived; elsewhere, the distance shows where the card's writes go.  */
/* - The write-back of the oldest transmit descriptor in use, if it did not arrive: its      */
/*   first word with the owner bit cleared, as stored and with its bytes reversed.          */

static BOOL IsPattern(ULONG v)
{
    ULONG p = SCAN_PATTERN, r = le32(SCAN_PATTERN);
    WORD k;

    for (k = 0; k < 4; k++)
    {
        if (v == p || v == r)
            return TRUE;
        p = (p << 8) | (p >> 24);
        r = (r << 8) | (r >> 24);
    }
    return FALSE;
}

static void ReportPattern(struct UnitData *ud, ULONG value, ULONG start, ULONG longs)
{
    ULONG buf = (ULONG)ud->ud_RxBuf[0];

    if (++DIAG(DG_PATTERNRUNS) == 1)
        DIAG(DG_PATTERNADDR) = start;
    if (DIAG(DG_PATTERNRUNS) <= 16)
        KPrintF("RTL8169: scan: pattern $%08lx, %ld bytes at $%08lx (receive buffer 0 %s $%08lx)%s\n",
                value, longs * 4, start, (LONG)(start >= buf ? "+" : "-"),
                start >= buf ? start - buf : buf - start,
                (LONG)(start >= buf && start < buf + BUF_SIZE ? ": received correctly" : ""));
}

static void ScanMemory(struct UnitData *ud)
{
    struct ExecBase *SysBase = (struct ExecBase *)ud->ud_SysBase;
    struct RtlDesc *d = ud->ud_TxCount ? &ud->ud_TxRing[ud->ud_TxTail] : NULL;
    ULONG lower[17], upper[17];
    ULONG stored = 0, expect = 0, mask = 0, swapped = 0, swmask = 0;
    WORD regions = 0, r;
    struct MemHeader *mh;

    DIAG(DG_PATTERNRUNS) = DIAG(DG_PATTERNADDR) = DIAG(DG_WRITEBACKS) = 0;

    DmaSync(ud, ud->ud_RxRing, sizeof(struct RtlDesc));
    KPrintF("RTL8169: scan: receive descriptor 0 at $%08lx holds $%08lx, buffer 0 at $%08lx\n",
            (ULONG)ud->ud_RxRing, ud->ud_RxRing[0].opts1, (ULONG)ud->ud_RxBuf[0]);

    if (d)
    {
        DmaSync(ud, d, sizeof(struct RtlDesc));
        stored = d->opts1;
        if (DESC32(stored) & DESC_OWN)
        {
            /* Length, first/last fragment and owner bits must match; the card may add status */
            expect = DESC32(DESC32(stored) & ~DESC_OWN);
            mask = DESC32(TXS_LEN_MASK | DESC_OWN | DESC_FS | DESC_LS);
            swapped = le32(expect);
            swmask = le32(mask);
            KPrintF("RTL8169: scan: transmit descriptor at $%08lx holds $%08lx, looking for $%08lx (mask $%08lx)\n",
                    (ULONG)d, stored, expect, mask);
        }
        else
        {
            KPrintF("RTL8169: scan: transmit descriptor $%08lx was written back ($%08lx)\n", (ULONG)d, stored);
            d = NULL;
        }
    }

    Forbid();
    for (mh = (struct MemHeader *)SysBase->MemList.lh_Head;
         mh->mh_Node.ln_Succ && regions < 16;
         mh = (struct MemHeader *)mh->mh_Node.ln_Succ)
    {
        lower[regions] = ((ULONG)mh->mh_Lower + 3) & ~3UL;
        upper[regions] = (ULONG)mh->mh_Upper & ~3UL;
        regions++;
    }
    Permit();
    if (ud->ud_VramBitMap)      /* graphics memory is not in the list */
    {
        lower[regions] = (ULONG)ud->ud_DmaMem;
        upper[regions] = (ULONG)ud->ud_DmaMem + DMA_SIZE - DMA_GUARD;
        regions++;
    }

    KPrintF("RTL8169: scan: looking for pattern $%08lx in %ld regions\n", (ULONG)SCAN_PATTERN, (LONG)regions);
    for (r = 0; r < regions; r++)
    {
        volatile ULONG *a;
        ULONG prev = 0, run = 0, start = lower[r];

        KPrintF("RTL8169: scan: $%08lx-$%08lx\n", lower[r], upper[r]);
        for (a = (volatile ULONG *)lower[r]; (ULONG)a < upper[r]; a++)
        {
            ULONG v = *a;

            if (d && ((v & mask) == (expect & mask) || (v & swmask) == (swapped & swmask)))
            {
                if (++DIAG(DG_WRITEBACKS) <= 16)
                    KPrintF("RTL8169: scan: write-back $%08lx at $%08lx (descriptor %s $%08lx)%s\n",
                            v, (ULONG)a, (LONG)((ULONG)a >= (ULONG)d ? "+" : "-"),
                            (ULONG)a >= (ULONG)d ? (ULONG)a - (ULONG)d : (ULONG)d - (ULONG)a,
                            (LONG)((v & mask) == (expect & mask) ? "" : " bytes reversed"));
            }
            if (v == prev)
                run++;
            else
            {
                if (run >= SCAN_MINRUN && IsPattern(prev))
                    ReportPattern(ud, prev, start, run);
                prev = v;
                run = 1;
                start = (ULONG)a;
            }
        }
        if (run >= SCAN_MINRUN && IsPattern(prev))
            ReportPattern(ud, prev, start, run);
    }
    KPrintF("RTL8169: scan: %ld pattern runs, %ld write-backs\n", DIAG(DG_PATTERNRUNS), DIAG(DG_WRITEBACKS));
}

///
/// ReadBridgeRegs()

/* DMA test (XF_BRIDGEREG): reads two longwords of the G-Rex bridge, which NetBSD names but */
/* does not use. Only if mmu.library shows the page mapped and cache-inhibited, so that the */
/* read cannot fault or be served from the cache. $FFFFFFFF means not read.                 */

static void ReadBridgeRegs(struct UnitData *ud)
{
    USE_U(OpenPciBase)
    struct Library *MMUBase = ud->ud_MMUBase;
    struct TagItem notags[1] = {{TAG_DONE, 0}};
    ULONG props;

    DIAG(DG_BRIDGEREG0) = DIAG(DG_BRIDGEREG10) = 0xFFFFFFFF;
    if (!(pci_bus() & (GrexA1200Bus | GrexA4000Bus)))
    {
        KPrintF("RTL8169: bridge registers: not a G-Rex\n");
        return;
    }
    if (!MMUBase)
    {
        KPrintF("RTL8169: bridge registers: not read without mmu.library\n");
        return;
    }
    props = GetPagePropertiesA(NULL, GREX_BRIDGE, notags);
    KPrintF("RTL8169: bridge registers at $%08lx: page properties $%08lx\n", (ULONG)GREX_BRIDGE, props);
    if ((props & MAPP_INVALID) || !(props & (MAPP_CACHEINHIBIT | MAPP_IO)))
    {
        KPrintF("RTL8169: bridge registers: page invalid or cacheable, not read\n");
        return;
    }
    DIAG(DG_BRIDGEREG0) = *(volatile ULONG *)GREX_BRIDGE;
    DIAG(DG_BRIDGEREG10) = *(volatile ULONG *)(GREX_BRIDGE + 0x10);
    KPrintF("RTL8169: bridge registers: $%08lx, $%08lx\n", DIAG(DG_BRIDGEREG0), DIAG(DG_BRIDGEREG10));
}

///
/// S2GetSpecialStats()

static void S2GetSpecialStats(struct UnitData *ud, struct IOSana2Req *req)
{
    struct Sana2SpecialStatHeader *hdr = (struct Sana2SpecialStatHeader *)req->ios2_StatData;
    struct Sana2SpecialStatRecord *rec;
    ULONG i;

    if (!hdr)
    {
        IoDone(ud, req, S2ERR_BAD_ARGUMENT, S2WERR_NULL_POINTER);
        return;
    }

    DIAG(DG_TXINFLIGHT) = ud->ud_TxCount;
    DIAG(DG_RXRINGNEXT) = ud->ud_RxNext;

    /* Live card state. Reading these registers changes nothing on the card. */
    {
        USE_U(OpenPciBase)

        DIAG(DG_PCICMDSTATUS) = ((ULONG)pci_read_config_word(PCI_STATUS, ud->ud_PciDev) << 16) |
                                pci_read_config_word(PCI_COMMAND, ud->ud_PciDev);
        RegSync(ud);
        DIAG(DG_REGCHIPCMD) = R8(RTL_CHIPCMD);
        DIAG(DG_REGINTSTATUS) = R16(RTL_INTRSTATUS);
        DIAG(DG_REGINTMASK) = R16(RTL_INTRMASK);
        DIAG(DG_REGTXCONFIG) = R32(RTL_TXCONFIG);
        DIAG(DG_REGRXCONFIG) = R32(RTL_RXCONFIG);
        DIAG(DG_REGCPLUSCMD) = R16(RTL_CPLUSCMD);
        DIAG(DG_REGTXDESC) = R32(RTL_TXDESC_LO);
        DIAG(DG_REGRXDESC) = R32(RTL_RXDESC_LO);
        DmaSync(ud, ud->ud_RxRing, (RX_RING + TX_RING) * sizeof(struct RtlDesc));
        DIAG(DG_TXDESCTAIL) = ud->ud_TxRing[ud->ud_TxTail].opts1;
        DIAG(DG_TXTAILOPTS2) = ud->ud_TxRing[ud->ud_TxTail].opts2;
        DIAG(DG_TXTAILADDR) = ud->ud_TxRing[ud->ud_TxTail].addr_lo;
        DIAG(DG_TXTAILADDRHI) = ud->ud_TxRing[ud->ud_TxTail].addr_hi;
        DIAG(DG_RXDESCNEXT) = ud->ud_RxRing[ud->ud_RxNext].opts1;
    }

    if (ud->ud_XFlags & XF_SCAN)
        ScanMemory(ud);
    if (ud->ud_XFlags & XF_BRIDGEREG)
        ReadBridgeRegs(ud);

    rec = (struct Sana2SpecialStatRecord *)(hdr + 1);
    for (i = 0; i < DG_COUNT && i < hdr->RecordCountMax; i++)
    {
        rec[i].Type = (S2WireType_Ethernet << 16) | i;
        rec[i].Count = DIAG(i);
        rec[i].String = (STRPTR)DiagNames[i];
    }
    hdr->RecordCountSupplied = i;
    IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
}

///
/// CmdNSDQuery()

static void CmdNSDQuery(struct UnitData *ud, struct IOStdReq *req)
{
    USE_U(SysBase)
    struct NSDeviceQueryResult *qdata;
    LONG error = 0;

    if (req->io_Length < sizeof(struct NSDeviceQueryResult))
        error = IOERR_BADLENGTH;
    else if (!(qdata = (struct NSDeviceQueryResult *)req->io_Data))
        error = IOERR_BADADDRESS;
    else if (qdata->nsdqr_DevQueryFormat != 0 || qdata->nsdqr_SizeAvailable != 0)
        error = IOERR_BADLENGTH;
    else
    {
        qdata->nsdqr_SizeAvailable = sizeof(struct NSDeviceQueryResult);
        qdata->nsdqr_DeviceType = NSDEVTYPE_SANA2;
        qdata->nsdqr_DeviceSubType = 0;
        qdata->nsdqr_SupportedCommands = NSDSupported;
        req->io_Actual = sizeof(struct NSDeviceQueryResult);
    }

    /* Not IoDone(): it writes ios2_WireError, and this may be a plain IOStdReq */
    req->io_Error = error;
    if (!(req->io_Flags & IOF_QUICK))
        ReplyMsg(&req->io_Message);
}

///

// COMMANDS RUN BY THE UNIT TASK

/// S2ConfigInterface() / S2Online() / S2Offline()

static BOOL address_has_all(const UBYTE *addr, UBYTE num)
{
    WORD i;

    for (i = 0; i < ETHER_ADDR_LEN; i++)
    {
        if (addr[i] != num)
            return FALSE;
    }
    return TRUE;
}

static void S2ConfigInterface(struct UnitData *ud, struct IOSana2Req *req)
{
    USE_U(SysBase)

    ClearGlobalStats(ud);
    if (ud->ud_Flags & UF_CONFIGURED)
        IoDone(ud, req, S2ERR_BAD_STATE, S2WERR_IS_CONFIGURED);
    else if (address_has_all(req->ios2_SrcAddr, 0x00) || address_has_all(req->ios2_SrcAddr, 0xFF))
        IoDone(ud, req, S2ERR_BAD_ADDRESS, S2WERR_SRC_ADDRESS);
    else
    {
        /* Not configured means not online either: S2_ONLINE requires configuration */
        CopyMem(req->ios2_SrcAddr, ud->ud_SoftAddress, ETHER_ADDR_LEN);
        if (GoOnline(ud))
        {
            ud->ud_Flags |= UF_ONLINE | UF_CONFIGURED;
            IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
        }
        else
            IoDone(ud, req, S2ERR_NO_RESOURCES, S2WERR_GENERIC_ERROR);
    }
}

static void S2Online(struct UnitData *ud, struct IOSana2Req *req)
{
    if (!(ud->ud_Flags & UF_CONFIGURED))
        IoDone(ud, req, S2ERR_BAD_STATE, S2WERR_NOT_CONFIGURED);
    else if (ud->ud_Flags & UF_ONLINE)
        IoDone(ud, req, S2ERR_BAD_STATE, S2WERR_UNIT_ONLINE);
    else if (GoOnline(ud))
    {
        ClearGlobalStats(ud);
        ud->ud_Flags |= UF_ONLINE;
        IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
    }
    else
        IoDone(ud, req, S2ERR_NO_RESOURCES, S2WERR_GENERIC_ERROR);
}

static void S2Offline(struct UnitData *ud, struct IOSana2Req *req)
{
    if (ud->ud_Flags & UF_ONLINE)
    {
        TakeOffline(ud);
        IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
    }
    else
        IoDone(ud, req, S2ERR_BAD_STATE, S2WERR_UNIT_OFFLINE);
}

///
/// SearchReadRequest()

static struct IOSana2Req *SearchReadRequest(struct UnitData *ud, ULONG type)
{
    USE_U(SysBase)
    struct IOSana2Req *req, *found = NULL;

    ObtainSemaphore(&ud->ud_RxSem);
    for (req = (struct IOSana2Req *)ud->ud_RxQueue.mlh_Head;
         req->ios2_Req.io_Message.mn_Node.ln_Succ;
         req = (struct IOSana2Req *)req->ios2_Req.io_Message.mn_Node.ln_Succ)
    {
        if (req->ios2_PacketType == type)
        {
            Remove((struct Node *)req);
            found = req;
            break;
        }
    }
    ReleaseSemaphore(&ud->ud_RxSem);
    return found;
}

///
/// FlushQueues()

static void FlushQueues(struct UnitData *ud, LONG err, LONG werr)
{
    USE_U(SysBase)
    struct IOSana2Req *req;

    ObtainSemaphore(&ud->ud_RxSem);
    while ((req = (struct IOSana2Req *)RemHead((struct List *)&ud->ud_RxQueue)))
        IoDone(ud, req, err, werr);
    ReleaseSemaphore(&ud->ud_RxSem);

    ObtainSemaphore(&ud->ud_TxSem);
    while ((req = (struct IOSana2Req *)RemHead((struct List *)&ud->ud_TxQueue)))
        IoDone(ud, req, err, werr);
    ReleaseSemaphore(&ud->ud_TxSem);
}

///
/// TakeOffline()

/* Unit task only. Stops the card, drops the frames still in the transmit ring (their      */
/* requests were replied when they were copied there) and returns all queued reads and     */
/* writes with S2ERR_OUTOFSERVICE.                                                          */

static void TakeOffline(struct UnitData *ud)
{
    USE_U(SysBase)

    if (!(ud->ud_Flags & UF_ONLINE))
        return;

    ObtainSemaphore(&ud->ud_TxSem);
    ud->ud_Flags &= ~UF_ONLINE;
    ReleaseSemaphore(&ud->ud_TxSem);
    GoOffline(ud);

    ud->ud_TxTail = ud->ud_TxHead;
    ud->ud_TxCount = 0;
    FlushQueues(ud, S2ERR_OUTOFSERVICE, S2WERR_UNIT_OFFLINE);
}

///
/// DeliverFrame()

/* Hands a received frame to a pending CMD_READ of its packet type, or drops it */
static void DeliverFrame(struct UnitData *ud, UBYTE *frame, ULONG len)
{
    USE_U(SysBase)
    struct IOSana2Req *req;
    ULONG type = *(UWORD *)(frame + 2 * ETHER_ADDR_LEN);
    ULONG offset;

    if (!(req = SearchReadRequest(ud, type)))
    {
        DIAG(DG_RXNOREADER)++;
        DIAG(DG_LASTDROPTYPE) = type;
        ud->ud_DevStats.UnknownTypesReceived++;
        return;
    }

    offset = (req->ios2_Req.io_Flags & SANA2IOF_RAW) ? 0 : ETHER_HDR_LEN;
    req->ios2_DataLength = len - offset;
    CopyMem(frame, req->ios2_DstAddr, ETHER_ADDR_LEN);
    CopyMem(frame + ETHER_ADDR_LEN, req->ios2_SrcAddr, ETHER_ADDR_LEN);
    req->ios2_Req.io_Flags &= ~(SANA2IOF_BCAST | SANA2IOF_MCAST);
    if (address_has_all(frame, 0xFF))
        req->ios2_Req.io_Flags |= SANA2IOF_BCAST;
    else if (frame[0] & 0x01)
        req->ios2_Req.io_Flags |= SANA2IOF_MCAST;

    if (((struct BuffFunctions *)req->ios2_BufferManagement)->bf_CopyTo(req->ios2_Data, frame + offset, len - offset))
    {
        ud->ud_DevStats.PacketsReceived++;
        DIAG(DG_RXDELIVERED)++;
        IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
    }
    else
        IoDone(ud, req, S2ERR_NO_RESOURCES, S2WERR_BUFF_ERROR);
}

///
/// CheckGuards()

/* Bring-up aid, in every build: reports (the first few times) when the card has written    */
/* into guard bytes, that is outside the frame buffers. 'buf' is a receive buffer whose     */
/* tail to check, or -1 for the guard after the last buffer.                               */

static void CheckGuards(struct UnitData *ud, WORD buf)
{
    UBYTE *g = (buf >= 0) ? ud->ud_RxBuf[buf] + BUF_SIZE - GUARD_TAIL : ud->ud_Guard;
    WORD n = (buf >= 0) ? GUARD_TAIL : DMA_GUARD, k;

    DmaSync(ud, g, n);
    for (k = 0; k < n; k++)
    {
        if (g[k] != GUARD_FILL)
        {
            DIAG(DG_GUARDHITS)++;
            DIAG(DG_LASTGUARDHIT) = (ULONG)(g + k) - (ULONG)ud->ud_RxRing;
            if (DIAG(DG_GUARDHITS) <= 4)
                KPrintF("RTL8169: guard byte overwritten at $%08lx (ring + $%lx, %s %ld): $%02lx %02lx %02lx %02lx\n",
                        (ULONG)(g + k), DIAG(DG_LASTGUARDHIT),
                        (LONG)((buf >= 0) ? "receive buffer" : "after buffers"), (LONG)buf,
                        (LONG)g[k], (LONG)(k + 1 < n ? g[k + 1] : 0),
                        (LONG)(k + 2 < n ? g[k + 2] : 0), (LONG)(k + 3 < n ? g[k + 3] : 0));
            for (k = 0; k < n; k++)    /* restore, to see the next hit */
                g[k] = GUARD_FILL;
            DmaSync(ud, g, n);
            return;
        }
    }
}

///
/// ReceiveFrames()

/* Takes every frame the card has handed back from the receive ring, then gives the        */
/* descriptor back to the card.                                                             */

static void ReceiveFrames(struct UnitData *ud)
{
    WORD n;

    /* DMA tests: the card owns no receive descriptor, so there is nothing to take, or one, */
    /* whose frame XF_SCAN looks for                                                        */
    if (ud->ud_XFlags & (XF_RXNODESC | XF_ONERX))
        return;

    DIAG(DG_TASKSTATE) = TS_RECEIVE;
    for (n = 0; n < RX_RING; n++)
    {
        UWORD i = ud->ud_RxNext;
        struct RtlDesc *d = &ud->ud_RxRing[i];
        ULONG opts1;

        DmaSync(ud, d, sizeof(struct RtlDesc));
        opts1 = DESC32(d->opts1);
        if (opts1 & DESC_OWN)
            break;

        DIAG(DG_RXFRAMES)++;
        if (DESC32(d->addr_lo) != ud->ud_RxBufPhys[i] || d->addr_hi)
        {
            DIAG(DG_DESCADDRBAD)++;
            if (DIAG(DG_DESCADDRBAD) <= 4)
                KPrintF("RTL8169: receive descriptor %ld came back as $%08lx $%08lx $%08lx $%08lx\n",
                        (LONG)i, d->opts1, d->opts2, d->addr_lo, d->addr_hi);
            d->addr_lo = DESC32(ud->ud_RxBufPhys[i]);
            d->addr_hi = 0;
        }
        CheckGuards(ud, i);
        if ((opts1 & (DESC_FS | DESC_LS)) != (DESC_FS | DESC_LS) || (opts1 & RXS_RES) ||
            (opts1 & RXS_LEN_MASK) < ETHER_MIN_FRAME + ETHER_CRC_LEN ||
            (opts1 & RXS_LEN_MASK) > ETHER_MAX_FRAME + ETHER_CRC_LEN)
        {
            /* A bad frame, or one that did not fit one buffer (RXMAXSIZE should prevent it) */
            DIAG(DG_RXERRORS)++;
            DIAG(DG_LASTRXSTATUS) = opts1;
            ud->ud_DevStats.BadData++;
        }
        else
        {
            ULONG len = (opts1 & RXS_LEN_MASK) - ETHER_CRC_LEN;

            DmaSync(ud, ud->ud_RxBuf[i], len);
            DeliverFrame(ud, ud->ud_RxBuf[i], len);
        }

        /* Back to the card. The buffer address is still in place. */
        d->opts1 = DESC32(DESC_OWN | (i == RX_RING - 1 ? DESC_RINGEND : 0) | BUF_SIZE);
        DmaSync(ud, d, sizeof(struct RtlDesc));
        ud->ud_RxNext = (i + 1) & (RX_RING - 1);
    }
}

///
/// UploadPacket()

/* Copies a write request's frame into the buffer of transmit descriptor 'slot' and gives  */
/* the descriptor to the card. Returns FALSE if the request was rejected instead (it has   */
/* been replied with an error then).                                                        */

static BOOL UploadPacket(struct UnitData *ud, struct IOSana2Req *req, UWORD slot)
{
    USE_U(SysBase)
    UBYTE *frame = ud->ud_TxBuf[slot], *data;
    ULONG len = req->ios2_DataLength;
    struct RtlDesc *d = &ud->ud_TxRing[slot];

    /* A raw packet brings its own Ethernet header */
    if (len > ((req->ios2_Req.io_Flags & SANA2IOF_RAW) ? ETHER_MAX_FRAME : ETHERMTU))
    {
        IoDone(ud, req, S2ERR_MTU_EXCEEDED, S2WERR_GENERIC_ERROR);
        return FALSE;
    }

    if (req->ios2_Req.io_Flags & SANA2IOF_RAW)
        data = frame;
    else
    {
        struct EthFrame *ef = (struct EthFrame *)frame;

        CopyMem(req->ios2_DstAddr, ef->ef_DestAddr, ETHER_ADDR_LEN);
        CopyMem(ud->ud_SoftAddress, ef->ef_SrcAddr, ETHER_ADDR_LEN);
        ef->ef_Type = req->ios2_PacketType;
        data = ef->ef_Data;
        len += ETHER_HDR_LEN;
    }

    if (!((struct BuffFunctions *)req->ios2_BufferManagement)->bf_CopyFrom(data, req->ios2_Data, req->ios2_DataLength))
    {
        IoDone(ud, req, S2ERR_NO_RESOURCES, S2WERR_BUFF_ERROR);
        return FALSE;
    }

    /* The RTL8169 does not pad short frames itself; it appends the CRC */
    while (len < ETHER_MIN_FRAME)
        frame[len++] = 0;
    DmaSync(ud, frame, len);

    d->opts1 = DESC32(DESC_OWN | DESC_FS | DESC_LS | (slot == TX_RING - 1 ? DESC_RINGEND : 0) | len);
    DmaSync(ud, d, sizeof(struct RtlDesc));
    return TRUE;
}

///
/// StartNextWrite()

/* Fills free transmit descriptors from the write queue and tells the card to look at the  */
/* ring. Requests UploadPacket() rejects are skipped. Unit task only.                       */

static void StartNextWrite(struct UnitData *ud)
{
    USE_U(SysBase)
    struct IOSana2Req *req;
    BOOL started = FALSE;

    DIAG(DG_TASKSTATE) = TS_SEND;
    while (ud->ud_TxCount < TX_RING)
    {
        ObtainSemaphore(&ud->ud_TxSem);
        req = (struct IOSana2Req *)RemHead((struct List *)&ud->ud_TxQueue);
        ReleaseSemaphore(&ud->ud_TxSem);
        if (!req)
            break;

        /* The frame is in the descriptor's own buffer now, so the request is done: the */
        /* stack can reuse its buffer at once, and no write can be left waiting on the  */
        /* card (an AbortIO() could not take it back from there).                       */
        if (UploadPacket(ud, req, ud->ud_TxHead))
        {
            ud->ud_TxHead = (ud->ud_TxHead + 1) & (TX_RING - 1);
            ud->ud_TxCount++;
            DIAG(DG_TXSTARTED)++;
            ud->ud_DevStats.PacketsSent++;
            IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
            started = TRUE;
        }
    }

    /* Diagnostics: writes are waiting for descriptors. Only the list's tail pointer is    */
    /* read, a single long: no locking needed for this estimate.                           */
    if (ud->ud_TxCount == TX_RING && ud->ud_TxQueue.mlh_TailPred != (struct MinNode *)&ud->ud_TxQueue)
        DIAG(DG_TXRINGFULL)++;

    if (started)
    {
        WatchChipCmd(ud, "StartNextWrite before poll");
        W8(RTL_TXPOLL, TXPOLL_NPQ);
        RegSync(ud);
        WatchChipCmd(ud, "StartNextWrite after poll");
    }
}

///
/// ReclaimTx()

/* Frees the transmit descriptors whose frames the card has sent */
static void ReclaimTx(struct UnitData *ud)
{
    while (ud->ud_TxCount)
    {
        UWORD i = ud->ud_TxTail;
        struct RtlDesc *d = &ud->ud_TxRing[i];

        DmaSync(ud, d, sizeof(struct RtlDesc));
        if (DESC32(d->opts1) & DESC_OWN)
            break;

        DIAG(DG_TXDONE)++;
        ud->ud_TxTail = (i + 1) & (TX_RING - 1);
        ud->ud_TxCount--;
    }
}

///
/// ServiceCard()

/* Handles all pending card events in the unit task, after IntCode() masked the card and   */
/* signalled us (or DevBeginIO() signalled a new write). The card's interrupts stay masked */
/* for the whole function and are unmasked at the end.                                     */

static void ServiceCard(struct UnitData *ud)
{
    UWORD status;
    WORD pass;

    if (!(ud->ud_Flags & UF_ONLINE))
        return;

    DIAG(DG_SERVICERUNS)++;
    DIAG(DG_TASKSTATE) = TS_SERVICE;
    W16(RTL_INTRMASK, 0);
    ud->ud_IntMasked = TRUE;
    RegSync(ud);
    WatchChipCmd(ud, "ServiceCard");

    /* A bounded number of passes: an event that is raised again at once (such as "no      */
    /* receive descriptor" while the ring stays full) must not keep the task here forever. */
    /* Whatever is left interrupts again after the unmask below.                          */
    for (pass = 0; pass < 8; pass++)
    {
        status = R16(RTL_INTRSTATUS);
        if (status == 0xFFFF)
            break;          /* the card does not answer */

        /* Acknowledge first: an event arriving while this one is handled sets it again. */
        /* All bits, also the ones the driver does not handle, are recorded and cleared.  */
        if (status)
        {
            W16(RTL_INTRSTATUS, status);
            RegSync(ud);
            DIAG(DG_INTSEEN) |= status;
            DIAG(DG_LASTINTSTATUS) = status;
        }
        status &= ud->ud_IntMask;

        if (status & INT_SYSERR)
        {
            USE_U(OpenPciBase)

            DIAG(DG_SYSERRORS)++;
            DIAG(DG_LASTPCISTATUS) = pci_read_config_word(PCI_STATUS, ud->ud_PciDev);
            DBG2("RTL8169: PCI bus error, PCI status $%04lx, CHIPCMD $%02lx",
                 DIAG(DG_LASTPCISTATUS), R8(RTL_CHIPCMD));
        }
        if (status & INT_LINKCHG)
        {
            DIAG(DG_LINKCHANGES)++;
            ReadLinkStatus(ud);
            DBG1("RTL8169: link change, PHY status $%02lx", DIAG(DG_PHYSTATUS));
            WatchChipCmd(ud, "link change");
        }
        if (status & INT_RXDESCUNAVAIL)
        {
            DIAG(DG_RXRINGFULL)++;
            ud->ud_DevStats.Overruns++;
        }
        if (status & INT_RXFIFOOVER)
        {
            DIAG(DG_RXFIFOOVER)++;
            ud->ud_DevStats.Overruns++;
        }
        if (status & INT_TXERR)
            DIAG(DG_TXERRORS)++;

        /* Free transmit descriptors before the write queue is looked at, see DevBeginIO() */
        ReclaimTx(ud);
        ReceiveFrames(ud);
        StartNextWrite(ud);
        CheckGuards(ud, -1);
        DIAG(DG_TASKSTATE) = TS_SERVICE;

        if (!status)
            break;
    }

    DIAG(DG_RXMISSED) += R32(RTL_RXMISSED) & 0xFFFFFF;
    W32(RTL_RXMISSED, 0);

    /* Unmask. If something became pending since the loop ended the card interrupts at once */
    /* and IntCode() signals us again.                                                       */
    DIAG(DG_TASKSTATE) = TS_PORT;
    if (ud->ud_Flags & UF_ONLINE)
    {
        ud->ud_IntMasked = FALSE; /* before the write, see IntCode() */
        W16(RTL_INTRMASK, ud->ud_IntMask);
        RegSync(ud);
    }
}

///
/// MainLoop()

static void MainLoop(struct UnitData *ud, struct MsgPort *port)
{
    USE_U(SysBase)
    struct IOSana2Req *req;
    ULONG signals, sigmask = 1UL << port->mp_SigBit;

    for (;;)
    {
        DIAG(DG_TASKSTATE) = TS_WAITING;
        signals = Wait(SIGBREAKF_CTRL_C | sigmask | ud->ud_ServiceMask);
        DIAG(DG_TASKSTATE) = TS_PORT;

        if (signals & ud->ud_ServiceMask)
            ServiceCard(ud);

        if (signals & SIGBREAKF_CTRL_C)
        {
            /* The unit is going away: stop the card and hand every request back */
            DBG("Unit task: quitting.");
            TakeOffline(ud);
            FlushQueues(ud, IOERR_ABORTED, S2WERR_GENERIC_ERROR);
            while ((req = (struct IOSana2Req *)GetMsg(port)))
                IoDone(ud, req, IOERR_ABORTED, S2WERR_GENERIC_ERROR);
            return;
        }

        if (signals & sigmask)
        {
            while ((req = (struct IOSana2Req *)GetMsg(port)))
            {
                switch (req->ios2_Req.io_Command)
                {
                case S2_CONFIGINTERFACE:
                    S2ConfigInterface(ud, req);
                    break;
                case S2_ONLINE:
                    S2Online(ud, req);
                    break;
                case S2_OFFLINE:
                    DBG("Unit task: S2_OFFLINE.");
                    S2Offline(ud, req);
                    break;
                case CMD_FLUSH:
                    FlushQueues(ud, IOERR_ABORTED, S2WERR_GENERIC_ERROR);
                    IoDone(ud, req, S2ERR_NO_ERROR, S2WERR_GENERIC_ERROR);
                    break;
                default:
                    IoDone(ud, req, IOERR_NOCMD, S2WERR_GENERIC_ERROR);
                    break;
                }
            }
        }
    }
}

///
/// UnitTask()

static void UnitTask(void)
{
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Warray-bounds"
    struct Library *SysBase = *(struct Library **)4; /* AbsExecBase */
#pragma GCC diagnostic pop
    struct Task *task;
    struct MsgPort *port;
    struct UnitData *ud;

    task = FindTask(NULL);
    if ((port = CreateMsgPort()))
    {
        port->mp_Node.ln_Name = task->tc_Node.ln_Name;
        port->mp_Node.ln_Pri = 20;
        AddPort(port);
        WaitPort(port);
        RemPort(port);
        ud = (struct UnitData *)GetMsg(port);
        if ((ud->ud_ServiceBit = AllocSignal(-1)) != -1)
        {
            ud->ud_ServiceMask = 1UL << ud->ud_ServiceBit;
            MainLoop(ud, port);
            FreeSignal(ud->ud_ServiceBit);
        }
        DeleteMsgPort(port);
        Forbid();
        ReplyMsg(&ud->ud_Message);
    }
}

///
