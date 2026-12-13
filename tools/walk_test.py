"""Walk test: read IMU state now, wait for the watch to be unplugged and plugged back in, read it again.

Never resets the watch (DTR/RTS both asserted on open)."""
import glob, sys, time
import serial

out_path, limit_s = sys.argv[1], float(sys.argv[2])

def open_port():
    ports = glob.glob("/dev/cu.usbmodem*")
    if not ports:
        return None
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = ports[0], 115200, 0.1
    s.dtr = True
    s.rts = True
    s.open()
    return s

def query(s, cmd=b"P", secs=1.5):
    s.write(cmd); s.flush()
    buf, t0 = b"", time.time()
    while time.time() - t0 < secs:
        buf += s.read(4096)
    return b"\n".join(l for l in buf.split(b"\n") if l.startswith(b"[imu]") or l.startswith(b"[night]") or l.startswith(b"[nav]") or l.startswith(b"[raise]"))

log = []
s = open_port()
log.append(b"=== before\n" + (query(s, b"N") + b"\n" + query(s) if s else b"no port"))
s.close() if s else None
t0 = time.time()
while glob.glob("/dev/cu.usbmodem*") and time.time() - t0 < limit_s:   # wait for unplug
    time.sleep(0.5)
unplugged = time.time()
log.append(f"=== unplugged after {unplugged - t0:.0f} s".encode())
while not glob.glob("/dev/cu.usbmodem*") and time.time() - t0 < limit_s:   # wait for replug
    time.sleep(0.5)
log.append(f"=== plugged back after {time.time() - unplugged:.0f} s off USB".encode())
time.sleep(2.0)
s = open_port()
if s:
    log.append(b"=== after\n" + query(s) + b"\n" + query(s, b"N"))
    s.write(b"W"); s.flush()
    raw, t1 = b"", time.time()
    while time.time() - t1 < 6:
        raw += s.read(65536)
    open(out_path + ".walk", "wb").write(raw)
    log.append(f"=== walk recording: {raw.count(b'[w] ')} lines".encode())
    s.close()
open(out_path, "wb").write(b"\n".join(log) + b"\n")
print(b"\n".join(log).decode(errors="replace"))
