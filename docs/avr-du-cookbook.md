# AVR DU bare-metal cookbook

Project-agnostic notes for developing directly on the AVR DU family
(AVR16/32/64DU, 14/20/28/32-pin). Distilled from a full USB-composite
bring-up on an AVR64DU32 Curiosity Nano; everything marked "bench" was
observed on silicon. Companion to any specific project's handoff doc.

## 1. Toolchain without waiting on anything

Mainline avr-gcc predates the DU. Either install the AVR-Du DFP and use
`-mmcu=avrNNduNN`, or bootstrap with three files and `-mmcu=avrxmega2`:

1. Vendor the device io header (Microchip's, mirrored in
   SpenceKonde/DxCore `megaavr/extras/ioheaders/`).
2. Shadow `avr/io.h`: define `_AVR_IO_H_`, include `<avr/sfr_defs.h>`,
   then the vendored header (it refuses direct inclusion otherwise).
3. Minimal crt0.S: N-vector jump table (`_VECTORS_SIZE` in the header /
   4 bytes each), SP := RAMEND, call libgcc `__do_copy_data` +
   `__do_clear_bss`, jmp main. Link `-nostartfiles
   -Wl,-Tdata=0x80xxxx` where xxxx = INTERNAL_SRAM_START.

Rule that paid for itself repeatedly: **grep the vendored header for
every register/bit name before using it.** DU names that differ from
sibling families seen so far: GPIOR->`GPR_GPRn`, ADC is 10-bit
(`ADC_MODE_SINGLE_10BIT_gc`), no PORTB/PORTE on small pin counts.

## 2. Boot recipe

```c
ccp_write(&CLKCTRL.OSCHFCTRLA, CLKCTRL_FRQSEL_24M_gc | CLKCTRL_AUTOTUNE_OFF_gc);
ccp_write(&CLKCTRL.MCLKCTRLB, 0);                     /* no prescaler */
while (!(CLKCTRL.MCLKSTATUS & CLKCTRL_OSCHFS_bm)) {}  /* osc stable */
```

- **Never wait on OSCHFSTATUS bit0 (ATSYNC)** - it is SOF-autotune lock
  and cannot assert before USB attach. Bench: boot deadlock, zero
  host-side evidence.
- Autotune OFF is what MCC ships; factory trim is within USB FS
  tolerance. Revisit autotune only after everything works.
- USB needs CLK_PER >= 12 MHz. Baud math at 24 MHz: BAUD = 96e6/baud.
- `ccp_write` = `CPU_CCP = CCP_IOREG_gc;` then the store, back to back.

## 3. USB power

VUSB is a separate pad-domain supply (MVIO heritage):
- VDD = 3.3V: **tie VUSB to the 3.3V rail** (100n + ~1u at the pin),
  USBVREG disabled. The internal regulator only steps down from ~5V.
- VDD = 5V: enable `SYSCFG.VUSBCTRL = SYSCFG_USBVREG_ENABLE_gc`.
- No VUSB power => ATTACH set but no D+ pull-up => host sees literally
  nothing (bench). First thing to check when "no device appears".
- On Curiosity Nano boards this is a physical jumper (VBUS pinheader).

## 4. USB device module

See `avr-du-usb-stack.md` for the full quirk ledger (Q1-Q7), composite
CDC guidance, SerialUPDI-over-CDC, host behaviours, and the debugging
method. Short version: RMWBUSY gates every STATUS write; the endpoint
table has a FRAMENUM word after the pairs; control OUT data lands at
IN.DATAPTR (share one EP0 buffer); never force EP0 toggles; CNT/DATAPTR/
MCNT only under BUSNAK; VUSB must be fed from 3V3 at VDD=3.3V; never
wait on ATSYNC before attach.

## 5. USART

- One-wire half-duplex (UPDI-style): CTRLA `LBME` + CTRLB `ODME`;
  receiver hears its own TX (protocol hosts usually expect the echo).
- **Pin overrides beat PORT drive** even with RXEN and TXEN cleared
  (LBME keeps the pad claimed - bench: DIR=out, OUT=low, pad reads
  high). To drive a USART pin as GPIO, portmux the USART to a
  not-connected mapping for the duration, then restore.
- CDC bridges must honor full line coding (parity/stop - UPDI is 8E2)
  and runtime baud changes; CTRLC from PMODE/SBMODE/CHSIZE groups.
- CTRLA interrupt-enable RMW from main context races the ISRs' own
  CTRLA RMW: cli/sei around it.

## 5b. NVM, CCP, clock (bench facts)

