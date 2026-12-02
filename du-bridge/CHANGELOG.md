# du-bridge changelog

Reconstructed from the development session for v0.1–v0.19 (bring-up on
the AVR64DU32 Curiosity Nano); per-release notes from v0.20 on.

## v0.1 – v0.19: bring-up (Aug 2026, Curiosity Nano)
- v0.1: first draft; built against the vendored DU32 header with the
  avrxmega2 shim. Boot deadlocked waiting on ATSYNC before attach.
- v0.2: wait on OSCHFS instead; boot heartbeat LED. Still no attach.
- v0.3: USBVREG disabled (VUSB fed from 3V3 at VDD=3.3V).
- v0.4: autotune off (factory trim), STFRNUM, settle before ATTACH.
  First host-visible attach; setAddress timed out.
- v0.5: RMWBUSY guards on all STATUS writes (Q1); full endpoint table
  with FRAMENUM (Q2); MCC toggle/setup-ack choreography. **Enumerated.**
- v0.6: boot counter, reset flags, per-layer byte counters, STATS cmd.
- v0.7: port order UART/CTL/UPDI; DTR-gated forwarding; CTL tunnel to
  the UART rings.
- v0.8: REGDUMP and GPIO pintest. v0.9: GPR canaries, corruption probe,
  self-healing DIR. v0.10: SETUP-vs-data-stage guard (not the fix).
- v0.11: uartmode (ODME + pullups); validate.py suite.
- v0.12: GNAK around SETUP; EP0 event trace ring. v0.13: OUT.MCNT per arm
  (Q3); firmware-native break; EP0 buffer dump. v0.14: removed forced
  OUT toggle; traced buffer tail and raw STATUS.
- v0.15: diagnose.py consolidated report. v0.16: DATAPTR rewrite per arm;
  P-trace showed DATAPTR static; break RXEN clear.
- **v0.17: shared EP0 buffer — control OUT data lands at IN.DATAPTR (Q4).
  Line coding fixed.** v0.18: reply-queue size for the trace dump.
- **v0.19: UPDI break via portmux disconnect (Q7). 14/14.**

## v0.21
Adds HANDOFF.md - development handoff for future sessions (bring-up,
pitfalls, debug infrastructure). Firmware unchanged from v0.19.

## v0.22
Dual-target build: `make` produces du-bridge-du32.hex (CNano, unchanged
v0.19 behavior) and du-bridge-du14.hex (AVR32DU14 board r1: SRAM@0x7000,
PC3 LED only, iSerial DU14BRIDGE, PD7=RX2 note). Firmware logic
unchanged from validated v0.19.

## v0.26
Identity + console: iSerial from SIGROW ("db"+4hex, lowercase) with
USERROW name override (console "name <s>", CTL persists across chip
erase, applies at replug). CTL port is dual-mode: first byte 0xA5 =
binary protocol; printable = human console (banner, echo, help/info/
scan/xfer/led/stats/name). Host tools flush the banner and verify
checksums. tools/avr32du14.py + BACKLOG.md added.

## v0.32
- Default serial gains a trailing "p" (dbXXXXp -> nodes ...p1/p3/p5).
- Banner shows name, default id, port-5 mode, led mode. `id` prints the
  full SIGROW serial. INFO reply length bug fixed (was leaking bytes).
- `mode updi|uart2` (persisted in USERROW): USART1 one-wire UPDI on PD6,
  or two-wire UART2 on PD6/PD7. UART2 stays open-drain by default so a
  target left on the UPDI cable cannot be driven against (R7 bounds the
  fault case anyway); use uartmode for push-pull. Breaks only in UPDI mode.
- PPS measurement: in `led pps`, rising edges on PC3 are timestamped at
  24 MHz; `pps` reports period and ppm error. Measure-only, no trim yet.
- diagnose.py / dubridge.py accept the base node or any function port.
- REGDUMP stack buffer was undersized since v0.8 (5-byte overrun) - fixed.

## v0.33
- Console strings moved to flash (PROGMEM): RAM data 1362 -> 468 B.
  Console queue 640 B; full help now fits.
- `tune <n>` / CTL 0x35: OSCHFTUNE, volatile, -64..63. `pps` shows the
  current tune. Bench baseline read +2365 ppm on factory trim - inside
  the DU spec but at the edge of USB FS tolerance (+/-2500 ppm), which
  is what makes trimming worth doing. Measure the step size empirically
  before automating.

## v0.34
- PPS capture moved to hardware: PC3 -> PORTC EVGEN0 -> EVSYS ch0 ->
  TCB1 input capture (zero software latency), OVF-extended to 32 bits.
  `pps` reports last/mean/min/max/spread over the window; `pps clear`.
- `tune save` persists OSCHFTUNE in USERROW[15], applied at boot.
- `autotune on|off` toggles USB-SOF-referenced trim at runtime.
- uptime counter + host `clockcheck [secs]` (device vs wall clock) as an
  independent cross-check of the PPS-derived ppm.
- Bench findings that motivated this: OSCHFTUNE step ~390 ppm (7-bit
  over +/-2.5%), factory trim +2365 ppm, warm-up drift ~+100 ppm over
  minutes, and per-sample spread that needs the hardware capture to
  attribute (software ISR latency vs oscillator short-term stability).

## v0.36
- `save` persists port mode, tune, LED mode and autotune to USERROW
  (name via `name`). All applied at boot; autotune is enabled only once
  USB is configured (SOFs exist), never before attach.
- Banner shows current vs saved tune, autotune on/off with ATSYNC lock
  state, saved autotune, LED mode.
- `pps` adds ATSYNC and a drift-immune jitter metric: mean |delta|
  between consecutive one-second periods.
- Bench interpretation so far: autotune appears to drive the same 7-bit
  tune register (centers near 0 ppm, hunts one ~390 ppm step); warm-up
  drift ~+350 ppm from cold dominates any single window.
- Ledger: never read-modify-write a CCP-protected register after the
  unlock - precompute, then unlock+store.

## v0.38
- pps mean fixed (32-bit sum overflowed after ~3 min; now deviation sum).
- Autotune status shows both bits: atsync (bit0) and atlock (bit1).
- Docs: HANDOFF.md section 11 (board bring-up ledger), BACKLOG.md
  refreshed, I2C-SLAVE-DESIGN.md draft v0 added.

## v0.39
- Review-driven USB fixes (verified before adoption, see HANDOFF s12):
  BUSNAK discipline (Q6), CLEAR_FEATURE(ENDPOINT_HALT), no EP0 toggle
  forcing, software ZLP for exact-64 control INs, GET_STATUS recipients,
  in_arm MCNT/STALLED hygiene, ledger corrections (Q4 note, DATAPTR).
- Synthesized UPDI break when the host requests <1500 baud on port 5
  (30 ms low / 25 ms idle, echoes 0x00). `topo synth off` disables.
- Topology config (USERROW 18..21) via `topo`: pc3 role, reset-pin role
  (PF6 as PPS input when fused GPIO), twi slave address (slave-only by
  default), flags. Banner shows it. Same image for dev board or bare DU14.
