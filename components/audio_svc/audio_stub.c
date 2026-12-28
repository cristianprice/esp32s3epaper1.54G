// Audio service for boards without audio hardware (BOARD_HAS_AUDIO 0, e.g. the ESP32-S3-GEEK):
// the same API as audio_svc.c, but nothing starts (no I2S, no codec, no task) and every action
// answers ESP_ERR_NOT_SUPPORTED, whose text is BOARD_NOT_AVAILABLE. The REST routes and MCP
// tools are also gated at registration; this keeps every other caller (alert beeps, the SNMP
// private MIB, live listen) safe and consistent. No task, no allocation, no locks: every
// function is safe from any task. Name tables match audio_svc.c so parsing behaves the same.
#include "board.h"
#if !BOARD_HAS_AUDIO
#include <string.h>
#include <strings.h>
#include "audio_svc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"

static const char *TAG = "audio";

const char *audio_svc_err_str(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ok";
    case ESP_ERR_NOT_SUPPORTED: return BOARD_NOT_AVAILABLE;
    default: return esp_err_to_name(err);
    }
}

const char *audio_svc_mode_name(audio_mode_t m)
{
    static const char *n[] = { "idle", "recording", "monitoring", "playing", "paused" };
    return (unsigned)m < 5 ? n[m] : "?";
}

esp_err_t audio_svc_start(void)
{
    ESP_LOGI(TAG, "no audio hardware on this board: audio %s", BOARD_NOT_AVAILABLE);
    return ESP_ERR_NOT_SUPPORTED;
}

// Idle, silent meter, and last_error = BOARD_NOT_AVAILABLE so status pages can show why.
void audio_svc_get_state(audio_state_t *out)
{
    memset(out, 0, sizeof *out);
    out->mode = AUDIO_IDLE;
    out->source = "";
    out->format = "";
    out->peak_db = out->rms_db = -96.0f;
    strlcpy(out->last_error, BOARD_NOT_AVAILABLE, sizeof out->last_error);
}

esp_err_t audio_svc_record_start(const audio_rec_opts_t *opts, char *path_out, size_t path_len)
{
    (void)opts;
    if (path_out && path_len) {
        path_out[0] = '\0';
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t audio_svc_record_stop(audio_rec_result_t *out)
{
    if (out) {
        memset(out, 0, sizeof *out);
        out->err = ESP_ERR_NOT_SUPPORTED;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t audio_svc_play_file(const char *path, bool force)
{
    (void)path;
    (void)force;
    return ESP_ERR_NOT_SUPPORTED;
}

// No buffer is ever handed out; audio_svc_buffer_free() still frees a heap pointer it is given
// (heap_caps_free, like au_free() in audio_svc.c), so callers can use one code path.
uint8_t *audio_svc_buffer_alloc(size_t len)
{
    (void)len;
    return NULL;
}

void audio_svc_buffer_free(uint8_t *data)
{
    heap_caps_free(data);
}

// Same contract as audio_svc.c: always takes ownership of data, so it is freed here.
esp_err_t audio_svc_play_buffer(uint8_t *data, size_t len, const char *save_as, bool force)
{
    heap_caps_free(data);
    (void)len;
    (void)save_as;
    (void)force;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t audio_svc_play_base64(const char *b64, size_t b64_len, const char *save_as, bool force)
{
    (void)b64;
    (void)b64_len;
    (void)save_as;
    (void)force;
    return ESP_ERR_NOT_SUPPORTED;
}

esp_err_t audio_svc_pause(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t audio_svc_resume(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t audio_svc_stop(void) { return ESP_ERR_NOT_SUPPORTED; }

esp_err_t audio_svc_set_volume(int volume)
{
    (void)volume;
    return ESP_ERR_NOT_SUPPORTED;
}

int audio_svc_get_volume(void)
{
    return 0;
}

esp_err_t audio_svc_set_mic_gain(float db)
{
    (void)db;
    return ESP_ERR_NOT_SUPPORTED;
}

float audio_svc_get_mic_gain(void)
{
    return 0.0f;
}

static const char *const PATTERN_NAMES[] = { "single", "double", "rising", "falling" };

const char *audio_svc_beep_pattern_name(audio_beep_pattern_t p)
{
    return (unsigned)p < 4 ? PATTERN_NAMES[p] : "?";
}

bool audio_svc_beep_pattern_parse(const char *name, audio_beep_pattern_t *out)
{
    for (int i = 0; name && i < 4; i++) {
        if (!strcasecmp(name, PATTERN_NAMES[i])) {
            *out = (audio_beep_pattern_t)i;
            return true;
        }
    }
    return false;
}

esp_err_t audio_svc_beep(const audio_beep_t *beep)
{
    (void)beep;
    return ESP_ERR_NOT_SUPPORTED;
}

static const char *const ALERT_NAMES[AUDIO_ALERT_COUNT] = {
    "mcp_command", "battery_20", "battery_10", "sd_inserted", "sd_removed", "wifi_connected", "wifi_lost", "trap_sent",
};

const char *audio_svc_alert_name(audio_alert_t ev)
{
    return (unsigned)ev < AUDIO_ALERT_COUNT ? ALERT_NAMES[ev] : "?";
}

bool audio_svc_alert_parse(const char *name, audio_alert_t *out)
{
    for (int i = 0; name && i < AUDIO_ALERT_COUNT; i++) {
        if (!strcasecmp(name, ALERT_NAMES[i])) {
            *out = (audio_alert_t)i;
            return true;
        }
    }
    return false;
}

void audio_svc_get_alerts(audio_alert_cfg_t *out)
{
    memset(out, 0, sizeof *out);
}

esp_err_t audio_svc_set_alerts(const audio_alert_cfg_t *cfg)
{
    (void)cfg;
    return ESP_ERR_NOT_SUPPORTED;
}

void audio_svc_alert(audio_alert_t ev)
{
    (void)ev;   // no beeps on this board
}

esp_err_t audio_svc_live_open(bool force, uint32_t *id)
{
    (void)force;
    if (id) {
        *id = 0;
    }
    return ESP_ERR_NOT_SUPPORTED;
}

// -1 = "session closed": a reader exits at once (live_open never hands out an id here).
int audio_svc_live_read(uint32_t id, int16_t *frame, uint32_t timeout_ms)
{
    (void)id;
    (void)frame;
    (void)timeout_ms;
    return -1;
}

void audio_svc_live_close(uint32_t id)
{
    (void)id;
}
#endif  // !BOARD_HAS_AUDIO
