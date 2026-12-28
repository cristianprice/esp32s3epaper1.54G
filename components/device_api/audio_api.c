// Audio REST routes, the live-listen WebSocket and the JSON shared with the MCP tools
// (see audio_api.h). Handlers run inline in the server task: every audio_svc call only
// queues a command for the audio task and waits for its answer (bounded by
// AUDIO_CMD_TIMEOUT_MS), so nothing here blocks on I2S or the card for long.
//
// Live listen: the handshake (ws_post_handshake_cb: ESP-IDF 5.5 does not call the handler for
// the handshake itself) opens an audio_svc live session and hands it to one parked sender task (PSRAM stack: sockets only). The sender reads 20 ms frames and sends two per
// binary message through httpd_queue_work(), so every send runs in the server task, after a
// check that the socket still carries the same session (a closed fd may be reused). The
// session id is also the socket's session context, whose free function closes the audio
// session when the socket goes away for any reason (close frame, reset, LRU purge).
// A listener that stops reading must not hold the server task: the socket's send function is
// non-blocking with a deadline (LIVE_SEND_DEADLINE_MS per header or payload write; a partial
// write never returns as a success), and a send that fails drops the session without a close
// frame. A blocking send with SO_SNDTIMEO was tried first: lwIP returns partial writes after
// each timeout, so httpd kept going and held the server task for 4 s.
//
// Memory: the live task stack, its frame buffer and the per-socket contexts are PSRAM (sockets
// only, no flash access). Per board: see device_api_register_audio_rest() at the bottom.
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/select.h>
#include <sys/socket.h>
#include "audio_api.h"
#include "board.h"
#include "device_api.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "http_server.h"
#include "net_services.h"
#include "sd_service.h"
#include "wifi_manager.h"

static const char *TAG = "audio_api";

#define MSG_LEN          160
#define LIST_MAX         500       // recordings listed
#define HDR_READ_MAX     200       // of which WAV headers are read for the duration
#define LIVE_STACK       3072      // PSRAM
#define LIVE_PRIO        5
#define LIVE_PER_MSG     2         // 20 ms frames per WebSocket message
#define LIVE_WAIT_MS     200
#define LIVE_SEND_DEADLINE_MS 500 // per write: a stalled listener holds the server task ~1 s at most

// ---- JSON ----

// Rounds to one decimal so the JSON shows -18.4 rather than float noise.
static double r1(float v)
{
    return round((double)v * 10.0) / 10.0;
}

const char *api_audio_http_status(esp_err_t err)
{
    switch (err) {
    case ESP_ERR_INVALID_ARG: return "400 Bad Request";
    case ESP_ERR_NOT_FOUND: return "404 Not Found";
    case ESP_ERR_INVALID_STATE: return "409 Conflict";
    case ESP_ERR_NOT_SUPPORTED: return "415 Unsupported Media Type";
    case ESP_ERR_INVALID_SIZE: return "507 Insufficient Storage";
    case ESP_ERR_INVALID_RESPONSE:
    case ESP_ERR_NO_MEM: return "503 Service Unavailable";
    case ESP_ERR_TIMEOUT: return "504 Gateway Timeout";
    default: return "500 Internal Server Error";
    }
}

cJSON *api_audio_rec_json(const audio_rec_result_t *r)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "path", r->path);
    cJSON_AddNumberToObject(o, "duration_ms", r->duration_ms);
    cJSON_AddNumberToObject(o, "size", (double)r->size);
    if (r->err != ESP_OK) {
        cJSON_AddStringToObject(o, "error", audio_svc_err_str(r->err));
    }
    return o;
}

cJSON *api_audio_alerts_json(void)
{
    audio_alert_cfg_t a;
    audio_svc_get_alerts(&a);
    cJSON *o = cJSON_CreateObject();
    cJSON *ev = cJSON_AddObjectToObject(o, "events");
    for (int i = 0; i < AUDIO_ALERT_COUNT; i++) {
        cJSON_AddBoolToObject(ev, audio_svc_alert_name((audio_alert_t)i), (a.enabled >> i) & 1);
    }
    cJSON_AddNumberToObject(o, "beep_level_db", a.beep_level_db);
    return o;
}

