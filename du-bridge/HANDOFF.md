# AVR DU firmware development handoff

Context: du-bridge, a 3xCDC composite USB bridge (UPDI / UART / I2C)
written bare-metal for the AVR DU family. Proven 14/14 on an AVR64DU32
Curiosity Nano (EV59F82A); designed pin-for-pin portable to the AVR32DU14
(board.h is the only intended change). Plan of record: one personalizable
firmware, DU14 as a bridge chip, application logic elsewhere.

This doc is what a future session needs to continue without rediscovering
anything. Read it before touching usb.c.

## 1. Toolchain: two paths

**Path A (this repo, zero-install):** mainline avr-gcc predates the DU.
Build with `-mmcu=avrxmega2` plus three shims, all in-tree:
- `ioavr64du32.h` vendored from Microchip (via DxCore's ioheaders mirror)
- `include/avr/io.h` shadow that defines `_AVR_IO_H_` and includes the
  vendored header (the real header refuses direct inclusion)
- `crt0.S`: 34-vector jump table (4-byte vectors), SP init to 0x7FFF,
  `__do_copy_data`/`__do_clear_bss` from libgcc, jmp main. Link with
  `-nostartfiles -Wl,-Tdata=0x806000` (SRAM at 0x6000 on the 64K part;
  check INTERNAL_SRAM_START for other parts).

**Path B:** MPLAB/xc8 or avr-gcc + AVR-Du DFP: delete the shims, build
`-mmcu=avr64du32`. Preferred once installed; A exists so nothing blocks.

When unsure of a register/bit name: grep the vendored header, never guess.
Every register name in this codebase was verified against it; several
"obvious" names (GPIOR->GPR_GPRn, 12-bit ADC->10-bit) differ from other
AVR families.

## 2. Boot and clock

- OSCHF to 24 MHz: `ccp_write(&CLKCTRL.OSCHFCTRLA, CLKCTRL_FRQSEL_24M_gc
  | CLKCTRL_AUTOTUNE_OFF_gc)`. **Autotune OFF** - factory trim is within
  USB FS tolerance and MCC ships it off.
- **NEVER wait on OSCHFSTATUS bit0 (ATSYNC).** That is SOF-autotune lock,
  which cannot assert before USB ATTACH -> boot deadlock (our v0.1 bug:
  firmware ran, USB never attached, no host-side evidence at all). Wait
  on `CLKCTRL.MCLKSTATUS & CLKCTRL_OSCHFS_bm`.
- `ccp_write(&CLKCTRL.MCLKCTRLB, 0)` to kill the prescaler.
- USB requires CLK_PER >= 12 MHz; we run 24. Baud formula everywhere:
  BAUD = 64*F_CPU/(16*baud) = 4*F_CPU/baud = 96e6/baud at 24 MHz.

## 3. USB power: VUSB rules

The internal USBVREG **steps down from a 5V VDD**. At VDD=3.3V it cannot
power the USB pad domain: tie the VUSB pin to the 3.3V rail (plus 100n
close in) and leave USBVREG disabled. No VUSB power = ATTACH bit set but
no D+ pull-up = host sees nothing (our v0.2/v0.3 hunt). On the CNano the
VBUS pinheader jumper does this tie. At VDD=5V (VBUS direct), enable
USBVREG instead; firmware can auto-detect via the ADC VDD channel.

## 4. USB module: the quirk ledger (all bench-proven)

The DU USB device is a modernized XMEGA-AU IP. MCC's stack absorbs every
quirk below implicitly, which is why none is documented anywhere findable.

**Q1 - RMWBUSY.** USB0.STATUS[n].OUTSET/OUTCLR/INSET/INCLR go through an
RMW engine. Writes issued while `USB0.INTFLAGSB & USB_RMWBUSY_bm` are
**silently dropped**. Wrap every access (usb.c st_* helpers). Symptom of
violation: intermittent state-machine wedges, e.g. status stages never
armed -> host setAddress timeouts.

**Q2 - endpoint table frame.** Hardware layout is
`[FIFO: 2 bytes/EP-addr][EP pairs: 16 bytes each][FRAMENUM: 2 bytes]`
with EPPTR pointing at the EP pairs. With CTRLA.STFRNUM set and no
FRAMENUM slot allocated, hardware writes the frame number 2 bytes past
your array **every millisecond**. Allocate the full struct (usb.c
usb_tbl). Alignment(2) suffices (MCC uses aligned(2)).

**Q3 - OUT.MCNT is a receive bound.** Set it (= endpoint size) on every
OUT arm, like MCC's transaction start. (Note: on the bench, bulk OUT
worked even with MCNT=0 - but do it anyway; it is what shipping code
does and it is free.)

