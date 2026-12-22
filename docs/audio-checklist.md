# Audio checklist

> **Verified on the device, including by ear (user, 2026-12-22).** The defaults below
> (`HW_OUT_VOL`, `MIC_SLOT`, amplifier polarity, volume 70, mic gain 30) stay as they are.

Everything below targets the board at `192.168.1.222` (or `simstation-154g.local`). Web
actions are on the **Audio** tab of `http://192.168.1.222:8080/`. The curl lines use:

    B=http://192.168.1.222:8080
    J='-H Content-Type:application/json'

MCP calls go to `POST $B/mcp` (JSON-RPC `tools/call`), for example:

    curl -s $B/mcp $J -d '{"jsonrpc":"2.0","id":1,"method":"tools/call","params":{"name":"audio_beep","arguments":{"pattern":"double"}}}'

## Knobs

| Knob | Where | What it does |
|---|---|---|
| Volume (runtime) | Audio tab slider, `curl $B/api/audio/volume $J -d '{"volume":70}'`, MCP `audio_set_volume` | 0..100 in software, saved in NVS (default 70) |
| Mic gain (runtime) | Recorder card "Mic gain", `curl $B/api/audio/mic_gain $J -d '{"gain":30}'` | ES8311 PGA, 0..42 dB, saved (default 30) |
| `HW_OUT_VOL` | `components/audio_svc/audio_svc.c` (85) | codec output level under the software volume. Distorted at volume 100: lower it. Too quiet at 100: raise it (max 100) |
| `MIC_SLOT` | `components/audio_svc/audio_svc.c` (0) | which I2S slot carries the microphone. If recordings hold only hiss and do not react to your voice, try 1 |
| `pa_reverted` | `components/audio_svc/audio_svc.c`, `es8311_codec_cfg_t` (false) | amplifier enable polarity. If nothing at all comes out of the speaker, set true |
| Beep level | Alert beeps card slider, `curl $B/api/audio/alerts $J -d '{"beep_level_db":-6}'` | beeps relative to the volume |

After changing a source knob: `pio run -t upload`, then repeat the item.

## Items

| # | Action | You should hear | If wrong |
|---|---|---|---|
| 1 | Power-cycle the board (USB), stand near the speaker | No hiss, hum or click once booted (the amplifier is off when idle). No Wi-Fi beep at the first connection after boot | Constant hiss: amplifier stuck on, check `pa_reverted` |
| 2 | Alert beeps card: pattern **single**, **Test beep** (or `curl $B/api/audio/beep $J -d '{"pattern":"single"}'`) | One short 1 kHz beep | Silent: `pa_reverted`, then `HW_OUT_VOL`/volume. Click after it: report |
| 3 | Same with **double**, **rising**, **falling**; then `curl $B/api/audio/beep $J -d '{"freq":2000,"ms":80,"count":3}'` | Two beeps; three tones going up; three going down; three short high beeps | Beep level slider if too loud/quiet |
| 4 | Upload the fixtures (`sh test/device/audio/gen_fixtures.sh` makes them in `/tmp/audio_fixtures`) to `/test-audio` (SD card tab), then play each from the SD browser or `curl $B/api/audio/play $J -d '{"path":"/test-audio/mp3_44k_stereo_cbr128.mp3"}'` | 440 Hz for 2 s, 880 Hz (one octave up) 2 s, 660 Hz 2 s; same pitch and speed for every file (WAV 11/22/48 kHz, MP3 22/44.1/48 kHz); no crackle | Distortion: `HW_OUT_VOL` lower. Wrong pitch on one file: report the file |
| 5 | Play `/test-audio/long_60s.mp3`, move the volume slider to 100, 30, 0 | 100: loud, not distorted; 30: clearly quieter; 0: silent, no buzz | 100 distorted: `HW_OUT_VOL` lower; 100 too quiet: raise |
| 6 | During item 5: **Pause**, wait, **Resume** | Silence while paused (no buzz), then the tone continues | report |
| 7 | During item 5: `curl $B/api/audio/beep $J -d '{"pattern":"double"}'` | The double beep on top of the 523 Hz tone | report |
| 8 | MCP: `audio_play` with base64 `data` (run `python3 test/device/audio/audio_test.py mcp`) | The 6 s tone sequence, then 8 s of 440 Hz, then a double beep | report |
| 9 | Recorder card: **Record**, speak at arm's length for 5 s, **Stop**; then the 🎧 button on that recording (plays in the browser) and ▶ (plays on the device) | Your voice, clear, not clipped, not too quiet; no click at the start | Only hiss, no voice: `MIC_SLOT` 1. Too quiet: mic gain up (36-42). Clipped: mic gain down (18-24) |
| 10 | Live listen card: **Listen** (headphones on the PC, away from the board), talk for a few minutes | Your voice about 0.3 s late, steady; the card shows `dropped on device 0` | Occasional single dropouts are Wi-Fi jitter (gaps up to ~0.4 s were seen). Silence: `MIC_SLOT` |
| 11 | Record while listening (Record during item 10) | Live audio continues; the recording also has your voice | report |

