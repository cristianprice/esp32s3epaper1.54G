# Profile `geek`: Waveshare ESP32-S3-GEEK

PlatformIO env `esp32s3geek`. Docs: https://www.waveshare.com/wiki/ESP32-S3-GEEK
(pins from Waveshare's GEEK demo code, `ESP32-S3-GEEK_Code.zip`).

| Part | Details |
|---|---|
| SoC | ESP32-S3R2 (QFN56, rev v0.2): 16 MB flash (QIO), 2 MB embedded quad PSRAM (AP_3v3), 80 MHz |
| Display | 1.14" ST7789 IPS LCD, 240x135 landscape, RGB565, SPI2 at 40 MHz. MOSI 11, SCLK 12, CS 10, DC 8, RST 9, backlight 7 (high = on). The window sits at offset 40,53 of the controller's 240x320 RAM; colour inversion on, MADCTL MV+MX. |
| TF card | Vendor wiring is SPI (CS 34, MOSI 35, SCK 36, MISO 37). SimStation drives the same lines as SDMMC 1-bit: CLK 36, CMD 35, D0 37, with D3 = 34 held high and internal pull-ups. |
| Buttons | BOOT GPIO0 only. A short press toggles the status screen; held 5 s within 30 s of boot, it forgets the Wi-Fi network. |
| USB | USB-A plug, USB Serial/JTAG console |
| USB serial by-id | `usb-Espressif_USB_JTAG_serial_debug_unit_84:FC:E6:52:1E:3C-if00` |
| Not on this board | Audio codec, microphone and speaker; SHTC3 sensor; RTC (time comes from NTP only); battery; PWR button and power off |

The soft-AP is `SimStation-GEEK-XXXX`; the default hostname is `simstation-geek`.

The missing hardware keeps its API:
- `/api/audio*`, `/api/sensors*` and `/api/power/off` answer `501 {"error":"not available on this board"}`.
- The MCP `audio_*`, `sensor_*` and `power_off` tools are listed as not available and answer a tool error.
- The live-listen WebSocket sends a text frame with that error and closes.
- The web app's Audio tab and sensor card show a "not available on this board" card.
- `ssAudioState` reads `notAvailable(6)`.
- ENTITY-MIB has no rows for the codec, microphone, speaker, SHTC3, RTC or battery.

Display: the screens match the e-paper board (a toolbar with Wi-Fi glyph and IP plus USB, the
image area, the status screen). Images are shown in full RGB565 colour without dithering
(the `dither` option is accepted and ignored). The LCD updates at once, so there is no boot
settle time, no minimum interval and no network hold. Only the chosen screen is saved in NVS.

Memory budgets (2 MB PSRAM; about 1.42 MB is free at idle):
- Shared PSRAM budget of 820 KB for the big transient users. An image job reserves 680 KB, and
  waits up to 15 s for it. An MCP request reserves 2 x its body and gets 503 "device memory
  busy, retry" when that does not fit. So an image decode and a large MCP request never run at
  the same time, and at least 400 KB stays free.
- MCP requests: 192 KB each (about 140 KB of base64 data), 288 KB in flight. `sd_read` returns at
  most 64 KB per call; `sd_write` takes chunks of about 128 KB of base64.
- JPEG input: 256 KB and 8 MP at most. The decoder scales down to the smallest size that still
  covers the 240x119 area, decodes to RGB565 (at most 256 KB after scaling), and box-filters to
  at most the target size. Interlaced PNG (decoded whole): up to 0.1 MP. Non-interlaced PNG and
  BMP are streamed row by row. The web app re-encodes uploads to at most 800 px, so photos fit.
- SNMP simulation: index budget 192 KB (larger datasets are indexed sparsely), block cache
  64 KB, live-edit overlays 128 KB.
- HTTPS simulator: 1 session.
- Wi-Fi dynamic RX buffers: 64 (TX buffers are the static default).
