<!-- browser/README.md -->
# ESP32-S3 browser

## Flashing (Erase All Flash: OFF)

| Offset | File |
|---|---|
| 0x8000 | partitions_new_0x8000.bin |
| 0xD000 | otadata_bootmenu_0xD000.bin |
| 0xDB0000 | browser_0xDB0000.bin |
| 0x4E0000 | your new Boot_Menu app .bin (not the merged one) |

Keep your old `partitions_new.bin` as the rollback: flash it at 0x8000 with the same otadata
file replaced by 8 KB of 0xFF (boots `launcher`).

## Keys
F6 / Ctrl+L address, F5 reload, Backspace back, Tab / Shift+Tab links, Enter open, F1 home,
F2 proxy, F12 exit. Mouse: click, wheel scrolls, right button goes back.

## Limits
Tables render as rows. No JavaScript. Baseline JPEG and 8-bit non-interlaced PNG only.
Page HTML is cut at 1.5 MB (768 KB if sent uncompressed).
