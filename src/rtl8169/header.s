/*
 * openpci-rtl8169.device - SANA-II driver for RTL8169 PCI Gigabit Ethernet cards via openpci.library
 *
 * Copyright (c) 2026 Steen Lund
 * SPDX-License-Identifier: MIT (see LICENSE)
 *
 * The resident structure (ROMTag) that makes the binary a loadable device. This file is
 * linked first, so the binary starts with the two instructions below: run from a Shell, the
 * device returns -1 and does nothing else.
 */

#include "rev.h"

            .global     _DevInit
            .global     _romtag
            .global     _IdString

            moveq       #-1,d0
            rts

_romtag:    .short      0x4AFC                  /* RTC_MATCHWORD */
            .long       _romtag                 /* rt_MatchTag */
            .long       _tagend                 /* rt_EndSkip */
            .byte       0                       /* rt_Flags: no RTF_AUTOINIT, DevInit does it */
            .byte       DEV_VERSION             /* rt_Version */
            .byte       3                       /* rt_Type: NT_DEVICE */
            .byte       0                       /* rt_Pri */
            .long       _devname                /* rt_Name */
            .long       _IdString               /* rt_IdString */
            .long       _DevInit                /* rt_Init */

_tagend:
            .align      2
_devname:   .string     DEV_NAME
