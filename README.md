# esp32s3epaper1.54G

PlatformIO + ESP-IDF 5.5 firmware for the
[Waveshare ESP32-S3-ePaper-1.54G](https://docs.waveshare.com/ESP32-S3-ePaper-1.54G).

## Status

| Feature | State |
|---|---|
| Board pins, power rails, battery voltage | works |
| E-paper driver (power on, refresh, deep sleep, power off per refresh) | works (~21 s per refresh) |
| Everything else (gfx, display service, sensors, Wi-Fi, web, MCP, SNMP, FTP, audio) | not yet |

`src/main.c` currently draws a colour test pattern twice, powering the panel off in between.

## Build, flash, monitor

    pio run                      # build
    pio run -t upload            # flash over USB (/dev/ttyACM0)
    pio device monitor           # serial log, 115200

After editing `sdkconfig.defaults`, delete `sdkconfig.esp32s3epaper154g` so the defaults apply.
After a partition-table change, run `pio run -t erase` once before uploading.

## Flash layout

| Partition | Offset | Size |
|---|---|---|
| phy_init | 0xF000 | 4 KB |
| factory app | 0x10000 | 7.75 MB |
| nvs | 0x7D0000 | 192 KB |

The app stays at 0x10000 because pioarduino's upload step always flashes `firmware.bin` there
when the table has no `ota_0` partition.

## Components

| Component | Contents |
|---|---|
| `board` | Pin map (`board.h`), power rails, battery voltage |
| `epd_1in54g` | 200x200 4-colour e-paper driver (from Waveshare's IDF example) |

## Changes

- **Phase 0**: PlatformIO ESP-IDF scaffold, board pin map, e-paper driver, test pattern.
- **Phase 1a (foundation)**: NVS enlarged to 192 KB at the end of flash; e-paper driver split
  into one-time bus init and a per-refresh power-on/wake/refresh/sleep/power-off cycle
  (`epd_show`); frame buffers may live in PSRAM; sdkconfig prepared for later phases
  (24 sockets, httpd WebSocket, mbedTLS and Wi-Fi/lwIP buffers in PSRAM, FATFS long names).
