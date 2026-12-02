#!/usr/bin/env python3
"""du-bridge v0.19 validation suite.

Usage:
  validate.py CTL_PORT UART_PORT UPDI_PORT [--jumper] [--i2c-addr 0xNN]

  e.g. validate.py /dev/cu.usbmodemDU32PROTO13 \\
                   /dev/cu.usbmodemDU32PROTO11 \\
                   /dev/cu.usbmodemDU32PROTO15 --jumper

--jumper     : PD4<->PD5 jumper installed; loopback + pintest become required
--i2c-addr N : an I2C device at address N is on PA0/PA1 (with pullups);
               scan must find it

Stages (self-explanatory PASS/FAIL each):
  1  ping + version
  2  canary baseline
  3  line-coding matrix on UART port (incl. 8E2 - the SerialUPDI format)
  4  line-coding 8E2 on UPDI port + BAUD readback
  5  SEND_BREAK on UPDI port observed at the pin (PORTD.IN bit 6)
  6  LBME internal echo through the UPDI USART (no wires needed)
  7  open-drain mode switch readback (ODME bit)
  8  pintest + full loopback           (required with --jumper)
  9  I2C scan                          (required hit with --i2c-addr)
 10  vsense sanity
 11  boot counter stable across the whole run
"""
import sys, time, argparse, serial
from dubridge import frame, read_reply

F_UART = 96_000_000  # 64*F_CPU/16

class V:
    def __init__(self, ctl):
        self.s = serial.Serial(ctl, 115200, timeout=2)
        self.n = self.fails = 0
    def xact(self, c, p=b""):
        self.s.write(frame(c, p)); return read_reply(self.s)
    def check(self, name, ok, detail=""):
        self.n += 1
        if not ok: self.fails += 1
        print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f"  ({detail})" if detail else ""))
        return ok
    def regs(self):
        _, _, p = self.xact(0x04); return p
    def probe(self):
        _, _, p = self.xact(0x05); return p
    def stats(self):
        _, _, p = self.xact(0x03); return p