cJSON *api_audio_state_json(void)
{
    audio_state_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM);
    if (s == NULL) {
        return NULL;
    }
    audio_svc_get_state(s);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "mode", audio_svc_mode_name(s->mode));
    cJSON_AddStringToObject(o, "path", s->path);
    cJSON_AddStringToObject(o, "source", s->source ? s->source : "");
    cJSON_AddStringToObject(o, "format", s->format ? s->format : "");
    cJSON_AddNumberToObject(o, "rate", s->rate);
    cJSON_AddNumberToObject(o, "src_rate", s->src_rate);
    cJSON_AddNumberToObject(o, "src_channels", s->src_channels);
    cJSON_AddNumberToObject(o, "elapsed_ms", s->elapsed_ms);
    cJSON_AddNumberToObject(o, "duration_ms", s->duration_ms);
    cJSON_AddNumberToObject(o, "bytes", (double)s->bytes);
    cJSON_AddNumberToObject(o, "peak_db", r1(s->peak_db));
    cJSON_AddNumberToObject(o, "rms_db", r1(s->rms_db));
    cJSON_AddNumberToObject(o, "level", s->level);
    cJSON_AddNumberToObject(o, "volume", s->volume);
    cJSON_AddNumberToObject(o, "mic_gain_db", r1(s->mic_gain_db));
    cJSON_AddBoolToObject(o, "live", s->live_active);
    cJSON_AddNumberToObject(o, "live_frames", s->live_frames);
    cJSON_AddNumberToObject(o, "live_dropped", s->live_dropped);
    cJSON_AddNumberToObject(o, "underruns", s->underruns);
    cJSON_AddNumberToObject(o, "overruns", s->overruns);
    cJSON_AddBoolToObject(o, "powered", s->powered);
    cJSON_AddStringToObject(o, "last_error", s->last_error);
    if (s->last_rec.path[0]) {
        cJSON_AddItemToObject(o, "last_recording", api_audio_rec_json(&s->last_rec));
    }
    cJSON_AddItemToObject(o, "alerts", api_audio_alerts_json());
    heap_caps_free(s);
    return o;
}

esp_err_t api_audio_set_alerts(const cJSON *in, char *msg, size_t len)
{
    audio_alert_cfg_t a;
    audio_svc_get_alerts(&a);
    const cJSON *ev = cJSON_GetObjectItem(in, "events");
    if (ev != NULL) {
        if (!cJSON_IsObject(ev)) {
            snprintf(msg, len, "events must be an object {name: true|false}");
            return ESP_ERR_INVALID_ARG;
        }
        const cJSON *it;
        cJSON_ArrayForEach(it, ev) {
            audio_alert_t id;
            if (!audio_svc_alert_parse(it->string, &id) || !cJSON_IsBool(it)) {
                snprintf(msg, len, "unknown event or not a boolean: %s (events: mcp_command, battery_20, "
                         "battery_10, sd_inserted, sd_removed, wifi_connected, wifi_lost, trap_sent)",
                         it->string ? it->string : "?");
                return ESP_ERR_INVALID_ARG;
            }
            if (cJSON_IsTrue(it)) {
                a.enabled |= 1u << id;
            } else {
                a.enabled &= ~(1u << id);
            }
        }
    }
    const cJSON *lv = cJSON_GetObjectItem(in, "beep_level_db");
    if (lv != NULL) {
        if (!cJSON_IsNumber(lv) || lv->valuedouble < -40 || lv->valuedouble > 6) {
            snprintf(msg, len, "beep_level_db must be -40..6");
            return ESP_ERR_INVALID_ARG;
        }
        a.beep_level_db = (int)lround(lv->valuedouble);
    }
    esp_err_t err = audio_svc_set_alerts(&a);
    if (err != ESP_OK) {
        snprintf(msg, len, "%s", audio_svc_err_str(err));
    }
    return err;
}

// Optional integer member: absent leaves *out unchanged and passes; present must be a number in
// min..max (msg gets the complaint otherwise). The fraction is truncated.
static bool num_in(const cJSON *in, const char *key, int min, int max, int *out, char *msg, size_t len)
{
    const cJSON *v = cJSON_GetObjectItem(in, key);
    if (v == NULL) {
        return true;
    }
    if (!cJSON_IsNumber(v) || v->valuedouble < min || v->valuedouble > max) {
        snprintf(msg, len, "%s must be %d..%d", key, min, max);
        return false;
    }
    *out = (int)v->valuedouble;
    return true;
}

