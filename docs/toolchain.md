# Building for the AVR DU without waiting on toolchain support

Mainline `gcc-avr` (7.3 in Debian/Ubuntu) predates the DU family. Two
paths; `du-bridge/Makefile` uses path A so nothing blocks.

## Path A: avrxmega2 + vendored header + crt0 (no DFP needed)

1. Vendor the device io header. Microchip's `ioavrNNduNN.h` is mirrored
   in SpenceKonde/DxCore under `megaavr/extras/ioheaders/`. Keep its
   licence text intact (it is Microchip's; see LICENSE notes).
2. Shadow `<avr/io.h>` with `include/avr/io.h`: define `_AVR_IO_H_`,
   include `<avr/sfr_defs.h>`, then the vendored header (it refuses
   direct inclusion otherwise), then `<avr/common.h>`.
3. `crt0.S`: N-vector jump table (`_VECTORS_SIZE`/4 entries, 34 on the
   DU), SP := RAMEND, `__do_copy_data` + `__do_clear_bss` from libgcc,
   `call main`. Link with `-nostartfiles -Wl,-Tdata=0x80XXXX` where XXXX
   = `INTERNAL_SRAM_START` (0x6000 on 64K parts, 0x7000 on 32K).
4. Compile with `-mmcu=avrxmega2`.

Grep the vendored header for every register and bit name before using
it; DU names differ from sibling families in small ways.

## Path B: DU-aware toolchain

MPLAB X / xc8-avr, or avr-gcc + the AVR-Du DFP: delete the shims and
build `-mmcu=avr32du14` (etc.).

## Programming

- **SerialUPDI** works with pymcuprog over any one-wire adapter — and a
  du-bridge *is* one (`-u <its port 5>`). pymcuprog 3.19 lacks a DU14
  device file; `tools/avr32du14.py` is a hardware-verified one (drop it
  in `pymcuprog/deviceinfo/devices/`). DU20 and 16K variants are the
  same edit with their sizes/IDs.
- Curiosity Nano: `pymcuprog write -t nedbg -d avr64du32 --erase
  --verify -f fw.hex`, or drag-and-drop the hex onto the CURIOSITY
  volume (flaky; see hardware notes).
- Fuses that matter: `RSTPINCFG` (reset pin as GPIO for a PPS input) is
  programmer-only; firmware can read `FUSE.SYSCFG0` but not change it.

## Sizes

du-bridge v0.39: ~17 KB flash, ~2.4 KB static RAM. A 3×CDC composite
with a console and diagnostics fits the 32K/4K parts; the backlog
(sniffers, 4th CDC, MSC/UF2) wants the 64K/8K tier.
