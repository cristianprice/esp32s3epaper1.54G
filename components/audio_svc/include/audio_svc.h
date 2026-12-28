// Audio service (PLAN section 9): ES8311 codec through esp_codec_dev on the shared I2C bus,
// I2S standard mode (MCLK 14, SCLK 15, LRCK 38, DOUT->DSDIN 45, DIN<-ASDOUT 16), PA_CTRL 46,
// codec/amplifier rail GPIO42 (low = on, board_audio_power()).
//
// - Recording: microphone -> PCM 16-bit mono WAV on the SD card (8/16/22.05/44.1 kHz ...),
//   default /recordings/rec-YYYYMMDD-HHMMSS.wav in local time (rec-NNNNN.wav before the
//   clock is set). Crash-safe: the header carries placeholder sizes from the start and is
//   patched every 2 s and at stop; a recording cut by a power loss or card removal is
//   repaired at the next boot / card insert.
// - Playback: WAV (PCM 8/16/24/32-bit, float, mono..8 ch) and MP3 (MPEG-1/2 Layer III, CBR or
//   VBR, 16-48 kHz) from an SD path or from a PSRAM buffer (MCP base64 data, optional
//   save_as). The I2S runs at the file's own rate when the ES8311 supports it (8, 11.025, 12,
//   16, 22.05, 24, 32, 44.1, 48 kHz); other rates are resampled to 48 kHz (16 kHz below 16 kHz).
//   Stereo is mixed down to mono (the ES8311 has one DAC) and sent to both I2S slots.
// - Live listen: 20 ms frames of 16 kHz mono s16 for one WebSocket consumer; frames are
//   dropped when it is slow, the recording never stalls.
// - Beeps: sine patterns mixed into playback (skipped while recording/monitoring), following
//   the volume with a separate beep-level offset; alert events switchable in NVS.
// - One thing at a time: recording (or monitoring) and playback exclude each other; starting
//   one while the other runs returns ESP_ERR_INVALID_STATE ("busy") unless force is set.
//   The amplifier is off and the codec rail is cut when idle.
//
// Threads: an "audio" task (internal stack) owns I2S and the codec, handles the command
// queue and writes NVS; an "audio_io" worker (PSRAM stack) reads/decodes files and writes
// recordings. The API functions below may be called from any task (not from an ISR); the
// control calls wait for the audio task's answer for at most AUDIO_CMD_TIMEOUT_MS (a stop
// that finalises a recording takes up to ~1 s on a slow card; a play with save_as writes the
// buffer to the card first). audio_svc_alert() and
// audio_svc_get_state() never block.
//
// Per board: the description above is the ES8311 board (BOARD_HAS_AUDIO 1, audio_svc.c). On
// boards without audio (BOARD_HAS_AUDIO 0, the ESP32-S3-GEEK) audio_stub.c implements this same
// API: audio_svc_start() returns ESP_ERR_NOT_SUPPORTED, every action returns
// ESP_ERR_NOT_SUPPORTED ("not available on this board"), the state reads idle and alerts are
// silently ignored.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AUDIO_REC_DIR            "/recordings"
#define AUDIO_PATH_MAX           256          // virtual SD path incl. NUL (= SD_VPATH_MAX)
#define AUDIO_REC_DEFAULT_RATE   16000
#define AUDIO_LIVE_RATE          16000
#define AUDIO_LIVE_FRAME_SAMPLES 320          // 20 ms at 16 kHz, s16 mono = 640 bytes
#define AUDIO_MAX_BUFFER         (1536 * 1024)   // largest playable PSRAM buffer (MCP data)
#define AUDIO_CMD_TIMEOUT_MS     10000
#define AUDIO_MIC_GAIN_MAX_DB    42.0f        // ES8311 PGA: 0..42 dB in 6 dB steps
#define AUDIO_DEFAULT_VOLUME     70
#define AUDIO_DEFAULT_MIC_GAIN   30.0f
#define AUDIO_DEFAULT_BEEP_DB    (-6)

