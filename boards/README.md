# Board profiles

SimStation builds for several boards from one codebase. Each board is a **profile**: a folder
`boards/<profile>/` with everything that is specific to that board. The PlatformIO env selects
the profile.

| Profile | PlatformIO env | Board |
|---|---|---|
| [`epaper154g`](epaper154g/README.md) | `esp32s3epaper154g` | Waveshare ESP32-S3-ePaper-1.54G |
| [`geek`](geek/README.md) | `esp32s3geek` | Waveshare ESP32-S3-GEEK |

Build one board with `pio run -e <env>`, and flash it with `pio run -e <env> -t upload`. Always
name the env: each env's upload port is the by-id path of its own board's USB serial (it
contains the chip's MAC), so an env can never flash the wrong board.

## What a profile contains

| File | Purpose |
|---|---|
| `board.h` | Pins, capabilities (`BOARD_HAS_AUDIO`, `BOARD_HAS_SHTC3`, `BOARD_HAS_RTC`, `BOARD_HAS_BATTERY`, `BOARD_HAS_PWR_BUTTON`, `BOARD_HAS_I2C`), display type and size (`BOARD_DISPLAY_EPD` / `BOARD_DISPLAY_LCD`, `BOARD_DISP_W`, `BOARD_DISP_H`, `BOARD_TOOLBAR_H`), SD bus, names (`BOARD_DEVICE_NAME`, `BOARD_MODEL`, `BOARD_HOSTNAME`) and memory budgets (`BOARD_IMG_*`, `BOARD_PSRAM_SMALL`). It ends with `#include "board_api.h"`. |
| `sdkconfig.defaults` | Board-specific ESP-IDF options: flash size, PSRAM mode, partition table, soft-AP name, MCP and Wi-Fi buffer budgets. It is loaded after the common `sdkconfig.defaults`, so it overrides it. |
| `partitions.csv` | Partition table. Keep the factory app at `0x10000` (pioarduino flashes `firmware.bin` there), and put the 192 KB NVS at the end of the flash. |
| `README.md` | Hardware notes: chip, pins, what the board has and lacks, and what has been verified. |

## How the selection works

- **platformio.ini:** the env passes
  `board_build.cmake_extra_args = -DSIMSTATION_BOARD=<profile> "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;boards/<profile>/sdkconfig.defaults"`.
- **Root `CMakeLists.txt`:** it adds `-Iboards/<profile>` to every component, and it defines
  `SIMSTATION_BOARD_<PROFILE>=1` build-wide. Code includes `"board.h"`, which resolves to the
  profile's header. The board API that every profile shares (`board_caps()`, buttons, shutdown
  hooks, I2C bus, battery ADC) is in `components/board/include/board_api.h`.
- **Code** uses the `BOARD_*` macros at compile time: `#if BOARD_DISPLAY_LCD` picks the
  ST7789 backend, and `audio_stub.c` replaces `audio_svc.c` when `BOARD_HAS_AUDIO` is 0.
  At run time it uses `board_caps()`: REST and MCP gating, and the `board` object of
  `/api/status`.
- **Missing hardware** keeps the same API surface:
  - REST routes answer `501 {"error":"not available on this board"}` (`api_route()` in
    `device_api/board_api.c`).
  - MCP tools stay listed but are described as unavailable, and they answer a tool error with
    the same text (`mcp_tools_register_array_if()`).
  - The web app shows a "not available on this board" card instead of the controls.
  - SNMP ENTITY-MIB rows of absent hardware do not exist (`sa_mib_entity.c`).

## Adding a board

1. Copy the profile closest to the new board: `boards/geek` for an LCD board, `boards/epaper154g`
   for the e-paper one. Rename the folder; the folder name is the profile name.
2. Edit `board.h`:
   - Set the pins from the vendor schematic or examples, and set every `BOARD_HAS_*` to match the
     hardware.
   - Set the display size and toolbar height, the names, and the memory budgets for the PSRAM size.
3. Edit `sdkconfig.defaults` (flash size, `CONFIG_SPIRAM_MODE_*`, partition file path, soft-AP
   name) and `partitions.csv`.
4. Add an env to `platformio.ini`:
   - Set the board JSON, `board_build.flash_size` and `board_build.partitions`.
   - Set `cmake_extra_args` as above.
   - Set `upload_port` and `monitor_port` to the board's `/dev/serial/by-id/...` path.
5. If the board needs a new driver (another display controller, another SD bus), add it as a
   component that compiles to nothing on the other boards (`#if BOARD_...` around the source).
   Then select it with the profile macros, the way `display_svc.c` selects `lcd_st7789` or
   `epd_1in54g`.
6. For a new kind of hardware the other boards lack:
   - Add a `BOARD_HAS_*` capability and a field in `board_caps_t`.
   - Gate its REST routes and MCP tools with it, and add it to `api_board_json()` and the web
     app.
7. Add the board to the ENTITY-MIB tables in `components/snmp_agent/sa_mib_entity.c`, under
   `#if defined(SIMSTATION_BOARD_<PROFILE>)`. Also update `sa_config.c` (sysDescr and the
   default sysName).
8. Build with `pio run -e <env>`, check for 0 warnings, then delete `sdkconfig.<env>` whenever
   either defaults file changes. Document the board in its `README.md` and in the per-board
   feature table of the top-level README.
