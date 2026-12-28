# Handoff: `int/audio` (PLAN phase 9, audio)

Branch `int/audio`, from `main` at d1609ea. It merges `feat/audio-core` (ea645b1) with
`--no-ff` and wires it in. It builds with zero warnings. **Nothing here has run on the
board.** The test script was dry-run against a local mock only for `status` and `live`.
Its WAV checker was also run on synthetic data.

## What was wired

| Piece | Where |
|---|---|
| Start-up | `src/main.c`: `audio_svc_start()` right after `sd_service_start()`, so its shutdown hook (finish the recording) runs before the SD unmount |
| REST | new `components/device_api/audio_api.c` + `include/audio_api.h`: `GET /api/audio`, `POST /api/audio/{record,record/stop,play,pause,resume,stop,volume,mic_gain,beep}`, `GET`/`POST /api/audio/alerts`, `GET /api/audio/recordings` (extra: `/recordings` with rate and duration from the WAV header), WebSocket `GET /api/audio/live` |
| MCP | new `components/mcp_tools/mcp_audio.c` + `include/mcp_audio.h`: `audio_status`, `audio_record_start`, `audio_record_stop`, `audio_play` (`path` or base64 `data`, `save_as`, `force`), `audio_pause`, `audio_resume`, `audio_stop`, `audio_set_volume` (+ `mic_gain_db`), `audio_list_recordings`, `audio_beep`, `audio_set_alerts` |
| Web | new `components/web_ui/web/js/50_audio.js` and `web/css/50_audio.css`: recorder (rate, stop-after, mic gain, timer, level meter), now-playing bar (pause/resume, stop, volume, debounced 200 ms), live listen (WebSocket + AudioWorklet in secure contexts, ScriptProcessor on plain `http://`, 200 ms jitter buffer, drops back to 200 ms above 600 ms, level meter, samples/s and device drop count), alert settings with a test button, recordings list (play on the device, play in the browser through one shared `<audio>` on `GET /api/sd/file`, download, rename, delete). Busy (409) asks whether to retry with `force` |
| Alerts | MCP command (`mcp_server` per-call hook; the `audio_*` tools themselves are skipped), battery 20 % / 10 % (`sys_info` callback), SD inserted/removed (`sd_service_on_event` listener in `main.c`, silent during power-off), Wi-Fi connected/lost (wrapper around `net_services_on_wifi` passed to `wifi_manager_start`, STA-has-IP edges, probes ignored). `trap_sent` is left to phase 10 |
| README | Status row, Web app bullet, new `## Audio` section, Components row, Changes entry |

### Live listen design

- The handshake handler calls `audio_svc_live_open(force)` (`?force=1`). On an error it sends
  `{"error":"busy"}` (or the error text) as a text frame, then a CLOSE, then closes the socket.
  The 101 has already gone out at that point, so a 409 is impossible.
- On success the session id becomes the socket's `sess_ctx`. Its `free_ctx` calls
  `audio_svc_live_close(id)`, so the audio session ends whenever the socket goes away (close
  frame, TCP reset, LRU purge).
- One parked sender task, `audio_ws` (3 KB stack in PSRAM, prio 5), reads two 20 ms frames
  and sends them as one 1280-byte binary message, 25 messages/s. Each send goes through
  `httpd_queue_work()`, so it runs in the server task. There it first checks that the fd
  still carries the same session id (a closed fd may be reused), then sends, then bumps the
  socket's LRU counter. Without that bump, a send-only socket would be the first one purged
  when all 7 sockets are in use.
- When no frame arrives for 200 ms, the sender checks that the socket is still alive.

## Shared files touched

| File | Change | Lines |
|---|---|---|
| `src/main.c` | 3 includes; 4 small static functions (SD, battery, MCP and Wi-Fi alert sources); `audio_svc_start()` + 3 hook registrations after `sd_service_start()`; `on_wifi` instead of `net_services_on_wifi` in `wifi_manager_start()`; 2 registration lines after `web_ui_register()` | +53 / -1 |
| `src/CMakeLists.txt` | `audio_svc` in REQUIRES | 1 |
| `components/device_api/CMakeLists.txt` | `audio_api.c` in SRCS, `audio_svc` in PRIV_REQUIRES | 2 |
| `components/mcp_tools/CMakeLists.txt` | `mcp_audio.c` in SRCS, `audio_svc` in PRIV_REQUIRES | 2 |
| `components/mcp_server/include/mcp_server.h` | `mcp_call_hook_t` + `mcp_server_set_call_hook()` | +7 |
| `components/mcp_server/mcp_rpc.c` | static hook + setter; one call in `do_tools_call()` after the tool is found | +10 |
| `components/sys_info/include/sys_info.h` | `sys_battery_low_cb_t` + `sys_info_on_battery_low()` | +6 |
| `components/sys_info/sys_info.c` | `check_low()` (20/10 %, re-arm at +3 % or on USB, not at the first sample) + 1 call after the cache update | +27 |
| `components/web_ui/web/js/90_later.js` | removed the Audio placeholder line | -2 |
| `tools/build_web.py` | also bundles `web/css/*.css` after `app.css` (name order) | +3 |
| `README.md` | see above | |

