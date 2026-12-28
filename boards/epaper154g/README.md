# Profile `epaper154g`: Waveshare ESP32-S3-ePaper-1.54G

PlatformIO env `esp32s3epaper154g`. This is the board SimStation was first written for.
Docs: https://docs.waveshare.com/ESP32-S3-ePaper-1.54G

| Part | Details |
|---|---|
| SoC / module | ESP32-S3-PICO-1-N8R8: 8 MB flash (QIO), 8 MB octal PSRAM |
| Display | 1.54" 4-colour e-paper (black, white, yellow, red), 200x200, SPI. SCK 12, MOSI 13, CS 11, DC 10, RST 9, BUSY 8; panel rail GPIO6 (low = on). A refresh takes about 20 s. |
| TF card | SDMMC 1-bit: CLK 39, CMD 41, D0 40, 40 MHz |
| Audio | ES8311 codec on I2C 0x18 and I2S (MCLK 14, SCLK 15, ASDOUT 16, LRCK 38, DSDIN 45). Amplifier PA_CTRL 46, codec/amp rail GPIO42 (low = on). Microphone and speaker. |
| Sensors | SHTC3 temperature/humidity on I2C 0x70 |
| RTC | PCF85063 on I2C 0x51 (INT GPIO5) |
| I2C | SDA 47, SCL 48 |
| Power | LiPo. VBAT on ADC1_CH3 (GPIO4, x2 divider), battery latch GPIO17 (high = on) |
| Buttons | BOOT GPIO0; PWR GPIO18 (short press: status screen, held 3 s: power off) |
| USB | USB-C, USB Serial/JTAG console |
| USB serial by-id | `usb-Espressif_USB_JTAG_serial_debug_unit_70:04:1D:D8:74:38-if00` |

Every feature is present on this board. The soft-AP is `SimStation-154G-XXXX`; the default
hostname is `simstation-154g`.

Memory budgets (8 MB PSRAM):
- MCP requests: 2 MB each, 3 MB in flight.
- JPEG input: 4 MB, decoded size after scaling: 2 MB RGB, interlaced PNG up to 1 MP.
- HTTPS simulator: 2 sessions.