esp_err_t api_audio_parse_beep(const cJSON *in, audio_beep_t *out, char *msg, size_t len)
{
    memset(out, 0, sizeof(*out));
    const cJSON *p = cJSON_GetObjectItem(in, "pattern");
    if (p != NULL && (!cJSON_IsString(p) || !audio_svc_beep_pattern_parse(p->valuestring, &out->pattern))) {
        snprintf(msg, len, "pattern must be single, double, rising or falling");
        return ESP_ERR_INVALID_ARG;
    }
    int freq = 0, ms = 0, count = 0;
    if (!num_in(in, "freq", 100, 8000, &freq, msg, len) || !num_in(in, "ms", 10, 2000, &ms, msg, len) ||
        !num_in(in, "count", 1, 10, &count, msg, len)) {
        return ESP_ERR_INVALID_ARG;
    }
    out->freq_hz = (uint16_t)freq;
    out->ms = (uint16_t)ms;
    out->count = (uint8_t)count;
    return ESP_OK;
}

esp_err_t api_audio_stop(audio_rec_result_t *rec, bool *was_recording)
{
    audio_state_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM);
    if (s == NULL) {
        return ESP_ERR_NO_MEM;
    }
    audio_svc_get_state(s);
    const bool rec_mode = s->mode == AUDIO_RECORDING;
    heap_caps_free(s);
    *was_recording = false;
    if (rec_mode) {
        esp_err_t err = audio_svc_record_stop(rec);
        if (err == ESP_OK) {
            *was_recording = true;
            return ESP_OK;
        }
        // It ended by itself meanwhile (max_seconds, card full): stop whatever runs now.
    }
    return audio_svc_stop();
}

// ---- recordings ----

typedef struct {
    cJSON *arr;
    int total;
} rec_list_t;

// sd_list() callback: files only, at most LIST_MAX entries (total still counts them all).
static bool rec_list_cb(const sd_entry_t *e, void *arg)
{
    rec_list_t *c = arg;
    if (e->dir) {
        return true;
    }
    c->total++;
    if (cJSON_GetArraySize(c->arr) >= LIST_MAX) {
        return true;
    }
    char t[40];
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "name", e->name);
    cJSON_AddNumberToObject(o, "size", (double)e->size);
    cJSON_AddNumberToObject(o, "mtime", (double)e->mtime);
    net_services_format_local(e->mtime, t, sizeof t);
    cJSON_AddStringToObject(o, "modified", t);
    cJSON_AddItemToArray(c->arr, o);
    return true;
}

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

// Rate and duration from the WAV header (and the file size: a recording in progress or cut by
// a power loss has placeholder sizes in the header).
static void wav_info(const char *vpath, uint64_t size, cJSON *o)
{
    sd_file_t *f;
    if (sd_open(vpath, SD_OPEN_READ, &f) != ESP_OK) {
        return;
    }
    uint8_t h[96];
    const ssize_t n = sd_read(f, h, sizeof h, NULL);
    sd_close(f);
    if (n < 44 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        return;
    }
    uint32_t rate = 0, data_off = 0;
    uint16_t ch = 0, bits = 0;
    for (size_t pos = 12; pos + 8 <= (size_t)n;) {
        const uint32_t sz = le32(h + pos + 4);
        if (!memcmp(h + pos, "fmt ", 4) && pos + 24 <= (size_t)n) {
            ch = le16(h + pos + 10);
            rate = le32(h + pos + 12);
            bits = le16(h + pos + 22);
        } else if (!memcmp(h + pos, "data", 4)) {
            data_off = (uint32_t)pos + 8;
            break;
        }
        if (sz > sizeof h) {
            break;
        }
        pos += 8 + sz + (sz & 1);
    }
    const uint32_t frame = (uint32_t)ch * ((bits + 7) / 8);
    if (rate == 0 || frame == 0 || data_off == 0 || size < data_off) {
        return;
    }
    cJSON_AddNumberToObject(o, "rate", rate);
    cJSON_AddNumberToObject(o, "channels", ch);
    cJSON_AddNumberToObject(o, "duration_ms", (double)((size - data_off) / frame * 1000 / rate));
}

