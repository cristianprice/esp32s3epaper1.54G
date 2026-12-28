// Audio MCP tools: thin wrappers over audio_svc and the JSON of audio_api.c, so MCP and REST
// behave the same. Handlers run in the http_server or mcp task (internal stacks), so the
// blocking audio_svc calls (bounded by AUDIO_CMD_TIMEOUT_MS) are fine here. Temporary
// audio_state_t / audio_rec_result_t copies (~0.7 KB) go to PSRAM to keep those stacks small.
//
// Per board: on boards without audio the tools are registered as not available
// (mcp_tools_register_array_if), so these handlers never run there.
#include <string.h>
#include "audio_api.h"
#include "audio_svc.h"
#include "board.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "mcp_audio.h"
#include "mcp_tools.h"

static const char *TAG = "mcp_audio";

#define MSG_LEN 192

// Turns an audio_svc error into an MCP tool error: busy names the current mode and hints at
// force, other errors add the service's last_error when there is one. Returns ESP_OK because
// the tool call itself was handled.
static esp_err_t audio_fail(mcp_result_t *res, esp_err_t err, const char *what)
{
    audio_state_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM);
    if (s != NULL) {
        audio_svc_get_state(s);
    }
    if (err == ESP_ERR_INVALID_STATE && s != NULL) {
        mcp_result_error(res, "%s: busy or not possible now (audio is %s). Pass force=true to stop the "
                         "current recording/playback first.", what, audio_svc_mode_name(s->mode));
    } else if (s != NULL && s->last_error[0] && err != ESP_ERR_INVALID_ARG) {
        mcp_result_error(res, "%s: %s (%s)", what, audio_svc_err_str(err), s->last_error);
    } else {
        mcp_result_error(res, "%s: %s", what, audio_svc_err_str(err));
    }
    heap_caps_free(s);
    return ESP_OK;
}