**Q4 - control OUT data stages store through the IN descriptor's
DATAPTR.** Status/TRNCOMPL/CNT arrive via the OUT entry; the payload
bytes land at IN.DATAPTR. Bench signature with split buffers: data-stage
completion with correct CNT, OUT buffer untouched, payload found in the
IN buffer. MCC is immune because it points BOTH EP0 DATAPTRs at one
shared buffer. **Do the same** (usb.c ep0_buf) and copy the SETUP out
before the data stage can overwrite it - which is what GNAK is for:
set USB0.CTRLB GNAK on EPSETUP, process, arm, clear GNAK.

**Q5 - USART pin overrides beat PORT drive.** With LBME set, the pad
stays claimed even after clearing RXEN and TXEN: DIR=out + OUT=low and
the pin still reads high. To drive a USART pin as GPIO (UPDI break),
**portmux the USART to its not-connected mapping** for the duration,
then restore (uart.c cdc_on_break). USART1's DEFAULT mapping on the DU
is literally "not connected", which makes this clean.

Also: SETUP packets ignore MCNT and always land at OUT.DATAPTR; EP0
toggles are hardware-managed across the SETUP - do NOT manually force
the OUT toggle before a control data stage (v0.5-v0.13 did; harmless
after the shared buffer but unnecessary and it muddied debugging).

## 5. USART specifics

- One-wire half duplex: CTRLA LBME + CTRLB ODME; receiver hears own TX
  (SerialUPDI hosts expect the echo - pass it through). Internal pullup
  on the pin; board should add a modest external one.
- SET_LINE_CODING must be honored fully: UPDI is **8E2**, and hosts
  change baud mid-session. CTRLC mapping in uart.c ctrlc_from().
- Break: see Q5. Duration 0xFFFF = hold until a zero-length break.
- CTRLA DREIE manipulation from main context races the ISRs' CTRLA RMW:
  wrap in cli/sei.

## 6. TWI notes

Master (i2c.c twi_xfer) is standard megaAVR-0/Dx TWI - MADDR/MDATA/flag
polling with ms timeouts; clock stretching handled by hardware while we
wait. Slave is polled (APIF/DIF/SCTRLB commands), works dual-address
match per datasheet, **untested against a real master**. Known artifact:
scanning a floating bus (no pullups) ACKs every address - meaningless,
not a bug; diagnose.py summarizes >32 hits as floating-bus.

## 7. Debug infrastructure (keep all of it)

Everything below rides the I2C-CTL CDC port. Frame: `A5 cmd len payload
ck(xor)`; reply `5A cmd status len payload ck`. Commands:

| cmd | name | notes |
|---|---|---|
| 01 | PING | "DUB1" |
| 02 | INFO | version string - bump every release |
| 03 | STATS | boot_count, RSTFR, cdc rx/tx x3, usart rx/tx x2 |
| 04 | REGDUMP | 17 live regs: mux, U0/U1 config+BAUD, PORTD, TWI mux |
| 05 | PROBE | GPR canaries, VPORT DIRs, raw cdc_line[0], EPPTR, ADDR |
| 06 | TRACE [half] | EP0 event ring, 64 entries paged 2x32 |
| 07 | EP0BUF | first 16 bytes of shared EP0 buffer |
| 10-12 | I2C xfer/scan/speed | |
| 20/22 | slave cfg / response preload | |
| 30/31 | vsense mV / LED override | |
| 40-43 | UART tunnel: tx/rx/status/mode(ODME+pullups) | |
| 44 | UPDI_BREAK ms | firmware-native break (macOS ACM shim) |
| 50 | PINTEST | PD4 GPIO drive, PD5 sample - jumper continuity |

Trace tags: S=setup(bRequest,cnt) D=out-data(cnt,buf0) P=DATAPTR
Z=status-done T=raw OUT/IN STATUS B=break(ms) E=spare. The trace ring +
targeted snapshot commands solved every bug in this project; the method
was: never fix on theory alone, instrument until the silicon narrates.

Supporting machinery: GPR0-3 boot canaries (A5 5A C3 3C) catch wild
low-memory writes; per-layer byte counters (CDC vs USART ISR) bisect
datapaths; `.noinit` boot counter detects soft restarts - **caveat: its
address shifts between builds, so the count is garbage across a reflash
and only meaningful within one firmware's lifetime** (stable count
during a run = zero resets, the actually useful signal).

