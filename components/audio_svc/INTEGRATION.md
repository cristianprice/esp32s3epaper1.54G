# audio_svc: integration notes (PLAN phase 9)

Branch `feat/audio-core`. The component is complete and builds for the device with zero
warnings. Its portable core is covered by host tests. Nothing is wired into `main.c`, REST,
MCP or the web app yet. That is the integrating agent's job, described here. It has **not**
run on the board: every item in "Board tests" below still needs a human to listen.

## Files

| File | Role |
|---|---|
| `include/audio_svc.h` | Public API: start, record, play (file, buffer, base64), pause/resume/stop, volume, mic gain, beeps, alerts, live listen, state |
| `audio_svc.c` | Device side. The `audio` task owns I2S, the ES8311 codec and NVS writes. The `audio_io` worker handles SD files, decoding and the WAV writer |
| `au_core.h`, `au_*.c` | Portable core: SPSC ring, WAV reader/writer/repair, MP3 (libhelix), resampler, mixer, meter, beeps, names, base64 |
| `au_port.h`, `port_idf.c`, `port_posix.c` | Platform hooks: sd_service and PSRAM on the device, a folder and malloc on the host |
| `idf_component.yml` | `espressif/esp_codec_dev ~1.5.11`, `chmorgan/esp-libhelix-mp3 1.0.3` (fetched into `managed_components/` on the first build) |
| `test/host/audio_svc/` | `make test`: ASan/UBSan suite and a TSan ring stress test. MP3 fixtures are made with ffmpeg in `/tmp` |

## main.c

```c
#include "audio_svc.h"
...
err = board_i2c_init();          // the codec uses board_i2c_bus()
...
err = sd_service_start();
...
// After sd_service_start(): shutdown hooks run in reverse order, so the audio hook (stop the
// recording, patch the WAV header) runs before the SD card is flushed and unmounted.
// After nvs_init() and net_services_tz_init() (recording names use local time).
err = audio_svc_start();
if (err != ESP_OK) {
    ESP_LOGE(TAG, "audio: %s", esp_err_to_name(err));
}
...
ESP_ERROR_CHECK(device_api_register_rest());   // + audio REST routes (below)
```

Add `audio_svc` to `REQUIRES` in `src/CMakeLists.txt`, and in `device_api`, `mcp_tools` and
`web_ui` if they call it.

At start, `audio_svc_start()`:

- allocates its PSRAM rings and buffers;
- loads its NVS settings;
- starts both tasks;
- registers the `"audio"` shutdown hook and an `sd_service_on_event` listener;
- repairs a recording that a power loss interrupted. The NVS key `rec_open` names that file.

The codec stays unpowered until it is first used: GPIO42 stays high.

### Alert wiring (integrator)

Call `audio_svc_alert(ev)` from these places. It never blocks, and the audio side does
nothing if the event is disabled or a recording is running.

| Event | Where to call it |
|---|---|
| `AUDIO_ALERT_MCP_COMMAND` | `mcp_server`, once per `tools/call`. Missing hook: `mcp_server` has no per-call callback. Add one, or call it at the top of each tool handler. Off by default |
| `AUDIO_ALERT_BATTERY_20`, `_10` | `sys_info`, when the battery percent crosses 20 or 10 going down, on battery only. Use hysteresis: re-arm at +3 %. Missing hook: `sys_info` has no threshold callback |
| `AUDIO_ALERT_SD_INSERTED`, `_REMOVED` | An `sd_service_on_event()` listener, which can be in `main.c` |
| `AUDIO_ALERT_WIFI_CONNECTED`, `_LOST` | `net_services_on_wifi()`, or a wrapper listener passed to `wifi_manager_start()`, on STA got-IP and STA lost |
| `AUDIO_ALERT_TRAP_SENT` | The trap sender (phase 10) |

## sdkconfig.defaults

- `CONFIG_HTTPD_WS_SUPPORT=y` is already set and is needed for `/api/audio/live`.
- `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY=y` is already set. The `audio_io` worker stack
  is in PSRAM.
