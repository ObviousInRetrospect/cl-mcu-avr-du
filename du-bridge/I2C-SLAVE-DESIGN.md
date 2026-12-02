# du-bridge I2C slave interface — design draft v0

Status: DRAFT for discussion. Nothing here is implemented yet beyond the
existing polled slave (address match, response preload, write events).

## Use cases (from discussion) and what each really needs

| # | Use case | Core need |
|---|---|---|
| 0 | printf-style debug from an MCU with no free UART/USB | MCU→host byte FIFO, appearing as a serial port on the Mac |
| 1 | MCU reads/writes UART1/UART2 through the bridge | I2C-side access to the UART rings + ownership vs USB |
| 2 | MCU configures the UART1→UART2 filter | register writes into shared config |
| 3 | Python (USB) ↔ MCU firmware shared register file | mailbox registers + change notification both ways |

Observation: 0, 1 and 2 are all special cases of 3 — a register file where
some registers are FIFO ports and some are config. Design the register
file once; the use cases become register ranges. Prior art for the shape:
FTDI FT200XD (USB↔I2C-slave bridge), NXP SC16IS7xx (I2C↔UART with FIFO
registers).

## Things the use-case list was missing

1. **Flow control in both directions.** MCU→bridge: FIFO-free count
   register + optional clock stretching when full (hardware-supported,
   but some masters — bit-bang libs — can't tolerate it; make it a
   register bit, default off, and let the MCU poll the count).
   Bridge→MCU: an **ALERT/IRQ pin** so the MCU isn't polling for "host
   sent me something." On rev A the only candidates are PD7 (free in
   UPDI mode only) and PC3 (LED). Rev B fixes this (see pins below).
2. **Discovery/identity**: WHO_AM_I, version, capabilities registers.
   7-bit address from USERROW (default 0x2A?), and — cheaply available
   on the DU — **dual address match**: address A = register file,
   address B = raw MCU→host FIFO with no register-pointer byte, so
   printf costs one address byte per burst. Use case 0 gets faster and
   simpler at zero cost.
3. **Timestamps.** The debug channel can stamp lines with bridge uptime
   or PPS-disciplined time. Cheap, and a real differentiator over a
   plain UART for a timing-oriented MCU.
4. **Host presentation of the MCU console.** Muxing it into the CTL
   port's binary frames is possible but wrong: the point of use case 0
   is `miniterm` with zero host software. It wants a **4th CDC
   interface, "MCU"**. Endpoint budget allows (7/16 used). Typing into
   it fills the host→MCU FIFO, so the console is bidirectional — it is
   a UART-over-I2C, with a name.
5. **UART ownership.** The RX rings have one consumer. Existing rule:
   USB owns a UART while its CDC port has DTR; the CTL tunnel otherwise.
   Extend to a per-UART OWNER register: `usb-if-dtr` (default), `i2c`,
   `usb`, `tee` (second 128 B ring so both see everything; cheap).
6. **Atomicity/semantics.** 8-bit register pointer with auto-increment
   for normal registers; FIFO-port registers do **not** auto-increment
   (repeated reads pop). Write-1-to-clear flag registers.
7. **Safety.** Anything that changes USB enumeration (personality, name)
   requires a commit key sequence — a misbehaving MCU must not be able
   to make the bridge re-enumerate under the host.
8. **Master coexistence.** The DU TWI can be host and client on the same
   pins; USB `scan`/`xfer` keep working while slave mode is enabled.
   Arbitration: the slave is passive; master transactions only start
   when the bus is idle. Document that a busy MCU master delays USB
   xfer, not corrupts it.
9. **Bus recovery.** SCL-stuck-low detection + release, reportable.
10. **Events to the host.** MCU writes to mailbox/config registers raise
    an async 0x21 frame on the CTL port (already exists for slave
    writes) with the register range touched, so Python can react
    without polling.

## Register map v0 (8-bit pointer, values are bytes)