Host tools (host/): dubridge.py (all commands + `term` tunnel REPL),
validate.py, diagnose.py (validation + forensics interleaved, one
paste-able report - **always prefer extending diagnose.py over giving a
human manual command sequences**). Port naming: macOS suffix = 2*port+1
(...11=UART, ...13=I2C-CTL, ...15=UPDI); Linux by-id if00/if02/if04.

Roadmap for debug: 4th CDC printf console as a debug personality
(endpoint budget 7/16 used, room exists). On the CNano the debugger-UART
console trick collides with UPDI (see 8).

## 8. CNano EV59F82A operational gotchas

- **VBUS jumper must be fitted** (VUSB<-3V3). See section 3.
- **Debugger CDC is wired to PD6/PD7** = our UPDI USART (NOT PD4/PD5 as
  on the DD32 CNano). Consequences: UPDI tests want the debugger cable
  unplugged; PD7 vsense reads ~VDD when the debugger drives its idle-high
  CDC TX (bench saw 3148 mV vs 409 mV floating).
- Drag-drop flashing intermittently no-ops (copy races the programmer);
  a failed cycle leaves OLD firmware running. Check FAIL.TXT, or use
  `pymcuprog write -t nedbg -d avr64du32 --erase --verify -f x.hex`.
- First-ever connect triggers the macOS accessory prompt; approval is
  cached per device hash afterwards.
- Edge holes ship unpopulated - a "fitted" jumper may not conduct.
- macOS ACM did NOT forward pyserial break_condition on the bench (warn
  in diagnose). If pymcuprog's double-break fails there, shim it through
  CTL cmd 0x44.

## 9. Open items and near-term plan

Untested (needs parts): I2C against a real pulled-up device; slave mode
against a real master; pymcuprog against a real UPDI target. All three
are simple paths; run them on the DU14 v0 board - the firmware's
self-diagnostics (pintest, loopback, scan, diagnose.py) are the board
bring-up plan.

DU14 port: board.h only. Settled board decisions: 3.3V-only (SOT-23-5
LDO, VUSB tied to 3V3, USBVREG off), 2x5.1k CC pulldowns, ESD array,
series 220-470R on serial + ~470R on target-UPDI, dual SH-4 serial
(straight + crossover by connector orientation - crossover is NOT
software-possible, no RX mux exists; open-drain IS software via
ODME+PULLUPEN, cmd 0x43), Qwiic on PA0/PA1 from the 3V3 rail, dual SH-3
UPDI (self-program + program-others, DNP option), PC3 LED, PD7 vsense
divider, 5V VDD option as unpopulated footprints with firmware
auto-detect via ADC VDD channel.

Firmware roadmap: USER ROW personalities (bridge / N-UART / I2C-device
with ALERT pin - repurposes PC3 or PD7, edge headers already expose
them); iSerial from SIGROW factory serial; 4th-CDC debug console;
MSC/UF2 drag-and-drop programming of the TARGET over UPDI (~10K, fits;
UF2 over hex to avoid FAT write-order parsing); real pid.codes PID
before anything ships (1209:0001 is bench-only).

## 10. File map

- crt0.S / include/avr/io.h / ioavr64du32.h - toolchain shims (path A)
- board.h - all pins; the DU14 port point
- usb.c/.h - polled USB stack; quirks Q1-Q4 live here, commented at site
- usb_descriptors.c/.h - 3xCDC composite, IADs, pid.codes test VID/PID
- uart.c/.h - USART bridges, one-wire UPDI, break (Q5), tunnel, modes
- i2c.c/.h - TWI master/slave + the entire CTL protocol dispatcher
- main.c - clock (section 2), tick, LED, canaries, main loop
- host/ - dubridge.py, validate.py, diagnose.py
- Makefile - path A build; `make flash` = pymcuprog via nEDBG

## 11. Additions from the DU14 board bring-up (Sep 2026)

Quirks/facts learned on the real board, all bench-proven:

- **USERROW is flash-domain.** EEPROM commands (EEERWR) return NVMCTRL
  INVALIDCMD (0x10). Write with FLPER + dummy store (erase) then FLWR +
  word stores; poll FLBUSY; clear STATUS first. cfg.c has the sequence.
- **CCP-protected registers: precompute, then unlock+store.** A
  read-modify-write after `CPU_CCP = CCP_IOREG_gc` overruns the 4-cycle
  window and the store is silently ignored (bit the autotune switch).
