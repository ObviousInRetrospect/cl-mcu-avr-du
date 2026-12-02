# cl-mcu-avr-du

Bare-metal firmware and documentation for Microchip's **AVR DU** family
(AVR16/32/64DU14/20/28/32): a USB full-speed AVR with two USARTs and
TWI, in packages down to SOIC-14. The DU is good silicon with a thin
ecosystem — no mainline toolchain support, no pymcuprog device file for
the small parts, and a USB module whose quirks are absorbed silently by
Microchip's MCC stack and written down nowhere. This repo is the
missing ecosystem, as built while making one real device.

## Projects

- **[du-bridge/](du-bridge/)** — a 3×CDC composite USB bridge:
  SerialUPDI programmer, UART, and an I2C master/slave with a binary
  protocol and an interactive console. Validated 14/14 on an AVR64DU32
  Curiosity Nano and on a custom AVR32DU14 board, which programs its
  siblings over its own UPDI port. ~17 KB flash.

## Documentation (project-agnostic)

- **[docs/avr-du-usb-stack.md](docs/avr-du-usb-stack.md)** — building a
  USB device (especially composite CDC) on the DU without MCC: the quirk
  ledger, SerialUPDI-over-CDC, host behaviours, debugging method, errata
  that constrain designs. Start here for any DU USB work.
- **[docs/avr-du-hardware.md](docs/avr-du-hardware.md)** — pin mux
  reality, a validated 14-pin pin assignment, electrical rules, PPS/clock
  measurement, package trade-offs, sniffer feasibility, Curiosity Nano
  traps.
- **[docs/avr-du-cookbook.md](docs/avr-du-cookbook.md)** — boot recipe,
  NVM/CCP/clock facts, USART one-wire, TWI, debug patterns.
- **[docs/toolchain.md](docs/toolchain.md)** — building with stock
  avr-gcc today; programming; sizes.

## Tools

- **[tools/avr32du14.py](tools/avr32du14.py)** — pymcuprog device file
  for the AVR32DU14 (hardware-verified: erase/write/verify over
  SerialUPDI). Copy into `pymcuprog/deviceinfo/devices/`.

## Status and provenance

Firmware was written from the device header and behavioural observation
on silicon, with Microchip's MCC example and askn37/UPDI4AVR-USB read as
references (not copied). The vendored `ioavr*.h` headers are Microchip's
under their own licence terms; `tools/avr32du14.py` is derived from
pymcuprog's MIT-licensed `avr64du32.py`. Everything else: see LICENSE.

USB VID/PID: builds use the pid.codes **test** PID 1209:0001, which must
not ship. A real PID is on the backlog.