- Optional: esp_codec_dev compiles drivers for every codec by default. Only the ES8311 is
  used. The linker already drops the unused drivers (esp_codec_dev adds 12 KB in total), so
  this only saves build time.

  ```
  CONFIG_CODEC_ES7210_SUPPORT=n
  CONFIG_CODEC_ES7243_SUPPORT=n
  CONFIG_CODEC_ES7243E_SUPPORT=n
  CONFIG_CODEC_ES8156_SUPPORT=n
  CONFIG_CODEC_ES8374_SUPPORT=n
  CONFIG_CODEC_ES8388_SUPPORT=n
  CONFIG_CODEC_ES8389_SUPPORT=n
  CONFIG_CODEC_TAS5805M_SUPPORT=n
  CONFIG_CODEC_AW88298_SUPPORT=n
  CONFIG_CODEC_ZL38063_SUPPORT=n
  CONFIG_CODEC_CJC8910_SUPPORT=n
  ```

  Delete `sdkconfig.esp32s3epaper154g` after editing so that these apply. The build check
  below used the defaults, with all codecs.
- Leave `CONFIG_CODEC_I2C_BACKWARD_COMPATIBLE` off. The codec then uses the new
  `i2c_master` bus handle from `board_i2c_bus()`.

## Design decisions

- **Output rate.** The I2S is reconfigured for each file to the file's own rate whenever
  the ES8311 table has it: 8, 11.025, 12, 16, 22.05, 24, 32, 44.1 or 48 kHz. That means no
  resampling for normal files. Any other rate is resampled linearly to 48 kHz (or 16 kHz if
  the source is below 16 kHz).
- **Mono output.** The ES8311 has one DAC, so stereo is mixed down to mono and written to
  both I2S slots, as 16-bit at 2 channels like the vendor example.
- **Microphone.** The codec is opened with 2 channels. The ES8311 ADC is on the left slot
  (`no_dac_ref = true` leaves the right slot empty), so the code uses `MIC_SLOT 0`.
- **Volume.** Volume is applied in software, 0..100 in 0.5 dB steps (100 = 0 dB, 1 = -49.5
  dB, 0 = mute). The codec's hardware output volume is fixed at `HW_OUT_VOL 85` (esp_codec_dev
  scale) with `pa_gain 6` from the vendor's `board_cfg.txt`.
- **Beeps.** Beep gain = volume dB + `beep_level_db`, which defaults to -6 and ranges from
  -40 to +6.
- **Codec power.** `es8311_codec_new()` writes the codec registers when it is created, so
  the codec is recreated on each power-up:
  - Output ends: `esp_codec_dev_close()` after 300 ms (amplifier off).
  - Idle for 5 s: codec objects and I2S channels deleted, GPIO42 high (rail off).
  - The next sound or recording powers it up again. That takes about 30 ms (an estimate:
    20 ms of rail settling plus I2C setup; measure it on the board).
- **Amplifier during capture.** `es8311_enable()` switches the amplifier on in BOTH mode
  whatever the direction. After opening the microphone, `audio_svc` drives PA_CTRL low
  again, so the speaker is off while recording or monitoring.
- **MP3.** MPEG-1 and MPEG-2 Layer III are supported (32/44.1/48 and 16/22.05/24 kHz).
  libhelix 1.0.3 is built with the 12-bit sync word, so **MPEG 2.5 (8/11.025/12 kHz MP3) is
  not supported**. Those files get `ESP_ERR_NOT_SUPPORTED`. They are rejected before
  libhelix sees them, because libhelix trusts headers blindly.
- **Busy rule.**
  - Recording and monitoring exclude playback.
  - `force` on play stops a recording (finalised) or a monitoring session.
  - `force` on record or live-open stops a playback.
  - A new `play` replaces the current playback without `force`.
- **Crash-safe recordings.**
  - The header is written first with placeholder sizes (0xFFFFFFFF).
  - Every 2 s it is patched with the real size and `sd_sync()`ed. That also updates the FAT
    directory size.
  - At stop it is finalised and the NVS marker is cleared.
  - After a power loss or card pull, the marker remains. The file is repaired from its size
    at the next boot or card insert.