```
0x00  WHO_AM_I        R   0xDB
0x01  VERSION         R   fw minor
0x02  CAPS            R   bit0 uart1 bit1 uart2 bit2 filter bit3 pps bit4 console
0x03  STATUS          R   bit0 host_console_open  bit1 pps_valid  bit2 usb_configured
0x04  IRQ_FLAGS       RW1C bit0 host->mcu data  bit1 mailbox written by host
                          bit2 uart1 rx avail  bit3 uart2 rx avail  bit4 pps edge
0x05  IRQ_MASK        RW  which flags drive ALERT

0x10  CON_TX_FIFO     W   MCU -> host console (also whole address B)
0x11  CON_TX_FREE     R   bytes free in that FIFO
0x12  CON_RX_FIFO     R   host -> MCU (typed into the MCU CDC port)
0x13  CON_RX_AVAIL    R
0x14  CON_CTRL        RW  bit0 stretch-when-full  bit1 timestamp lines

0x20  U1_OWNER        RW  0 usb-if-dtr  1 i2c  2 usb  3 tee
0x21  U1_TX_FIFO      W
0x22  U1_TX_FREE      R
0x23  U1_RX_FIFO      R
0x24  U1_RX_AVAIL     R
0x25  U1_BAUD_L/H     RW  (0x25,0x26)  0 = leave as set by USB
0x28  U2_*            same layout for UART2 (only valid in uart2 mode)

0x30  FILTER_CTRL     RW  bit0 enable  bit1 pass NMEA  bit2 snoop counters
0x31  FILTER_N        RW  entries in allowlist (max 8)
0x32  FILTER_TBL      RW  8 x (class, id)  id 0xFF = whole class   (0x32..0x41)
0x42  SNOOP_*         R   per-class/id counters exposed via CTL only (big)

0x50  MAILBOX         RW  16 general-purpose bytes (0x50..0x5F), visible
                          identically over USB CTL; writes from either
                          side set the other side's notification
0x60  TIME            R   uptime ms (4 bytes) then PPS count (2) - latched
                          on read of 0x60 for atomicity

0x7E  COMMIT_KEY      W   two-byte sequence required before 0x7F
0x7F  PERSONALITY     RW  guarded by commit key
```

Address B (dual match): every byte written is CON_TX_FIFO data; reads
return CON_RX_FIFO. No pointer byte.

## Data flow sketches

- **printf (use case 0):** MCU: `i2c_write(addrB, "hello\n")`. Bridge:
  bytes → console ring → 4th CDC IN. Mac: `miniterm /dev/cu...7` shows
  it. Optional timestamp prefix per line. Backpressure: CON_TX_FREE or
  stretch.
- **UART via I2C (use case 1):** MCU sets U1_OWNER=i2c (or tee), polls
  U1_RX_AVAIL / uses ALERT, reads U1_RX_FIFO in bursts; writes U1_TX_FIFO.
  USB side sees the ring only if owner permits — no silent theft.
- **Filter config (use case 2):** MCU writes FILTER_TBL entries; same
  registers reachable via CTL from Python (`filter add 01 07`).
- **Shared registers (use case 3):** MAILBOX both ways with edge
  notifications: ALERT toward the MCU, 0x21 event toward Python.

## UART1→UART2 filter (from the same discussion)

Firmware keeps only UBX framing knowledge: sync B5 62, class, id, len
LE16, payload, CK_A/CK_B. Allowlist of (class, id) with id wildcard.
NMEA (`$...\r\n`) dropped unless pass-NMEA. Initial set: NAV-PVT (01 07),
TIM-TP (0D 01) — or class 0D wildcard for all TIM. **Snoop mode** counts
(class,id) seen on UART1 so `ubxstats` over CTL can list what the module
emits; message semantics stay in Python. Firmware cost ~60 lines + 16 B
table + counters.

## Pins: rev A reality vs rev B

Rev A (DU14): ALERT can only be PD7 (and only in UPDI mode) or PC3 (LED,
shared with PPS_B). Workable for bring-up, not for the product shape.

Rev B: the 20-pin part removes every compromise at once — dedicated
ALERT, dedicated PPS input (PF6 as GPIO also works on the 14-pin if the
reset pin is sacrificed: PORTF event generator → TCB1, same as today),
WS2812 on its own pin (the PPS-on-PC3 conflict that killed the RGB LED
disappears), vsense divider back, and both USARTs two-wire simultaneously
(UPDI + UART2 + console all live). Recommend the 20-pin for rev B unless
the 32-pin's extra ports buy something specific.

## Open questions (for the next pass / the old-slave analysis)

- Address B raw-FIFO mode: worth it, or is a pointer byte per burst fine?
- Clock stretching default: off (poll counts) or on (simplest MCU code)?
- ALERT polarity/mode: open-drain active-low with pullup (multi-source
  friendly) vs push-pull.
- Console FIFO depth: 256 B each way is comfortable on the 4K part.
- Should the MCU be able to read PPS-disciplined time (0x60) — yes if
  timing MCUs are the audience; define the epoch.
- Register-pointer wrap and undefined-register behavior (return 0xFF?).
