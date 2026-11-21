# CydLoader App Guide

CydLoader turns an ESP32-2432S028 (CYD) into a multi-app device. Apps live on the SD card,
are copied into spare flash slots on first launch, and run natively from flash. When an app
runs, **the launcher is not in RAM at all** - the ESP32 simply boots the app's flash image.

## 1. SD card layout

    /apps/<folder>/app.bin     required - app-only firmware image
    /apps/<folder>/app.txt     optional - first matching line "name=Display Name"
    /apps/<folder>/data.bin    created by the launcher - backup of the app's virtual flash

- `<folder>` is at most 23 characters. It identifies the app (data ownership, slot cache).
- Display names are ASCII only (built-in TFT_eSPI font).
- Replacing `app.bin` (different size or modified time) makes the launcher re-flash it on the next launch.

## 2. Producing app.bin

It must be the **app-only** image, the file normally written at flash offset 0x10000.

- PlatformIO: `.pio/build/<env>/firmware.bin`
- Arduino IDE: Sketch > Export Compiled Binary, use `<sketch>.ino.bin`.
  Do NOT use `.bootloader.bin`, `.partitions.bin` or `.merged.bin`.
- ESP-IDF: `build/<project>.bin`

Limits: 4MB board gives 1 slot of 2688 KB (0x2A0000). An oversize or non-app file is rejected with a message.
The partition scheme chosen in your IDE does not matter - at run time the device uses CydLoader's table.

## 3. Using cyd_app.h

Copy `include/cyd_app.h` into your project. Minimal app:

```cpp
#include <TFT_eSPI.h>
#include "cyd_app.h"

TFT_eSPI tft;

void setup() {
  tft.init();
  tft.setRotation(1);       // 1 or 3 for touch mapping
  cyd_app_begin();          // hold-to-menu check, touch pins, backlight from user setting
  tft.fillScreen(TFT_BLACK);
  tft.drawString("Hello CYD", 10, 10, 2);
}

void loop() {
  int x, y;
  if (cyd_touch_get(1, &x, &y)) {   // same rotation number you passed to setRotation()
    if (x < 60 && y < 30) cyd_exit_to_menu();
  }
}
```

Build flags for the display are the same as in the launcher's `platformio.ini`.
**Do not define TFT_BL**; `cyd_backlight_apply(pct)` drives the backlight with PWM.

### API summary

| Function | Purpose |
|---|---|
| `cyd_app_begin()` | Call once after `tft.init()`. Hold-to-menu check, touch pins, backlight |
| `cyd_touch_get(rot, &x, &y)` | Calibrated touch in screen pixels; rot = 1 or 3 |
| `cyd_touch_raw(&a,&b)` / `cyd_touch_xy(cfg,rot,a,b,&x,&y)` | Lower-level variants |
| `cyd_cfg()` | Read-only `CydConfig*` (calibration, brightness, timeout) or nullptr |
| `cyd_backlight_apply(pct)` | Set backlight 0-100 |
| `cyd_exit_to_menu()` | Return to the launcher (never returns) |
| `cyd_menu_if_touched(ms)` | Exit to menu if the screen is held at start-up |
| `cyd_appdata_partition()` | The 256 KB virtual flash partition |

Touch calibration is relative to TFT_eSPI rotation 1 (320x240). Rotation 3 is supported.
Portrait rotations (0/2) are not provided; transform the rotation-1 coordinates yourself.
Never write the config (`cyd_cfg_write`) from an app.

## 4. Virtual flash (persistent app data)

Each app gets the same 256 KB flash partition labeled `appdata`. The launcher guarantees that
when your app starts, the partition contains your app's last saved data:

1. Launching app X while app Y owns the partition: Y's data is saved to `/apps/Y/data.bin`,
   then `/apps/X/data.bin` (or blank 0xFF if none) is loaded.
2. Whenever the launcher starts (i.e. after you exit to the menu) and "Auto-save data to SD"
   is on, the owner's data is saved to SD if it changed.
3. If the app is reset in place (not via the menu), data stays in flash and is saved the next time the launcher runs.

Mount LittleFS on it:

```cpp
#include <LittleFS.h>
if (!LittleFS.begin(true, "/data", 5, "appdata")) { /* handle error */ }
File f = LittleFS.open("/score.txt", "w");
f.print(highScore);
f.close();
```

Or use it raw:

