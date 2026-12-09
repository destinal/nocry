#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# accel-check.py: why does the printer say error 2119 ("Invalid adxl345 id")?
# For Creality Klipper printers on their stock firmware (Ender-5 Max, CR-10 SE, K1 family), run as root
# on the printer:   python3 accel-check.py   (from https://github.com/destinal/nocry, tools/accel-check.py)
# Read-only: it changes no file and moves nothing. It reads the Klipper log and printer.cfg, and asks
# Klipper (while it runs) to read two registers of the accelerometer on the tool head.
import glob, json, os, re, socket, sys, time

def section(t):
    print("\n== " + t)

# 1. where Klipper keeps its files
roots = [p for p in ("/mnt/UDISK/printer_data", "/usr/data/printer_data") + tuple(glob.glob("/*/*/printer_data"))
         if os.path.isdir(p)]
root = roots[0] if roots else None
print("printer_data:", root or "not found")

# 2. the tool head chip and the accelerometer, as Klipper's log tells them
section("Klipper log: tool head chip and accelerometer")
logs = sorted(glob.glob((root or "/nonexistent") + "/logs/klippy.log*"), key=os.path.getmtime)
pat = re.compile(r"Loaded MCU 'nozzle_mcu'|nozzle_mcu.*(version|Unknown|error)|adxl345|lis2dw|key119|"
                 r"accel_use_chip|Accel_chip|Not adxl345|Not lis2dw|Chip mismatch|Start printer at", re.I)
hits = []
for p in logs:
    try:
        with open(p, errors="replace") as f:
            for line in f:
                if pat.search(line):
                    hits.append(line.rstrip()[:300])
    except OSError:
        pass
for line in hits[-40:]:
    print(line)
if not hits:
    print("nothing found in", logs or "no klippy.log")

# 3. which accelerometer type Klipper was told to use
section("printer.cfg: accelerometer settings")
cfg = (root or "") + "/config/printer.cfg"
try:
    sec = None
    with open(cfg, errors="replace") as f:
        for line in f:
            s = line.strip()
            m = re.match(r"#?\*?#?\s*\[([^\]]+)\]", s)
            if m:
                sec = m.group(1)
            if sec and ("accel" in sec or "adxl" in sec or "lis2dw" in sec) or "accel_use_chip" in s:
                print(line.rstrip())
except OSError as e:
    print(cfg, e)

# 4. ask the chip itself, through Klipper (/tmp/klippy_uds)
section("the accelerometer's ID registers, read now")
def klipper(script, timeout=5.0):
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect("/tmp/klippy_uds")
    def send(o):
        s.sendall(json.dumps(o).encode() + b"\x03")
    send({"id": 1, "method": "gcode/subscribe_output", "params": {"response_template": {"key": "out"}}})
    send({"id": 2, "method": "gcode/script", "params": {"script": script}})
    out, buf, end = [], b"", time.time() + timeout
    while time.time() < end:
        try:
            d = s.recv(4096)
        except socket.timeout:
            break
        if not d:
            break
        buf += d
        while b"\x03" in buf:
            msg, buf = buf.split(b"\x03", 1)
            o = json.loads(msg)
            if o.get("key") == "out":
                out.append(o["params"]["response"])
            if o.get("id") == 2:
                if "error" in o:
                    out.append("error: " + str(o["error"].get("message", o["error"]))[:300])
                s.close()
                return out
    s.close()
    return out
if not os.path.exists("/tmp/klippy_uds"):
    print("Klipper is not running (no /tmp/klippy_uds)")
else:
    try:
        for reg, what in ((0x00, "ADXL345 DEVID: 0xe5 if the chip is an ADXL345"),
                          (0x0F, "LIS2DW WHO_AM_I: 0x44 if the chip is a LIS2DW12")):
            print("REG 0x%02x (%s):" % (reg, what))
            for line in klipper("ACCELEROMETER_DEBUG_READ REG=%d" % reg):
                print("   ", line)
    except Exception as e:
        print("could not ask Klipper:", e)
print("\nRead: 0xe5 at 0x00 = an ADXL345 that answers (then 2119 was a passing fault);"
      "\n      0x44 at 0x0f = a LIS2DW12 accelerometer: error 2119 then means the tool head program has no"
      "\n                     LIS2DW12 driver (Creality's Ender-5 Max one, noz0_005_000, has none);"
      "\n      0x00 or 0xff at both = no answer: cable, connector or the accelerometer itself.")
