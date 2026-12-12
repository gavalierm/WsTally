# python tally_serial.py PORT SEKUNDY [riadok ...]  – číta log tally cez USB a pošle riadky (rovnaké správy ako z bridge)
import serial, sys, time
p = serial.Serial(sys.argv[1], 115200, timeout=0.2)
dur = float(sys.argv[2]); lines = sys.argv[3:]
t0 = time.time(); nxt = t0 + 1.0
while time.time() - t0 < dur:
    if lines and time.time() >= nxt:
        l = lines.pop(0); print(">>> " + (" ".join(l.split(" ")[:2]) + " ***" if l.startswith("WIFI ") else l), flush=True); p.write((l + "\n").encode()); nxt = time.time() + 1.5
    b = p.readline()
    if b:
        print(b.decode(errors="replace").rstrip(), flush=True)
