# REPO ABANDONED
# CydLoader

Multi-app launcher for the ESP32-2432S028 ("CYD", 4 MB). Apps live on a FAT32 SD card, are copied into a flash
slot on first launch and run natively from flash, so the launcher uses no RAM while an app runs.

- Touch calibration shared with apps (with on-screen confirmation)
- 256 KB "virtual flash" per app, backed up to / restored from the SD card
- Settings: brightness, idle dim + backlight off, orientation, auto-save, SD format (behind a slider)
- Custom bootloader: hold the screen at reset to return to the launcher from any app

## Layout

    src/, include/, partitions.csv   launcher firmware (PlatformIO, Arduino)
    include/cyd_app.h                header-only API for apps
    bootloader/                      custom bootloader (ESP-IDF via PlatformIO)
    examples/cydai/                  example app: AI chat client
    docs/APP_GUIDE.md                app developer guide

## Build and flash

    pio run -t upload                      # launcher; first time also: pio run -t erase

    # custom bootloader (once). Back up the current one first:
    esptool.py --port /dev/ttyUSB0 read_flash 0x1000 0x7000 bootloader_backup.bin
    cd bootloader && pio run
    esptool.py --chip esp32 --port /dev/ttyUSB0 --baud 460800 write_flash \
      --flash_mode dio --flash_freq 40m --flash_size 4MB 0x1000 .pio/build/cyd/bootloader.bin

## SD card

FAT32 on an MBR partition table (the launcher can format a card from Settings > Danger zone).
Each app goes in `/apps/<name>/app.bin` (app-only image, max 2688 KB) with an optional `app.txt` (`name=Display Name`).

See `docs/APP_GUIDE.md` for the app API.
