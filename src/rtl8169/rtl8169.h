/*
 * openpci-rtl8169.device - SANA-II driver for RTL8169 PCI Gigabit Ethernet cards via openpci.library
 *
 * Copyright (c) 2026 Steen Lund
 * SPDX-License-Identifier: MIT (see LICENSE)
 *
 * Registers, bits and descriptor layout of the RTL8169 family (RTL8169, RTL8169S/SB/SC,
 * RTL8110S/SB/SC), from Realtek's RTL8169 datasheet. All multi-byte registers and descriptor
 * fields are little-endian: see the access macros in driver.c.
 */

#ifndef RTL8169_H
#define RTL8169_H

#include <exec/types.h>

/* Register offsets in the 256-byte register window */

#define RTL_MAC0            0x00    /* station address, bytes 0-3 (32-bit write only) */
#define RTL_MAC4            0x04    /* station address, bytes 4-5 (32-bit write only) */
#define RTL_MAR0            0x08    /* multicast hash filter, bits 0-31 */
#define RTL_MAR4            0x0C    /* multicast hash filter, bits 32-63 */
#define RTL_TXDESC_LO       0x20    /* normal priority transmit ring, PCI address */
#define RTL_TXDESC_HI       0x24
#define RTL_TXHDESC_LO      0x28    /* high priority transmit ring (unused) */
#define RTL_TXHDESC_HI      0x2C
#define RTL_CHIPCMD         0x37    /* 8 bit */
#define RTL_TXPOLL          0x38    /* 8 bit */
#define RTL_INTRMASK        0x3C    /* 16 bit */
#define RTL_INTRSTATUS      0x3E    /* 16 bit, write 1 to clear */
#define RTL_TXCONFIG        0x40    /* 32 bit */
#define RTL_RXCONFIG        0x44    /* 32 bit */
#define RTL_RXMISSED        0x4C    /* 24 bit missed packet counter, write to clear */
#define RTL_CFG9346         0x50    /* 8 bit: unlocks the configuration registers */
#define RTL_CONFIG0         0x51
#define RTL_CONFIG1         0x52
#define RTL_CONFIG2         0x53
#define RTL_CONFIG3         0x54
#define RTL_CONFIG4         0x55
#define RTL_CONFIG5         0x56
#define RTL_TIMERINT        0x58    /* 32 bit */
#define RTL_MULTIINTR       0x5C    /* 16 bit */
#define RTL_PHYAR           0x60    /* 32 bit: PHY register access */
#define RTL_PHYSTATUS       0x6C    /* 8 bit */
#define RTL_RXMAXSIZE       0xDA    /* 16 bit: longest frame accepted, CRC included */
#define RTL_CPLUSCMD        0xE0    /* 16 bit */
#define RTL_INTRMITIGATE    0xE2    /* 16 bit */
#define RTL_RXDESC_LO       0xE4    /* receive ring, PCI address */
#define RTL_RXDESC_HI       0xE8
#define RTL_EARLYTXTHRES    0xEC    /* 8 bit, in 32-byte units */

#define RTL_REGS_SIZE       256

/* RTL_CHIPCMD */
#define CHIPCMD_RESET           0x10
#define CHIPCMD_RXENB           0x08
#define CHIPCMD_TXENB           0x04
#define CHIPCMD_RXBUFEMPTY      0x01

/* RTL_TXPOLL */
#define TXPOLL_HPQ          0x80    /* high priority queue */
#define TXPOLL_NPQ          0x40    /* normal priority queue */

/* RTL_INTRMASK / RTL_INTRSTATUS */
#define INT_SYSERR          0x8000  /* PCI bus error */
#define INT_PCSTIMEOUT      0x4000
#define INT_SWINT           0x0100
#define INT_TXDESCUNAVAIL   0x0080  /* transmit ring empty when polled */
#define INT_RXFIFOOVER      0x0040  /* receive FIFO overflow */
#define INT_LINKCHG         0x0020
#define INT_RXDESCUNAVAIL   0x0010  /* no receive descriptor owned by the card (ring full) */
#define INT_TXERR           0x0008
#define INT_TXOK            0x0004
#define INT_RXERR           0x0002
#define INT_RXOK            0x0001

