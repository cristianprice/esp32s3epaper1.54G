# esp32s3epaper1.54G

PlatformIO + ESP-IDF 5.5 project for the
[Waveshare ESP32-S3-ePaper-1.54G](https://docs.waveshare.com/ESP32-S3-ePaper-1.54G).

- `components/board`: pin map (`board.h`), power rails, battery voltage
- `components/epd_1in54g`: 200x200 4-colour e-paper driver (from Waveshare's IDF example)
- `src/main.c`: prints chip/PSRAM/battery info and draws a colour test pattern

Build, flash and monitor:

    pio run -t upload -t monitor
