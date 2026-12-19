"""Overnight serial logger for a CareConnect board (e.g. relay F101 on COM4).

    python relay_log.py COM4            (from the ESP-IDF PowerShell, in the testing folder)

* Opens the port WITHOUT pulsing DTR/RTS, so the board is not reset.
* Adds the laptop's date and time to every line, strips colour codes.
* Writes to logs\\relay_COM4_YYYY-MM-DD_HHMM.txt (flushed every line) and shows it on screen.
* If the port disappears (USB hiccup, board replugged) it waits and reconnects by itself.
* Stop with Ctrl+C.
"""
import os, re, sys, time
from datetime import datetime

try:
    import serial
except ImportError:
    sys.exit('pyserial missing: run this from the ESP-IDF PowerShell (its Python has pyserial).')

port = sys.argv[1] if len(sys.argv) > 1 else 'COM4'
baud = int(sys.argv[2]) if len(sys.argv) > 2 else 115200
os.makedirs('logs', exist_ok=True)
path = os.path.join('logs', f"relay_{port}_{datetime.now():%Y-%m-%d_%H%M}.txt")
ansi = re.compile(r'\x1b\[[0-9;]*m')
out = open(path, 'a', encoding='utf-8', buffering=1)


def log(line):
    stamp = datetime.now().strftime('%Y-%m-%d %H:%M:%S')
    text = f'{stamp}  {line}'
    out.write(text + '\n')
    try:
        print(text, flush=True)
    except UnicodeEncodeError:
        print(text.encode('ascii', 'replace').decode(), flush=True)


log(f'--- logger started on {port} at {baud} baud, file {path} (Ctrl+C to stop) ---')
lines = 0
while True:
    try:
        ser = serial.Serial()
        ser.port, ser.baudrate, ser.timeout = port, baud, 1
        ser.dtr = False          # set before open: no reset pulse on the ESP32's EN / IO0
        ser.rts = False
        ser.open()
        log(f'--- connected to {port} ---')
        buf = b''
        while True:
            chunk = ser.read(512)
            if not chunk:
                continue
            buf += chunk
            while b'\n' in buf:
                raw, buf = buf.split(b'\n', 1)
                line = ansi.sub('', raw.decode('utf-8', 'replace')).rstrip('\r')
                if line:
                    log(line)
                    lines += 1
    except KeyboardInterrupt:
        log(f'--- stopped by user after {lines} lines ---')
        break
    except (serial.SerialException, OSError) as e:
        log(f'--- {port} not available ({e.__class__.__name__}: {str(e)[:80]}); retrying in 5 s ---')
        try:
            ser.close()
        except Exception:
            pass
        time.sleep(5)
out.close()
print(f'Saved: {os.path.abspath(path)}')
