# du-bridge backlog

## Near-term
- I2C slave: iterate I2C-SLAVE-DESIGN.md (register map v0), then
  implement: 4th CDC "MCU console", FIFO registers, OWNER arbitration,
  mailbox + events, ALERT pin. Fold in findings from the old-slave
  analysis when available.
- UBX filter: framing-only allowlist (class,id) + snoop counters;
  initial set NAV-PVT + TIM-*; message semantics in Python.
- PPS: 5-min averaged windows autotune off vs on to settle ATLOCK
  semantics; then optional PPS-driven trim for USB-less personalities.
- PPS clock measurement: TCB capture of PPS edges on PC3 (input mode),
  CTL command reporting oscillator ppm vs GPS. Closed-loop OSCHFTUNE
  trim later, with guardrails (USB rides the same oscillator).
- I2C slave register set: design pass needed. Wants: read/write access
  to both UARTs from the I2C side; decide whether that merits its own
  endpoint/personality or extends the current slave. Test rig: one
  board mastering the other.
- GPS filter-repeater personality (USART0 -> USART1 minimal message
  set, host-programmable filter; PPS_B/TX2_B to timing MCU).

## From the askn37 stack review (sized separately)
- USB suspend handling (drop to <2.5 mA on SUSPEND, resume on RESUME).
- Double-buffered CDC IN with SOF-deferred flush (throughput at high baud).
- Block-mode bulk IN (retarget DATAPTR, MULTIPKT, even address only).
- CDC SerialState notifications on EP4-6 (framing/parity/overrun).
- CTL protocol sequence numbers (CRC-failed packets vanish silently).
- Bootloader constraint: RWW non-functional; page writes need Idle sleep,
  no interrupts, USB unserviced - design any USB bootloader around it.

## Ship-ability
- pid.codes PID (requires public repo; 1209:0001 is bench-only).
- Upstream tools/avr32du14.py to microchip-pic-avr-tools/pymcuprog.
- Keep debug infra (trace/probe/regdump/canaries) behind a flag in
  production builds.

## Topology roles without drivers yet
- pc3=ws2812 (needs a dedicated pin: shared PC3/PPS corrupts the stream).
- pc3=alert / port5=gpio-adc+alert (I2C-device personality).
- Debug-tee mode: RX inputs on both sides of an existing link, forward
  or tee to USB (OWNER=tee + wiring).

## Parked features
- USERROW personality selection + per-personality PID.
- 4th CDC printf/debug console.
- MSC/UF2 drag-and-drop programming of the TARGET over UPDI (~10K).
- WS2812 driver (board rev with RGB LED).
- RX-ring tee (tunnel + CDC simultaneous copies).

## Validation debt
- I2C slave mode against a real master (deferred pending register-set
  design).
- Known-benign gaps: no ZLP for exact-64 control transfers, no 5-7 bit
  UART formats, notification EPs permanently NAK'd.

## Board rev-B (tbd; JLC assembly, DU consigned or hand-placed)
- Consider the 20-pin part: dedicated ALERT + PPS input + WS2812 pin +
  vsense, both USARTs two-wire simultaneously. (PF6-as-GPIO is the
  14-pin fallback for a dedicated PPS input.)
- WS2812 needs its own pin: sharing PC3 with PPS_B corrupts the LED
  stream once per second - this is why rev A has no RGB footprint.
- vsense divider return or formal PD7=RX2 reassignment.
- VDD auto-detect if the 5V population option is used.
