# openpci-rtl8169.device

A SANA-II network device driver for RTL8169 family PCI Gigabit Ethernet cards on classic
AmigaOS (m68k), using `openpci.library`. It works with Roadshow and other SANA-II TCP/IP
stacks.

This is an early version that has not yet been tested on hardware.

Maintained by Steen Lund.

## Supported cards

RTL8169, RTL8169S/SB/SC and RTL8110S/SB/SC on PCI, also under the IDs of the D-Link
DGE-528T and DGE-530T rev C, Linksys EG1032 v3 and U.S. Robotics USR997902 (the list is
`CardIDs` in `src/rtl8169/driver.c`). PCI Express cards (RTL8111/8168) are not supported.

The card moves frames by bus-master DMA through descriptor rings. The driver gets that
memory from openpci (`AllocateDMAMemoryForBoard()`), which decides whether the card can
reach Amiga memory or needs memory on the PCI bus, such as graphics card memory through
P96 3.5 or later.

## Building

See `CLAUDE.md` for the toolchain and all make targets. In short:

```bash
make RELEASE=1 dist  # dist/openpci-rtl8169.adf and .lha: installer, driver, client, s2stat
make server          # bin/macOS/server: host side of the network test
```

## Installing

The driver needs `openpci.library` version 5 or later from the openpci package (Aminet
`driver/other/openpci68k.lha`). Write `dist/openpci-rtl8169.adf` to a floppy (or mount it)
and double-click the `Install` icon on it, or unpack `dist/openpci-rtl8169.lha` and use the
`Install` icon in its `openpci-rtl8169` drawer. The installer copies the driver to
`DEVS:Networks/`, or removes it. To install by hand, copy
`Devs/Networks/openpci-rtl8169.device` to `DEVS:Networks/`.

`openpci-rtl8169.guide` on the disk documents the driver, the test client and `s2stat`.
`TEST_PROCEDURE.md` describes testing on the Amiga.

## License

MIT, see `LICENSE`. The 32-bit division routines in `src/rtl8169/__divsi3.c` and
`__udivsi3.c` are from libnix (bebbo/libnix) and are in the public domain.
