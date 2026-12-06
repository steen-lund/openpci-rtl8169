# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## What this is

A SANA-II network device driver (`openpci-rtl8169.device`) for RTL8169 family PCI Gigabit Ethernet cards (RTL8169/8169S/SB/SC, RTL8110S/SB/SC; IDs in `CardIDs` in `driver.c`) on classic AmigaOS (m68k), using `openpci.library`. The device structure (request handling, unit task, interrupt server, diagnostics) follows the maintainer's `openpci-rtl8029.device`; the hardware layer is new. The repo also holds the TCP client/server pair and `s2stat` from that project, used to exercise the driver.

Everything is MIT (`LICENSE`), except `src/rtl8169/__divsi3.c`/`__udivsi3.c` (libnix, public domain). Source files carry an `SPDX-License-Identifier` line. The maintainer considers the code taken from the RTL8029 driver his own. Files there that carry Matay/Kraszewski GPL headers (its `Install` script, `header.s`, `ne2000.h`) were rewritten here rather than copied; keep it that way, and take only facts (register values, init order) from GPL sources such as the Linux `r8169` driver, not code.

Development hardware is a G-Rex bridge, whose cards can DMA into Amiga memory; other bridges need openpci's bounce memory on the PCI bus. The driver must not care: see "DMA memory" below.

## Build