### Expected conflicts when merging into main

Main's working tree (phase 12) touches some of the same lines. Keep both sides in each:

- `device_api/CMakeLists.txt` SRCS / PRIV_REQUIRES: `... "display_api.c" "http_sim_api.c" "audio_api.c"`,
  `... ftp_server http_sim audio_svc ... heap lwip`.
- `mcp_tools/CMakeLists.txt` SRCS: `... "mcp_http_sim.c" "mcp_audio.c"`.
- `src/CMakeLists.txt` REQUIRES: `... ftp_server http_sim audio_svc`.
- `90_later.js`: main rewrites the Simulation part. Just delete the `laterTab("audio", ...)`
  line, as here.
- `README.md` Status table and Changes list: keep both rows.
- `main.c` should merge cleanly. The audio registration lines sit after `web_ui_register()`,
  not next to main's `mcp_tools_register_http_sim()`. The audio helpers sit after `nvs_init()`,
  not before `app_main`. Check that `on_wifi` is still the callback passed to
  `wifi_manager_start()`.
- **Layout primitives:** this branch's `app.css` (d1609ea) has no `--ctl-h`, `.stack`,
  `.actions` or card-masonry class. They are defined at the top of `web/css/50_audio.css`:
  - `--ctl-h`, `.stack` and `.actions`, as in main's af7bc8b;
  - card masonry, done the way main's 20ffb3a does it: `main` is the column container. The
    tab sets `view.dataset.tab = "audio"` and clears it in `leave()`. The rules are
    `main[data-tab=audio] { columns: 3 }` (2 below 900 px, 1 below 560 px), children with
    `break-inside: avoid`, and `.wide` with `column-span: all`.

  When merging, delete that block (the first 14 lines), except
  `main[data-tab=audio] { columns: 3; }`: main's default is 2 columns. Everything else in the
  file is scoped to `.au` or uses `au-*` classes.
- **Card layout:**
  - The Recorder, Now playing, Live listen and Alert beeps cards flow in the columns.
    Recordings is a `.wide` card that spans all columns below them.
  - Labels sit above their controls (rate, stop-after, mic gain in one `.row`).
  - The pattern select and the Test button share one `.row`.
  - The number input is 96 px wide.
  - No `overflow-wrap` is used. Long names and paths get an ellipsis, with the full text as
    a `title`.

## sdkconfig

No changes. `CONFIG_HTTPD_WS_SUPPORT` and `CONFIG_SPIRAM_ALLOW_STACK_EXTERNAL_MEMORY` were
already on. The optional `CONFIG_CODEC_*_SUPPORT=n` lines from the core's INTEGRATION.md were
not added: the linker drops the unused codecs anyway. No clean build is needed, but the first
build downloads `espressif/esp_codec_dev` and `chmorgan/esp-libhelix-mp3` into
`managed_components/`.

## Build and memory

`pio run` from clean: **zero warnings** (log `/tmp/int-audio-clean.log` on the host).
Sizes are from `esp_idf_size` on `firmware.map`:

| | d1609ea (main) | int/audio | delta |
|---|---|---|---|
| Image (`Total image size`) | 1,389,909 B | 1,524,225 B | +134,316 B (+9.7 %) |
| `firmware.bin` | 1,390,064 B | 1,524,384 B | +134,320 B |
| Static DIRAM (.text+.data+.bss) | 132,355 B | 135,327 B | +2,972 B |
| of which .bss / .data / .text | 29,480 / 24,320 / 78,555 | 30,440 / 24,992 / 79,895 | +960 / +672 / +1,340 |