- **NVS (namespace `audio`).** Keys: `vol`, `mic`, `alerts` (bitmask), `beep_db`,
  `rec_open`. All writes happen in the `audio` task, which has an internal stack:
  - volume and mic gain are saved 2 s after the last change, and only while idle or paused,
    so a flash write never interrupts playback;
  - alert settings are saved at once.

## REST (device_api) — suggested shapes

Every handler only calls the API. Waits are bounded by `AUDIO_CMD_TIMEOUT_MS` (10 s):

- a stop that finalises a recording takes up to about 1 s;
- a play with `save_as` first writes up to 1.5 MB to the card;
- a normal play prefills 250 ms. Map `esp_err_t` to HTTP as follows:

| Error | HTTP status |
|---|---|
| `ESP_ERR_INVALID_STATE` | 409 "busy" |
| `ESP_ERR_NOT_FOUND` | 404 |
| `ESP_ERR_NOT_SUPPORTED` | 415 |
| `ESP_ERR_INVALID_RESPONSE` | 503 "no SD card" |
| `ESP_ERR_INVALID_ARG` | 400 |
| `ESP_ERR_INVALID_SIZE` | 413 / 507 |

Use `audio_svc_err_str()` for the message.

| Method and path | Body | Call | Response |
|---|---|---|---|
| `GET /api/audio` | | `audio_svc_get_state()` + `audio_svc_get_alerts()` | state JSON (below) |
| `POST /api/audio/record` | `{rate?, max_seconds?, path?, gain?, force?}` | `audio_svc_record_start()` | `{ok, path}` |
| `POST /api/audio/record/stop` (or `/stop` while recording) | | `audio_svc_record_stop()` | `{path, duration_ms, size}` |
| `POST /api/audio/play` | `{path, force?}` | `audio_svc_play_file()` | `{ok}` |
| `POST /api/audio/pause`, `/resume`, `/stop` | | `audio_svc_pause/resume/stop()` | `{ok}` |
| `POST /api/audio/volume` | `{volume}` | `audio_svc_set_volume()` | `{ok, volume}` |
| `POST /api/audio/mic_gain` | `{gain}` (dB 0..42) | `audio_svc_set_mic_gain()` | `{ok}` |
| `POST /api/audio/beep` | `{pattern?, freq?, ms?, count?}` | `audio_svc_beep()` | `{ok}` |
| `GET /api/audio/alerts` | | `audio_svc_get_alerts()` | `{events:{mcp_command:false, battery_20:true, ...}, beep_level_db}` |
| `POST /api/audio/alerts` | same shape (partial allowed) | `audio_svc_set_alerts()` | `{ok}` |
| `GET /api/audio/live` | WebSocket | see below | binary frames |

The recordings list needs no new code: `GET /api/sd/list?path=/recordings`. Download, delete
and rename use the existing SD endpoints.

State JSON (`audio_state_t` → JSON):

```json
{"mode":"playing","path":"/music/a.mp3","source":"file","format":"mp3","rate":44100,
 "src_rate":44100,"src_channels":2,"elapsed_ms":12340,"duration_ms":215000,"bytes":0,
 "peak_db":-6.1,"rms_db":-18.4,"level":69,"volume":70,"mic_gain_db":30,"live":false,
 "live_frames":0,"live_dropped":0,"underruns":0,"overruns":0,"powered":true,
 "last_error":"","last_recording":{"path":"/recordings/rec-20261221-154000.wav",
 "duration_ms":5000,"size":160044},
 "alerts":{"events":{...},"beep_level_db":-6}}
```

Poll it every 200 ms while the Audio tab is open: it is a mutex-guarded copy and costs
nothing.

### WebSocket `GET /api/audio/live`

Register an `httpd_uri_t` with `.is_websocket = true` through `http_server_register()`. The
struct is copied.

Set `.handle_ws_control_frames = true` to see CLOSE frames.

1. **Handshake** (`req->method == HTTP_GET`):
   - esp_http_server has already sent the `101 Switching Protocols` reply before the handler
     runs (`httpd_uri.c`), so the handler cannot answer 409.
   - Call `audio_svc_live_open(force_from_query, &id)`.
   - On `ESP_ERR_INVALID_STATE` (busy: playing, or another listener), send a text frame
     `{"error":"busy"}`, then a CLOSE frame, and return.
   - The page can check `GET /api/audio` first (`mode`, `live`) and show "busy" itself.
   - Otherwise remember `fd = httpd_req_to_sockfd(req)` and start a **sender task**. It
     may use a PSRAM stack: sockets only, no NVS.
