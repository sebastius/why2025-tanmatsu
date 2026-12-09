"""Ask the WHY2025 launcher (console at 115200 baud) to switch UART0 to BadgeLink mode."""
import sys
import time

import serial

port = sys.argv[1]
s = serial.Serial(port, 115200, timeout=0.3)
s.reset_input_buffer()
s.write(b"\nBADGESERIAL\n")
s.flush()
buf = b""
end = time.time() + 2
while time.time() < end and b"OK switching" not in buf:
    buf += s.read(256)
s.close()
if b"OK switching" in buf:
    print("Badge switched to BadgeLink mode", file=sys.stderr)
    time.sleep(0.2)
else:
    print("No answer at 115200 baud; assuming BadgeLink mode is already active", file=sys.stderr)