// Errors: ESP_ERR_INVALID_STATE = busy (or not in a state that allows it, e.g. pause when
// idle), ESP_ERR_NOT_FOUND = no such file, ESP_ERR_NOT_SUPPORTED = unsupported/corrupt audio,
// ESP_ERR_INVALID_RESPONSE = no SD card, ESP_ERR_INVALID_SIZE = card full / too big,
// ESP_ERR_INVALID_ARG, ESP_ERR_NO_MEM, ESP_ERR_TIMEOUT. audio_svc_err_str() gives the text.
const char *audio_svc_err_str(esp_err_t err);

typedef enum {
    AUDIO_IDLE,
    AUDIO_RECORDING,      // microphone -> file (live listen may also be on)
    AUDIO_MONITORING,     // microphone -> live listen only
    AUDIO_PLAYING,
    AUDIO_PAUSED,
} audio_mode_t;
const char *audio_svc_mode_name(audio_mode_t mode);   // "idle", "recording", ...

typedef struct {
    char path[AUDIO_PATH_MAX];
    uint32_t duration_ms;
    uint64_t size;            // file bytes incl. the 44-byte header
    esp_err_t err;            // ESP_OK, or why the recording ended early (card removed/full)
} audio_rec_result_t;

typedef struct {
    audio_mode_t mode;
    char path[AUDIO_PATH_MAX];  // file recorded or played; "" for a buffer (see source)
    const char *source;         // "file", "buffer" or ""
    const char *format;         // "wav", "mp3" or ""
    uint32_t rate;              // I2S rate now
    uint32_t src_rate;          // file rate (playback)
    uint16_t src_channels;
    uint32_t elapsed_ms;        // position (playback) or length so far (recording)
    uint32_t duration_ms;       // playback: file duration (0 = unknown); recording: max_seconds*1000 or 0
    uint64_t bytes;             // recording: bytes written to the card so far
    float peak_db, rms_db;      // last ~100 ms, dBFS (-96 = silence); input or output
    int level;                  // 0..100 meter (-60..0 dBFS RMS)
    int volume;                 // 0..100
    float mic_gain_db;
    bool live_active;
    uint32_t live_frames, live_dropped;
    uint32_t underruns;         // playback: blocks padded with silence (card too slow)
    uint32_t overruns;          // recording: blocks lost (card stalled longer than the ring)
    bool powered;               // codec rail on
    char last_error[64];
    audio_rec_result_t last_rec;  // the last finished recording
} audio_state_t;

// After board_i2c_init() and sd_service_start() (so its shutdown hook runs before the SD
// card's) and after nvs_flash_init(). Allocates the PSRAM rings, loads NVS settings, starts
// both tasks, registers the shutdown hook and repairs a recording interrupted by power loss.
esp_err_t audio_svc_start(void);

void audio_svc_get_state(audio_state_t *out);

// ---- recording ----
typedef struct {
    uint32_t rate;            // 0 = 16000; 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000
    uint32_t max_seconds;     // 0 = until stopped (or the card is full)
    const char *path;         // NULL = automatic name in /recordings; must end in ".wav"
    bool set_gain;            // false = keep the current microphone gain
    float gain_db;            // 0..42 when set_gain
    bool force;               // stop a playback first
} audio_rec_opts_t;
// path_out (optional) receives the file name.
esp_err_t audio_svc_record_start(const audio_rec_opts_t *opts, char *path_out, size_t path_len);
// Stops and finalises the header. out (optional): path, duration, size.
esp_err_t audio_svc_record_stop(audio_rec_result_t *out);