2. **Sender loop:**
   ```c
   int16_t f[AUDIO_LIVE_FRAME_SAMPLES * 2];   // two frames per message = 40 ms, 25 msgs/s
   while (audio_svc_live_read(id, f, 200) == 1 && audio_svc_live_read(id, f + 320, 200) == 1) {
       httpd_ws_frame_t ws = { .type = HTTPD_WS_TYPE_BINARY, .payload = (uint8_t *)f, .len = sizeof(f) };
       if (httpd_ws_send_data(http_server_handle(), fd, &ws) != ESP_OK) break;   // client gone
   }
   audio_svc_live_close(id);
   ```
   `audio_svc_live_read()` returns 0 on a timeout (keep waiting, check that the socket is
   still alive) and -1 when the session was closed or replaced (exit).
3. **Client close.** In the WS data handler, on `HTTPD_WS_TYPE_CLOSE`, call
   `audio_svc_live_close(id)`. The sender then exits on -1.
4. **Format.** 16 kHz, mono, s16 little-endian, 640 bytes per 20 ms. The page plays it with
   an AudioWorklet or a ScriptProcessor and about 200 ms of jitter buffer.
5. **Backpressure.** A slow client never stalls the recording: the audio task drops frames
   when the 12-frame ring is full. `live_dropped` counts them.

## MCP tools (mcp_tools) — suggested

The handlers run in the http_server or mcp task. Both have internal stacks, so the blocking
API calls are fine.

| Tool | Arguments | Call / result |
|---|---|---|
| `audio_status` | — | state JSON as above |
| `audio_record_start` | `rate` (int, default 16000), `max_seconds` (int), `path` (string, `.wav`), `gain_db` (0..42), `force` (bool) | `{path}` |
| `audio_record_stop` | — | `{path, duration_ms, size}` |
| `audio_play` | `path` **or** `data` (base64 WAV/MP3, ≤ 1.5 MB decoded), `save_as` (string), `force` | `audio_svc_play_file()` / `audio_svc_play_base64(data, strlen(data), save_as, force)` |
| `audio_pause`, `audio_resume`, `audio_stop` | — | |
| `audio_set_volume` | `volume` 0..100 | |
| `audio_list_recordings` | — | `sd_list("/recordings")`: name, size, mtime, and duration = (size-44)/(rate*2) after reading the 44-byte header (or omit it) |
| `audio_beep` | `freq` (Hz), `ms`, `count`, `pattern` (single/double/rising/falling) | `audio_svc_beep()` |
| `audio_set_alerts` | `events` object {name: bool}, `beep_level_db` | `audio_svc_set_alerts()`; parse names with `audio_svc_alert_parse()` |

`sd_read` already returns a recording as base64.

`audio_play` with `data` peaks at about 3.5 MB of PSRAM: the 2 MB request plus up to 1.5 MB
decoded. The decoded buffer is freed when playback ends.

## Web Audio tab — needs

- **Record.** Rate select (8/16/22.05/44.1 kHz), optional max seconds, Record/Stop button, a
  timer from `elapsed_ms`, and a level bar from `level` (0..100). Poll `/api/audio` every
  200 ms.
- **Recordings list** from `/api/sd/list?path=/recordings`, with these actions per file:
  - play on the device: `POST /api/audio/play`;
  - play in the browser: `<audio src="/api/sd/file?path=...">`. Range support matters for
    seeking;
  - download, delete and rename through the SD endpoints.
- **Now-playing bar.** Path, `elapsed_ms`/`duration_ms`, pause/resume/stop, and a volume
  slider (`POST /api/audio/volume`, debounced about 200 ms).
- **Listen button.** WebSocket `/api/audio/live`, 16 kHz PCM through WebAudio at about
  200 ms buffering, with a level meter computed in JS from the frames. Show "busy" when the
  first message is `{"error":"busy"}`.
- **Alerts card.** A checkbox per event, a beep-level slider (-40..+6 dB) and a Test button
  (`POST /api/audio/beep`).
