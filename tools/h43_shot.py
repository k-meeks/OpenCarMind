#!/usr/bin/env python3
# h43_shot.py - screenshots from the Hosyond 4.3 over the serial console (firmware built with CONFIG_OCM_BENCH=y)
# Version: 1.0
# Date: 2026-12-24
# Author: Kyle Meeks
# Version history:
#   1.0  2026-12-24  First version
"""Usage: h43_shot.py PORT OUTDIR KEYS   KEYS are sent one by one; every "s" saves one PNG. Example: d1s2s3s"""
import base64, os, struct, sys, time, zlib
import serial

def png(path, px):
    rows = b"".join(b"\0" + b"".join(bytes(((p >> 11) * 255 // 31, (p >> 5 & 63) * 255 // 63, (p & 31) * 255 // 31))
                                     for p in px[y * 800:(y + 1) * 800]) for y in range(480))
    def chunk(t, d): return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", 800, 480, 8, 2, 0, 0, 0)) +
                chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))

def main():
    port, out, keys = sys.argv[1:4]
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.dtr, s.rts = port, 115200, 5, False, False   # both off: BOOT not held
    s.open()
    time.sleep(9)                    # opening the port pulses the reset line: let the board boot
    os.makedirs(out, exist_ok=True)
    n = 0
    for k in keys:
        s.reset_input_buffer()
        s.write(k.encode())
        if k != "s":
            time.sleep(0.8)
            continue
        px, on, page, t0 = [], False, "?", time.time()
        while time.time() - t0 < 60:
            line = s.readline().decode("ascii", "replace").strip()
            if line.startswith("SHOT BEGIN"): on, page = True, line.split()[-1]
            elif line == "SHOT END": break
            elif on and line:
                try: raw = base64.b64decode(line, validate=True)
                except ValueError: continue
                for c, v in struct.iter_unpack("<HH", raw[:len(raw) // 4 * 4]): px += [v] * c
        if len(px) != 800 * 480:
            print(f"shot {n}: {len(px)} pixels of {800 * 480}, skipped")
            continue
        path = os.path.join(out, f"{n:02d}-page{page}.png")
        png(path, px)
        print(f"{path}  {time.time() - t0:.1f} s")
        n += 1

if __name__ == "__main__":
    main()
