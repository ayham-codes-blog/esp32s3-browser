<!-- browser/README.md -->
# ESP32-S3 browser

## Flashing (Erase All Flash: OFF)

| Offset | File |
|---|---|
| 0xCB0000 | browser_0xCB0000.bin |

Flash nothing else: no partition table, no otadata. The slot is 0xCB0000-0xEAFFFF (ota_11).
Never write 0xDB0000; it is inside the slot.

## Keys
F6 / Ctrl+L address, F5 reload, Backspace back, Tab / Shift+Tab links, Enter open, F1 home,
F2 Wi-Fi, F12 exit to boot menu. Alt+Shift or Scroll Lock: Arabic / English.
Ctrl+A, C, X, V in the address bar and fields. Drag over page text, then Ctrl+C.
Mouse: click, wheel scrolls, right button opens the menu.