- **Errors.** Show `last_error` and the HTTP error text (busy, no SD card, unsupported
  format).

## Memory

| What | Where | Size |
|---|---|---|
| Static `.bss`/`.data` (audio_svc + esp_codec_dev + libhelix tables) | internal | +896 B `.bss`, +672 B `.data` (640 B is libhelix's writable tables) |
| I2S driver code placed in IRAM/DIRAM | internal | +1.3 KB DIRAM `.text` |
| `audio` task stack | internal | 4608 B (NVS writes, codec I2C) |
| `audio_io` task stack | PSRAM | 6144 B |
| Queues/semaphores/TCBs | internal (queue storage in PSRAM) | ~1 KB |
| I2S DMA (TX + RX, 4 × 256 frames × 4 B each), only while the codec is powered | internal (DMA) | ~8 KB |
| esp_codec_dev objects + I2C device, only while powered | internal | < 1 KB |
| Rings: play 64 KB, recording 256 KB, live 32 KB (51 frames of 20 ms, about 1 s) | PSRAM | 352 KB |
| Work buffers (blocks, 16 KB I/O chunk) + 5 KB context | PSRAM | ~26 KB |
| libhelix decoder (malloc routed to PSRAM by compile definitions in our CMakeLists), only while an MP3 plays | PSRAM | ~28 KB |
| au_src buffers (8 KB MP3 input, PCM, resample) while playing | PSRAM | ~32 KB |
| MCP `data` buffer while it plays | PSRAM | ≤ 1.5 MB |

Image size: +114.9 KB, from 1,179,309 B to 1,294,213 B with the component linked and every
API function referenced. The growth by archive:

| Archive | Size |
|---|---|
| libhelix | 33.5 KB |
| audio_svc | 23.1 KB |
| I2S driver | 17.4 KB |
| esp_codec_dev | 12.2 KB |
| libm (powf, log10, sinf) | 9.0 KB |
| hal | 5.1 KB |
| esp_hw_support | 2.2 KB |
| main executable (build check stub and version) | 10 KB |

While the component is present but not called from main.c, the image is unchanged
(1,179,309 B).

Static internal DIRAM: +2.9 KB (131,667 → 134,575 B).

## Tasks

| Task | Stack | Caps | Prio | Does |
|---|---|---|---|---|
| `audio` | 4608 | internal | 6 (above httpd 5) | commands, codec I2C, I2S read/write (blocking DMA writes of 256 frames), volume/beep mix, meter, live frames, NVS |
| `audio_io` | 6144 | PSRAM | 4 | SD reads + WAV/MP3 decode into the play ring; recording ring → WAV, header checkpoints; repair |

Neither task is pinned. If MP3 at 48 kHz stutters while Wi-Fi is busy, pin `audio` to core 1.
The log line "codec off (audio task stack free N)" reports the stack high-water mark at every
power-down. Check it on the board.

## Board tests for phase 9 (what to listen for)

Copy test files to the card first. Use a 44.1 kHz stereo MP3 (CBR 128k), a VBR MP3, a 48 kHz
WAV, a 22.05 kHz mono WAV and an 8-bit 11.025 kHz WAV.

1. **Boot.** The log shows `audio: started: volume 70, mic gain 30 dB ...`. No codec I2C
   errors. GPIO42 stays high and the speaker is silent with no hiss.
2. **Beep** (`POST /api/audio/beep {}`): one clean 1 kHz beep. No click at the start or end,
   and no hum after it. About 5 s later the log shows `codec off`.
3. **Patterns:**
   - `double`: two beeps of the same pitch.
   - `rising`: three tones going up.
   - `falling`: three tones going down.
   - `count: 3`: three repeats.
4. **Volume.** Play the MP3 at volume 70, then 100, then 30. The change is audible in about
   half a second. The steps sound even, with no distortion at 100. Volume 0 is silent.
   `HW_OUT_VOL` (85) can be tuned if 100 is too quiet or distorts.
5. **WAV and MP3 playback.**
   - Each test file plays at the right pitch and speed. That catches a wrong I2S rate or
     slot setup.
   - It plays to the end without crackles. `underruns` stays 0 in `GET /api/audio`.
   - Stereo files keep both channels' content, mixed to mono.
   - `elapsed_ms` advances and `duration_ms` is right: within about 2 % for CBR and exact
     for VBR with a Xing header.
6. **Pause, resume, stop.** Pause is silent with no buzz, resume continues at the same
   place, and stop ends it at once.
7. **Recording.**
   - Record 10 s at 16 kHz while speaking. `level` moves while you talk, and the speaker
     stays silent (amplifier off during capture).
   - Stop it, play it on the device and download it. The voice is clear, not too quiet and
     not clipped. If it is too quiet, raise `mic_gain` (0..42, 6 dB steps).
   - If it is silent, the microphone is on the right slot: set `MIC_SLOT 1`.
   - Repeat at 44.1 kHz and at 8 kHz.
8. **max_seconds 5.** The recording stops by itself and its duration is about 5000 ms.
9. **Power loss mid-recording.** Start a recording, wait 5 s, then pull USB and battery or
   hold PWR. After boot the log shows `header repaired` and the file plays to the cut point.
10. **Live listen.** Open `/api/audio/live` in the web page.
    - Speech is heard in the browser with about 0.3 s of delay, without gaps, for 10 minutes.
      `live_dropped` stays at or near 0.
    - Start a recording while listening: listening continues and the file is correct.
11. **Busy rule.**
    - Play while recording gives 409 busy. With `force`, the recording is finalised and the
      playback starts.
    - Record while playing gives busy.
    - A beep during playback is mixed in without stopping the music.
    - A beep during recording is refused or skipped.
12. **MCP data.** `audio_play` with a ~1 MB base64 MP3 and `save_as`. It plays, and the file
    then exists on the card.
13. **Alerts.** Insert and remove the SD card: a rising beep, then a falling one, once the
    integrator has wired them. Wi-Fi connect and lose: rising and falling. Turn an event off
    and it is silent.
14. **Amplifier off when idle.** After playback, no hiss within about 0.5 s. The board's idle
    current drops after about 5 s, when the rail turns off.

## Open questions / risks

- **I2S framing** has not been heard on the board. Duplex on one port and the mic on the
  left slot both mirror the vendor's 07_Audio_Test. esp_codec_dev resolved to 1.5.11 here;
  the vendor used 1.3.6. Tests 5 and 7 cover both.
- **Worker timeouts.** If the `audio_io` worker misses a deadline (open phase over 8 s, or
  a stop not finished within 3 to 5 s), it is told to stop. New play or record commands then
  return busy until it has finished. Its job data and buffer are never reused while it
  runs.
- **PA polarity.** GPIO46 high enables the amplifier (`pa_reverted = false`, as in the
  vendor's codec_board). If there is no sound but the log is clean, try `pa_reverted = true`.
- **MPEG 2.5 MP3** (8/11/12 kHz) is unsupported. The error is clean.
- **Live listen during a 44.1 kHz recording** is resampled to 16 kHz with linear
  interpolation, without a low-pass filter. There is a little aliasing, which is fine for
  monitoring.
- **Stalled card.** If the SD card stalls for more than about 8 s at 16 kHz (3 s at 44.1
  kHz), blocks are dropped and `overruns` counts them. The recording never blocks the I2S.
- **Missing hooks in shared components.** These are listed under alert wiring: an MCP
  per-call hook and a battery-threshold callback in `sys_info`. `http_server` has no
  WebSocket helper; plain `httpd_ws_*` calls on `http_server_handle()` are enough.

## README text (for the integrator)

> **Audio.** Records the on-board microphone to `/sdcard/recordings/rec-YYYYMMDD-HHMMSS.wav`
> (16-bit mono, 8–48 kHz). Plays WAV and MP3 (MPEG-1/2 Layer III) from the SD card or sent
> over MCP (`audio_play` with base64 `data`, optional `save_as`). Supports pause, resume,
> stop and volume (saved). Live listen in the browser over WebSocket `/api/audio/live`
> (16 kHz PCM). Alert beeps for events, each switchable. Recording and playback exclude each
> other (`force` overrides). Recordings survive a power cut: the header is repaired at the
> next boot.
