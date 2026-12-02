#!/usr/bin/env python3
"""Host client for the du-bridge I2C-CTL channel.

Port order (v0.7+): macOS suffix ...11 = UART, ...13 = I2C-CTL (this
tool talks here), ...15 = UPDI.  On Linux: if00 = UART, if02 = I2C-CTL,
if04 = UPDI under /dev/serial/by-id/.

Usage:
  dubridge.py PORT ping
  dubridge.py PORT info
  dubridge.py PORT scan
  dubridge.py PORT xfer ADDR [--write "aa bb"] [--read N]
  dubridge.py PORT speed KHZ
  dubridge.py PORT slave ADDR | slave off
  dubridge.py PORT slave-resp "aa bb cc"
  dubridge.py PORT vsense
  dubridge.py PORT led auto|on|off|pps
  dubridge.py PORT id | mode updi|uart2 | pps | tune <-64..63> | clockcheck [secs]
  PORT may be the base node (/dev/cu.usbmodemdb0464p) or any function port.
  dubridge.py PORT uartsend CDCPORT "text"     (CDCPORT: 0=UART 2=UPDI)
  dubridge.py PORT uartrecv CDCPORT [MAX]
  dubridge.py PORT uartstat CDCPORT
  dubridge.py PORT term CDCPORT                (interactive tunnel terminal)

"""
import sys, serial, argparse

def frame(cmd, payload=b""):
    body = bytes([cmd, len(payload)]) + payload
    ck = 0
    for b in body: ck ^= b
    return b"\xA5" + body + bytes([ck])

def read_reply(s, expect=None):
    # v0.26: resync on 0x5A, verify checksum, skip async events (0x21),
    # optionally require a specific cmd echo.  Tolerates the human-mode
    # banner text that precedes binary lock-in.
    while True:
        b = s.read(1)
        if not b: raise TimeoutError("no reply")
        if b != b"\x5A": continue
        hdr = s.read(3)
        if len(hdr) < 3: continue
        cmd, status, ln = hdr
        payload = s.read(ln)
        ck = s.read(1)
        if len(payload) < ln or not ck: continue
        calc = cmd ^ status ^ ln
        for x in payload: calc ^= x
        if calc != ck[0]: continue
        if cmd == 0x21 and expect not in (None, 0x21): continue
        if expect is not None and cmd != expect: continue
        return cmd, status, payload

def resolve_ports(p):
    """Accept the base node (/dev/cu.usbmodemdb0464p) or any of its three
    function ports; return (ctl, uart, updi).  Suffix digits are fixed by
    interface order: 1=UART 3=CTL 5=UPDI."""
    base = p[:-1] if p and p[-1] in "135" and not p[-2].isdigit() else p
    if p and p[-1] in "135" and p[-2].isdigit():
        base = p[:-1]           # name ended in a digit; trust the caller
    return base + "3", base + "1", base + "5"