- **USERROW is flash-domain**: EEPROM commands return INVALIDCMD (0x10).
  FLPER + dummy store to erase, FLWR + word stores, poll FLBUSY. Survives
  chip erase - the right home for identity/config.
- **CCP-protected registers**: precompute, then `CPU_CCP = CCP_IOREG_gc;
  REG = value;` back to back. An RMW after the unlock is silently dropped.
- **OSCHFTUNE** is 7-bit, ~390 ppm/step. Factory trim seen at +2365 ppm.
  Autotune modes: OFF / 32K (watch crystal) / SOF (USB). Autotune does
  not write OSCHFTUNE. Warm-up drift ~350 ppm; 1-s jitter ~30 ppm.
- **SIGROW.SERNUM0..15** is a factory-unique serial - fold it into an
  iSerial for free per-unit USB identity.
- **PORTx.EVGENCTRLA** selects the pin for the port's event generator
  (`EVSYS_CHANNEL_PORTx_EVGENn_gc`) - the route for hardware timestamping
  via TCB capture.
- 10-bit ADC (`ADC_MODE_SINGLE_10BIT_gc`); no PORTB/PORTE; `GPR_GPRn`.

## 6. TWI

Master is standard megaAVR-0/Dx (MADDR/MDATA, WIF/RIF polling, MCTRLB
commands); hardware handles client clock stretching while you wait.
Client mode: SADDR, poll APIF/DIF, SCTRLB RESPONSE/COMPTRANS. Dual
address match exists on all parts; dual *mode* (separate pins) needs
the larger packages. Scanning a floating bus ACKs every address -
meaningless, add pullups.

## 6b. Reading another stack as documentation

Both Microchip's MCC example repo and askn37/UPDI4AVR-USB are worth
reading at the peripheral layer when a USB symptom resists theory. Verify
any third-party fix list against your own code and against primary
sources (pymcuprog source, errata PDF) before adopting: one such list
had three correct findings, one refuted premise, and one fix that would
have broken enumeration (AZLP without MULTIPKT).

## 7. Debug patterns that worked

All generic - carry them into any DU project:

- **Event trace ring** (tag + 2 data bytes + seq, 64 entries) written
  at protocol decision points, dumped over any available channel. This
  converted four wrong theories into one confirmed mechanism per round.
  Doctrine: *don't fix on theory - instrument until the silicon
  narrates.*
- **Canaries** in GPR0-3 (data addresses 0x1C-0x1F) catch wild
  low-memory writes; VPORT DIR mirrors at 0x00-0x0F are the other
  early-warning zone.
- **Layered byte counters** (e.g. USB-side vs ISR-side per channel)
  bisect a datapath in one query.
- **`.noinit` boot counter** detects soft restarts (stray interrupt ->
  vector 0). Caveat: its address moves between builds, so the absolute
  count is garbage across reflashes; *stability during a run* is the
  signal.
- **Live register dump command** (portmux, CTRLx, BAUD, PORT DIR/OUT/IN)
  beats any amount of "the code sets it" reasoning - bench found two
  bugs where the code was right and the silicon state wasn't what the
  code implied.
- Keep a **firmware-native break/GPIO override command**: macOS's ACM
  driver did not forward pyserial break_condition on the bench.
- Prefer one consolidated diagnostic script over telling a human
  command sequences - single paste-able report, forensics interleaved
  with pass/fail.

## 8. Curiosity Nano operational notes (DU32 kit, patterns generalize)

- VBUS jumper must be fitted for 3.3V USB operation (section 3).
- The onboard debugger's CDC UART is wired to target pins - **check the
  kit pinout card, not sibling-board schematics** (DU32: PD6/PD7; the
  DD32 uses PD4/PD5). Those pins are loaded/driven when the debugger is
  powered; unplug it when testing functions on them.
- Drag-and-drop flashing intermittently no-ops and leaves OLD firmware
  running; check FAIL.TXT, or use
  `pymcuprog write -t nedbg -d <part> --erase --verify -f fw.hex`.
- Edge holes ship unpopulated; "jumpered" pins may not conduct.
- ADC pins float to plausible-looking values; a debugger idle-high UART
  line reads as ~VDD on a shared sense pin.

## 9. Flash/RAM intuition

A full 3xCDC composite bridge with UPDI/UART/I2C, diagnostics, and a
binary control protocol: ~7 KB flash, <2 KB static RAM. The 32K/4K
parts are roomy; a USB MSC+UF2 feature adds ~8-12 KB and still fits.
16K/2K parts: watch endpoint buffers + rings against 2 KB.