- **OSCHFTUNE is 7-bit, ~390 ppm/step** (+/-2.5% span). Factory trim on
  the bench: +2365 ppm - inside spec, at the edge of USB FS +/-2500. Warm-
  up drift ~+350 ppm over minutes. Second-to-second jitter ~30 ppm
  (hardware-captured, so this is the oscillator). Autotune does not
  write OSCHFTUNE; OSCHFSTATUS has ATSYNC (bit0, appears to mean SOF
  present) and ATLOCK (bit1). Status still being characterized.
- **PPS/edge timestamping:** use PORTx.EVGENCTRLA -> EVSYS channel ->
  TCB input capture (TCB_CNTMODE_CAPT + EVCTRL CAPTEI), OVF-extended to
  32 bits. Software PORT-interrupt timestamps carry tens of ppm of ISR
  latency/tick-race noise; hardware capture removes it.
- **macOS iSerial handling:** any non-alphanumeric character becomes
  `_`; the CDC comm-interface digit (1/3/5) is appended by the driver
  and is not controllable. End serials in a letter (default `dbXXXXp`).
- **pyserial flushes input on open** (after asserting DTR). A banner
  sent at the DTR edge is discarded by the host; delay ~150 ms.
- **Console output queue:** long PROGMEM text streams through a fixed
  queue (stream_p in i2c.c) - do not enlarge txq for text. Keep string
  literals in flash (PSTR/HQ) on the 4K part: .data was 1.3K before.
- **Drag-and-drop flashing** intermittently no-ops; a board can program
  another over its own UPDI port with pymcuprog (device file in tools/).
- **pymcuprog approximates UPDI break at low baud**, not OS break - so
  the macOS ACM break limitation does not affect SerialUPDI.

Console (CTL port, human mode): help/?/info/scan/xfer/led/stats/name/id/
mode/pps/pps clear/tune/autotune/save. Binary protocol unchanged; new
CTL cmds 0x32 PPS stats, 0x33 MODE, 0x34 ID, 0x35 TUNE, 0x36 UPTIME.
Persisted (USERROW): name, port5 mode, tune, led mode, autotune.

Design docs: I2C-SLAVE-DESIGN.md (draft register map), BACKLOG.md.

## 12. Review against askn37/UPDI4AVR-USB (Sep 2026) - verdicts

Fix list r3 (generated by another session) was checked before adoption:
- P1 double-break: pulse-width constraint CONFIRMED (our baud floor 1465
  -> 6.8 ms vs 24.6 ms required). Gap claim REFUTED for current pymcuprog
  3.19: it reads the echo and sleeps 100 ms between the two breaks, so
  the errata 20 ms spacing is already met host-side. Synth break
  implemented anyway (30 ms low / 25 ms idle, echoes 0x00), switchable
  via `topo synth on|off` because the errata clause itself is unverified.
- P2a BUSNAK discipline: adopted (Q6). P2b endpoint halt: adopted.
  P2c toggle removal: adopted (enumeration re-verified by diagnose).
  P2d/P2e: ledger corrected as above; in_arm zeroes MCNT, clears STALLED.
- P3a AZLP: NOT adopted as a bit - without MULTIPKT the hardware would
  append a ZLP after every full 64-byte chunk. Implemented in software
  (ctl_zlp_needed) instead. MULTIPKT on bulk OUT stays off (overflow
  unrecoverable; odd-DATAPTR erratum).
- P3b GET_STATUS per recipient: adopted. P3c suspend: backlog.
- Enhancements (double-buffered IN + SOF-deferred flush, block-mode IN,
  SerialState notifications, CTL sequence numbers): backlog.
- Constraint for any future self-programming: RWW non-functional on
  this silicon - page writes need Idle sleep with no interrupts, so USB
  cannot be serviced during a write. A resident bootloader must buffer a
  page, go quiet, write, resume.

## 13. Topology config (v0.39)

USERROW bytes 18..21: pc3 role (led+pps / led / ws2812* / alert*), reset-
pin role (reset / pps-in / gpio-in; the latter two need RSTPINCFG=GPIO,
set with the programmer - firmware only reads FUSE.SYSCFG0), twi slave
address (0 = off; slave-only by default, master ops only on USB request),
flags (bit0 synth-break off). `topo` shows/sets. Roles marked * have no
driver yet and are reported, not applied. Same firmware image serves the
dev board and a bare DU14 on another PCB.