Cross-compiled with the m68k-amigaos GCC toolchain at `/opt/amiga` (the makefile's `TOOLCHAIN`; override with `make TOOLCHAIN=<dir>`). It provides the NDK 3.2, the openpci SDK (`proto/openpci.h`, `libraries/openpci.h`, `pcitags.h`, `pcimemory.h`, and `doc/openpci.doc`, the API reference), the mmu.library headers and `devices/sana2.h`. `make adf` needs `xdftool` (amitools, `pip3 install amitools`) on `PATH`; `make lha` uses the toolchain's `/opt/amiga/bin/lha` (Homebrew's `lhasa` cannot create archives).

```bash
make                 # driver + Amiga tools (debug build: -O0 -g -DPDEBUG) -> bin/AmigaOS/
make driver          # bin/AmigaOS/openpci-rtl8169.device (+ unstripped .debug)
make client s2stat pcistat rtleeprom  # the Amiga-side tools
make RELEASE=1       # -O2, no debug output
make adf / lha / dist  # dist/openpci-rtl8169.adf / .lha / both
make server          # bin/macOS/server: host-side test server (host cc)
make bump VERSION=0.2 [DATE=dd.mm.yyyy]  # version and dates in rev.h, guide, readme, release_notes
make clean           # obj/ and bin/; distclean also dist/
```

- `-Wall -Werror`: any warning fails the build.
- Objects go to `obj/AmigaOS/<debug|release>/`, so switching `RELEASE` needs no clean; executables in `bin/AmigaOS/` are relinked when `bin/AmigaOS/.config` shows another configuration built them.
- Driver sources are in `src/rtl8169/`; add one by appending its bare filename to `SRCS` in `makefile`. `header.s` must stay first (the binary starts at its `moveq #-1,d0; rts` stub).
- The driver links with `-nostdlib`: no C library. `KPrintF` from libdebug needs `__divsi3`/`__udivsi3`, hence those files.
- The distribution layout (installer, guide, readme, `LICENSE.txt` at the root, driver in `Devs/Networks`, tools in `C`) is staged in `obj/dist/openpci-rtl8169/` by the `$(STAGE)` rule; the ADF and LhA are made from it. The icons (`src/dist/*.info`, `src/rtl8169/Install.info`) came from the RTL8029 project and are edited on the Amiga. Never update files inside an existing ADF (corrupt copies resulted before); it is always rebuilt from scratch.
- `.github/workflows/build.yml` builds both configurations and the distributions in a pinned `amigadev/crosstools` image; `release.yml` (manual) tags `v<version>` from `rev.h` and publishes the `.adf`/`.lha`/`.readme` with the version's `release_notes` section (refuses a section with TODO). The GitHub URL in the readme and guide (`steen-lund/openpci-rtl8169`) assumes that repository name.
- User documentation: `src/dist/openpci-rtl8169.guide` (AmigaGuide, plain ASCII, lines of at most 76 characters) and the Aminet readme `src/dist/openpci-rtl8169.readme` (lines at most 78). Keep the guide's s2stat section in step with the counters.

## Testing

Nothing runs on the host except the server; there are no automated tests. The user tests on the Amiga and pastes results back. After changing the driver, a successful `make` is the only local verification: say so rather than claiming a fix works. `TEST_PROCEDURE.md` has the bring-up steps, the expected serial output and a symptom table.

- `s2stat [UNIT <n>] [SER]` prints the counters (`SER` also sends them to the serial port with `KPutStr()`, so s2stat links `-ldebug`) (`S2_GETSPECIALSTATS`, answered in the caller's context, so it works while the unit task hangs). It opens with the private `OPENF_MONITOR` flag (query-only, allowed beside Roadshow's exclusive open); the value is duplicated in `s2stat.c` and `driver.c`. A new counter needs an entry in the `DG_*` enum and `DiagNames` in `driver.c` and in a group list in `s2stat.c` (otherwise it prints under "Other"), and a line in the guide. The task state names in `s2stat.c` must match the `TS_*` values.
- `pcistat [CLEAR] [DUMP] [SER]` (openpci directly, no driver) prints every PCI device's command and status registers decoded; openpci's `lspci` shows no configuration space. `CLEAR` resets the write-1-to-clear error bits afterwards.
- `rtleeprom [UNIT <n>] [TO <file>] [WORD <n> OLD <v> NEW <v>] [RESTORE <file>] [SER]` reads the card's 93C46/93C56 EEPROM by bit-banging `CFG9346` in programming mode, and with WORD (only if the word holds OLD; never word 0) or RESTORE (from a TO backup) writes it (EWEN, WRITE, ready poll, EWDS, read back to verify). It shows the byte offsets holding the live Config0-5 and station address; refuses while the driver owns the card (`PRM_BoardOwner`). Written to find where Config3's fast back-to-back bit (bit 0, read-only in the register, `$A1` on the maintainer's DGE-528T) comes from (6.12.2026): on that card it is byte `$0D`, the high byte of word 6 (`$A101`); the station address is at `$0E`, Config1 at `$15`, Config4 at `$19`; 93C46, no checksum known.
- The client and server implement one fixed protocol and must change together: handshake, 14 length-prefixed pattern packets each way, a 22-byte byte-order struct each way, then a UDP echo of exact frame sizes (60 and 1506–1514 bytes of frame). The UDP phase is what checks frame-size handling; TCP hides lost sizes.
- `ping -s <n>` sends a frame of n + 42 bytes: a quick deterministic frame-size sweep.

## Driver architecture

All code is in `src/rtl8169/driver.c` (sections delimited by `///` fold markers); registers, bits and the descriptor layout are in `rtl8169.h`; `rev.h` holds the version strings; `header.s` the ROMTag.

Three execution contexts share a `UnitData`:

- **Caller context**: `DevBeginIO()` answers queries inline, puts `CMD_READ`/`CMD_WRITE`/`S2_BROADCAST` straight onto `ud_RxQueue`/`ud_TxQueue` (semaphore-protected), and signals the unit task for a write only if a transmit descriptor is free (`ud_TxCount < TX_RING`). Everything that reprograms the card (`S2_CONFIGINTERFACE`, `S2_ONLINE`, `S2_OFFLINE`, `CMD_FLUSH`) goes to the unit task's port.
- **Unit task**: `UnitTask()`/`MainLoop()`, one per unit. `ServiceCard()` acknowledges the interrupt status, then `ReclaimTx()` (frees descriptors of sent frames), `ReceiveFrames()` (hands frames to matching reads, gives descriptors back) and `StartNextWrite()` (fills free transmit descriptors from the queue, then pokes `TXPOLL`), looping until the status is clear, then unmasks.
- **Interrupt server**: `IntCode()` via `pci_add_intserver()`, installed once in `InitializeUnit()` and removed in `ExpungeUnit()`; the card's interrupts are masked while offline. It only masks the card (`INTRMASK` = 0) and signals the unit task. The chain is shared: status 0 or `0xFFFF` is not ours, and an interrupt while already masked is passed on.

Rules (inherited from the RTL8029 driver, where breaking each caused stalls):

- No `Disable()`/`Enable()`; every card access except IntCode's mask-and-signal happens in the unit task. `IntCode()` stays minimal: no `Delay()`, semaphores, debug output or packet work.
- Requests queued directly get `ln_Type = NT_MESSAGE` (`DevAbortIO()` relies on it). A write is never stranded: the unit task frees descriptors (`ReclaimTx()`) before it reads the queue, and `DevBeginIO()` queues before it checks `ud_TxCount`. `UF_ONLINE` is changed and checked under `ud_TxSem`.
- Going offline (`TakeOffline()`) drops the frames still in the transmit ring (already replied) and returns all queued requests with `S2ERR_OUTOFSERVICE`. `S2_ONLINE` requires a prior `S2_CONFIGINTERFACE`. On expunge the task takes the card offline and replies everything; the closing task waits on a reply port it creates itself (`KillTask()`), because a unit is not necessarily closed by the task that opened it (Roadshow's `NetShutdown`).
- No per-packet debug output.

Hardware details:

- **Byte order**: the card is little-endian and the bridges keep byte lanes, so every 16/32-bit register access and every descriptor field goes through `le16()`/`le32()` (the `R16`/`R32`/`W16`/`W32` macros). Byte registers need nothing. The station address registers only take 32-bit writes (`WriteHwAddress()`), with `CFG9346` unlocked.
- **Registers**: `FindHardware()` prefers the memory BAR (BAR 1 on the RTL8169) over the I/O BAR, claims the card with `PRM_BoardOwner` (released in `ExpungeUnit()`) and enables bus mastering with `pci_set_master()`.
- **DMA memory**: `AllocRings()` gets one block from `AllocateDMAMemoryForBoard()` (cache-inhibited if available, else cacheable) holding both rings (256-byte aligned) and one `BUF_SIZE` buffer per descriptor, and translates every part with `PciAddress()`. That uses `pci_logic_to_physic_addr()`, but on the G-Rex openpci 40.16 hands out CPU-board memory (which G-Rex cards reach by DMA) and then cannot translate it (NULL, seen on the maintainer's machine); there, and only when a G-Rex bus is present, it falls back to the physical 68k address from `CachePreDMA()`, as G-Rex drivers traditionally do. The card only ever sees those addresses. Frames are copied between the stack and these buffers with the stack's `CopyToBuff`/`CopyFromBuff`; the stack's own buffers are never given to the card.
- **Caches**: `AllocRings()` always pushes and invalidates the data cache over the new DMA block first: it was cacheable memory before, and on the 040/060 lines cached then can stay valid (and dirty) after the page becomes cache-inhibited. `is_cache_inhibited()` asks mmu.library about the registers and the DMA block. If not inhibited, `RegSync()`/`DmaSync()` flush with `CacheClearE()`. That is only correct because CPU and card never write the same cache line: descriptors are 16 bytes on 16-byte (cache line) boundaries, buffers are 16-aligned multiples of 16, and the CPU syncs right after each of its own writes and before each read.
- **Order in `GoOnline()`**: reset, rings, restart PHY autonegotiation, unlock `CFG9346`, C+ command, `RXMAXSIZE`, ring addresses, station address, lock; then enable transmit/receive in `CHIPCMD` before writing `TXCONFIG`/`RXCONFIG` (the RTL8169 ignores them otherwise); then interrupt server, unmask. `pci_add_intserver()` must not be called after the card is configured: on the G-Rex (openpci 40.16) that reset `CHIPCMD`, `TXCONFIG` and `RXCONFIG`, so transmit and receive stopped silently (seen 26.11.2026). The server is therefore installed once in `InitializeUnit()`.
- **Receive**: descriptors are handed back with `DESC_OWN` clear; the length in `opts1` includes the 4-byte CRC, which is stripped. Frames are not 2-byte offset like the RTL8029's: the card needs 8-byte aligned receive buffers. `RXMAXSIZE` = `BUF_SIZE` keeps frames in one buffer.
- **Transmit**: the RTL8169 does not pad short frames; `UploadPacket()` pads to 60 bytes, the card adds the CRC. A write request is replied as soon as its frame is copied into the descriptor's buffer, not when the card has sent it: a write held until then could not be aborted, and Roadshow's `NetShutdown` hung waiting for one. `ReclaimTx()` only frees descriptors; `TxDone` counts them.
- **Bring-up aids**: `ENV:openpci-rtl8169.flags` (`XF_*`, read in `InitializeUnit()`) switches off `PCIMulRW` (1), shortens PCI bursts (2) or stores descriptors big-endian (4, via `DESC32()`) skips the PHY autonegotiation restart (8) leaves receive off so the card only reads host memory (16), or enables receive without giving the card receive descriptors so it writes no frames (32), or flushes the caches around DMA memory even when mmu.library reports it cache-inhibited (128), or puts the rings and buffers in graphics card memory from a P96 bitmap (512, `AllocVram()`: a friend of the Workbench screen in its format, blitted to the screen once if P96 still keeps it in system RAM, which it does for a plain displayable bitmap; locked only to read its address, since a P96 lock blocks drawing); 16, 32 and 512 are DMA tests, documented for the user in the guide's "DMA tests" node. Finding so far (27.11.2026): on the maintainer's G-Rex the card's DMA reads from CPU-board RAM arrive correctly, its writes do not (the transmit write-back never shows in the descriptor, and receive corrupts memory elsewhere). Not cache, slot, address bits (chip RAM failed too), latency timer 64, or bus aborts (tested with flags since removed, as were a RAM search for lost writes and a G-Rex bridge register read); with the DMA memory in Voodoo 3 memory (flag 512) the write-backs arrive (29.11.2026), so the card and driver are fine and the G-Rex loses card writes into Amiga memory. The "Card registers" counters (`DG_XFLAGS` onward) are read live in `S2GetSpecialStats()`: PCI command/status, chip registers and the raw opts1 of the stuck transmit / next receive descriptor. `IntSeen` records all interrupt status bits, not only `INTMASK`.
- **Not done yet**: Realtek's PHY tuning values for the RTL8169S/8110S, multicast filtering (all multicast is accepted), hardware checksums, interrupt mitigation, the tally counters. Bus error recovery (`SysErrors`) only counts.

Conventions: `__NOLIBBASE__`, so no global library bases: each function declares the bases it uses with `USE(x)` (from `dd`) or `USE_U(x)` (from `ud`). Entry points take register arguments via `reg(a1)`. `DBG*` macros print only with `PDEBUG`; `INIT_DBG*` always print and are for one-time initialisation messages.
