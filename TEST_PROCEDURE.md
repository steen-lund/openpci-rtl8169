# Test procedure

Everything here runs on real hardware: the Amiga with the card, and a host on the same
network for the test server. Nothing can be tested on the build machine beyond `make`.

## 1. Before loading the driver

- `lspci NUMERIC VERBOSE` on the Amiga lists the card (`10ec:8169` or another ID from
  `CardIDs` in `src/rtl8169/driver.c`) with its BARs and interrupt line. If plain `lspci`
  crashes, update boards.library to 3.122 or later (3.120 loops forever with identify.library
  on unknown products).
- Connect a serial terminal (9600 baud unless changed): the driver prints its initialisation
  messages there with `KPrintF`, in every build.

## 2. First start

Copy `bin/AmigaOS/openpci-rtl8169.device` to `DEVS:Networks/` (a debug build, plain `make`,
prints more), set up the interface in the TCP/IP stack and start it. Expected serial output:

```
Initializing RTL8169 device...
Device loaded, base at $...
RTL8169: unit 0 is 10ec:8169, registers in BAR 1 at $...
RTL8169: DMA memory at $..., PCI address $...
RTL8169: DMA memory cache-inhibited: 0 or 1
RTL8169: station address 00:e0:4c:..
openpci-rtl8169.device (0) initialized.
```

What goes wrong first, by symptom:

| Symptom | Look at |
|---|---|
| `openpci.library version 5 or newer is required` | install openpci68k |
| `no DMA memory` | openpci found no memory the card can reach: on bridges without DMA into Amiga memory it needs P96 3.5+ with `GRANTDIRECTACCESS=Yes` |
| `DMA memory ... has no PCI address` | `pci_logic_to_physic_addr()` cannot translate the block |
| Station address all `ff` or `00` | register access is wrong: BAR choice or byte order |
| Interface comes up, nothing received | `s2stat`: `Interrupts`, `RxFrames`, `PhyStatus`, `SysErrors` |

## 3. Counters

`s2stat` (in `C` on the disk) prints the driver's counters; run it twice a few seconds apart.
Things to check first:

- `PhyStatus`: `$02` set means link; `$10` 1000, `$08` 100, `$04` 10 Mbit/s; `$01` full duplex.
- `Interrupts` and `ServiceRuns` rising while traffic flows. `Interrupts` stuck at 0 with
  `RxFrames` rising means the interrupt never arrives and only writes wake the unit task.
- `SysErrors`: the card reports PCI bus errors, typically a DMA address it cannot reach.
- `RxErrors` with `LastRxStatus`, `RxRingFull`, `RxMissed`: frames lost on receive.
- `TxStarted` against `TxDone`, and `TxInFlight` stuck at 16: the card does not send.

## 4. Ping

From the host, `ping <amiga-ip>`, then a size sweep: `ping -s <n> <amiga-ip>` sends a
frame of n + 42 bytes, so `-s 18` is the shortest frame (60 bytes, padded by the driver) and
`-s 1472` the longest (1514).

## 5. Client and server

1. On the host: `make server`, then `bin/macOS/server`. It prints its addresses and serves
   one client run.
2. On the Amiga: `client <host-ip>`, or `client <host-ip> BENCH` to add a 4 MB throughput
   test each way.

The client checks TCP transfers of 14 sizes in both directions, byte order, and a UDP echo of
every frame size from 60 to 1514 bytes. `openpci-rtl8169.guide` describes its output.
