# du-bridge

A composite USB bridge for the AVR DU: three CDC-ACM ports —
**SerialUPDI programmer**, **UART**, and an **I2C-CTL** port carrying
both an interactive console and a binary control protocol (I2C master/
slave, diagnostics, configuration). Zero host drivers on macOS and Linux.

| Port (macOS `cu.usbmodem<serial>N`) | Function |
|---|---|
| `…1` | UART (USART0, PD4/PD5) |
| `…3` | I2C-CTL: console (type `?`) or binary protocol (`0xA5`-framed) |
| `…5` | UPDI one-wire (USART1, PD6) — or UART2 two-wire (PD6/PD7) via `mode uart2` |

Validated 14/14 (`host/diagnose.py`) on the AVR64DU32 Curiosity Nano and
on the custom AVR32DU14 board described in `docs/avr-du-hardware.md`;
boards program each other over their UPDI ports with pymcuprog.

## Build and flash

```
make                    # du-bridge-du32.hex (CNano) and du-bridge-du14.hex
make flash-du32         # pymcuprog via the CNano's nEDBG
pymcuprog write -t uart -u /dev/cu.usbmodemXXXX5 -d avr32du14 \
    --erase --verify -f du-bridge-du14.hex      # DU14 via any SerialUPDI
```

Builds with stock `gcc-avr` (see `docs/toolchain.md`). Prebuilt hexes
for each release are in `releases/`. pymcuprog needs
`tools/avr32du14.py` for the 14-pin part.

## First contact

```
miniterm.py /dev/cu.usbmodemdb0464p3      # banner, then '?'
python3 host/diagnose.py /dev/cu.usbmodemdb0464p --jumper   # self-test
python3 host/dubridge.py /dev/cu.usbmodemdb0464p scan        # I2C bus
```

`diagnose.py` takes the base node or any of the three ports and derives
the rest. `--jumper` means TX↔RX is looped at the serial header;
`--i2c-addr 0x50` makes an attached device a required scan hit.

## Console commands

`help`/`?`, `info`, `scan`, `xfer <ad> [w <hex..>] [r <n>]`,
`led auto|on|off|pps`, `stats`, `name <s>`, `id`, `mode updi|uart2`,
`pps`, `pps clear`, `tune <n>`, `autotune on|off`, `save`,
`topo [pc3|rst|twi|synth ..]`. Persisted settings (USERROW, survives
chip erase): name, port-5 mode, oscillator tune, LED mode, autotune,
hardware topology.

## Binary protocol (port 3)

Frame `A5 cmd len payload ck` (ck = XOR of cmd, len, payload); reply
`5A cmd status len payload ck`. The first byte after open routes the
port: `0xA5` → binary (silent), anything printable → console. Commands
are listed in `HANDOFF.md` §7; `host/dubridge.py` implements all of them.

## Documents

- `HANDOFF.md` — development handoff: toolchain, every quirk with its
  bench signature, debug infrastructure, CNano traps, review verdicts.
- `BACKLOG.md` — planned work, parked features, validation debt.
- `I2C-SLAVE-DESIGN.md` — register-file design draft for the I2C-device
  personality.
- `CHANGELOG.md` — per-version history from v0.1 through v0.39.

## Layout

`usb.c` polled USB stack · `usb_descriptors.c` 3×CDC composite ·
`uart.c` USART bridges, one-wire UPDI, synthesised break · `i2c.c` TWI
master/slave + the CTL protocol and console · `cfg.c` USERROW identity
and topology · `main.c` clock, tick, LED, PPS capture ·
`crt0.S`/`include/avr/io.h` toolchain shims · `host/` Python tools.
