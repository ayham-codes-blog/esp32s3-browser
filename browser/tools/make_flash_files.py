#!/usr/bin/env python3
# browser/tools/make_flash_files.py
# Builds the new partition table (your 17 rows untouched, one row appended) and otadata,
# and fails if the app does not fit its slot.
import binascii, hashlib, pathlib, shutil, struct, sys

ORIGINAL = [  # type, subtype, offset, size, label - decoded from your 0x8000 dump
    (1,2,0x9000,0x4000,"nvs"), (1,0,0xD000,0x2000,"otadata"), (1,1,0xF000,0x1000,"phy_init"),
    (0,0x10,0x10000,0x120000,"launcher"), (0,0x11,0x130000,0x110000,"retro-core"),
    (0,0x12,0x240000,0xE0000,"prboom-go"), (0,0x13,0x320000,0x110000,"gwenesis"),
    (0,0x14,0x430000,0xB0000,"fmsx"), (0,0x15,0x4E0000,0xC0000,"boot-menu"),
    (0,0x16,0x5A0000,0xB0000,"usb-hid"), (0,0x17,0x650000,0x130000,"mediabox"),
    (0,0x18,0x780000,0x280000,"xiaozhi-gemini"), (1,2,0xA00000,0x10000,"nvs_ps2"),
    (0,0x19,0xA10000,0xA0000,"ps2-ble"), (0,0x1A,0xAB0000,0x200000,"snes9x"),
    (0,0x1B,0xCB0000,0x100000,"aviplayer"), (1,2,0xFF0000,0x10000,"nvs_apps"),
]
ORIGINAL_SHA256 = "e72243679e861ba5269ef2a7c24aec95a9729af9d907ddcc468df55ef3d324d9"
SLOT_OFFSET, SLOT_SIZE = 0xDB0000, 0x200000

def row(t, s, off, size, label):
    return struct.pack("<2sBBII16sI", b"\xaa\x50", t, s, off, size, label.encode(), 0)

old = b"".join(row(*r) for r in ORIGINAL)
assert hashlib.sha256(old).hexdigest() == ORIGINAL_SHA256, "existing rows differ from the dump"

app = pathlib.Path(sys.argv[1])
size = app.stat().st_size
print(f"app: {size} bytes, slot: {SLOT_SIZE} bytes, free: {SLOT_SIZE - size}")
if size > SLOT_SIZE:
    sys.exit("ERROR: app does not fit the browser slot")

new = old + row(0, 0x1C, SLOT_OFFSET, SLOT_SIZE, "browser")
table = new + b"\xeb\xeb" + b"\xff" * 14 + hashlib.md5(new).digest()

# otadata selecting boot-menu (ota_5) with 13 OTA slots: (seq - 1) % 13 == 5
seq = struct.pack("<I", 6)
entry = seq + b"\xff" * 24 + struct.pack("<I", binascii.crc32(seq, 0xFFFFFFFF) & 0xFFFFFFFF)
otadata = entry.ljust(0x1000, b"\xff") + b"\xff" * 0x1000

out = pathlib.Path("flash")
out.mkdir(exist_ok=True)
(out / "partitions_new_0x8000.bin").write_bytes(table.ljust(0xC00, b"\xff"))
(out / "otadata_bootmenu_0xD000.bin").write_bytes(otadata)
shutil.copy(app, out / "browser_0xDB0000.bin")