def open_ctl(port, **kw):
    port = resolve_ports(port)[0]
    import time
    s = serial.Serial(port, 115200, timeout=2, **kw)
    time.sleep(0.2)
    s.reset_input_buffer()     # discard the human-mode banner
    return s

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port"); ap.add_argument("cmd"); ap.add_argument("args", nargs="*")
    ap.add_argument("--write", default=""); ap.add_argument("--read", type=int, default=0)
    a = ap.parse_args()
    s = open_ctl(a.port)

    def xact(c, p=b""):
        s.write(frame(c, p)); return read_reply(s, expect=c)

    if a.cmd == "ping":
        print(xact(0x01)[2].decode())
    elif a.cmd == "info":
        print(xact(0x02)[2].decode())
    elif a.cmd == "scan":
        _, st, m = xact(0x11)
        found = [i for i in range(128) if m[i >> 3] & (1 << (i & 7))]
        print("devices:", " ".join(f"0x{x:02X}" for x in found) or "(none)")
    elif a.cmd == "xfer":
        addr = int(a.args[0], 0)
        wr = bytes(int(x, 16) for x in a.write.split()) if a.write else b""
        _, st, rd = xact(0x10, bytes([addr, len(wr), a.read]) + wr)
        print(f"status={st}", rd.hex(" ") if rd else "")
    elif a.cmd == "speed":
        khz = int(a.args[0]); xact(0x12, bytes([khz & 0xFF, khz >> 8]))
        print("ok")
    elif a.cmd == "slave":
        v = 0 if a.args[0] == "off" else int(a.args[0], 0)
        xact(0x20, bytes([v])); print("ok")
    elif a.cmd == "slave-resp":
        xact(0x22, bytes(int(x, 16) for x in a.args[0].split())); print("ok")
    elif a.cmd == "vsense":
        _, _, p = xact(0x30)
        print(f"{p[0] | (p[1] << 8)} mV")
    elif a.cmd == "stats":
        _, _, p = xact(0x03)
        u16 = lambda o: p[o] | (p[o+1] << 8)
        print(f"boots={u16(0)} rstfr=0x{p[2]:02X}")
        print(f"cdc  rx UPDI/UART/CTL: {u16(3)}/{u16(5)}/{u16(7)}")
        print(f"cdc  tx UPDI/UART/CTL: {u16(9)}/{u16(11)}/{u16(13)}")
        print(f"usart rx UPDI/UART:    {u16(15)}/{u16(17)}")
        print(f"usart tx UPDI/UART:    {u16(19)}/{u16(21)}")
    elif a.cmd == "uarttest":
        # scripted loopback: ctl port stays open, uart port from args[0]
        import time
        u = serial.Serial(a.args[0], 115200, timeout=1)
        u.reset_input_buffer()
        u.write(b"du-bridge-loopback-123\r\n"); u.flush()
        time.sleep(0.3)
        rx = u.read(64)
        print("echo:", rx if rx else "(nothing)")
        u.close()
        _, _, p = xact(0x03)
        u16 = lambda o: p[o] | (p[o+1] << 8)
        print(f"after test: boots={u16(0)} cdc_rx_uart={u16(5)} cdc_tx_uart={u16(11)} "
              f"usart_tx_uart={u16(21)} usart_rx_uart={u16(17)}")
    elif a.cmd == "regdump":
        _, _, p = xact(0x04)
        names = ["USARTROUTEA","U0.CTRLA","U0.CTRLB","U0.CTRLC","U0.BAUDL","U0.BAUDH",
                 "U0.STATUS","PORTD.DIR","PORTD.OUT","PORTD.IN","PD5CTRL",
                 "U1.CTRLA","U1.CTRLB","TWIROUTEA","U1.CTRLC","U1.BAUDL","U1.BAUDH"]
        for nm, v in zip(names, p):
            print(f"{nm:12s} = 0x{v:02X}")
        # quick interpretation
        ok_mux = p[0] & 0x07 == 0x03
        rxen, txen = bool(p[2] & 0x80), bool(p[2] & 0x40)
        print(f"-> USART0 mux ALT3(PD4/PD5): {'OK' if ok_mux else 'WRONG'}"
              f" | RXEN={rxen} TXEN={txen}"
              f" | PD4 dir out={bool(p[7] & 0x10)} | PD5 reads={bool(p[9] & 0x20)}")
    elif a.cmd == "break":
        v = 0xFFFF if a.args[0] in ("on", "1") else 0
        xact(0x44, bytes([v & 0xFF, v >> 8]))
        print("break", "asserted (run regdump: PORTD.IN bit6 should be 0)" if v else "released")
    elif a.cmd == "ep0buf":
        _, _, p = xact(0x07)
        print("ep0_out_buf[0:16]:", p.hex(" "))
    elif a.cmd == "trace":
        _, _, p = xact(0x06)
        n = p[0]
        print(f"{n} EP0 events total, last {min(n,16)}:")
        entries = [(p[1+i*4], p[2+i*4], p[3+i*4], p[4+i*4]) for i in range(16)]
        entries.sort(key=lambda e: e[3])
        for tag, va, vb, seq in entries:
            if n < 16 and seq >= n: continue
            t = chr(tag)
            desc = {"S": f"SETUP bRequest=0x{va:02X} cnt={vb}",
                    "D": f"OUT-data cnt={va} buf0=0x{vb:02X}",
                    "Z": "status-IN done",
                    "E": f"buf[8..9]= {va:02X} {vb:02X}",
                    "T": f"OUT.STATUS=0x{va:02X} IN.STATUS=0x{vb:02X}",
                    "B": f"BREAK ms=0x{va:02X}{vb:02X}"}.get(t, f"{t} {va:02X} {vb:02X}")
            print(f"  #{seq:3d} {desc}")
    elif a.cmd == "probe":
        _, _, p = xact(0x05)
        can = p[0:4]
        ok = bytes(can) == b"\xA5\x5A\xC3\x3C"
        print(f"canaries GPR0-3: {can.hex(' ')}  -> {'INTACT' if ok else '*** CORRUPTED ***'}")
        print(f"VPORT DIR A/C/F/D: {p[4]:02X} {p[5]:02X} {p[6]:02X} {p[7]:02X}   VPORTD.OUT: {p[8]:02X}")
        rate = p[9] | (p[10] << 8) | (p[11] << 16) | (p[12] << 24)
        print(f"cdc_line[UART]: rate={rate} fmt={p[13]} par={p[14]} bits={p[15]}")
        print(f"EPPTR=0x{p[16] | (p[17] << 8):04X}  USB.ADDR={p[18]}")
    elif a.cmd == "pintest":
        _, _, p = xact(0x50)
        verdict = "PASS (jumper conducts)" if (p[0], p[1]) == (0, 1) else                   "FAIL - PD5 stuck high (no continuity)" if (p[0], p[1]) == (1, 1) else                   "FAIL - PD5 stuck low" if (p[0], p[1]) == (0, 0) else "FAIL - inverted?!"
        print(f"PD5 with PD4 low: {p[0]}, with PD4 high: {p[1]}  -> {verdict}")
    elif a.cmd == "uartsend":
        port = int(a.args[0]); data = a.args[1].encode() + b"\r\n"
        _, st, p = xact(0x40, bytes([port]) + data)
        print(f"accepted {p[0]}/{len(data)} bytes" if st == 0 else f"err {st}")
    elif a.cmd == "uartrecv":
        port = int(a.args[0]); mx = int(a.args[1]) if len(a.args) > 1 else 64
        _, st, p = xact(0x41, bytes([port, mx]))
        print(p.decode(errors="replace") if p else "(empty)")
    elif a.cmd == "uartstat":
        port = int(a.args[0])
        _, st, p = xact(0x42, bytes([port]))
        print(f"rx_avail={p[0]} tx_free={p[1]} dtr_mask=0x{p[2]:02X}")
    elif a.cmd == "term":
        # line-based interactive terminal over the CTL tunnel
        import time
        port = int(a.args[0])
        print(f"tunnel terminal to cdc port {port} - blank line polls, Ctrl-C exits")
        try:
            while True:
                line = input("> ")
                if line:
                    xact(0x40, bytes([port]) + line.encode() + b"\r\n")
                time.sleep(0.1)
                _, _, p = xact(0x41, bytes([port, 64]))
                while p:
                    sys.stdout.write(p.decode(errors="replace"))
                    _, _, p = xact(0x41, bytes([port, 64]))
                sys.stdout.flush()
        except (KeyboardInterrupt, EOFError):
            print()
    elif a.cmd == "id":
        _, _, p = xact(0x34)
        print(f"default id {p[:7].decode()}  sigrow {p[7:].decode()}")
    elif a.cmd == "mode":
        m = {"updi": 0, "uart2": 1}[a.args[0]]
        _, st, _ = xact(0x33, bytes([m]))
        print("ok (persisted)" if st == 0 else f"nvm err 0x{st:02X}")
    elif a.cmd == "pps":
        _, _, p = xact(0x32)
        u32 = lambda o: p[o] | (p[o+1] << 8) | (p[o+2] << 16) | (p[o+3] << 24)
        cnt = p[0] | (p[1] << 8); n = p[18] | (p[19] << 8)
        ppm = lambda v: (v - 24_000_000) / 24
        if n:
            last, mean, mn, mx = u32(2), u32(6), u32(10), u32(14)
            print(f"edges={cnt} n={n}  last {ppm(last):+.2f}  mean {ppm(mean):+.2f}  "
                  f"min {ppm(mn):+.2f}  max {ppm(mx):+.2f}  spread {(mx-mn)/24:.2f} ppm")
        else:
            print(f"edges={cnt} (no period yet - is led in pps mode?)")
    elif a.cmd == "clockcheck":
        # independent sanity check: device uptime vs wall clock over N seconds
        import time
        secs = int(a.args[0]) if a.args else 120
        _, _, p = xact(0x36); u0 = p[0] | (p[1]<<8) | (p[2]<<16) | (p[3]<<24); t0 = time.time()
        print(f"sampling for {secs}s ...")
        time.sleep(secs)
        _, _, p = xact(0x36); u1 = p[0] | (p[1]<<8) | (p[2]<<16) | (p[3]<<24); t1 = time.time()
        dev = (u1 - u0) / 1000.0; wall = t1 - t0
        print(f"device {dev:.3f}s  wall {wall:.3f}s  -> {(dev/wall - 1)*1e6:+.0f} ppm (host clock as reference)")
    elif a.cmd == "tune":
        v = int(a.args[0])
        v = max(-64, min(63, v))
        xact(0x35, bytes([v & 0x7F]))
        print(f"tune={v} (volatile) - re-read pps after a few edges")
    elif a.cmd == "led":
        m = {"auto": 0, "on": 1, "off": 2, "pps": 3}.get(a.args[0], None)
        if m is None: m = int(a.args[0])
        xact(0x31, bytes([m])); print("ok")
    else:
        sys.exit(__doc__)

if __name__ == "__main__":
    main()
