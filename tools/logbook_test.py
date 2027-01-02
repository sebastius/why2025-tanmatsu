#!/usr/bin/env python3
"""Drive a test build of Logbook (LOGBOOK_TEST=1 ./build.sh) over its serial console, and see its screen.

  logbook_test.py --port /dev/... [--log file] COMMAND...
     key:NAME[:ctrl][:shift]   NAME as in plat.h, lower case (cross, enter, down ...)      type:TEXT   ctrl:LETTER
     shot:FILE.png   wait:SECONDS   mem   quit (back to the launcher)
"""
import argparse, base64, re, sys, time, zlib
import serial

KEYS = "none char esc enter tab backspace delete left right up down home end pgup pgdn cross triangle square circle cloud diamond".split()


class Badge:
    def __init__(self, port, log=None):
        self.s = serial.Serial()
        self.s.port, self.s.baudrate, self.s.timeout = port, 115200, 0.1
        # DTR and RTS stay as opened: changing them one after the other resets the badge
        self.s.open()
        self.log = open(log, "ab") if log else None
        self.buf = b""
        self.send("")  # ends whatever half line is there
        self.wait(0.5)

    def read(self):
        d = self.s.read(65536)
        if d and self.log: self.log.write(d); self.log.flush()
        self.buf += d
        *lines, self.buf = self.buf.split(b"\n")
        return [l.strip() for l in lines]

    def send(self, line):
        self.s.write(line.encode() + b"\n"); self.s.flush(); time.sleep(0.03)

    def wait(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            for l in self.read():
                if not l.startswith((b"@D", b"@@S")): print(l.decode(errors="replace"))

    def shot(self, file):
        for _ in range(3):
            self.send("@@S")
            size = crc = None; data = b""; end = time.time() + 40
            while time.time() < end:
                for l in self.read():
                    if l.startswith(b"@@S-ERR"): sys.exit("no screenshot: " + l.decode())
                    if m := re.match(rb"@@S (\d+) ([0-9a-f]+)", l): size, crc, data = int(m[1]), int(m[2], 16), b""
                    elif l.startswith(b"@D"): data += l[2:]
                    elif l.startswith(b"@@S-END"): end = 0
                    elif l: print(l.decode(errors="replace"))
            try: png = base64.b64decode(data)
            except ValueError: continue
            if size and len(png) == size and zlib.crc32(png) == crc:
                open(file, "wb").write(png); print("shot", file); return
        sys.exit("screenshot damaged three times")

    def run(self, c):
        name, _, arg = c.partition(":")
        if name == "key":
            k, *mods = arg.split(":"); self.send(f"@@K {KEYS.index(k)} {('shift' in mods) + 2 * ('ctrl' in mods)}")
        elif name == "type":
            for i in range(0, len(arg), 40): self.send("@@T0 " + arg[i:i + 40]); self.wait(0.3)
        elif name == "ctrl": self.send("@@T2 " + arg)
        elif name == "wait": self.wait(float(arg))
        elif name == "shot": self.wait(0.6); self.shot(arg)
        elif name == "mem": self.send("@@M"); self.wait(0.3)
        elif name == "quit": self.send("@@Q")
        else: sys.exit("? " + c)


if __name__ == "__main__":
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--port", required=True); p.add_argument("--log"); p.add_argument("commands", nargs="+")
    a = p.parse_args(); b = Badge(a.port, a.log)
    for c in a.commands: b.run(c)