/* RTL_TXCONFIG */
#define TXCFG_IFG_SHIFT     24      /* inter-frame gap: 3 = the standard 96 bit times */
#define TXCFG_DMA_SHIFT     8       /* PCI burst: 4 = 256, 5 = 512, 6 = 1024, 7 = unlimited */
#define TXCFG_HWVER_MASK    0xFC800000  /* chip version bits */

/* RTL_RXCONFIG */
#define RXCFG_FIFO_SHIFT    13      /* receive FIFO threshold: 7 = whole frame first */
#define RXCFG_DMA_SHIFT     8       /* PCI burst, as TXCFG_DMA_SHIFT */
#define RXCFG_ACCEPT_ERR    0x20
#define RXCFG_ACCEPT_RUNT   0x10
#define RXCFG_ACCEPT_BCAST  0x08
#define RXCFG_ACCEPT_MCAST  0x04
#define RXCFG_ACCEPT_MYPHYS 0x02
#define RXCFG_ACCEPT_ALLPHYS 0x01

/* RTL_CFG9346 */
#define CFG9346_LOCK        0x00
#define CFG9346_UNLOCK      0xC0

/* RTL_PHYAR: bit 31 is the flag, PHY register in bits 16-20, data in bits 0-15 */
#define PHYAR_FLAG          0x80000000
#define PHYAR_REG_SHIFT     16

/* RTL_PHYSTATUS */
#define PHY_TBI             0x80
#define PHY_TXFLOW          0x40
#define PHY_RXFLOW          0x20
#define PHY_1000MF          0x10    /* 1000 Mbit/s full duplex */
#define PHY_100M            0x08
#define PHY_10M             0x04
#define PHY_LINK            0x02
#define PHY_FULLDUP         0x01

/* RTL_CPLUSCMD */
#define CPLUS_RXVLAN        0x0040
#define CPLUS_RXCHKSUM      0x0020
#define CPLUS_PCIDAC        0x0010  /* 64-bit PCI addressing */
#define CPLUS_PCIMULRW      0x0008  /* PCI memory read multiple / write and invalidate */

/* MII registers of the PHY, through RTL_PHYAR */
#define MII_BMCR            0x00
#define BMCR_RESET          0x8000
#define BMCR_ANENABLE       0x1000
#define BMCR_ANRESTART      0x0200

/* Descriptors: 16 bytes, little-endian, in host memory the card reaches by DMA. The rings  */
/* must start on a 256-byte boundary.                                                        */

struct RtlDesc
{
    ULONG opts1;    /* DESC_* flags, then status (receive) and length */
    ULONG opts2;    /* VLAN tag; unused */
    ULONG addr_lo;  /* PCI address of the buffer */
    ULONG addr_hi;
};

#define DESC_OWN            0x80000000  /* the card owns it */
#define DESC_RINGEND        0x40000000  /* last descriptor of its ring */
#define DESC_FS             0x20000000  /* first fragment of a frame */
#define DESC_LS             0x10000000  /* last fragment of a frame */

/* Receive status in opts1, valid once the card has handed a descriptor back */
#define RXS_RES             0x00200000  /* error summary: one of the following */
#define RXS_RWT             0x00400000  /* receive watchdog: frame longer than 8 KB */
#define RXS_RUNT            0x00100000  /* frame shorter than 64 bytes */
#define RXS_CRC             0x00080000  /* CRC error */
#define RXS_LEN_MASK        0x00003FFF  /* frame length, CRC included */

/* Transmit length in opts1 */
#define TXS_LEN_MASK        0x0000FFFF

/* Ethernet. Frame sizes here exclude the 4-byte CRC, which the card adds and strips. */

#define ETHER_ADDR_LEN      6
#define ETHER_HDR_LEN       (2 * ETHER_ADDR_LEN + 2)   /* destination, source, type */
#define ETHER_CRC_LEN       4
#define ETHERMTU            1500
#define ETHER_MIN_FRAME     60
#define ETHER_MAX_FRAME     (ETHER_HDR_LEN + ETHERMTU)  /* 1514 */

struct EthFrame
{
    UBYTE ef_DestAddr[ETHER_ADDR_LEN];
    UBYTE ef_SrcAddr[ETHER_ADDR_LEN];
    UWORD ef_Type;
    UBYTE ef_Data[ETHERMTU];
};

#endif
