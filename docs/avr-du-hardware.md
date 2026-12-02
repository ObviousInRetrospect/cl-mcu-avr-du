# AVR DU hardware notes — pin assignments, packages, board design

Design-side knowledge from the du-bridge boards (AVR32DU14 rev A, built
and validated) and the Curiosity Nano prove-out. Companion to
`avr-du-usb-stack.md`.

## 1. The family's pin mux, in one paragraph

The serial complement **saturates at 20 pins**. USART0: PA0/PA1 (default)
or PD4/PD5 (ALT3). USART1: PD6/PD7 only (its default PC0/PC1 is not
bonded on any DU package). TWI0: PA2/PA3 (default) or PA0/PA1 (ALT3).
SPI0: PA4–7 (default) or PD4–7 (ALT4). Everything the 28/32-pin parts add
— PD0–3, PF0–5 — is ADC, TCA waveform outputs, the 32 kHz crystal pins,
and plain GPIO. The DU is a USB-plus-analog chip, not a serial hub.

The 14-pin part exposes PA0, PA1, PC3, PD4–PD7, PF6 (reset), PF7 (UPDI).
Consequences: TWI has exactly one mapping (PA0/PA1), USART0 exactly one
(PD4/PD5), SPI exactly one (PD4–7 — which evicts both USARTs). On the
20-pin, PA0/PA1 can carry either USART0 or TWI or the 32 kHz crystal,
with TWI defaulting to PA2/PA3.

## 2. du-bridge rev A pin assignment (AVR32DU14)

| Pin | Function | Notes |
|---|---|---|
| PA0 | TWI0 SDA (ALT3) | Qwiic; 5k1 pull-ups on board |
| PA1 | TWI0 SCL (ALT3) | |
| PC3 | status LED via FET; PPS_B through 5k1 | DIR=out: firmware LED. DIR=in: hardware PPS display *and* PPS capture input |
| PD4 | USART0 TX (ALT3) | 470 Ω series to connector; FET TX LED |
| PD5 | USART0 RX (ALT3) | 5k1 series; FET RX LED |
| PD6 | USART1 TX, one-wire UPDI (LBME+ODME) or UART2 TX | 470 Ω series |
| PD7 | USART1 RX (UART2 mode) / free in UPDI mode | 5k1 series |
| PF6 | RESET; GPIO-input if fused (then: PPS input) | input-only as GPIO |
| PF7 | self-UPDI | header + test points |
| VUSB | tied to 3V3 rail | 100 nF at pin |

Power: VBUS → diode-OR with VIN → AP2112K-3.3 → 3V3. 2× 5k1 CC
pull-downs. D+/D− through 22 Ω to the connector (on-die termination makes
these optional; harmless). No crystal: crystal-less FS USB on OSCHF.

Connectors: USB-C; 2× Qwiic (I2C); 2× Qwiic-footprint serial (straight
and crossover — crossover is by *connector*, since TX/RX swap is not
possible in firmware; open-drain IS firmware via ODME + PULLUPEN); 2×
JST-SH-3 UPDI (self + target); 0.1" edge headers on everything.
74LVC2G34 buffers give push-pull copies of TX2 and PPS for a timing MCU.

Validated: all of the above, 14/14 on the firmware self-test, plus
board-programs-board over the UPDI port. One rev-A oddity: Qwiic power
is unconditionally on the 3V3 rail (fine for the dev board; see §5 for
the I2C-device use case).

## 3. Electrical rules learned

- **Series resistors on every external serial line** (220–470 Ω TX, up
  to 5k1 RX). With ODME (open-drain TX) the resistor's only job is fault
  current on miswire; the SerialUPDI community's 4k7+diode arrangement
  exists for push-pull adapters and is unnecessary here. Do **not** use
  4k7 in series on an open-drain line: against the pull-ups it forms a
  divider and the low never reaches logic 0.
- A target left on the UPDI cable while the port runs as UART2 is safe:
  ODME can't drive against it, and R7 bounds the fault case anyway.
- LED on a TX/RX line via sense-FET: no pulse stretching, so bursty
  traffic is invisible; fine as a presence indicator. The firmware LED
  on PC3 does stretched blinks.
- WS2812 **cannot share a pin with PPS**: a 100 ms PPS pulse on the data
  line is decoded as garbage bits once per second. Needs its own pin.
- PC3 contention design: FET gate directly on PC3, PPS_B through 5k1.
  MCU output overpowers PPS_B trivially (~0.65 mA); input mode lets PPS
  drive the LED and be read/captured. Direction bit is the mux.
- Two AP2112K outputs paralleled through a cable (both boards USB-
  powered with 3-wire UPDI cables) is benign: no reverse sink, one
  regulator carries the load. Formally correct fix is a 2-wire cable.
- JST-SH insertion life is tens of cycles: leave cables seated and move
  the USB plug instead.

## 4. PPS / clock measurement hardware path

