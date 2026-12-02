# Provenance

This firmware was produced in a series of interactive sessions with an
AI model (Claude), directed and bench-tested by the repository owner. It
was written from the Microchip device header, the datasheet, and direct
observation of the hardware's behaviour. Two external code bases were
read as references during debugging and are credited here; neither was
copied:

- Microchip MCC USB CDC example for the AVR64DU32 Curiosity Nano
  (`microchip-pic-avr-examples/avr64du32-cnano-usb-cdc-virtual-serial-port-mplab-mcc`)
  — consulted for init sequences, endpoint-table layout and EP0 choreography.
- askn37/UPDI4AVR-USB and the accompanying Qiita article — consulted
  for the BUSNAK rule and endpoint-halt handling.

Third-party files with their own licences, retained verbatim:

- `du-bridge/ioavr32du14.h`, `du-bridge/ioavr64du32.h` — Microchip
  Technology device headers (licence text in each file). Vendored so the
  project builds with stock avr-gcc; delete them and build with a
  DU-aware toolchain if preferred.
- `tools/avr32du14.py` — derived from pymcuprog's `avr64du32.py`
  (Microchip, MIT licence), with memory map and device ID corrected for
  the AVR32DU14 from its header.

A grep of the tree for MCC identifiers (`USB_PeripheralInitialize`,
`endpointTable`, `USB_Endpoint...`) finds none outside comments.