```cpp
const esp_partition_t* p = cyd_appdata_partition();
esp_partition_erase_range(p, 0, 4096);        // erase in 4096-byte sectors
esp_partition_write(p, 0, buf, len);
esp_partition_read(p, 0, buf, len);
```

Rules: use only `appdata` for persistent data; never write outside it. A blank partition reads as all 0xFF
(LittleFS with `formatOnFail=true` handles that).

## 5. Leaving the app

- `cyd_exit_to_menu()` erases the boot-selection data and reboots into the launcher.
- Pressing hardware RESET restarts the **same app** (the stock bootloader remembers the last selection).
  Calling `cyd_app_begin()` lets the user hold a finger on the screen at start-up for 0.8 s to jump to the menu.

## 6. Shared resources and cautions

- NVS is shared by all apps and the launcher. Use unique Preferences namespaces. Do not call `nvs_flash_erase()`
  (it would wipe other apps' settings; launcher settings and calibration are in a separate partition and are safe).
  NVS contents are not backed up to the SD card.
- The SD card is on the default SPI pins (CS 5, SCK 18, MISO 19, MOSI 23). Initialize it yourself if needed.
- Do not do self-OTA into the launcher's slots.
- Power loss while the launcher is flashing a slot or saving data: the slot is simply re-flashed next time;
  an interrupted data dump keeps the previous `data.bin` (written to a temp file and renamed).

## 7. CYD pin reference

| Function | GPIO |
|---|---|
| TFT MISO/MOSI/SCLK/CS/DC | 12 / 13 / 14 / 15 / 2 (HSPI) |
| Backlight | 21 (PWM) |
| Touch CLK/MOSI/MISO/CS (XPT2046) | 25 / 32 / 39 / 33 |
| SD CS/SCK/MISO/MOSI | 5 / 18 / 19 / 23 |
| RGB LED R/G/B (active low) | 4 / 16 / 17 |
| BOOT button | 0 |

## 8. Launcher settings

Brightness, screen timeout (launcher only; apps may read `cyd_cfg()->timeout_idx`), auto-save of app data,
touch calibration, save data now, clear flash cache, reset app data, about.

## 9. Troubleshooting

- "Not an app image": you used a merged/bootloader bin. Use the app-only image.
- App boots then returns to launcher: it crashed or called `cyd_exit_to_menu()`; check serial output.
- Touch is offset: Settings > Calibrate touch, and use the same rotation number in `setRotation()` and `cyd_touch_get()`.
- Colors wrong in the launcher: see the comment in `platformio.ini` (inversion / driver).

## 10. Screen orientation

The user picks the orientation in launcher Settings > Orientation (Landscape, Portrait,
Landscape 180, Portrait 180). Apps should follow it. This replaces the "rotation 1 or 3 only"
note in section 3.

```cpp
void setup() {
  tft.init();
  tft.setRotation(cyd_rotation());   // the user's choice (TFT_eSPI rotation 0-3)
  cyd_app_begin();
  int w = tft.width(), h = tft.height();   // 320x240 landscape, 240x320 portrait
  // lay out the UI using w and h
}

void loop() {
  int x, y;
  if (cyd_touch_get(&x, &y)) { /* x, y already match the current rotation */ }
}
```

- `cyd_rotation()` returns the TFT_eSPI rotation: 1 landscape, 0 portrait, 3 landscape +180, 2 portrait +180 (1 if no config).
- `cyd_touch_get(&x, &y)` uses that rotation. `cyd_touch_get(rot, &x, &y)` still works with any rotation 0-3.
- An app that hardcodes rotation 1 keeps working, it just ignores the user's setting.
- Calibration is always done in landscape. All four orientations are derived from it.
- The launcher's own screen size changes with orientation, so design apps for both 320x240 and 240x320
  if you want to support portrait.

## 11. SD card detection and formatting

- The launcher re-checks the card every ~1.5 s on the home screen. Removing the card shows "No SD card";
  inserting one (re)mounts it and rescans `/apps`. Apps are not told about card changes.
- The standard CYD has no card-detect pin. To add one, wire a detect switch between a spare GPIO and GND
  and set `-DCYD_SD_CD_PIN=<gpio>` (and `-DCYD_SD_CD_ACTIVE_LOW=0` if it reads HIGH when inserted)
  in the launcher's `platformio.ini`. GPIO 34-39 have no internal pull-up.
- Settings > Format SD card creates one FAT32 partition on an MBR table and an empty `/apps` folder.
  The card must be formatted FAT32 (or FAT16) to be readable at all.
