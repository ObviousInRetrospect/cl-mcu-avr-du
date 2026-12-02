#!/usr/bin/env python3
"""du-bridge consolidated diagnostic - one command, one paste-able report.

Usage:
  diagnose.py /dev/cu.usbmodemdb0464p [--jumper] [--i2c-addr 0xNN]
  (base node or any of its function ports; the other two are derived)

Runs the validation suite AND captures the forensic state (ep0 buffer,
event trace, registers) at each decision point, so the whole story lands
in one output block.  Firmware v0.19 required.
"""
import sys, time, argparse, serial
from dubridge import frame, read_reply, open_ctl, resolve_ports

F_UART = 96_000_000

class D:
    def __init__(self, ctl):
        self.s = open_ctl(ctl)
        self.n = self.fails = 0
    def xact(self, c, p=b""):
        self.s.write(frame(c, p)); return read_reply(self.s, expect=c)
    def check(self, name, ok, detail=""):
        self.n += 1
        if not ok: self.fails += 1
        print(f"[{'PASS' if ok else 'FAIL'}] {name}" + (f"  ({detail})" if detail else ""))
        return ok
    def regs(self): return self.xact(0x04)[2]
    def probe(self): return self.xact(0x05)[2]
    def boots(self):
        p = self.xact(0x03)[2]; return p[0] | (p[1] << 8)
    def dump_trace(self, label):
        try:
            self._dump_trace(label)
        except Exception as e:
            print(f"  trace[{label}]: <dump failed: {e}>")
    def _dump_trace(self, label):
        _, _, p0 = self.xact(0x06, bytes([0]))
        _, _, p1 = self.xact(0x06, bytes([1]))
        n = p0[0]
        raw = p0[1:] + p1[1:]
        ent = sorted(((raw[i*4], raw[i*4+1], raw[i*4+2], raw[i*4+3]) for i in range(64)),
                     key=lambda e: e[3])
        out = []
        for tag, va, vb, seq in ent:
            if n < 64 and seq >= n: continue
            t = chr(tag)
            out.append({"S": f"S:req{va:02X}c{vb}", "D": f"D:c{va}b0={vb:02X}",
                        "E": f"E:{va:02X}{vb:02X}", "T": f"T:{va:02X}/{vb:02X}",
                        "P": f"P:{vb:02X}{va:02X}",
                        "Z": "Z", "B": f"B:{va:02X}{vb:02X}"}.get(t, f"{t}?"))
        print(f"  trace[{label}] n={n}: " + " ".join(out))
    def dump_ep0(self, label):
        try:
            self._dump_ep0(label)
        except Exception as e:
            print(f"  ep0buf[{label}]: <dump failed: {e}>")
    def _dump_ep0(self, label):
        _, _, p = self.xact(0x07)
        print(f"  ep0buf[{label}]: {p.hex(' ')}")

