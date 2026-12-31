#!/usr/bin/env python3
"""Drive an app built with components/devlink over its USB serial console.

  devlink.py [--port P] shot out.png [--rot DEG]     screenshot (rotated like the launcher's: 90 on Tanmatsu)
  devlink.py [--port P] key return down down ...      navigation keys (names as in bsp/input.h, lower case)
  devlink.py [--port P] type "text"                   characters (\\n = return)
  devlink.py [--port P] log SECONDS [file]            read the console
  devlink.py [--port P] scan NAME...                  scancodes (bsp/input.h names, e.g. escaped_down)
  devlink.py [--port P] launcher                      restart into the launcher
"""
import argparse, os, re, sys, time
import serial
from PIL import Image

HERE = os.path.dirname(os.path.abspath(__file__))
HDR = os.path.join(HERE, "..", "components", "badge-bsp", "bsp", "input.h")


def nav_keys():
    text = open(HDR).read()
    body = re.search(r"typedef enum _bsp_input_navigation_key \{(.*?)\}", text, re.S).group(1)
    names = re.findall(r"BSP_INPUT_NAVIGATION_KEY_(\w+)", body)
    return {n.lower(): i for i, n in enumerate(names)}


def scancodes():
    text = open(HDR).read()
    return {n.lower(): int(v, 16) for n, v in re.findall(r"BSP_INPUT_SCANCODE_(\w+)\s*=\s*(0x[0-9a-fA-F]+)", text)}


def open_port(path):
    s = serial.Serial()
    # The USB serial JTAG resets the chip when DTR drops while RTS is high. Linux raises both on open; leave them
    # there (pyserial would drop DTR first when told to clear both).
    s.port, s.baudrate, s.timeout = path, 115200, 0.2
    s.open()
    return s


def default_port():
    d = "/dev/serial/by-id/"
    for f in sorted(os.listdir(d)):
        if "E8:F6:0A:E0:66:C3" in f:
            return d + f
    sys.exit("no Tanmatsu P4 port")


def shot(s, out, rot, tries=3):
    for _ in range(tries):
        s.reset_input_buffer()
        s.write(b"\n@@S\n")
        buf, hdr, t0 = b"", None, time.time()
        data = []
        while time.time() - t0 < 60:
            buf += s.read(65536)
            *lines, buf = buf.split(b"\n")
            done = False
            for ln in lines:
                ln = ln.strip()
                if ln.startswith(b"@@S-ERR"):
                    sys.exit("device: no frame yet / unsupported format")
                if ln.startswith(b"@@S-END"):
                    done = True
                    break
                if ln.startswith(b"@@S "):
                    hdr = [int(x) for x in ln.split()[1:]]
                    data = []
                elif ln.startswith(b"@D") and hdr:
                    data.append(ln[2:])
            if done:
                break
        if not hdr:
            continue
        w, h, bpp, little = hdr
        raw = bytearray()
        try:
            for chunk in data:
                b = bytes.fromhex(chunk.decode())
                rec = 2 + bpp
                for i in range(0, len(b), rec):
                    n = b[i] | b[i + 1] << 8
                    raw += b[i + 2:i + rec] * n
        except ValueError:
            continue
        if len(raw) != w * h * bpp:
            print(f"retry: got {len(raw)} of {w*h*bpp} bytes", file=sys.stderr)
            continue
        if bpp == 2:
            img = Image.frombytes("RGB", (w, h), bytes(raw), "raw", "BGR;16" if little else "BGR;16")
            if not little:
                sw = bytearray(raw)
                sw[0::2], sw[1::2] = raw[1::2], raw[0::2]
                img = Image.frombytes("RGB", (w, h), bytes(sw), "raw", "BGR;16")
        else:
            img = Image.frombytes("RGB", (w, h), bytes(raw), "raw", "BGR")
        if rot:
            img = img.rotate(rot, expand=True)
        img.save(out)
        print(f"saved {img.size[0]}x{img.size[1]} {out}")
        return
    sys.exit("screenshot failed")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port")
    ap.add_argument("cmd")
    ap.add_argument("args", nargs="*")
    ap.add_argument("--rot", type=int, default=90)
    ap.add_argument("--delay", type=float, default=0.15)
    ap.add_argument("--hold", type=float, default=0.08, help="seconds each scan key stays down")
    a = ap.parse_args()
    s = open_port(a.port or default_port())
    if a.cmd == "shot":
        shot(s, a.args[0], a.rot)
    elif a.cmd == "key":
        keys = nav_keys()
        for k in a.args:
            code = keys[k.lower()]
            s.write(f"\n@@N {code} 1\n".encode()); s.flush(); time.sleep(0.05)
            s.write(f"@@N {code} 0\n".encode()); s.flush(); time.sleep(a.delay)
    elif a.cmd == "scan":  # for apps that read scancodes (games): names from bsp/input.h, e.g. escaped_down, enter
        codes = scancodes()
        for k in a.args:
            code = codes[k.lower()]
            s.write(f"\n@@K {code} 1\n".encode()); s.flush(); time.sleep(a.hold)
            s.write(f"@@K {code} 0\n".encode()); s.flush(); time.sleep(a.delay)
    elif a.cmd == "type":
        keys = nav_keys()
        text = re.sub(r"\\(x[0-9a-fA-F]{2}|.)", lambda m: chr(int(m.group(1)[1:], 16)) if m.group(1)[0] == "x"
                      else {"n": "\n", "t": "\t", "e": "\x1b"}.get(m.group(1), m.group(1)), " ".join(a.args))
        for ch in text:
            if ch == "\n":
                s.write(f"\n@@N {keys['return']} 1\n@@N {keys['return']} 0\n".encode())
            else:
                s.write(f"\n@@C {ch}\n".encode())
            s.flush(); time.sleep(0.05)
    elif a.cmd == "mouse":  # mouse X Y [click]: apps that define devlink_mouse(), in their own coordinates
        x, y = int(a.args[0]), int(a.args[1])
        s.write(f"\n@@M {x} {y} 0\n".encode()); s.flush(); time.sleep(0.15)
        if len(a.args) > 2:
            s.write(f"@@M {x} {y} 1\n".encode()); s.flush(); time.sleep(0.15)
            s.write(f"@@M {x} {y} 0\n".encode()); s.flush(); time.sleep(0.1)
    elif a.cmd == "launcher":
        s.write(b"\n@@Q\n"); s.flush(); time.sleep(0.5)
    elif a.cmd == "log":
        end = time.time() + float(a.args[0])
        f = open(a.args[1], "ab") if len(a.args) > 1 else None
        while time.time() < end:
            d = s.read(4096)
            if d:
                (f.write(d), f.flush()) if f else (sys.stdout.buffer.write(d), sys.stdout.flush())
        if f: f.close()
    else:
        sys.exit("unknown command")


if __name__ == "__main__":
    main()