def ctrlc_expect(par, stop):
    c = 0x03
    c |= {"N": 0, "E": 0x20, "O": 0x30}[par]
    if stop == 2: c |= 0x08
    return c

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("ctl"); ap.add_argument("uart"); ap.add_argument("updi")
    ap.add_argument("--jumper", action="store_true")
    ap.add_argument("--i2c-addr", type=lambda x: int(x, 0), default=None)
    a = ap.parse_args()
    v = V(a.ctl)

    # 1
    _, st, p = v.xact(0x02)
    v.check("version", b"v0.19" in p, p.decode(errors="replace"))
    boots0 = None

    # 2
    p = v.probe()
    v.check("canaries", p[0:4] == b"\xa5\x5a\xc3\x3c", p[0:4].hex(" "))
    boots0 = v.stats()[0] | (v.stats()[1] << 8)

    # 3 line-coding matrix on UART port
    for rate, par, stop in [(115200, "N", 1), (9600, "N", 1),
                            (230400, "E", 2), (57600, "O", 1)]:
        s = serial.Serial(a.uart, rate, parity=par, stopbits=stop, timeout=0.2)
        time.sleep(0.15)
        r = v.regs(); pr = v.probe()
        got_baud = r[4] | (r[5] << 8)
        exp_baud = min(F_UART // rate, 0xFFFF)
        stored = pr[9] | (pr[10] << 8) | (pr[11] << 16) | (pr[12] << 24)
        ok = (abs(got_baud - exp_baud) <= 1 and r[3] == ctrlc_expect(par, stop)
              and stored == rate and pr[15] == 8)
        v.check(f"UART line coding {rate} 8{par}{stop}", ok,
                f"BAUD={got_baud} exp~{exp_baud} CTRLC=0x{r[3]:02X} stored={stored}")
        s.close(); time.sleep(0.1)

    # 4 UPDI port 8E2 (what pymcuprog uses)
    s = serial.Serial(a.updi, 115200, parity="E", stopbits=2, timeout=0.2)
    time.sleep(0.15)
    r = v.regs()
    got = r[15] | (r[16] << 8)
    v.check("UPDI line coding 115200 8E2",
            abs(got - F_UART // 115200) <= 1 and r[14] == ctrlc_expect("E", 2),
            f"U1.BAUD={got} U1.CTRLC=0x{r[14]:02X}")

    # 5a break via OS/pyserial path (informational: macOS ACM may not forward)
    s.break_condition = True; time.sleep(0.1)
    os_brk = v.regs()[9]           # PORTD.IN
    s.break_condition = False; time.sleep(0.1)
    os_post = v.regs()[9]
    os_ok = (os_brk & 0x40) == 0 and (os_post & 0x40)
    print(f"[{'PASS' if os_ok else 'warn'}] break via OS pyserial path  "
          f"(IN during=0x{os_brk:02X} after=0x{os_post:02X})"
          + ("" if os_ok else "  <- host ACM driver may not forward TIOCSBRK"))
    s.close(); time.sleep(0.2)     # close so DTR gate frees rings for tunnel

    # 5b break via firmware CTL command (must work regardless of OS)
    v.xact(0x44, bytes([0xFF, 0xFF]))
    time.sleep(0.05)
    fw_brk = v.regs()[9]
    v.xact(0x44, bytes([0x00, 0x00]))
    time.sleep(0.05)
    fw_post = v.regs()[9]
    v.check("break via CTL (firmware)", (fw_brk & 0x40) == 0 and (fw_post & 0x40),
            f"IN during=0x{fw_brk:02X} after=0x{fw_post:02X}")

    # 6 LBME internal echo (UPDI port must be closed)
    v.xact(0x41, bytes([2, 64]))                     # drain
    v.xact(0x40, bytes([2]) + b"lbme-echo-42")
    time.sleep(0.1)
    _, _, rx = v.xact(0x41, bytes([2, 64]))
    v.check("UPDI LBME internal echo", rx == b"lbme-echo-42", rx.decode(errors="replace"))

    # 7 open-drain switch on UART port
    v.xact(0x43, bytes([0, 0b101]))                  # ODME + RX pullup
    odme_on = v.regs()[2] & 0x08
    v.xact(0x43, bytes([0, 0b100]))                  # back to totem-pole
    odme_off = v.regs()[2] & 0x08
    v.check("software open-drain (ODME) toggles", odme_on and not odme_off,
            f"on=0x{odme_on:02X} off=0x{odme_off:02X}")

    # 8 pintest + loopback
    _, _, p = v.xact(0x50)
    pin_ok = (p[0], p[1]) == (0, 1)
    lb_ok = False
    if pin_ok or a.jumper:
        u = serial.Serial(a.uart, 115200, timeout=1)
        u.reset_input_buffer()
        u.write(b"validate-loopback-7\r\n"); u.flush()
        time.sleep(0.3)
        lb_ok = u.read(64) == b"validate-loopback-7\r\n"
        u.close()
    if a.jumper:
        v.check("pintest (jumper)", pin_ok, f"{p[0]},{p[1]}")
        v.check("full UART loopback", lb_ok)
    else:
        print(f"[skip] pintest/loopback (no --jumper; pintest read {p[0]},{p[1]})")

    # 9 i2c scan
    _, st, m = v.xact(0x11)
    found = [i for i in range(128) if m[i >> 3] & (1 << (i & 7))]
    if a.i2c_addr is not None:
        v.check(f"I2C scan finds 0x{a.i2c_addr:02X}", a.i2c_addr in found,
                "found: " + " ".join(f"0x{x:02X}" for x in found))
    else:
        print(f"[info] I2C scan: " +
              (" ".join(f"0x{x:02X}" for x in found) or "(no devices - bus may be unpulled)"))

    # 10 vsense
    _, _, p = v.xact(0x30)
    mv = p[0] | (p[1] << 8)
    v.check("vsense sane (0-3600mV)", mv <= 3600, f"{mv} mV")

    # 11 stability
    s = v.stats(); boots1 = s[0] | (s[1] << 8)
    v.check("no resets during run", boots1 == boots0, f"{boots0} -> {boots1}")

    print(f"\n{v.n - v.fails}/{v.n} passed" + ("" if not v.fails else f", {v.fails} FAILED"))
    sys.exit(1 if v.fails else 0)

if __name__ == "__main__":
    main()