// Two passes: sd_list() collects the entries first (the folder stays open only during the
// listing), then the WAV headers of the first HDR_READ_MAX files are read for rate/duration.
esp_err_t api_audio_list_recordings(cJSON **out)
{
    cJSON *o = cJSON_CreateObject();
    if (o == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(o, "path", AUDIO_REC_DIR);
    rec_list_t c = { .arr = cJSON_AddArrayToObject(o, "recordings") };
    esp_err_t err = sd_list(AUDIO_REC_DIR, rec_list_cb, &c);
    if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
        cJSON_Delete(o);
        return err;
    }
    audio_state_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM);
    if (s != NULL) {
        audio_svc_get_state(s);
    }
    char vpath[SD_VPATH_MAX];
    int i = 0;
    const cJSON *it;
    cJSON_ArrayForEach(it, c.arr) {
        const char *name = cJSON_GetStringValue(cJSON_GetObjectItem(it, "name"));
        snprintf(vpath, sizeof vpath, "%s/%s", AUDIO_REC_DIR, name);
        cJSON_AddStringToObject((cJSON *)it, "path", vpath);
        const size_t l = strlen(name);
        if (i++ < HDR_READ_MAX && l > 4 && !strcasecmp(name + l - 4, ".wav")) {
            wav_info(vpath, (uint64_t)cJSON_GetNumberValue(cJSON_GetObjectItem(it, "size")), (cJSON *)it);
        }
        const bool busy = s != NULL && s->mode == AUDIO_RECORDING && !strcmp(s->path, vpath);
        cJSON_AddBoolToObject((cJSON *)it, "recording", busy);
    }
    heap_caps_free(s);
    cJSON_AddNumberToObject(o, "total", c.total);
    cJSON_AddBoolToObject(o, "truncated", c.total > LIST_MAX);
    *out = o;
    return ESP_OK;
}

// ---- REST ----

// REST error answer for an audio_svc error (status from api_audio_http_status()), with the
// service's last_error as detail when useful.
static esp_err_t fail(httpd_req_t *req, esp_err_t err, const char *what)
{
    audio_state_t *s = heap_caps_malloc(sizeof(*s), MALLOC_CAP_SPIRAM);
    const char *detail = "";
    if (s != NULL) {
        audio_svc_get_state(s);
        detail = s->last_error;
    }
    // "busy" is the generic text of ESP_ERR_INVALID_STATE; name the current activity too.
    esp_err_t r;
    if (err == ESP_ERR_INVALID_STATE && s != NULL) {
        r = http_send_error(req, api_audio_http_status(err), "%s: %s (audio is %s)", what,
                            audio_svc_err_str(err), audio_svc_mode_name(s->mode));
    } else if (detail[0] && err != ESP_ERR_INVALID_ARG) {
        r = http_send_error(req, api_audio_http_status(err), "%s: %s (%s)", what, audio_svc_err_str(err), detail);
    } else {
        r = http_send_error(req, api_audio_http_status(err), "%s: %s", what, audio_svc_err_str(err));
    }
    heap_caps_free(s);
    return r;
}

