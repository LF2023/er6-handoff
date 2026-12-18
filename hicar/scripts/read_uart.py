import serial, sys, time

port = sys.argv[1] if len(sys.argv) > 1 else 'COM3'
baud = int(sys.argv[2]) if len(sys.argv) > 2 else 115200
dur = float(sys.argv[3]) if len(sys.argv) > 3 else 6.0
reset = (len(sys.argv) > 4 and sys.argv[4] == 'reset')

s = serial.Serial()
s.port = port
s.baudrate = baud
s.timeout = 0.2
s.dtr = False
s.rts = False
s.open()
time.sleep(0.2)
buf = b''
if reset:
    # pulse EN via RTS (active low reset on typical CH340 dev boards)
    s.rts = True
    time.sleep(0.1)
    s.rts = False
    time.sleep(0.05)
t0 = time.time()
while time.time() - t0 < dur:
    d = s.read(4096)
    if d:
        buf += d
s.close()
sys.stdout.write(buf.decode('utf-8', 'replace'))
print('\n--- bytes:', len(buf))
