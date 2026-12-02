# AVR DU USB device stack — bare-metal guide

How to build a USB device, especially a composite CDC device, directly on
the AVR DU USB module without MCC. Everything here was learned on silicon
(AVR64DU32 Curiosity Nano, then AVR32DU14 on a custom board) while
building `du-bridge` (a 3×CDC UPDI/UART/I2C bridge in this repo). Items
marked **bench** were observed, not read.

Reference implementation: `du-bridge/usb.c` (~600 lines, polled, no
interrupts). Read it alongside this document.

## 1. What the module is

A modernised XMEGA-AU USB device controller. Full-speed only, 16 endpoint
addresses × IN/OUT, endpoint configuration table in SRAM, per-endpoint
STATUS set/clear registers in the module. Microchip's MCC stack handles
every quirk below implicitly, which is why none of them is written down
anywhere findable — a from-scratch stack hits all of them.

**The single most useful debugging resource is Microchip's MCC example for
your board**, read as executable documentation:
`microchip-pic-avr-examples/avr64du32-cnano-usb-cdc-virtual-serial-port-mplab-mcc`
(`mcc_generated_files/usb/usb_peripheral/`). Fetch it as a zip from
codeload.github.com. It located four of the six quirks here.

A second independent stack exists: askn37/UPDI4AVR-USB (and his Qiita
article on the DU USB stack). Useful for cross-checking; see §4 for the
one place his description is layout-specific.

## 2. Boot prerequisites

```c
ccp_write(&CLKCTRL.OSCHFCTRLA, CLKCTRL_FRQSEL_24M_gc | CLKCTRL_AUTOTUNE_OFF_gc);
ccp_write(&CLKCTRL.MCLKCTRLB, 0);
while (!(CLKCTRL.MCLKSTATUS & CLKCTRL_OSCHFS_bm)) {}
```

- USB needs CLK_PER ≥ 12 MHz. 24 MHz internal, factory trim, works
  (bench: +2365 ppm on one part — inside DU spec, at the edge of USB FS
  ±2500 ppm; see the clock notes in `avr-du-cookbook.md`).
- **Never wait on `OSCHFSTATUS` bit 0 (ATSYNC) at boot.** It is the
  SOF-autotune sync flag and cannot assert before ATTACH → deadlock with
  zero host-side evidence (bench, v0.1).
- `AUTOTUNE_SOF` may be enabled *after* enumeration if wanted. Autotune
  does not write `OSCHFTUNE`; its mechanism is internal.
- **CCP-protected registers: precompute the value, then unlock + store
  back-to-back.** A read-modify-write after `CPU_CCP = CCP_IOREG_gc`
  overruns the 4-instruction window and the store is silently dropped
  (bench).

### VUSB power

VUSB is a separate pad-domain supply (MVIO lineage). The internal
USBVREG only **steps down from ~5 V**. At VDD = 3.3 V it cannot power
the pads: tie VUSB to the 3.3 V rail (100 nF + ~1 µF at the pin),
USBVREG disabled. Symptom of getting this wrong: ATTACH set, no D+
pull-up, host sees nothing at all (bench, v0.2–0.3). On the Curiosity
Nano this is the VBUS pin-header jumper.

## 3. Module initialisation

```c
SYSCFG.VUSBCTRL = SYSCFG_USBVREG_DISABLE_gc;   /* 3.3 V system */
USB0.EPPTR = (uint16_t)usb_tbl.EP;
USB0.CTRLA = USB_ENABLE_bm | USB_STFRNUM_bm | (MAXEP << USB_MAXEP_gp);
/* configure EP0, clear INTFLAGSA/B, short settle */
USB0.CTRLB = USB_ATTACH_bm;
```

### Q2 — the endpoint table has a hardware-defined frame

```
[FIFO: 2 bytes per EP address][EP pairs: 16 bytes each, OUT then IN][FRAMENUM: 2 bytes]
                                ^ EPPTR points here
```

With `STFRNUM` set and no FRAMENUM slot allocated, hardware writes the
frame number 2 bytes past your array **every millisecond** (bench).
Declare the whole struct. `aligned(2)` suffices.

## 4. The quirk ledger

### Q1 — STATUS writes are dropped while RMWBUSY

`USB0.STATUS[n].{OUT,IN}{SET,CLR}` go through a read-modify-write
engine. Writes issued while `USB0.INTFLAGSB & USB_RMWBUSY_bm` are
**silently ignored**. Wrap every access:

```c
static inline void st_outclr(uint8_t ep, uint8_t v)
{ while (USB0.INTFLAGSB & USB_RMWBUSY_bm) {} USB0.STATUS[ep].OUTCLR = v; }
```

Symptom: intermittent wedges, e.g. a status stage never armed → host
`setAddress` timeouts in a loop (bench, v0.4).

### Q3 — OUT.MCNT is the receive bound

Write it (endpoint size) on every OUT arm, as MCC's transaction start
does. (Bulk OUT worked on the bench even with MCNT = 0; set it anyway.
Without MULTIPKT the explicit bound is what shipping code uses.)

### Q4 — control OUT data stages land at the IN descriptor's DATAPTR

The SETUP packet lands at `OUT.DATAPTR`; status and CNT arrive via the
OUT entry; **the data-stage payload is stored at `IN.DATAPTR`** (bench:
split buffers, OUT buffer untouched, payload found in the IN buffer).
MCC is immune because it points both EP0 DATAPTRs at one shared buffer.
Do the same, and copy the SETUP out before the data stage can overwrite
it — under GNAK:

```c
if (OUT.STATUS & USB_EPSETUP_bm) {
    USB0.CTRLB |= USB_GNAK_bm;      /* host retries NAK'd until we're armed */
    st_outclr(0, USB_EPSETUP_bm | USB_TRNCOMPL_bm);
    st_inclr(0, USB_EPSETUP_bm);    /* MCC acks both directions */
    handle_setup();                 /* copies the 8 bytes first */
    USB0.CTRLB &= ~USB_GNAK_bm;
}
```

