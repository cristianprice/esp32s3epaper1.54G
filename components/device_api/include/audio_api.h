// Audio (PLAN section 9) for the REST API and the MCP tools: shared JSON builders and the
// /api/audio routes (audio_api.c). Every call only talks to audio_svc; nothing here touches
// I2S or the codec.
//
//   GET  /api/audio                  state (mode, file, position, level, volume, live, alerts)
//   POST /api/audio/record           {rate?, max_seconds?, path?, gain?, force?} -> {ok, path}
//   POST /api/audio/record/stop      -> {ok, recording:{path, duration_ms, size}}
//   POST /api/audio/play             {path, force?}
//   POST /api/audio/pause, /resume
//   POST /api/audio/stop             stops anything; while recording returns the recording
//   POST /api/audio/volume           {volume: 0..100}
//   POST /api/audio/mic_gain         {gain: 0..42 dB}
//   POST /api/audio/beep             {pattern?, freq?, ms?, count?}
//   GET  /api/audio/alerts, POST /api/audio/alerts {events:{name:bool}, beep_level_db}
//   GET  /api/audio/recordings       /recordings with WAV durations
//   GET  /api/audio/live             WebSocket: binary 40 ms messages (2 x 20 ms frames) of
//                                    16 kHz mono s16le; {"error":"busy"} text + close if busy.
//                                    ?force=1 takes over from a playback or another listener.
//
// Per board: without audio hardware (board_caps()->audio false, the GEEK) the REST routes stay
// registered but answer 501 {"error": "not available on this board"}; the WebSocket answers
// {"error":"not available on this board"} and closes. The JSON helpers below still work there
// (they report the stub's idle state).
#pragma once

#include <stddef.h>
#include "audio_svc.h"
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Registers the routes above on the HTTP server (once, at start) and, on audio boards, creates
// the live-listen sender task. ESP_ERR_NO_MEM if that task or its buffers cannot be created,
// else the first route registration error.
esp_err_t device_api_register_audio_rest(void);

// audio_svc_get_state() + alerts as JSON.
cJSON *api_audio_state_json(void);
// {events:{mcp_command:false, ...}, beep_level_db}
cJSON *api_audio_alerts_json(void);
// Applies {events:{name:bool,...}, beep_level_db} (both optional, partial allowed).
esp_err_t api_audio_set_alerts(const cJSON *in, char *msg, size_t len);
// {pattern, freq, ms, count} (all optional) -> beep; checks ranges.
esp_err_t api_audio_parse_beep(const cJSON *in, audio_beep_t *out, char *msg, size_t len);
// {path, duration_ms, size[, error]}
cJSON *api_audio_rec_json(const audio_rec_result_t *r);
// {path:"/recordings", recordings:[{name, path, size, modified, mtime, rate, duration_ms,
// recording}], total}; an absent folder is an empty list.
esp_err_t api_audio_list_recordings(cJSON **out);
// Stops whatever runs; while recording also fills *rec (and sets *was_recording).
esp_err_t api_audio_stop(audio_rec_result_t *rec, bool *was_recording);
// HTTP status line for an audio_svc error (409 busy, 415 unsupported, 503 no card, ...).
const char *api_audio_http_status(esp_err_t err);

#ifdef __cplusplus
}
#endif
