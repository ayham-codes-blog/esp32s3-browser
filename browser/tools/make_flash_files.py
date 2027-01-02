#!/usr/bin/env python3
# browser/tools/make_flash_files.py
# Checks that the app fits its slot and copies it out. It writes NO partition table and NO otadata:
# the live table already has the browser (ota_11) at 0xCB0000.
import pathlib, shutil, sys

SLOT_OFFSET, SLOT_SIZE = 0xCB0000, 0x200000
NAME = "browser_0xCB0000.bin"

app = pathlib.Path(sys.argv[1])
size = app.stat().st_size
print(f"app: {size} bytes, slot: {SLOT_SIZE} bytes, free: {SLOT_SIZE - size}")
if size > SLOT_SIZE:
    sys.exit("ERROR: app does not fit the browser slot")

out = pathlib.Path("flash")
out.mkdir(exist_ok=True)
shutil.copy(app, out / NAME)
print(f"Flash ONLY flash/{NAME} at 0x{SLOT_OFFSET:X}, with Erase All Flash OFF.")