Note on askn37's description ("data lands at OUT.DATAPTR + 8"): in his
layout `IN.DATAPTR == OUT.DATAPTR + 8`, so his observation cannot
distinguish the two; ours can. `OUT.CNT` reads 7 for a 7-byte stage in
our layout (does not include the SETUP's 8 bytes).

### Q5 — EP0 data toggles are hardware-managed

Never force the OUT or IN toggle before a control data or status stage.
(USART-related Q5 in older du-bridge docs is now Q7 below.)

### Q6 — non-STATUS endpoint registers need BUSNAK

`CNT`, `DATAPTR`, `MCNT` and the buffer may only be touched while
`BUSNAK` is set; `CNT` is only reliable once `BUSNAK` is confirmed.
`TRNCOMPL` alone is not a licence to write. Gate `in_idle()` on BUSNAK
and read `OUT.CNT` only after confirming it. (Source: askn37's notes;
adopted in du-bridge v0.39.)

### Q7 — USART pin overrides beat PORT drive

Not USB, but it bites USB-serial bridges: with `LBME` set, a USART holds
its TX pad even after clearing `RXEN` and `TXEN` — DIR=out + OUT=low and
the pin still reads high (bench). To drive a USART pin as GPIO (UPDI
break), portmux the USART to its not-connected mapping for the duration,
then restore.

### Declined / not applicable

- **AZLP on EP0 IN**: without MULTIPKT the hardware would append a ZLP
  after *every* full 64-byte chunk of a chunked descriptor send and break
  enumeration. Terminate exact-64-multiple control INs in software.
- **MULTIPKT on bulk OUT**: never. Overflow past MCNT is ACKed then
  discarded (unrecoverable), and the errata adds an odd-DATAPTR CNT bug.
- **DATAPTR does not march** between transactions (bench, P-trace
  static). Re-writing it per arm is harmless hygiene, not a fix.

## 5. Composite CDC specifics

A 3×CDC-ACM composite needs: device class `EF/02/01` (IAD), one IAD +
comm interface (header, call-mgmt, ACM, union, interrupt IN) + data
interface (bulk OUT, bulk IN) per function = 66 descriptor bytes each.
Endpoint budget for N functions: EP0 + N bulk pairs + N interrupt INs.
Three functions use 7 of 16 addresses; a 4th is cheap.

- **Distinct `iInterface` strings per function.** macOS and Linux both
  surface them (`ioreg`, udev `ATTRS{interface}`), which is how a user
  tells "UART" from "UPDI" from "CTL".
- **Interrupt IN notification endpoints can stay permanently NAK'd**;
  macOS and Linux ACM tolerate it indefinitely. Real SerialState
  reporting is an enhancement.
- **Chunk descriptor sends at 64 bytes** from a 64-byte EP0 buffer; a
  207-byte config descriptor arrives fine in four packets. The exact-64
  edge case needs a software ZLP (see above).
- `SET_LINE_CODING` must be honoured fully: parity, stop bits, and
  runtime baud changes. UPDI is 8E2; pymcuprog changes baud mid-session.
- `CLEAR_FEATURE(ENDPOINT_HALT)` must reset `STALLED | TOGGLE` on the
  endpoint, or a stalled pipe is dead until replug.
- `GET_STATUS` must distinguish recipients (device/interface/endpoint).

### Host behaviours worth knowing

- **macOS iSerial → device node**: `cu.usbmodem` + iSerial + a digit
  (CDC comm-interface index + 1). Any non-alphanumeric iSerial char is
  rewritten to `_`. The digit is not controllable. End serials in a
  letter so the digit reads cleanly (`db0464p` → `db0464p1/3/5`).
- **macOS accessory prompt** fires on first attach of a new device hash;
  approval is cached afterwards.
- **macOS ACM did not forward pyserial `break_condition`** on the bench.
  pymcuprog doesn't need it (see §6).
- **pyserial flushes input on open**, a few ms after asserting DTR. A
  banner sent at the DTR edge is discarded. Delay ~150 ms.
- A device that floods zero-length packets looks to pyserial like it
  vanished (`--- exit ---` in miniterm). Check drain arithmetic widths.

## 6. SerialUPDI through a CDC port

What pymcuprog / avrdude actually do: they **do not use CDC SEND_BREAK**.
The "double break" is the port reopened at 300 baud 8E1 and two `0x00`
bytes written (~30 ms low each; the target needs ≥ 24.6 ms), with
pymcuprog sleeping 100 ms between them. Then normal 8E2 at the session
baud.

Consequence for a 24 MHz device: the USART BAUD register floors at
~1465 baud, so a real `0x00` is only 6.8 ms — fine for a fresh target,
too short for the wedged-target recovery the double break exists for.
Synthesise it: when the host sets < 1500 baud on the UPDI port, treat
each `0x00` as a firmware-timed 30 ms low pulse (portmux-disconnected,
Q7), ≥ 25 ms idle between pulses, and echo `0x00` so the host's echo read
completes. du-bridge `uart.c` implements this.

One-wire UPDI on a USART: `LBME` + `ODME`; the receiver hears its own
TX (hosts expect the echo). Series ~470 Ω on the line; pull-ups to 3V3.

## 7. Debugging method that worked

Four wrong theories were killed by instrumentation before the right one
surfaced. Build these before you need them:

- **EP0 event trace ring** (tag + 2 bytes + seq) written at every
  decision point: SETUP seen, data-stage complete (CNT, first byte),
  status done, raw STATUS bytes, DATAPTR. Dump it over any channel.
- **Snapshot commands**: live register dump, EP0 buffer dump, canaries
  in GPR0–3 (low-memory corruption), layered byte counters (USB side vs
  USART ISR side), `.noinit` boot counter (stability within one run).
- Host-side: `log stream --predicate 'sender == "IOUSBHostFamily"'` on
  macOS shows exactly how far enumeration got. "setAddress timeout" vs
  "descriptor fragment invalid" vs "enumerated" partition the bug space.
- Doctrine: don't fix on theory; instrument until the silicon narrates.

## 8. Errata that constrain designs (DS80001125D rev D, silicon A0)

- **Read-While-Write is non-functional.** Flash page writes require Idle
  sleep with no other interrupts until `FLREADY`. USB cannot be serviced
  during a write: a USB bootloader must buffer a page, go silent, write,
  resume.
- MULTIPKT on an OUT endpoint with an odd DATAPTR mis-counts CNT.
- A second UPDI low pulse < 20 ms after the first (> 4 ms long) can leave
  UPDI disabled. pymcuprog's 100 ms gap already satisfies this.

## 9. USERROW / NVM (for persisted config)

USERROW is **flash-domain**: `EEERWR` returns NVMCTRL INVALIDCMD (0x10).
Erase with `FLPER` + a dummy word store, write with `FLWR` + word stores,
poll `FLBUSY`, clear `STATUS` first. Survives chip erase. du-bridge
`cfg.c` has the sequence.