PPS → PC3 (input mode) → `PORTC.EVGENCTRLA = PIN3` → EVSYS channel →
TCB1 input capture (`CNTMODE_CAPT`, `EVCTRL CAPTEI`), OVF-extended to 32
bits. Zero software latency in the timestamp. Alternative source: PF6
fused as GPIO → `PORTF.EVGENCTRLA = PIN6`.

Findings (one AVR32DU14, bench): factory trim +2365 ppm; `OSCHFTUNE` is
7-bit at ~390 ppm/step (±2.5 % span), so manual trim lands within
±200 ppm; warm-up drift ~+350 ppm over minutes; second-to-second jitter
~30 ppm under hardware capture (that is the RC oscillator). Average
≥ 10 s for any calibration decision. `AUTOTUNE_32K` exists for parts
with a watch crystal (PF0/PF1 on 28/32; PA0/PA1 on the 20) — the only
always-present reference for a bare-DU bridge without USB or GPS.

## 5. Topology config (why one firmware serves many boards)

The same image runs on the dev board and on a bare DU14 embedded in
another PCB. USERROW bytes describe the hardware:

- **pc3 role**: led+pps (dev board) / led / ws2812 / alert
- **reset-pin role**: reset / PPS input / GPIO input (needs the
  `RSTPINCFG=GPIO` fuse, which only a programmer can set — firmware reads
  `FUSE.SYSCFG0` and reports)
- **port-5 role**: UPDI one-wire / UART2 two-wire / (gpio-adc+alert, no
  driver yet)
- **TWI slave address** (0 = off; slave-only by default, master only on
  USB request)

For an I2C-device use (DU as the USB front-end for a host MCU, Qwiic-
powered): add a 3-pad VDD-source solder jumper (LDO / Qwiic) so two
regulators never fight; a DNP VBUS-sense divider to PF6 lets firmware
gate ATTACH and report "USB present" to the host MCU. Verify in the
datasheet that energised USB pads with VDD = 0 are tolerated (family
precedent via MVIO says yes; not confirmed for VUSB specifically).

## 6. Package decisions

| Package | Area (w/ leads) | Pitch | Memory tier | Verdict |
|---|---|---|---|---|
| SOIC-14N | ~52 mm² | 1.27 | 32K/4K | minimal bridge; traces route between leads |
| TSSOP-20 | ~42 mm² | 0.65 | 32K/4K | full serial mux; the pitch to trial |
| SOIC-28W | ~185 mm² | 1.27 | 64K/8K | too big |
| TQFP-32 | ~81 mm² | 0.8 | 64K/8K | featureful board; hand-solderable |
| VQFN-32 | ~25 mm² | 0.5 | 64K/8K | thermal pad blocks routing on 2-layer |

The 64K/8K parts exist only at 28/32 pins. The 32 adds a third supply
pair (ADC reference path) — one more cap. du-bridge at v0.39 is 17K
flash / 2.4K static RAM on the 4K part; the backlog (console FIFOs, I2C
register file, 4th CDC, sniffers, MSC/UF2 ~10K) plausibly outgrows it.

## 7. Sniffer feasibility (for the bench-tool personalities)

- **I2C sniffer via SPI client**: SCK=SCL (PD6), MOSI=SDA (PD4), MISO
  left tri-state (so PD5 still works as USART0 RX), SS=PD7 consumed.
  9-bit framing: TCB1 counts SCL via the port event generator, fires
  every 9 clocks, routed to EVOUTD on its ALT1 pin — which is PD7, the
  SS pin — to reset the shifter per byte. START/STOP via pin-change on
  SDA. Passive, sees both directions. ACK capture marginal at 400 kHz
  (CCL flip-flop fixes it). Needs bench confirmation that EVOUT→SS
  resets the SPI bit counter.
- **UART tee**: both USARTs receive-only (PD5, PD7), transmitters off;
  LBME lets USART1 monitor a one-wire line (including another board's
  UPDI session).
- On the 14-pin these are **mutually exclusive** (five inputs wanted,
  four port-D pins). The 20/32 dissolve the conflict.
- Promiscuous TWI slave (SADDRMASK + always-NACK) is a cheap half-sniffer
  (addresses + writes only) but excludes being a real slave.

## 8. Curiosity Nano (AVR64DU32, EV59F82A) traps

- VBUS jumper must be fitted for 3.3 V USB (VUSB ← 3V3).
- Debugger CDC is on PD6/PD7 (**not** PD4/PD5 as on the DD32 kit). Those
  pins are loaded/driven when the debugger side is powered — unplug it
  when testing functions on them. Check the kit's own pinout card, not a
  sibling board's schematic.
- Drag-and-drop flashing intermittently no-ops and leaves OLD firmware
  running; check FAIL.TXT or use `pymcuprog write -t nedbg`.
- Edge holes ship unpopulated; a "fitted" jumper may not conduct.
- ADC pins float to plausible values.