static esp_err_t send_state(httpd_req_t *req)
{
    cJSON *o = api_audio_state_json();
    if (o == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    return http_send_json(req, NULL, o);
}

static esp_err_t ok_json(httpd_req_t *req, cJSON *o)
{
    if (o == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    cJSON_AddBoolToObject(o, "ok", true);
    return http_send_json(req, NULL, o);
}

static esp_err_t get_audio(httpd_req_t *req)
{
    return send_state(req);
}

static esp_err_t post_record(httpd_req_t *req)
{
    cJSON *b = http_recv_json(req);
    if (b == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    int rate = 0, max_s = 0;
    audio_rec_opts_t o = { 0 };
    const cJSON *gain = cJSON_GetObjectItem(b, "gain");
    if (gain == NULL) {
        gain = cJSON_GetObjectItem(b, "gain_db");
    }
    const cJSON *path = cJSON_GetObjectItem(b, "path");
    if (!num_in(b, "rate", 8000, 48000, &rate, msg, sizeof msg) ||
        !num_in(b, "max_seconds", 0, 24 * 3600, &max_s, msg, sizeof msg)) {
        cJSON_Delete(b);
        return http_send_error(req, "400 Bad Request", "%s", msg);
    }
    if ((gain && (!cJSON_IsNumber(gain) || gain->valuedouble < 0 || gain->valuedouble > AUDIO_MIC_GAIN_MAX_DB)) ||
        (path && !cJSON_IsString(path))) {
        cJSON_Delete(b);
        return http_send_error(req, "400 Bad Request", "gain must be 0..42 (dB) and path a string ending in .wav");
    }
    o.rate = (uint32_t)rate;
    o.max_seconds = (uint32_t)max_s;
    o.path = path && path->valuestring[0] ? path->valuestring : NULL;
    o.set_gain = gain != NULL;
    o.gain_db = gain ? (float)gain->valuedouble : 0;
    o.force = cJSON_IsTrue(cJSON_GetObjectItem(b, "force"));
    char out[AUDIO_PATH_MAX];
    esp_err_t err = audio_svc_record_start(&o, out, sizeof out);
    cJSON_Delete(b);
    if (err != ESP_OK) {
        return fail(req, err, "record");
    }
    cJSON *r = cJSON_CreateObject();
    cJSON_AddStringToObject(r, "path", out);
    return ok_json(req, r);
}

static esp_err_t post_record_stop(httpd_req_t *req)
{
    audio_rec_result_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    if (r == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    esp_err_t err = audio_svc_record_stop(r);
    if (err != ESP_OK) {
        heap_caps_free(r);
        return fail(req, err, "record stop");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddItemToObject(o, "recording", api_audio_rec_json(r));
    heap_caps_free(r);
    return ok_json(req, o);
}

static esp_err_t post_play(httpd_req_t *req)
{
    cJSON *b = http_recv_json(req);
    if (b == NULL) {
        return ESP_OK;
    }
    const cJSON *path = cJSON_GetObjectItem(b, "path");
    if (!cJSON_IsString(path) || !path->valuestring[0]) {
        cJSON_Delete(b);
        return http_send_error(req, "400 Bad Request", "expected {\"path\": \"/music/a.mp3\", \"force\": false}");
    }
    char p[AUDIO_PATH_MAX];
    snprintf(p, sizeof p, "%s", path->valuestring);
    esp_err_t err = audio_svc_play_file(p, cJSON_IsTrue(cJSON_GetObjectItem(b, "force")));
    cJSON_Delete(b);
    if (err != ESP_OK) {
        return fail(req, err, p);
    }
    return send_state(req);
}

static esp_err_t post_pause(httpd_req_t *req)
{
    esp_err_t err = audio_svc_pause();
    return err == ESP_OK ? send_state(req) : fail(req, err, "pause");
}

static esp_err_t post_resume(httpd_req_t *req)
{
    esp_err_t err = audio_svc_resume();
    return err == ESP_OK ? send_state(req) : fail(req, err, "resume");
}

static esp_err_t post_stop(httpd_req_t *req)
{
    audio_rec_result_t *r = heap_caps_calloc(1, sizeof(*r), MALLOC_CAP_SPIRAM);
    if (r == NULL) {
        return http_send_error(req, "500 Internal Server Error", "out of memory");
    }
    bool was_rec;
    esp_err_t err = api_audio_stop(r, &was_rec);
    if (err != ESP_OK) {
        heap_caps_free(r);
        return fail(req, err, "stop");
    }
    cJSON *o = cJSON_CreateObject();
    if (was_rec) {
        cJSON_AddItemToObject(o, "recording", api_audio_rec_json(r));
    }
    heap_caps_free(r);
    return ok_json(req, o);
}

static esp_err_t post_volume(httpd_req_t *req)
{
    cJSON *b = http_recv_json(req);
    if (b == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    int v = -1;
    const bool ok = num_in(b, "volume", 0, 100, &v, msg, sizeof msg) && v >= 0;
    cJSON_Delete(b);
    if (!ok) {
        return http_send_error(req, "400 Bad Request", "expected {\"volume\": 0..100}");
    }
    esp_err_t err = audio_svc_set_volume(v);
    if (err != ESP_OK) {
        return fail(req, err, "volume");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "volume", audio_svc_get_volume());
    return ok_json(req, o);
}

static esp_err_t post_mic_gain(httpd_req_t *req)
{
    cJSON *b = http_recv_json(req);
    if (b == NULL) {
        return ESP_OK;
    }
    const cJSON *g = cJSON_GetObjectItem(b, "gain");
    if (g == NULL) {
        g = cJSON_GetObjectItem(b, "gain_db");
    }
    const bool ok = cJSON_IsNumber(g) && g->valuedouble >= 0 && g->valuedouble <= AUDIO_MIC_GAIN_MAX_DB;
    const float db = ok ? (float)g->valuedouble : 0;
    cJSON_Delete(b);
    if (!ok) {
        return http_send_error(req, "400 Bad Request", "expected {\"gain\": 0..42} (dB, 6 dB steps)");
    }
    esp_err_t err = audio_svc_set_mic_gain(db);
    if (err != ESP_OK) {
        return fail(req, err, "mic_gain");
    }
    cJSON *o = cJSON_CreateObject();
    cJSON_AddNumberToObject(o, "mic_gain_db", r1(audio_svc_get_mic_gain()));
    return ok_json(req, o);
}

static esp_err_t post_beep(httpd_req_t *req)
{
    cJSON *b = http_recv_json(req);
    if (b == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    audio_beep_t beep;
    esp_err_t err = api_audio_parse_beep(b, &beep, msg, sizeof msg);
    cJSON_Delete(b);
    if (err != ESP_OK) {
        return http_send_error(req, "400 Bad Request", "%s", msg);
    }
    err = audio_svc_beep(&beep);
    return err == ESP_OK ? http_send_ok(req, NULL) : fail(req, err, "beep");
}

static esp_err_t get_alerts(httpd_req_t *req)
{
    return http_send_json(req, NULL, api_audio_alerts_json());
}

static esp_err_t post_alerts(httpd_req_t *req)
{
    cJSON *b = http_recv_json(req);
    if (b == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    esp_err_t err = api_audio_set_alerts(b, msg, sizeof msg);
    cJSON_Delete(b);
    if (err != ESP_OK) {
        return http_send_error(req, api_audio_http_status(err), "%s", msg);
    }
    return ok_json(req, api_audio_alerts_json());
}

static esp_err_t get_recordings(httpd_req_t *req)
{
    cJSON *o;
    esp_err_t err = api_audio_list_recordings(&o);
    if (err != ESP_OK) {
        return http_send_error(req, api_sd_http_status(err), "%s: %s", AUDIO_REC_DIR, sd_err_str(err));
    }
    return http_send_json(req, NULL, o);
}

// ---- live listen (WebSocket) ----

typedef struct {
    uint32_t id;               // audio_svc live session of this socket
} live_ctx_t;

typedef enum { LIVE_SEND, LIVE_CHECK, LIVE_CLOSE, LIVE_DROP } live_op_t;

typedef struct {
    int fd;
    uint32_t id;
} live_job_t;

// s_live_q hands new sessions to live_task (one session at a time). s_work is the single
// request to the server task, owned by live_task until live_work gives s_live_done.
static QueueHandle_t s_live_q;
static SemaphoreHandle_t s_live_done;
static struct {
    httpd_handle_t hd;
    int fd;
    uint32_t id;
    live_op_t op;
    const uint8_t *data;
    size_t len;
    esp_err_t err;
} s_work;
static int16_t *s_live_buf;    // PSRAM, LIVE_PER_MSG frames

// Session-context free function: httpd calls it when the socket closes for any reason.
static void live_free_ctx(void *ctx)
{
    live_ctx_t *c = ctx;
    if (c != NULL) {
        audio_svc_live_close(c->id);   // no-op when the sender already closed or it was replaced
        heap_caps_free(c);
    }
}

// Runs in the server task: the socket is used only while it still carries our session.
static void live_work(void *arg)
{
    (void)arg;
    const live_ctx_t *c = httpd_sess_get_ctx(s_work.hd, s_work.fd);
    const bool ours = c != NULL && c->id == s_work.id &&
                      httpd_ws_get_fd_info(s_work.hd, s_work.fd) == HTTPD_WS_CLIENT_WEBSOCKET;
    s_work.err = ours ? ESP_OK : ESP_ERR_INVALID_STATE;
    if (ours && s_work.op == LIVE_SEND) {
        httpd_ws_frame_t f = { .final = true, .type = HTTPD_WS_TYPE_BINARY,
                               .payload = (uint8_t *)s_work.data, .len = s_work.len };
        s_work.err = httpd_ws_send_frame_async(s_work.hd, s_work.fd, &f);
        if (s_work.err == ESP_OK) {
            httpd_sess_update_lru_counter(s_work.hd, s_work.fd);   // a send-only socket is not idle
        }
    } else if (ours && s_work.op == LIVE_CLOSE) {
        httpd_ws_frame_t f = { .final = true, .type = HTTPD_WS_TYPE_CLOSE };
        httpd_ws_send_frame_async(s_work.hd, s_work.fd, &f);
        httpd_sess_trigger_close(s_work.hd, s_work.fd);
    } else if (ours && s_work.op == LIVE_DROP) {
        httpd_sess_trigger_close(s_work.hd, s_work.fd);   // stalled or broken: no close frame
    }
    xSemaphoreGive(s_live_done);
}

// Runs op on the session's socket in the server task (httpd_queue_work) and waits for it.
// Called only from live_task.
static esp_err_t live_do(const live_job_t *j, live_op_t op, const void *data, size_t len)
{
    s_work.hd = http_server_handle();
    s_work.fd = j->fd;
    s_work.id = j->id;
    s_work.op = op;
    s_work.data = data;
    s_work.len = len;
    if (httpd_queue_work(s_work.hd, live_work, NULL) != ESP_OK) {
        return ESP_FAIL;
    }
    xSemaphoreTake(s_live_done, portMAX_DELAY);   // s_work and the payload are in use until then
    return s_work.err;
}

// "audio_ws" sender: serves one session at a time. Reads frames until the session is closed
// or replaced (-1), the client is gone, or a send fails, then closes or drops the socket.
static void live_task(void *arg)
{
    (void)arg;
    for (;;) {
        live_job_t j;
        xQueueReceive(s_live_q, &j, portMAX_DELAY);
        ESP_LOGI(TAG, "live: session %lu on fd %d", (unsigned long)j.id, j.fd);
        wifi_manager_perf_hold(true);   // modem sleep delays a steady 25 messages/s stream

        int n = 0;
        uint32_t msgs = 0;
        bool replaced = false;
        bool send_failed = false;
        for (;;) {
            const int r = audio_svc_live_read(j.id, s_live_buf + n * AUDIO_LIVE_FRAME_SAMPLES, LIVE_WAIT_MS);
            if (r < 0) {
                replaced = true;    // closed (socket gone) or taken over by another listener
                break;
            }
            if (r > 0 && ++n < LIVE_PER_MSG) {
                continue;
            }
            if (n == 0) {           // nothing for 200 ms: is the client still there?
                if (live_do(&j, LIVE_CHECK, NULL, 0) != ESP_OK) {
                    break;
                }
                continue;
            }
            if (live_do(&j, LIVE_SEND, s_live_buf, (size_t)n * AUDIO_LIVE_FRAME_SAMPLES * sizeof(int16_t)) != ESP_OK) {
                send_failed = true;
                break;
            }
            msgs++;
            n = 0;
        }
        if (!replaced) {
            audio_svc_live_close(j.id);
        }
        live_do(&j, send_failed ? LIVE_DROP : LIVE_CLOSE, NULL, 0);   // only if the socket still carries it
        wifi_manager_perf_hold(false);
        ESP_LOGI(TAG, "live: session %lu ended after %lu messages%s", (unsigned long)j.id, (unsigned long)msgs,
                 replaced ? " (closed or replaced)" : send_failed ? " (send failed or timed out)" : "");
    }
}

// Refusal right after the handshake: one text frame, a close frame, then close the socket.
static esp_err_t ws_text_and_close(httpd_req_t *req, const char *text)
{
    httpd_ws_frame_t f = { .final = true, .type = HTTPD_WS_TYPE_TEXT, .payload = (uint8_t *)text, .len = strlen(text) };
    httpd_ws_send_frame(req, &f);
    httpd_ws_frame_t c = { .final = true, .type = HTTPD_WS_TYPE_CLOSE };
    httpd_ws_send_frame(req, &c);
    httpd_sess_trigger_close(req->handle, httpd_req_to_sockfd(req));
    return ESP_OK;
}

// Send function of a live socket: all or nothing within the deadline (see the top).
static int live_send(httpd_handle_t hd, int fd, const char *buf, size_t len, int flags)
{
    (void)hd;
    const int64_t deadline = esp_timer_get_time() + LIVE_SEND_DEADLINE_MS * 1000LL;
    size_t done = 0;
    while (done < len) {
        const int n = send(fd, buf + done, len - done, flags | MSG_DONTWAIT);
        if (n > 0) {
            done += (size_t)n;
            continue;
        }
        if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
            return HTTPD_SOCK_ERR_FAIL;
        }
        const int64_t left = deadline - esp_timer_get_time();
        if (left <= 0) {
            return HTTPD_SOCK_ERR_TIMEOUT;
        }
        fd_set w;
        FD_ZERO(&w);
        FD_SET(fd, &w);
        struct timeval tv = { .tv_sec = (time_t)(left / 1000000), .tv_usec = (suseconds_t)(left % 1000000) };
        select(fd + 1, NULL, &w, NULL, &tv);
    }
    return (int)len;
}

// Called once the 101 reply has gone out: errors are reported as a text frame + close.
static esp_err_t ws_live_open(httpd_req_t *req)
{
    char q[8] = "";
    const bool force = http_query_str(req, "force", q, sizeof q) && (q[0] == '1' || q[0] == 't');
    uint32_t id = 0;
    esp_err_t err = audio_svc_live_open(force, &id);
    if (err != ESP_OK) {
        char msg[96];
        snprintf(msg, sizeof msg, "{\"error\":\"%s\"}", audio_svc_err_str(err));
        return ws_text_and_close(req, msg);
    }
    live_ctx_t *c = heap_caps_malloc(sizeof(*c), MALLOC_CAP_SPIRAM);
    const live_job_t j = { .fd = httpd_req_to_sockfd(req), .id = id };
    if (c == NULL || xQueueSend(s_live_q, &j, 0) != pdTRUE) {
        heap_caps_free(c);
        audio_svc_live_close(id);
        return ws_text_and_close(req, "{\"error\":\"out of memory\"}");
    }
    httpd_sess_set_send_override(req->handle, j.fd, live_send);
    c->id = id;
    req->sess_ctx = c;
    req->free_ctx = live_free_ctx;
    return ESP_OK;
}

// WebSocket handler: the handshake is a no-op here; frames from the client are read and
// discarded (the stream is one-way).
static esp_err_t ws_live(httpd_req_t *req)
{
    if (req->method == HTTP_GET) {
        return ESP_OK;              // the handshake: handled by ws_live_open
    }
    // Data frames from the client (keep-alive text, anything): read and ignore.
    httpd_ws_frame_t f = { 0 };
    esp_err_t err = httpd_ws_recv_frame(req, &f, 0);
    if (err != ESP_OK) {
        return err;
    }
    if (f.len > 0) {
        uint8_t buf[64];
        size_t left = f.len;
        if (left > sizeof buf) {
            return ESP_FAIL;        // nothing big is expected: drop the connection
        }
        f.payload = buf;
        err = httpd_ws_recv_frame(req, &f, left);
    }
    return err;
}

esp_err_t device_api_register_audio_rest(void)
{
    // Without audio hardware every route answers "not available on this board" (live listen:
    // a text frame and close, from the audio stub), and the live-listen task is not created.
    const bool audio = board_caps()->audio;
    if (audio && s_live_q == NULL) {
        s_live_q = xQueueCreate(2, sizeof(live_job_t));
        s_live_done = xSemaphoreCreateBinary();
        s_live_buf = heap_caps_malloc(LIVE_PER_MSG * AUDIO_LIVE_FRAME_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM);
        if (s_live_q == NULL || s_live_done == NULL || s_live_buf == NULL ||
            xTaskCreatePinnedToCoreWithCaps(live_task, "audio_ws", LIVE_STACK, NULL, LIVE_PRIO, NULL, tskNO_AFFINITY,
                                            MALLOC_CAP_SPIRAM) != pdPASS) {
            return ESP_ERR_NO_MEM;
        }
    }
    static const struct {
        const char *uri;
        httpd_method_t method;
        esp_err_t (*fn)(httpd_req_t *);
    } routes[] = {
        { "/api/audio", HTTP_GET, get_audio },
        { "/api/audio/record", HTTP_POST, post_record },
        { "/api/audio/record/stop", HTTP_POST, post_record_stop },
        { "/api/audio/play", HTTP_POST, post_play },
        { "/api/audio/pause", HTTP_POST, post_pause },
        { "/api/audio/resume", HTTP_POST, post_resume },
        { "/api/audio/stop", HTTP_POST, post_stop },
        { "/api/audio/volume", HTTP_POST, post_volume },
        { "/api/audio/mic_gain", HTTP_POST, post_mic_gain },
        { "/api/audio/beep", HTTP_POST, post_beep },
        { "/api/audio/alerts", HTTP_GET, get_alerts },
        { "/api/audio/alerts", HTTP_POST, post_alerts },
        { "/api/audio/recordings", HTTP_GET, get_recordings },
    };
    esp_err_t first = ESP_OK;
    for (size_t i = 0; i < sizeof routes / sizeof routes[0]; i++) {
        esp_err_t err = api_route(routes[i].uri, routes[i].method, routes[i].fn, audio);
        if (first == ESP_OK) {
            first = err;
        }
    }
    const httpd_uri_t ws = { .uri = "/api/audio/live", .method = HTTP_GET, .handler = ws_live, .is_websocket = true,
                             .ws_post_handshake_cb = ws_live_open };
    esp_err_t err = http_server_register(&ws);
    return first == ESP_OK ? err : first;
}