// Tool result = the same state JSON as GET /api/audio.
static esp_err_t state_result(mcp_result_t *res)
{
    cJSON *o = api_audio_state_json();
    if (o == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    mcp_result_json(res, o);
    return ESP_OK;
}

static esp_err_t t_status(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return state_result(res);
}

static esp_err_t t_record_start(const cJSON *args, mcp_result_t *res)
{
    const int rate = mcp_arg_int(args, "rate", AUDIO_REC_DEFAULT_RATE);
    const int max_s = mcp_arg_int(args, "max_seconds", 0);
    const cJSON *gain = cJSON_GetObjectItem(args, "gain_db");
    if (rate < 8000 || rate > 48000 || max_s < 0 || max_s > 24 * 3600) {
        return mcp_result_error(res, "rate must be 8000..48000 and max_seconds 0..86400");
    }
    if (gain && (!cJSON_IsNumber(gain) || gain->valuedouble < 0 || gain->valuedouble > AUDIO_MIC_GAIN_MAX_DB)) {
        return mcp_result_error(res, "gain_db must be 0..42");
    }
    const char *path = mcp_arg_str(args, "path", NULL);
    const audio_rec_opts_t o = {
        .rate = (uint32_t)rate,
        .max_seconds = (uint32_t)max_s,
        .path = path && path[0] ? path : NULL,
        .set_gain = gain != NULL,
        .gain_db = gain ? (float)gain->valuedouble : 0,
        .force = mcp_arg_bool(args, "force", false),
    };
    char out[AUDIO_PATH_MAX];
    esp_err_t err = audio_svc_record_start(&o, out, sizeof out);
    if (err != ESP_OK) {
        return audio_fail(res, err, "audio_record_start");
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "path", out);
    cJSON_AddNumberToObject(r, "rate", rate);
    cJSON_AddNumberToObject(r, "max_seconds", max_s);
    mcp_result_json(res, r);
    return ESP_OK;
}

static esp_err_t t_record_stop(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    audio_rec_result_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    if (r == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    esp_err_t err = audio_svc_record_stop(r);
    if (err == ESP_OK) {
        mcp_result_json(res, api_audio_rec_json(r));
    }
    heap_caps_free(r);
    return err == ESP_OK ? ESP_OK : audio_fail(res, err, "audio_record_stop (nothing is being recorded?)");
}

// Exactly one of path (SD file) or data (base64, decoded into PSRAM by audio_svc) is required.
static esp_err_t t_play(const cJSON *args, mcp_result_t *res)
{
    const char *path = mcp_arg_str(args, "path", NULL);
    const char *data = mcp_arg_str(args, "data", NULL);
    const char *save_as = mcp_arg_str(args, "save_as", NULL);
    const bool force = mcp_arg_bool(args, "force", false);
    if ((path == NULL) == (data == NULL)) {
        return mcp_result_error(res, "pass either path (a WAV/MP3 on the SD card) or data (base64 WAV/MP3)");
    }
    if (save_as && !data) {
        return mcp_result_error(res, "save_as only applies to data");
    }
    esp_err_t err = path ? audio_svc_play_file(path, force)
                         : audio_svc_play_base64(data, strlen(data), save_as && save_as[0] ? save_as : NULL, force);
    if (err != ESP_OK) {
        if (err == ESP_ERR_INVALID_SIZE && data) {
            return mcp_result_error(res, "audio_play: data is larger than %u bytes decoded, or the card is full; "
                                    "upload with sd_write and play the path", (unsigned)AUDIO_MAX_BUFFER);
        }
        return audio_fail(res, err, path ? path : "audio_play");
    }
    return state_result(res);
}

static esp_err_t t_pause(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    esp_err_t err = audio_svc_pause();
    return err == ESP_OK ? state_result(res) : audio_fail(res, err, "audio_pause (nothing is playing?)");
}

static esp_err_t t_resume(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    esp_err_t err = audio_svc_resume();
    return err == ESP_OK ? state_result(res) : audio_fail(res, err, "audio_resume (nothing is paused?)");
}

static esp_err_t t_stop(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    audio_rec_result_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    if (r == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    bool was_rec;
    esp_err_t err = api_audio_stop(r, &was_rec);
    if (err == ESP_OK) {
        cJSON *o = cJSON_CreateObject();
        cJSON_AddBoolToObject(o, "ok", true);
        if (was_rec) {
            cJSON_AddItemToObject(o, "recording", api_audio_rec_json(r));
        }
        mcp_result_json(res, o);
    }
    heap_caps_free(r);
    return err == ESP_OK ? ESP_OK : audio_fail(res, err, "audio_stop");
}

static esp_err_t t_set_volume(const cJSON *args, mcp_result_t *res)
{
    const cJSON *v = cJSON_GetObjectItem(args, "volume");
    const cJSON *g = cJSON_GetObjectItem(args, "mic_gain_db");
    if ((v && (!cJSON_IsNumber(v) || v->valuedouble < 0 || v->valuedouble > 100)) ||
        (g && (!cJSON_IsNumber(g) || g->valuedouble < 0 || g->valuedouble > AUDIO_MIC_GAIN_MAX_DB)) || (!v && !g)) {
        return mcp_result_error(res, "pass volume 0..100 and/or mic_gain_db 0..42");
    }
    esp_err_t err = v ? audio_svc_set_volume((int)v->valuedouble) : ESP_OK;
    if (err == ESP_OK && g) {
        err = audio_svc_set_mic_gain((float)g->valuedouble);
    }
    if (err != ESP_OK) {
        return audio_fail(res, err, "audio_set_volume");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "volume", audio_svc_get_volume());
    cJSON_AddNumberToObject(o, "mic_gain_db", audio_svc_get_mic_gain());
    mcp_result_json(res, o);
    return ESP_OK;
}

static esp_err_t t_list(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    cJSON *o;
    esp_err_t err = api_audio_list_recordings(&o);
    if (err != ESP_OK) {
        return mcp_result_error(res, "%s: %s", AUDIO_REC_DIR, esp_err_to_name(err));
    }
    mcp_result_json(res, o);
    return ESP_OK;
}

static esp_err_t t_beep(const cJSON *args, mcp_result_t *res)
{
    char msg[MSG_LEN];
    audio_beep_t b;
    if (api_audio_parse_beep(args, &b, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    esp_err_t err = audio_svc_beep(&b);
    if (err != ESP_OK) {
        return audio_fail(res, err, "audio_beep (skipped while recording or listening)");
    }
    mcp_result_text(res, "beep queued (%s)", audio_svc_beep_pattern_name(b.pattern));
    return ESP_OK;
}

// With neither events nor beep_level_db it only reports the current settings.
static esp_err_t t_set_alerts(const cJSON *args, mcp_result_t *res)
{
    char msg[MSG_LEN];
    if ((cJSON_GetObjectItem(args, "events") || cJSON_GetObjectItem(args, "beep_level_db")) &&
        api_audio_set_alerts(args, msg, sizeof msg) != ESP_OK) {
        return mcp_result_error(res, "%s", msg);
    }
    mcp_result_json(res, api_audio_alerts_json());
    return ESP_OK;
}

#define FORCE_PROP "\"force\":{\"type\":\"boolean\",\"default\":false,\"description\":\"stop a running recording or playback first\"}"
#define NO_ARGS    "{\"type\":\"object\",\"properties\":{}}"

// Tool table: name, description shown to the MCP client, JSON input schema, handler.
static const mcp_tool_t AUDIO_TOOLS[] = {
    { "audio_status",
      "Audio state: mode (idle, recording, monitoring, playing, paused), path, format, rate, elapsed_ms, "
      "duration_ms, input/output level (peak_db, rms_db, level 0..100), volume, mic_gain_db, live listener, "
      "underruns/overruns, last_error, last_recording and the alert settings.",
      NO_ARGS, t_status },
    { "audio_record_start",
      "Starts recording the on-board microphone to a 16-bit mono WAV on the SD card (default "
      "/recordings/rec-YYYYMMDD-HHMMSS.wav). Returns the path. Recording and playback exclude each other. "
      "Stop with audio_record_stop, or set max_seconds.",
      "{\"type\":\"object\",\"properties\":{"
      "\"rate\":{\"type\":\"integer\",\"enum\":[8000,11025,12000,16000,22050,24000,32000,44100,48000],\"default\":16000},"
      "\"max_seconds\":{\"type\":\"integer\",\"minimum\":0,\"description\":\"0 = until stopped\"},"
      "\"path\":{\"type\":\"string\",\"description\":\"optional SD path ending in .wav\"},"
      "\"gain_db\":{\"type\":\"number\",\"minimum\":0,\"maximum\":42,\"description\":\"microphone gain, 6 dB steps\"},"
      FORCE_PROP "}}",
      t_record_start },
    { "audio_record_stop", "Stops the recording and finalises the WAV. Returns path, duration_ms and size (bytes). "
      "Fetch the file with sd_read (base64).",
      NO_ARGS, t_record_stop },
    { "audio_play",
      "Plays WAV (PCM 8/16/24/32-bit, any common rate, mono or stereo) or MP3 (MPEG-1/2 Layer III, 16-48 kHz) on "
      "the speaker: either `path` on the SD card or `data` = base64 of the file (at most 1.5 MB decoded; the "
      "whole request is capped at 2 MB, so about 1.4 MB in practice). With data, save_as also writes it to that "
      "SD path. A new play replaces the current playback; while recording it is refused unless force=true.",
      "{\"type\":\"object\",\"properties\":{"
      "\"path\":{\"type\":\"string\",\"description\":\"WAV or MP3 on the SD card\"},"
      "\"data\":{\"type\":\"string\",\"description\":\"base64 WAV or MP3\"},"
      "\"save_as\":{\"type\":\"string\",\"description\":\"with data: also save to this SD path\"},"
      FORCE_PROP "}}",
      t_play },
    { "audio_pause", "Pauses the playback.", NO_ARGS, t_pause },
    { "audio_resume", "Resumes a paused playback.", NO_ARGS, t_resume },
    { "audio_stop", "Stops playback, recording (finalised; returns its path, duration_ms and size) or live "
      "monitoring.", NO_ARGS, t_stop },
    { "audio_set_volume", "Sets the speaker volume 0..100 (0.5 dB per step, 100 = full, saved) and/or the "
      "microphone gain in dB (0..42, saved).",
      "{\"type\":\"object\",\"properties\":{"
      "\"volume\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":100},"
      "\"mic_gain_db\":{\"type\":\"number\",\"minimum\":0,\"maximum\":42}}}",
      t_set_volume },
    { "audio_list_recordings", "Lists /recordings on the SD card: name, path, size, modified, rate and "
      "duration_ms (from the WAV header and size), and whether it is being recorded now.",
      NO_ARGS, t_list },
    { "audio_beep", "Plays a short generated tone (mixed into a playback; refused while recording or "
      "listening). Defaults: single, 1000 Hz, 120 ms, once.",
      "{\"type\":\"object\",\"properties\":{"
      "\"pattern\":{\"type\":\"string\",\"enum\":[\"single\",\"double\",\"rising\",\"falling\"]},"
      "\"freq\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":8000},"
      "\"ms\":{\"type\":\"integer\",\"minimum\":10,\"maximum\":2000,\"description\":\"per tone\"},"
      "\"count\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":10}}}",
      t_beep },
    { "audio_set_alerts", "Switches the alert beeps per event and sets the beep level relative to the volume "
      "(saved). Pass only what changes; with no arguments returns the current settings. Events: mcp_command, "
      "battery_20, battery_10, sd_inserted, sd_removed, wifi_connected, wifi_lost, trap_sent.",
      "{\"type\":\"object\",\"properties\":{"
      "\"events\":{\"type\":\"object\",\"additionalProperties\":{\"type\":\"boolean\"},"
      "\"description\":\"e.g. {\\\"sd_inserted\\\": false}\"},"
      "\"beep_level_db\":{\"type\":\"integer\",\"minimum\":-40,\"maximum\":6}}}",
      t_set_alerts },
};

esp_err_t mcp_tools_register_audio(void)
{
    esp_err_t err = mcp_tools_register_array_if(AUDIO_TOOLS, sizeof AUDIO_TOOLS / sizeof AUDIO_TOOLS[0],
                                                board_caps()->audio, "no audio codec, speaker or microphone");
    ESP_LOGI(TAG, "%u audio tools registered (%s)", (unsigned)(sizeof AUDIO_TOOLS / sizeof AUDIO_TOOLS[0]),
             esp_err_to_name(err));
    return err;
}