Run-time memory (estimates; the core's INTEGRATION.md has the full table):

- **Internal RAM:**
  - `audio` task stack: 4.6 KB.
  - I2S DMA: about 8 KB, only while the codec is powered.
  - Queues and TCBs: about 1 KB.
  - This branch adds the `audio_ws` queue and semaphore (under 200 B) and one small
    `calloc` per live session inside `httpd`.
  - Watch the minimum free internal heap during a live listen combined with an MP3 playback.
- **PSRAM:**
  - Rings: 352 KB (the live ring is now 32 KB; it was 8 KB when this was written).
  - Work buffers: about 26 KB.
  - `audio_io` stack: 6 KB.
  - `audio_ws` stack: 3 KB, plus a 1.3 KB frame buffer.
  - While an MP3 plays: libhelix about 28 KB, decode buffers about 32 KB.
  - MCP `data`: up to 1.5 MB decoded on top of the 2 MB request body.
- **Tasks:**
  - `audio`: internal stack, prio 6.
  - `audio_io`: PSRAM stack, prio 4.
  - `audio_ws`: PSRAM stack, prio 5, parked when nobody listens.
- **Sockets:** a live listener holds 1 of the 7 sockets on 8080. While the Audio tab is open,
  the page also polls `GET /api/audio` every 200 ms over keep-alive.
- **Routes:** 13 REST routes and 1 WebSocket on top of the existing ones. The limit is 112.
- **SD listeners:** this branch uses 3 of the 4 slots (`http_sim`, `audio_svc`, `main.c`). If
  `snmp_sim` adds one, that is the 4th and last. `main.c` logs a warning when no slot is
  left, and SD beeps are then lost.

## Device test (board agent, after merging and flashing)

On the build host, with the board at `$IP`:

```sh
cd test/device/audio
sh gen_fixtures.sh /tmp/audio_fixtures       # ffmpeg: 8 files, 6 s tone sequences + a 60 s MP3
python3 audio_test.py --host $IP             # status record fixtures mcp beep live busy pause
python3 audio_test.py --host $IP --power reboot poweroff   # crash-safe recordings (reboots the board!)
```

Output is `PASS`/`FAIL` lines plus `LISTEN` lines for the person at the board. The exit code
is the failure count. It restores the volume and alert settings at the end, and it leaves its
fixtures in `/sdcard/test-audio`.

| Test | Checks |
|---|---|
| `status` | state JSON shape, alerts present |
| `record` | 5 s at 16 kHz with `max_seconds`: auto-stop; `last_recording` 4.8 to 5.3 s; downloaded WAV has a RIFF/WAVE header, PCM16 mono 16 kHz, data size = file - header, RIFF size = file - 8, duration 4.8 to 5.3 s, and is not digital silence (over 50 % non-zero samples and RMS above 1 LSB). `/api/audio/recordings` lists it with its duration. Then 3 s at 44.1 kHz with an explicit `stop`, which returns the recording. Files saved in `/tmp/audio_test_out` |
| `fixtures` | uploads each WAV/MP3 and plays it with `force`: `duration_ms` 6000 ± 200, wall time 6000 ± 700 ms (a wrong I2S rate shows here), `underruns` 0, no `last_error` |
| `mcp` | `audio_play` with base64 `data` (192 KB) and `save_as`: plays from `buffer` and the file exists. Also `audio_status`, `audio_list_recordings`, `audio_beep`; bad base64 returns a tool error; `audio_record_start`/`stop` |
| `beep` | 4 patterns and a 2 kHz ×3; a bad pattern returns 400; codec `powered=false` about 5 s later |
| `live` | WebSocket for 30 s (`--live-seconds`): measures samples/s (expects 15,200 to 16,300), the largest gap between messages (under 400 ms), the device's `live_dropped` delta (at most 1 per second), frames not all zero, monitoring ends when the socket closes. Then live during a 44.1 kHz recording: about 16 k samples/s and a correct 6 s file |
| `busy` | during playback: record → 409; beep is mixed in; live → `{"error":"busy"}` + close. Record with `force` stops the playback. During recording: play → 409, beep → 409. Play with `force` finalises the recording (header checked) |
| `pause` | pause holds the position, resume continues; volume 100/30/0/back |
| `reboot` (`--power`) | record, then `POST /api/reboot`. `api_reboot()` calls `esp_restart()` directly. The shutdown hooks run only from `power.c` (`board_shutdown_run()`), and nothing uses `esp_register_shutdown_handler`, so the header keeps its placeholder sizes. After the reboot the file must have a valid header and 3 to 6 s of audio (the boot-time repair). The serial log should show `header repaired` |
| `poweroff` (`--power`) | record, then `POST /api/power/off {"wake_after_s":10}`, on USB only. The shutdown hook finalises the file before the card is unmounted; header checked after the wake |

The mock used for the dry run (bundled web page, canned JSON, WebSocket sine) is not in the
repo.

- `status` and `live` passed against it. `record` failed only on mock limits (no
  `max_seconds` auto-stop).
- `fixtures`, `mcp`, `beep`, `busy`, `pause`, `reboot` and `poweroff` have **never run**, so
  expect script bugs on the first board run.
- In the browser, the live path measured about 16,000 samples/s, 0 gaps and a buffer of about
  170 ms, on both AudioWorklet and ScriptProcessor.
- Not exercised at all:
  - the JS resampler (used when the browser refuses a 16 kHz AudioContext);
  - real device timing.

### What the user must listen to or look at

1. **Boot:** no hiss or click from the speaker. The log shows
   `audio: started: volume 70, ...`.
2. **Beeps** (`beep` test, Alerts card → Test beep): single, double, rising and falling sound
   as named. No click at the start or end, no hum afterwards.
3. **Playback quality and volume** (`fixtures`, `pause`):
   - Every fixture plays 440 Hz, then 880 Hz, then 660 Hz at the same pitch, with no crackle.
   - Volume 100 is loud but not distorted, 30 is clearly quieter, 0 is silent.
   - Pause is silent.
4. **Recording audible** (`record`): speak during the 5 s. Play
   `/tmp/audio_test_out/rec-*.wav` on a PC, and play it on the device from the web list. The
   voice must be clear, not clipped and not too quiet.
5. **Live listen latency** (web Audio tab → Listen, on a phone and a PC): speech arrives
   about 0.3 s late with no gaps for several minutes. The card shows the buffer (about
   200 ms), samples/s (about 16000) and the device drops (0 or near it).
6. **Alerts:**
   - Unmount and remount the card on the SD tab (or pull it and put it back): a falling beep,
     then a rising one.
   - Wi-Fi: forget or reconnect gives falling, then rising. At boot, one rising beep when the
     station gets its address. That is expected.
   - Turn an event off in the Alerts card and it is silent.
   - `mcp_command` is off by default. Switch it on and any non-audio MCP tool call beeps.
7. **Web tab layout** at about 1280, 720 and 400 px. It was checked on the mock (3, 2 and 1
   columns): aligned, no horizontal scroll, no console errors.

### Tuning knobs (in `components/audio_svc/audio_svc.c`)

- `HW_OUT_VOL` (85, the esp_codec_dev 0..100 scale): the codec's fixed output level. Lower it
  if volume 100 distorts; raise it if 100 is too quiet. The user volume is applied in
  software in 0.5 dB steps.
- `MIC_SLOT` (0): the I2S slot that carries the ES8311 ADC. Set it to 1 if recordings are
  digital silence (the `record` test fails "not digital silence") while `level` stays 0.
- Mic gain: run time, `POST /api/audio/mic_gain {"gain":0..42}`, default 30 dB.
- If there is no sound but the log is clean, try `pa_reverted = true` (amplifier polarity).

## Known risks

- **The codec and I2S were never heard on this board.** Framing, the mic slot and amplifier
  polarity all copy the vendor example. See the core's INTEGRATION.md, "Open questions".
- **A stalled live listener blocks port 8080.**
  - Every WebSocket send runs in the server task.
  - If a client stops reading while its TCP window is full, `httpd` blocks for up to its send
    timeout (`send_wait_timeout = 10` s in `http_server.c`). The sender then gives up and
    closes the socket. Meanwhile the web app and MCP on 8080 are stalled.
- **The reverse: slow handlers cause live gaps.**
  - The sends queue behind whatever inline handler the server task is running, and the
    device's live ring holds about 1 s (32 KB; 240 ms with the original 8 KB). A handler slower than that gives dropped frames
    (`live_dropped`).
  - Examples: a Wi-Fi scan, an MCP call of the inline kind, a recording stop, and
    `GET /api/audio/recordings`, which reads up to 200 WAV headers.
  - The page polls `/api/audio` at most one request at a time.
  - The fallback is `httpd_ws_send_data_async()` with a dedicated socket write, if that
    shows up in tests.
- **Free-context close.** The session's `free_ctx` calls `audio_svc_live_close()` in the
  server task. That call waits for the audio task, usually for milliseconds and at most
  `AUDIO_CMD_TIMEOUT_MS`.
- **Browser support.**
  - Plain `http://<ip>:8080` is not a secure context, so live listen uses the
    deprecated-but-everywhere ScriptProcessor.
  - `AudioContext({sampleRate: 16000})` is used where supported (Chrome, Firefox, Safari
    14.1+). Elsewhere the page resamples linearly to the context rate.
  - iOS Safari needs the Listen tap, which it gets.
- **Boot beep:** "Wi-Fi connected" fires at every boot (enabled by default in the core).
  Switch it off in the Alerts card if that is unwanted.
- **Battery hook:** it relies on `sys_info`'s USB detection. A wrong `usb=false` on USB at
  a low reading would beep once and then stay armed until +3 %.
- **`audio_play` with `data`:** the 2 MB request cap leaves about 1.45 MB of decoded audio,
  so `AUDIO_MAX_BUFFER` (1.5 MB) cannot quite be reached over MCP.
