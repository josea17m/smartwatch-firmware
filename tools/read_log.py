"""Wait for the watch's USB serial port, then dump the battery log ('B') and IMU state ('P').

The port is opened with DTR and RTS both asserted (the macOS default on open), so the
USB-Serial-JTAG never sees the RTS-high/DTR-low pattern that resets the ESP32-S3 and
wipes the RAM-only battery log.
"""
import glob, sys, time
import serial

out_path = sys.argv[1]
deadline = time.time() + 45 * 60
port = None
while time.time() < deadline:
    ports = glob.glob("/dev/cu.usbmodem*")
    if ports:
        port = ports[0]
        break
    time.sleep(1)
if not port:
    print("no watch port after 45 min")
    sys.exit(1)
time.sleep(1.5)   # let the CDC device settle

s = serial.Serial()
s.port = port
s.baudrate = 115200
s.timeout = 0.2
s.dtr = True
s.rts = True
s.open()

def drain(quiet_s, max_s=8.0):
    # The watch prints [fps] lines every second while the charging screen animates, so the line is
    # never quiet: stop after quiet_s of silence OR max_s in total.
    buf = b""
    t0 = last = time.time()
    while time.time() - last < quiet_s and time.time() - t0 < max_s:
        chunk = s.read(4096)
        if chunk:
            buf += chunk
            last = time.time()
    return buf

pre = drain(2.0)
s.write(b"P"); s.flush()
p = drain(1.5)
s.write(b"B"); s.flush()
b = drain(3.0, max_s=15.0)
s.close()

with open(out_path, "wb") as f:
    f.write(b"=== port " + port.encode() + b"\n=== before commands\n" + pre)
    f.write(b"\n=== P\n" + p + b"\n=== B\n" + b)
print(f"saved {out_path}: {len(b)} bytes of battery log from {port}")