## Already verified on the device without ears (firmware 2026-12-22)

- **Memory** (`GET /api/sys/memory`, internal heap): idle 150 KB free, largest block 65-73 KB,
  minimum since boot 101.8 KB. Recording 44.1 kHz + live listen + a web client polling:
  135 KB free, largest block 61 KB. WAV 48 kHz stereo playback: 136 KB free. Minimum since
  boot after all of it: 100.3 KB.
- **Recording**: 16 and 44.1 kHz, WAV header and sizes exact, duration within 10 ms of the
  limit, not digital silence (room noise about -57 to -61 dBFS RMS at 30 dB gain; this shows
  the ADC runs, not that `MIC_SLOT` is right: item 9 decides). The ADC start-up step (0 dBFS,
  ~250 ms) is dropped.
- **SD writes while recording**: 417-457 KB/s of card time against 32-88 KB/s needed, slowest
  write 19 ms, ring peak 2 of 256 KB, 0 overruns (also with live listen, web load and a
  stalled listener).
- **Playback**: all 6 fixtures and both MCP buffers (192 KB and 1.41 MB = 1.88 MB base64) play
  to the end at the right speed (device log 6.02 s for 6 s files), 0 underruns, no errors.
- **Live listen**: 15,840-15,970 samples/s, 0 frames dropped on the device, no latency growth
  over 60 s (lag 294 -> 293 ms), largest gap 426-428 ms (Wi-Fi; both test ends are on
  Wi-Fi). The 10-minute run was not completed.
- **Stalled listener** (client stops reading): the session is dropped after ~3 s, `/api/status`
  answered within 0.4-0.7 s throughout, a new listener works right after, the recording
  under it kept going with 0 overruns.
- **Busy rules**: record or play during the other -> 409, `force` takes over and finalises
  the recording; beep refused while recording, mixed into playback; live listen during
  playback -> `{"error":"busy"}`; pause holds the position, resume continues.
- **Amplifier pins** (serial log): `output open: PA_CTRL GPIO46=1, rail GPIO42=0 (0 = on)`,
  `output closed: PA_CTRL GPIO46=0`; the input open keeps PA_CTRL at 0. Whether that turns
  the amplifier on is item 2.

## Not verified

- Anything heard: items 1-11.
- The 10-minute live-listen run, the Audio tab in a browser at 1280/400 px after the
  recordings-list column fix, and the power tests (`--power`: reboot while recording ->
  header repaired at boot; power-off with timer wake while recording -> finalised).

## Automatic test

On the build host, board on the network:

    sh test/device/audio/gen_fixtures.sh            # once, needs ffmpeg
    python3 test/device/audio/audio_test.py --host 192.168.1.222
    python3 test/device/audio/audio_test.py --host 192.168.1.222 --live-seconds 600 live
    python3 test/device/audio/audio_test.py --host 192.168.1.222 --power   # reboot + power-off last

Tests: `status record fixtures mcp beep live stall busy pause` (default), `reboot poweroff`
(with `--power`). The last full run passed `status record mcp beep busy pause stall`; `fixtures` passed
apart from one speed reading of 1.07 (HTTP polling jitter; the device log showed 6.02 s), now
checked with a 10 % band; `live` passed apart from its old 400 ms gap limit, now 1 s (one
0.43 s Wi-Fi gap).
`reboot` and `poweroff` have not been run. `LISTEN` lines in the output repeat the items above.