// ---- playback ----
esp_err_t audio_svc_play_file(const char *path, bool force);
// Plays a WAV/MP3 held in memory (sniffed by content). Always takes ownership of data
// (allocate it with audio_svc_buffer_alloc(); it is freed when playback ends or on error).
// save_as (optional): also written to that SD path first (fails if it cannot be saved).
esp_err_t audio_svc_play_buffer(uint8_t *data, size_t len, const char *save_as, bool force);
// Decodes base64 (MCP "data") into a PSRAM buffer and calls audio_svc_play_buffer().
esp_err_t audio_svc_play_base64(const char *b64, size_t b64_len, const char *save_as, bool force);
uint8_t *audio_svc_buffer_alloc(size_t len);   // PSRAM
void audio_svc_buffer_free(uint8_t *data);
esp_err_t audio_svc_pause(void);
esp_err_t audio_svc_resume(void);
esp_err_t audio_svc_stop(void);                // stops playback, recording or monitoring

// ---- settings (saved in NVS) ----
esp_err_t audio_svc_set_volume(int volume);    // 0..100, 0.5 dB per step
int audio_svc_get_volume(void);
esp_err_t audio_svc_set_mic_gain(float db);    // 0..42
float audio_svc_get_mic_gain(void);

// ---- beeps and alerts ----
typedef enum {
    AUDIO_BEEP_SINGLE,
    AUDIO_BEEP_DOUBLE,
    AUDIO_BEEP_RISING,
    AUDIO_BEEP_FALLING,
} audio_beep_pattern_t;
const char *audio_svc_beep_pattern_name(audio_beep_pattern_t p);   // "single", ...
// "single"/"double"/"rising"/"falling" -> pattern; false if unknown.
bool audio_svc_beep_pattern_parse(const char *name, audio_beep_pattern_t *out);

typedef struct {
    audio_beep_pattern_t pattern;
    uint16_t freq_hz;         // 100..8000 (0 = 1000)
    uint16_t ms;              // per tone, 10..2000 (0 = 120)
    uint8_t count;            // 1..10 (0 = 1)
} audio_beep_t;
// Queues a beep (mixed into playback). ESP_ERR_INVALID_STATE while recording/monitoring.
esp_err_t audio_svc_beep(const audio_beep_t *beep);

typedef enum {
    AUDIO_ALERT_MCP_COMMAND,
    AUDIO_ALERT_BATTERY_20,
    AUDIO_ALERT_BATTERY_10,
    AUDIO_ALERT_SD_INSERTED,
    AUDIO_ALERT_SD_REMOVED,
    AUDIO_ALERT_WIFI_CONNECTED,
    AUDIO_ALERT_WIFI_LOST,
    AUDIO_ALERT_TRAP_SENT,
    AUDIO_ALERT_COUNT
} audio_alert_t;
const char *audio_svc_alert_name(audio_alert_t ev);   // "mcp_command", "battery_20", ...
bool audio_svc_alert_parse(const char *name, audio_alert_t *out);

typedef struct {
    uint32_t enabled;         // bit (1 << audio_alert_t)
    int beep_level_db;        // -40..+6, added to the volume for beeps
} audio_alert_cfg_t;
void audio_svc_get_alerts(audio_alert_cfg_t *out);
esp_err_t audio_svc_set_alerts(const audio_alert_cfg_t *cfg);   // saved by the audio task
// Fire-and-forget from any task (not ISR): beeps the event's pattern if it is enabled and
// nothing is being recorded. Never blocks.
void audio_svc_alert(audio_alert_t ev);

// ---- live listen (one consumer) ----
// Starts monitoring if idle (or joins a recording). Returns a session id > 0 in *id. A second
// open fails with ESP_ERR_INVALID_STATE unless force (the old session then reads -1).
// While playing: ESP_ERR_INVALID_STATE unless force (stops the playback).
esp_err_t audio_svc_live_open(bool force, uint32_t *id);
// Copies the next 20 ms frame (AUDIO_LIVE_FRAME_SAMPLES samples). Returns 1 with a frame,
// 0 on timeout, -1 when the session was closed or replaced.
int audio_svc_live_read(uint32_t id, int16_t *frame, uint32_t timeout_ms);
void audio_svc_live_close(uint32_t id);

#ifdef __cplusplus
}
#endif