def ctrlc_expect(par, stop):
    c = 0x03
    c |= {"N": 0, "E": 0x20, "O": 0x30}[par]
    if stop == 2: c |= 0x08
    return c

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("port", help="base node (/dev/cu.usbmodemdb0464p) or any of its ports")
    ap.add_argument("uart", nargs="?"); ap.add_argument("updi", nargs="?")
    ap.add_argument("--jumper", action="store_true")
    ap.add_argument("--i2c-addr", type=lambda x: int(x, 0), default=None)
    a = ap.parse_args()
    a.ctl, uart_r, updi_r = resolve_ports(a.port)
    a.uart = a.uart or uart_r
    a.updi = a.updi or updi_r
    print(f"ports: ctl={a.ctl} uart={a.uart} updi={a.updi}")
    d = D(a.ctl)

    _, _, p = d.xact(0x02)
    ver = p.decode(errors="replace")
    d.check("version (any du-bridge v0.x)", p.startswith(b"du-bridge v0."), ver)
    pr = d.probe()
    d.check("canaries", pr[0:4] == b"\xa5\x5a\xc3\x3c", pr[0:4].hex(" "))
    boots0 = d.boots()
    print(f"  start: boots={boots0}")

    # --- line coding matrix with forensics on the first open -------------
    first = True
    for rate, par, stop in [(115200, "N", 1), (9600, "N", 1),
                            (230400, "E", 2), (57600, "O", 1)]:
        s = serial.Serial(a.uart, rate, parity=par, stopbits=stop, timeout=0.2)
        time.sleep(0.15)
        r = d.regs(); pr = d.probe()
        got = r[4] | (r[5] << 8)
        exp = min(F_UART // rate, 0xFFFF)
        stored = pr[9] | (pr[10] << 8) | (pr[11] << 16) | (pr[12] << 24)
        ok = (abs(got - exp) <= 1 and r[3] == ctrlc_expect(par, stop)
              and stored == rate and pr[15] == 8)
        d.check(f"UART line coding {rate} 8{par}{stop}", ok,
                f"BAUD={got} exp~{exp} CTRLC=0x{r[3]:02X} stored={stored}")
        if first:
            d.dump_ep0("after first open")
            d.dump_trace("after first open")
            first = False
        s.close(); time.sleep(0.1)

    s = serial.Serial(a.updi, 115200, parity="E", stopbits=2, timeout=0.2)
    time.sleep(0.15)
    r = d.regs()
    got = r[15] | (r[16] << 8)
    d.check("UPDI line coding 115200 8E2",
            abs(got - F_UART // 115200) <= 1 and r[14] == ctrlc_expect("E", 2),
            f"U1.BAUD={got} U1.CTRLC=0x{r[14]:02X}")

    # --- break, both paths, with trace forensics -------------------------
    s.break_condition = True; time.sleep(0.1)
    os_in = d.regs()[9]
    s.break_condition = False; time.sleep(0.1)
    os_ok = (os_in & 0x40) == 0 and (d.regs()[9] & 0x40)
    print(f"[{'PASS' if os_ok else 'warn'}] break via OS pyserial  (IN=0x{os_in:02X})"
          + ("" if os_ok else "  <- ACM driver may not forward TIOCSBRK"))
    s.close(); time.sleep(0.2)

    d.xact(0x44, bytes([0xFF, 0xFF])); time.sleep(0.05)
    r = d.regs()
    fw_in, dir_during, out_during, ctrlb_during = r[9], r[7], r[8], r[12]
    print(f"  during fw break: PORTD.DIR=0x{dir_during:02X} OUT=0x{out_during:02X} "
          f"IN=0x{fw_in:02X} U1.CTRLB=0x{ctrlb_during:02X}"
          f"  (want DIR bit6=1, OUT bit6=0, IN bit6=0)")
    d.xact(0x44, bytes([0x00, 0x00])); time.sleep(0.05)
    fw_ok = (fw_in & 0x40) == 0 and (d.regs()[9] & 0x40)
    d.check("break via CTL (firmware)", fw_ok,
            f"IN during=0x{fw_in:02X} U1.CTRLB during=0x{ctrlb_during:02X}")
    d.dump_trace("after breaks (want B:ffff and B:0000)")

    # --- LBME / ODME / pins / loopback -----------------------------------
    d.xact(0x41, bytes([2, 64]))
    d.xact(0x40, bytes([2]) + b"lbme-echo-42"); time.sleep(0.1)
    _, _, rx = d.xact(0x41, bytes([2, 64]))
    d.check("UPDI LBME internal echo", rx == b"lbme-echo-42", rx.decode(errors="replace"))

    d.xact(0x43, bytes([0, 0b101]))
    on = d.regs()[2] & 0x08
    d.xact(0x43, bytes([0, 0b100]))
    off = d.regs()[2] & 0x08
    d.check("software open-drain toggles", on and not off)

    _, _, p = d.xact(0x50)
    pin_ok = (p[0], p[1]) == (0, 1)
    lb_ok = False
    if pin_ok or a.jumper:
        u = serial.Serial(a.uart, 115200, timeout=1)
        u.reset_input_buffer(); u.write(b"diag-loopback-9\r\n"); u.flush()
        time.sleep(0.3); lb_ok = u.read(64) == b"diag-loopback-9\r\n"; u.close()
    if a.jumper:
        d.check("pintest (jumper)", pin_ok, f"{p[0]},{p[1]}")
        d.check("full UART loopback", lb_ok)
    else:
        print(f"[skip] pintest/loopback (no --jumper; pintest {p[0]},{p[1]})")

    # --- i2c (summarized) + vsense + stability ---------------------------
    r = d.regs()
    if len(r) >= 19:
        sda, scl = r[17] & 1, (r[17] >> 1) & 1
        print(f"  I2C idle levels: SDA={sda} SCL={scl}"
              + ("  (pulled up - bus powered)" if sda and scl else
                 "  <- NOT pulled up: check qwiic 3V3 power, pullups, pin order"))
    _, _, m = d.xact(0x11)
    found = [i for i in range(128) if m[i >> 3] & (1 << (i & 7))]
    if a.i2c_addr is not None:
        d.check(f"I2C finds 0x{a.i2c_addr:02X}", a.i2c_addr in found,
                f"{len(found)} addresses ACKed")
    elif len(found) > 32:
        print(f"[info] I2C scan: {len(found)} addresses ACKed - floating bus "
              f"(no pullups), result meaningless")
    else:
        print("[info] I2C scan: " + (" ".join(f"0x{x:02X}" for x in found) or "(none)"))

    _, _, p = d.xact(0x30)
    mv = p[0] | (p[1] << 8)
    d.check("vsense sane", mv <= 3600, f"{mv} mV")
    d.check("no resets during run", d.boots() == boots0, f"{boots0} -> {d.boots()}")
    prf = d.probe()
    print(f"  end: cdc_line[UART] rate="
          f"{prf[9] | (prf[10]<<8) | (prf[11]<<16) | (prf[12]<<24)} bits={prf[15]}")

    print(f"\n{d.n - d.fails}/{d.n} passed" + ("" if not d.fails else f", {d.fails} FAILED"))
    sys.exit(1 if d.fails else 0)

if __name__ == "__main__":
    main()
