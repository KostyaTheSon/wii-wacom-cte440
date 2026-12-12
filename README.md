# Wii Wacom CTE-440 Studio

Native Nintendo Wii (`libogc` + GX) USB HID driver and 60 FPS infinite drawing canvas for the **Wacom Graphire4 (`CTE-440`)** (`056A:0015`).

## Features
- **Direct `/dev/usb/oh0` Communication:** Sends the vendor `SET_REPORT` (`0x0302` -> `{0x02, 0x02}`) to unlock native Graphire4 absolute reporting.
- **Full Tablet Telemetry:** 10208×7424 coordinate space, 512 pressure levels, stylus/eraser detection, side rocker buttons, scroll wheel brush scaling, and ExpressKeys (`Back` = Clear, `Forward` = Undo).
- **Infinite GX Canvas:** Hardware-accelerated variable-width strokes backed by EFB-to-`GX_TF_RGBA8` texture baking (`GX_CopyTex`).
- **16:9 Widescreen HUD:** 720×480 VI output with 854×480 orthographic projection, baked anti-aliased TTF typography, and live raw hex packet monitor.

## Building & Running
Requires `devkitPPC` and `libogc`:
```bash
make dist
```
Copy `dist/apps/wacom_cte440/` (`boot.dol`, `icon.png`, `meta.xml`) to your Wii's SD card and launch via the Homebrew Channel (press `HOME` on Wii Remote or `START` on GameCube controller to exit).

## Running in Dolphin Emulator (USB Passthrough)
You can also run `boot.dol` in Dolphin using native USB passthrough:
1. Open **Options -> Configure -> Wii** (Настройки -> Wii).
2. Under **Whitelisted USB Passthrough Devices** (Белый список пробросанных USB-устройств), click **Add** and select **`CTE-440 [Graphire4 4x5] (056a:0015)`**.
3. *Linux note:* Ensure your user has read/write permissions to the USB device node (`/dev/bus/usb/...`) or temporarily unload the kernel `wacom` module (`sudo rmmod wacom`) so Dolphin can claim the interface exclusively.
4. *Windows note:* Install the `WinUSB` driver for `056A:0015` via Zadig.
