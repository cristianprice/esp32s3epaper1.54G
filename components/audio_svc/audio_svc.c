// Audio service: "audio" task (codec, I2S, commands, NVS) and "audio_io" worker (SD card
// files, MP3 decode, WAV writer). See include/audio_svc.h for the behaviour.
//
// Data paths (rings in PSRAM, single producer / single consumer, no locks):
//   playback:  file/buffer -> au_src (WAV/MP3 -> mono, resampled) -> s_play_ring -> audio task
//              (volume, beep mix, meter, mono->stereo) -> esp_codec_dev_write (I2S TX DMA)
//   recording: esp_codec_dev_read (I2S RX DMA) -> mic slot -> meter -> s_rec_ring -> worker
//              -> WAV on the card (header checkpoint every 2 s)
//              \-> resample to 16 kHz -> 20 ms frames -> s_live_ring -> WebSocket consumer
//
// Tasks and locks: API callers send a cmd_t to s_q and wait on s_reply_sem (s_api_lock lets one
// caller at a time wait for a reply; replies are matched by seq). The audio task owns
// the control state; s_state_lock guards the s_state copy that audio_svc_get_state()
// returns. The worker and the audio task hand jobs over with s_job_opened / s_job_done.
//
// Memory: rings, work buffers, the command queue storage and the ~5 KB context G are PSRAM
// (au_malloc). The audio task stack is internal because it writes NVS (flash) and talks I2C; the
// I2S DMA buffers are allocated internal by the driver, only while the codec is powered.
//
// Per board: compiled only when BOARD_HAS_AUDIO (ES8311 board); on boards without audio (the
// GEEK) audio_stub.c provides the same API instead.
#include <math.h>
#include <stdatomic.h>
#include <string.h>
#include <strings.h>
#include "au_core.h"
#include "audio_svc.h"
#include "board.h"
#if BOARD_HAS_AUDIO
#include "driver/i2s_std.h"
#include "es8311_codec.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include "sd_service.h"
#include "soc/gpio_reg.h"

static const char *TAG = "audio";

// ---- tuning ----
#define CTRL_STACK          4608      // internal: writes NVS, talks to the codec over I2C
#define CTRL_PRIO           6         // above httpd (5): I2S must be fed in time
#define IO_STACK            6144      // PSRAM: SD card and MP3 decode only, never flash/NVS
#define IO_PRIO             4
#define CMD_QUEUE_LEN       8
#define PLAY_RING_SIZE      (64 * 1024)    // 0.7 s at 48 kHz mono
#define REC_RING_SIZE       (256 * 1024)   // 8 s at 16 kHz, 3 s at 44.1 kHz
#define LIVE_RING_SIZE      (32 * 1024)    // PSRAM, 51 frames = 1 s: rides out a busy server task
#define OUT_BLOCK           256            // frames per I2S write
#define IN_BLOCK_MAX        480            // 10 ms at 48 kHz
// s_live_tmp: one capture block (>= 8 kHz) resampled to the live rate
#define LIVE_TMP_SAMPLES    (IN_BLOCK_MAX * AUDIO_LIVE_RATE / 8000 + 4)
#define IO_CHUNK            (16 * 1024)    // SD write chunk / decode chunk (bytes)
#define CHECKPOINT_MS       2000
#define JOB_OPEN_TIMEOUT_MS 8000           // open phase incl. save_as of a 1.5 MB buffer
#define PREFILL_MS          250
#define PA_OFF_MS           300            // output idle this long: close (amplifier off)
#define POWER_OFF_MS        5000           // codec idle this long: delete, rail off
#define NVS_SAVE_DELAY_MS   2000
#define HW_OUT_VOL          85             // esp_codec_dev 0..100; user volume is in software
#define MIC_SLOT            0              // ES8311 ADC data on the left slot (no_dac_ref)
#define BEEP_FIFO           4
#define IN_SETTLE_MS        250            // input dropped after each open: the ADC starts with a
                                           // full-scale step that decays over ~250 ms
#define NVS_NS              "audio"

// ---- commands ----
typedef enum {
    CMD_REC_START, CMD_REC_STOP, CMD_PLAY, CMD_PAUSE, CMD_RESUME, CMD_STOP, CMD_VOLUME,
    CMD_MIC_GAIN, CMD_BEEP, CMD_ALERTS, CMD_LIVE_OPEN, CMD_LIVE_CLOSE, CMD_SHUTDOWN,
    CMD_REPAIR, CMD_EV_REC_FAILED,
} cmd_type_t;

typedef struct {
    cmd_type_t type;
    uint32_t seq;            // 0 = no reply wanted
    bool force;
    union {
        struct { uint32_t rate, max_s; float gain; char path[AUDIO_PATH_MAX]; } rec;
        struct { char path[AUDIO_PATH_MAX]; uint8_t *buf; size_t len; char save_as[AUDIO_PATH_MAX]; } play;
        int volume;
        float gain;
        au_beep_req_t beep;
        audio_alert_cfg_t alerts;
        uint32_t live_id;
    } u;
} cmd_t;

typedef struct {
    uint32_t seq;
    esp_err_t err;
    uint32_t value;
    audio_rec_result_t rec;
} reply_t;

// ---- worker jobs ----
typedef enum { JOB_PLAY, JOB_REC, JOB_REPAIR } job_type_t;
typedef struct {
    job_type_t type;
    char path[AUDIO_PATH_MAX];      // play/repair path, record path ("" = automatic)
    uint8_t *buf;                   // play from memory (owned by the job)
    size_t len;
    char save_as[AUDIO_PATH_MAX];
    uint32_t rate;
} job_t;

typedef struct {
    int err;                        // AU_* of the open phase
    au_src_info_t info;
    char path[AUDIO_PATH_MAX];
    audio_rec_result_t rec;         // at the end of a recording
} job_res_t;

static QueueHandle_t s_q;
static SemaphoreHandle_t s_api_lock, s_reply_sem, s_state_lock, s_job_opened, s_job_done, s_live_sem;
static TaskHandle_t s_ctrl_task, s_io_task;
static uint32_t s_seq;
static bool s_started;

static atomic_bool s_job_stop, s_play_eof;
static atomic_uint_fast64_t s_rec_bytes;
static atomic_int s_rec_fail;       // AU_* error of the worker while recording
static bool s_job_active;

static au_ring_t s_play_ring, s_rec_ring, s_live_ring;
static int16_t *s_out;              // OUT_BLOCK * 2 (stereo)
static int16_t *s_mono;             // max(OUT_BLOCK, IN_BLOCK_MAX)
static int16_t *s_beepbuf;          // OUT_BLOCK
static int16_t *s_in;               // IN_BLOCK_MAX * 2 (stereo)
static int16_t *s_live_tmp;         // one input block resampled to 16 kHz (sized in audio_svc_start)
static size_t s_live_n;
static au_rs_t s_live_rs;
static uint8_t *s_io_buf;           // worker chunk (PSRAM)

// codec
static i2s_chan_handle_t s_tx, s_rx;
static const audio_codec_data_if_t *s_data_if;
static const audio_codec_ctrl_if_t *s_ctrl_if;
static const audio_codec_gpio_if_t *s_gpio_if;
static const audio_codec_if_t *s_codec_if;
static esp_codec_dev_handle_t s_play_dev, s_rec_dev;
static bool s_powered, s_out_open, s_in_open;
static uint32_t s_rate;
static int64_t s_idle_since_ms;

// control state (audio task only, mirrored into s_state)
static _Atomic audio_mode_t s_mode;
static bool s_shutdown;
static int s_volume = AUDIO_DEFAULT_VOLUME;
static float s_mic_gain = AUDIO_DEFAULT_MIC_GAIN;
static int32_t s_vol_q16;
static audio_alert_cfg_t s_alerts;
static bool s_nvs_dirty;
static uint32_t s_in_settle;            // input frames still to drop after an open
static int64_t s_nvs_dirty_ms;
static uint64_t s_play_samples, s_rec_frames, s_rec_max_frames;
static uint32_t s_underruns, s_overruns;
static au_meter_t s_meter;
static int64_t s_meter_ms;
static bool s_beep_on;
static int s_beep_n;
static _Atomic uint32_t s_live_id;
static atomic_bool s_live_flush;
static uint32_t s_live_gen;
static atomic_uint s_live_frames, s_live_dropped;

// Larger state (~5 KB) lives in one PSRAM block instead of internal .bss.
typedef struct {
    cmd_t cmd;                      // the command being handled (keeps the task stack small)
    reply_t reply;
    job_t job;
    job_res_t job_res;
    audio_state_t state;
    au_beep_t beep;
    au_beep_req_t beep_fifo[BEEP_FIFO];
    int16_t live_acc[AUDIO_LIVE_FRAME_SAMPLES];
    char rec_marker[AUDIO_PATH_MAX];
} ctx_t;
static ctx_t *G;
#define s_cmd (G->cmd)
#define s_reply (G->reply)
#define s_job (G->job)
#define s_job_res (G->job_res)
#define s_state (G->state)
#define s_beep (G->beep)
#define s_beep_fifo (G->beep_fifo)
#define s_live_acc (G->live_acc)
#define s_rec_marker (G->rec_marker)

// ---------------------------------------------------------------------------------------
// helpers
// ---------------------------------------------------------------------------------------
static esp_err_t au2esp(int e)
{
    switch (e) {
    case AU_OK: case AU_EOF: return ESP_OK;
    case AU_ERR_INVALID: return ESP_ERR_INVALID_ARG;
    case AU_ERR_NOT_FOUND: return ESP_ERR_NOT_FOUND;
    case AU_ERR_NO_MEM: return ESP_ERR_NO_MEM;
    case AU_ERR_FORMAT: return ESP_ERR_NOT_SUPPORTED;
    case AU_ERR_BUSY: case AU_ERR_STATE: return ESP_ERR_INVALID_STATE;
    case AU_ERR_NO_CARD: return ESP_ERR_INVALID_RESPONSE;
    case AU_ERR_FULL: return ESP_ERR_INVALID_SIZE;
    default: return ESP_FAIL;
    }
}

const char *audio_svc_err_str(esp_err_t err)
{
    switch (err) {
    case ESP_OK: return "ok";
    case ESP_ERR_INVALID_STATE: return "busy";
    case ESP_ERR_NOT_FOUND: return "file not found";
    case ESP_ERR_NOT_SUPPORTED: return "unsupported or corrupt audio";
    case ESP_ERR_INVALID_RESPONSE: return "no SD card";
    case ESP_ERR_INVALID_SIZE: return "card full or too big";
    case ESP_ERR_INVALID_ARG: return "invalid argument";
    case ESP_ERR_NO_MEM: return "out of memory";
    case ESP_ERR_TIMEOUT: return "timeout";
    default: return esp_err_to_name(err);
    }
}

const char *audio_svc_mode_name(audio_mode_t m)
{
    static const char *n[] = { "idle", "recording", "monitoring", "playing", "paused" };
    return (unsigned)m < 5 ? n[m] : "?";
}

static int64_t now_ms(void)
{
    return au_now_ms();
}

static void state_lock(void) { xSemaphoreTake(s_state_lock, portMAX_DELAY); }
static void state_unlock(void) { xSemaphoreGive(s_state_lock); }

// Stores "what: reason" in s_state.last_error (shown by REST/MCP) and logs it.
static void set_error(const char *what, esp_err_t err)
{
    state_lock();
    snprintf(s_state.last_error, sizeof(s_state.last_error), "%s: %s", what, audio_svc_err_str(err));
    state_unlock();
    ESP_LOGW(TAG, "%s: %s", what, audio_svc_err_str(err));
}

// Sets the mode (atomic, read lock-free by the API side) and mirrors it into s_state; idle and
// monitoring clear the per-file fields.
static void publish_mode(audio_mode_t m)
{
    atomic_store(&s_mode, m);
    state_lock();
    s_state.mode = m;
    if (m == AUDIO_IDLE || m == AUDIO_MONITORING) {
        s_state.path[0] = 0;
        s_state.source = "";
        s_state.format = "";
        s_state.elapsed_ms = s_state.duration_ms = 0;
        s_state.bytes = 0;
        s_state.src_rate = 0;
        s_state.src_channels = 0;
    }
    state_unlock();
}

// ---------------------------------------------------------------------------------------
// NVS: all writes run in the audio task (internal stack). nvs_load() is the exception: it runs
// once from audio_svc_start() in the caller's task, before the audio task exists.
// ---------------------------------------------------------------------------------------
static void nvs_load(void)
{
    s_alerts.enabled = ~(1u << AUDIO_ALERT_MCP_COMMAND) & ((1u << AUDIO_ALERT_COUNT) - 1);
    s_alerts.beep_level_db = AUDIO_DEFAULT_BEEP_DB;
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uint8_t v8;
    int8_t i8;
    uint32_t u32;
    if (nvs_get_u8(h, "vol", &v8) == ESP_OK && v8 <= 100) {
        s_volume = v8;
    }
    if (nvs_get_i8(h, "mic", &i8) == ESP_OK && i8 >= 0 && i8 <= (int)AUDIO_MIC_GAIN_MAX_DB) {
        s_mic_gain = i8;
    }
    if (nvs_get_u32(h, "alerts", &u32) == ESP_OK) {
        s_alerts.enabled = u32 & ((1u << AUDIO_ALERT_COUNT) - 1);
    }
    if (nvs_get_i8(h, "beep_db", &i8) == ESP_OK && i8 >= -40 && i8 <= 6) {
        s_alerts.beep_level_db = i8;
    }
    size_t len = sizeof(s_rec_marker);
    if (nvs_get_str(h, "rec_open", s_rec_marker, &len) != ESP_OK) {
        s_rec_marker[0] = 0;
    }
    nvs_close(h);
}

static void nvs_save_settings(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    nvs_set_u8(h, "vol", (uint8_t)s_volume);
    nvs_set_i8(h, "mic", (int8_t)lrintf(s_mic_gain));
    nvs_set_u32(h, "alerts", s_alerts.enabled);
    nvs_set_i8(h, "beep_db", (int8_t)s_alerts.beep_level_db);
    nvs_commit(h);
    nvs_close(h);
    s_nvs_dirty = false;
}

// "rec_open" names the recording being written; it is cleared once the header is final, so a
// marker found at boot or card insert means "repair this file" (start_repair()).
static void nvs_set_marker(const char *path)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    if (path && path[0]) {
        nvs_set_str(h, "rec_open", path);
        snprintf(s_rec_marker, sizeof(s_rec_marker), "%s", path);
    } else {
        nvs_erase_key(h, "rec_open");
        s_rec_marker[0] = 0;
    }
    nvs_commit(h);
    nvs_close(h);
}

static void mark_dirty(void)
{
    s_nvs_dirty = true;
    s_nvs_dirty_ms = now_ms();
}

// ---------------------------------------------------------------------------------------
// Codec and I2S (audio task only)
// ---------------------------------------------------------------------------------------
// Deletes the codec objects and I2S channels and cuts the codec/amplifier rail. Also the error
// path of codec_power_up(), so every handle may be NULL here.
static void codec_power_down(void)
{
    if (s_play_dev) {
        if (s_out_open || s_in_open) {
            esp_codec_dev_close(s_play_dev);
            esp_codec_dev_close(s_rec_dev);
        }
        esp_codec_dev_delete(s_play_dev);
        s_play_dev = NULL;
    }
    if (s_rec_dev) {
        esp_codec_dev_delete(s_rec_dev);
        s_rec_dev = NULL;
    }
    s_out_open = s_in_open = false;
    if (s_codec_if) { audio_codec_delete_codec_if(s_codec_if); s_codec_if = NULL; }
    if (s_ctrl_if) { audio_codec_delete_ctrl_if(s_ctrl_if); s_ctrl_if = NULL; }
    if (s_gpio_if) { audio_codec_delete_gpio_if(s_gpio_if); s_gpio_if = NULL; }
    if (s_data_if) { audio_codec_delete_data_if(s_data_if); s_data_if = NULL; }
    if (s_tx) { i2s_channel_disable(s_tx); i2s_del_channel(s_tx); s_tx = NULL; }
    if (s_rx) { i2s_channel_disable(s_rx); i2s_del_channel(s_rx); s_rx = NULL; }
    if (s_powered) {
        board_audio_power(false);
        s_powered = false;
        ESP_LOGI(TAG, "codec off (audio task stack free %u)", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    }
    state_lock();
    s_state.powered = false;
    s_state.rate = 0;
    state_unlock();
}

// Rail on, one duplex I2S port, then a fresh ES8311 instance: es8311_codec_new() writes the
// codec registers, so the codec is recreated at every power-up (INTEGRATION.md, codec power).
static esp_err_t codec_power_up(void)
{
    if (s_powered) {
        return ESP_OK;
    }
    board_audio_power(true);
    s_powered = true;
    vTaskDelay(pdMS_TO_TICKS(20));     // rail settles before the ES8311 is configured

    // One I2S port, TX and RX sharing the clocks (as in Waveshare's 07_Audio_Test).
    // esp_codec_dev reconfigures slot width and clock at every open.
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    chan_cfg.auto_clear = true;        // silence when not fed (pause, underrun)
    chan_cfg.dma_desc_num = 4;
    chan_cfg.dma_frame_num = 256;      // 4 x 256 frames: 21 ms at 48 kHz per direction
    esp_err_t err = i2s_new_channel(&chan_cfg, &s_tx, &s_rx);
    if (err == ESP_OK) {
        i2s_std_config_t std_cfg = {
            .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(16000),
            .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
            .gpio_cfg = {
                .mclk = BOARD_I2S_MCLK,
                .bclk = BOARD_I2S_SCLK,
                .ws = BOARD_I2S_LRCK,
                .dout = BOARD_I2S_DSDIN,
                .din = BOARD_I2S_ASDOUT,
            },
        };
        err = i2s_channel_init_std_mode(s_tx, &std_cfg);
        if (err == ESP_OK) {
            err = i2s_channel_init_std_mode(s_rx, &std_cfg);
        }
    }
    if (err == ESP_OK) {
        // MCLK must run while the codec registers are written
        i2s_channel_enable(s_tx);
        i2s_channel_enable(s_rx);
        audio_codec_i2s_cfg_t i2s_cfg = { .port = 0, .rx_handle = s_rx, .tx_handle = s_tx };
        s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
        audio_codec_i2c_cfg_t i2c_cfg = { .port = 0, .addr = ES8311_CODEC_DEFAULT_ADDR, .bus_handle = board_i2c_bus() };
        s_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
        s_gpio_if = audio_codec_new_gpio();
        if (!s_data_if || !s_ctrl_if || !s_gpio_if || !i2c_cfg.bus_handle) {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        es8311_codec_cfg_t es_cfg = {
            .ctrl_if = s_ctrl_if,
            .gpio_if = s_gpio_if,
            .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
            .pa_pin = BOARD_PA_CTRL,
            .pa_reverted = false,
            .master_mode = false,
            .use_mclk = true,
            .no_dac_ref = true,            // right ADC slot empty instead of the DAC loopback
            .hw_gain = { .pa_gain = 6 },   // board_cfg.txt: pa_gain 6
        };
        s_codec_if = es8311_codec_new(&es_cfg);
        if (!s_codec_if) {
            err = ESP_FAIL;
        }
    }
    if (err == ESP_OK) {
        esp_codec_dev_cfg_t dev_cfg = { .dev_type = ESP_CODEC_DEV_TYPE_OUT, .codec_if = s_codec_if, .data_if = s_data_if };
        s_play_dev = esp_codec_dev_new(&dev_cfg);
        dev_cfg.dev_type = ESP_CODEC_DEV_TYPE_IN;
        s_rec_dev = esp_codec_dev_new(&dev_cfg);
        if (!s_play_dev || !s_rec_dev) {
            err = ESP_FAIL;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "codec init failed: %s", esp_err_to_name(err));
        codec_power_down();
        return ESP_FAIL;
    }
    state_lock();
    s_state.powered = true;
    state_unlock();
    ESP_LOGI(TAG, "codec on");
    return ESP_OK;
}

// Driven output levels (output register: these pins are output-only, so gpio_get_level()
// would read 0): GPIO42 low = codec/amplifier rail on, GPIO46 high = amplifier enabled.
static void log_pa(const char *what)
{
    const uint32_t out1 = REG_READ(GPIO_OUT1_REG);
    ESP_LOGI(TAG, "%s: PA_CTRL GPIO%d=%lu, rail GPIO%d=%lu (0 = on)", what, BOARD_PA_CTRL,
             (unsigned long)((out1 >> (BOARD_PA_CTRL - 32)) & 1), BOARD_AUDIO_PWR,
             (unsigned long)((out1 >> (BOARD_AUDIO_PWR - 32)) & 1));
}

// Closes both directions (amplifier off) and starts the idle timers of housekeeping().
static void codec_close(void)
{
    if (s_out_open) {
        esp_codec_dev_close(s_play_dev);     // amplifier off
        log_pa("output closed");
    }
    if (s_in_open) {
        esp_codec_dev_close(s_rec_dev);
    }
    s_out_open = s_in_open = false;
    s_idle_since_ms = now_ms();
}

// Opens the codec for output (playback, beeps) or input (microphone) at rate.
static esp_err_t codec_open(bool out, uint32_t rate)
{
    if ((out && s_out_open && s_rate == rate) || (!out && s_in_open && s_rate == rate)) {
        return ESP_OK;
    }
    esp_err_t err = codec_power_up();
    if (err != ESP_OK) {
        return err;
    }
    codec_close();
    esp_codec_dev_sample_info_t fs = { .bits_per_sample = 16, .channel = 2, .sample_rate = rate };
    if (esp_codec_dev_open(out ? s_play_dev : s_rec_dev, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "codec open %s %lu Hz failed", out ? "out" : "in", (unsigned long)rate);
        return ESP_FAIL;
    }
    if (out) {
        esp_codec_dev_set_out_vol(s_play_dev, HW_OUT_VOL);
        s_out_open = true;
        log_pa("output open");
    } else {
        esp_codec_dev_set_in_gain(s_rec_dev, s_mic_gain);
        // es8311_enable() switches the amplifier on in BOTH mode whatever the direction:
        // keep it off while only the microphone is used (no hiss, no feedback, less current)
        s_gpio_if->set(BOARD_PA_CTRL, false);
        s_in_open = true;
        s_in_settle = rate * IN_SETTLE_MS / 1000;
        log_pa("input open");
    }
    s_rate = rate;
    state_lock();
    s_state.rate = rate;
    state_unlock();
    return ESP_OK;
}

// ---------------------------------------------------------------------------------------
// Worker ("audio_io", PSRAM stack): files only. Never touches NVS, flash or the codec.
// ---------------------------------------------------------------------------------------
static bool exists_cb(const char *vpath, void *arg)
{
    (void)arg;
    return au_fexists(vpath);
}

// save_as of a played buffer: creates the parent folder and writes the data in IO_CHUNK pieces.
static int save_buffer(const char *vpath, const uint8_t *data, size_t len)
{
    char dir[AUDIO_PATH_MAX];
    snprintf(dir, sizeof(dir), "%s", vpath);
    char *slash = strrchr(dir, '/');
    if (slash && slash != dir) {
        *slash = 0;
        au_mkdir(dir);
    }
    au_file_t *f;
    int err = au_fopen(vpath, AU_OPEN_WRITE, &f);
    if (err) {
        return err;
    }
    size_t off = 0;
    while (off < len && err == AU_OK) {
        size_t n = len - off > IO_CHUNK ? IO_CHUNK : len - off;
        long w = au_fwrite(f, data + off, n);
        if (w <= 0) {
            err = w < 0 ? (int)w : AU_ERR_IO;
        } else {
            off += (size_t)w;
        }
    }
    int e2 = au_fclose(f);
    return err ? err : e2;
}

// Playback job. Open phase (save_as, open, sniff/parse) ends with s_job_opened; then it decodes
// into s_play_ring while there is room for a whole chunk, until EOF or s_job_stop. The file is
// locked in sd_service so it cannot be deleted or renamed while it plays. Always frees s_job.buf.
static void job_play(void)
{
    au_io_t io;
    au_src_t *src = NULL;
    bool locked = false;
    int err = AU_OK;
    memset(&s_job_res, 0, sizeof(s_job_res));
    if (s_job.buf) {
        if (s_job.save_as[0]) {
            err = save_buffer(s_job.save_as, s_job.buf, s_job.len);
        }
        if (!err) {
            au_io_open_mem(&io, s_job.buf, s_job.len);
        }
    } else {
        err = au_io_open_file(&io, s_job.path);
    }
    if (!err) {
        err = au_src_open(&io, &src, &s_job_res.info);   // takes io
    }
    if (!err && !s_job.buf) {
        locked = sd_file_lock(s_job.path, "audio playback") == ESP_OK;
    }
    s_job_res.err = err;
    xSemaphoreGive(s_job_opened);
    if (!err) {
        int16_t *pcm = (int16_t *)s_io_buf;
        const size_t max = IO_CHUNK / sizeof(int16_t);
        while (!atomic_load(&s_job_stop)) {
            if (au_ring_space(&s_play_ring) < IO_CHUNK) {
                vTaskDelay(pdMS_TO_TICKS(5));
                continue;
            }
            long n = au_src_read(src, pcm, max);
            if (n <= 0) {
                if (n < 0) {
                    ESP_LOGW(TAG, "decode error: %s", au_err_str((int)n));
                }
                break;
            }
            au_ring_write_all(&s_play_ring, pcm, (uint32_t)n * sizeof(int16_t));
        }
    }
    atomic_store(&s_play_eof, true);
    au_src_close(src);
    if (locked) {
        sd_file_unlock(s_job.path);
    }
    au_free(s_job.buf);
    s_job.buf = NULL;
}

// Recording job: picks the file name, writes the placeholder header (open phase), then drains
// s_rec_ring to the card with a header checkpoint every CHECKPOINT_MS. A write error is reported
// to the audio task with CMD_EV_REC_FAILED; the ring is still drained so the producer never
// blocks. On stop the header is finalised and the result left in s_job_res.rec.
static void job_rec(void)
{
    memset(&s_job_res, 0, sizeof(s_job_res));
    int err = AU_OK;
    char *path = s_job_res.path;
    if (s_job.path[0]) {
        snprintf(path, AUDIO_PATH_MAX, "%s", s_job.path);
        char dir[AUDIO_PATH_MAX];
        snprintf(dir, sizeof(dir), "%s", path);
        char *slash = strrchr(dir, '/');
        if (slash && slash != dir) {
            *slash = 0;
            au_mkdir(dir);
        }
    } else {
        au_mkdir(AUDIO_REC_DIR);
        time_t now;
        bool valid = au_wall_time(&now);
        err = au_rec_name(path, AUDIO_PATH_MAX, AUDIO_REC_DIR, now, valid,
                          valid ? 0 : au_rec_next_counter(AUDIO_REC_DIR), exists_cb, NULL);
    }
    au_wavw_t w;
    if (!err) {
        err = au_wavw_open(&w, path, s_job.rate, 1, 16);
    }
    bool locked = !err && sd_file_lock(path, "recording") == ESP_OK;
    s_job_res.err = err;
    xSemaphoreGive(s_job_opened);
    if (err) {
        return;
    }
    int64_t last_ckpt = now_ms();
    int64_t write_us = 0, slowest_us = 0;     // card time: the log line at the end
    uint32_t ring_max = 0;
    int fail = AU_OK;
    for (;;) {
        const uint32_t used = au_ring_used(&s_rec_ring);
        ring_max = used > ring_max ? used : ring_max;
        uint32_t n = au_ring_read(&s_rec_ring, s_io_buf, IO_CHUNK);
        if (n) {
            if (!fail) {
                const int64_t t0 = esp_timer_get_time();
                fail = au_wavw_write(&w, s_io_buf, n);
                const int64_t dt = esp_timer_get_time() - t0;
                write_us += dt;
                slowest_us = dt > slowest_us ? dt : slowest_us;
                atomic_store(&s_rec_bytes, w.data_bytes);
                if (fail) {
                    atomic_store(&s_rec_fail, fail);
                    cmd_t *ev = &(cmd_t){ .type = CMD_EV_REC_FAILED };
                    xQueueSend(s_q, ev, 0);
                }
            }
            continue;      // keep draining (also after a failure, so the producer never blocks)
        }
        if (atomic_load(&s_job_stop)) {
            break;
        }
        if (!fail && now_ms() - last_ckpt >= CHECKPOINT_MS) {
            au_wavw_checkpoint(&w);
            last_ckpt = now_ms();
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    int cerr = au_wavw_close(&w);
    if (locked) {
        sd_file_unlock(path);
    }
    ESP_LOGI(TAG, "recorder: %llu B written in %lld ms of card time (%.0f KB/s), slowest write %lld ms, "
             "ring peak %lu of %d KB", (unsigned long long)w.data_bytes, write_us / 1000,
             write_us ? (double)w.data_bytes * 1000.0 / 1024.0 / ((double)write_us / 1000.0) : 0.0,
             slowest_us / 1000, (unsigned long)(ring_max / 1024), REC_RING_SIZE / 1024);
    audio_rec_result_t *r = &s_job_res.rec;
    snprintf(r->path, sizeof(r->path), "%s", path);
    r->duration_ms = (uint32_t)(w.data_bytes * 1000u / ((uint64_t)w.rate * 2u));
    r->size = AU_WAV_HEADER_SIZE + w.data_bytes;
    r->err = au2esp(fail ? fail : cerr);
}

// Repair job: fixes the header of a recording cut by a power loss or card removal.
static void job_repair(void)
{
    bool changed = false;
    uint64_t bytes = 0;
    s_job_res.err = au_wav_repair(s_job.path, &changed, &bytes);
    if (s_job_res.err == AU_OK) {
        ESP_LOGI(TAG, "recording %s: %s (%llu bytes of audio)", s_job.path,
                 changed ? "header repaired" : "header was fine", (unsigned long long)bytes);
    } else {
        ESP_LOGW(TAG, "repair %s: %s", s_job.path, au_err_str(s_job_res.err));
    }
    xSemaphoreGive(s_job_opened);
}

// "audio_io" worker loop: one job per task notification, s_job_done when it has finished.
static void io_task(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        switch (s_job.type) {
        case JOB_PLAY: job_play(); break;
        case JOB_REC: job_rec(); break;
        case JOB_REPAIR: job_repair(); break;
        }
        xSemaphoreGive(s_job_done);
    }
}

// Control side: start a job and wait for its open phase. The caller owns s_job before this.
static int job_start(void)
{
    atomic_store(&s_job_stop, false);
    atomic_store(&s_play_eof, false);
    atomic_store(&s_rec_fail, AU_OK);
    atomic_store(&s_rec_bytes, 0);
    xSemaphoreTake(s_job_opened, 0);
    xSemaphoreTake(s_job_done, 0);
    s_job_active = true;
    xTaskNotifyGive(s_io_task);
    if (xSemaphoreTake(s_job_opened, pdMS_TO_TICKS(JOB_OPEN_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "worker open phase took more than %d ms: stopping it", JOB_OPEN_TIMEOUT_MS);
        atomic_store(&s_job_stop, true);
        if (xSemaphoreTake(s_job_done, pdMS_TO_TICKS(5000)) == pdTRUE) {
            s_job_active = false;     // else job_idle() keeps refusing new jobs until it ends
        }
        return AU_ERR_IO;
    }
    if (s_job_res.err != AU_OK) {
        xSemaphoreTake(s_job_done, pdMS_TO_TICKS(2000));
        s_job_active = false;
    }
    return s_job_res.err;
}

static void job_wait(bool stop, int timeout_ms);

// True when no worker job runs (stopping a leftover one first). s_job must never be touched
// while a job runs: the worker reads it and owns its buffer.
static bool job_idle(void)
{
    if (s_job_active) {
        job_wait(true, 3000);
    }
    return !s_job_active;
}

static void job_wait(bool stop, int timeout_ms)
{
    if (!s_job_active) {
        return;
    }
    if (stop) {
        atomic_store(&s_job_stop, true);
    }
    if (xSemaphoreTake(s_job_done, pdMS_TO_TICKS(timeout_ms)) == pdTRUE) {
        s_job_active = false;
    } else {
        ESP_LOGE(TAG, "worker job did not finish in %d ms", timeout_ms);
    }
}

// ---------------------------------------------------------------------------------------
// Control: playback, recording, live listen
// ---------------------------------------------------------------------------------------
static void live_reset_resampler(uint32_t rate)
{
    au_rs_init(&s_live_rs, rate, AUDIO_LIVE_RATE);
    s_live_n = 0;
}

// Stops the playback job and drops what is still buffered.
static void stop_playback(void)
{
    job_wait(true, 3000);
    au_ring_flush(&s_play_ring);
    publish_mode(AUDIO_IDLE);
    s_idle_since_ms = now_ms();
}

// Stops the recording job (header finalised by the worker), clears the NVS marker on success
// and, if a live listener is attached, keeps the microphone open as monitoring at 16 kHz.
static audio_rec_result_t stop_recording(void)
{
    job_wait(true, 5000);
    audio_rec_result_t r = s_job_res.rec;
    if (s_job_active) {
        r.err = ESP_ERR_TIMEOUT;
    }
    if (r.err == ESP_OK) {
        nvs_set_marker(NULL);      // header final: nothing to repair
    }
    ESP_LOGI(TAG, "recording stopped: %s, %lu ms, %llu bytes%s%s", r.path, (unsigned long)r.duration_ms,
             (unsigned long long)r.size, r.err ? ", error: " : "", r.err ? audio_svc_err_str(r.err) : "");
    state_lock();
    s_state.last_rec = r;
    state_unlock();
    au_ring_flush(&s_rec_ring);
    if (atomic_load(&s_live_id)) {
        if (codec_open(false, AUDIO_LIVE_RATE) == ESP_OK) {
            live_reset_resampler(AUDIO_LIVE_RATE);
            publish_mode(AUDIO_MONITORING);
            return r;
        }
        atomic_store(&s_live_id, 0);
    }
    codec_close();
    publish_mode(AUDIO_IDLE);
    return r;
}

static void end_live_if_monitoring(void)
{
    if (atomic_load(&s_mode) == AUDIO_MONITORING) {
        codec_close();
        publish_mode(AUDIO_IDLE);
    }
}

// Frees whatever a capture or playback holds so that something else can start.
static esp_err_t make_room(bool for_capture, bool force)
{
    audio_mode_t m = atomic_load(&s_mode);
    if (m == AUDIO_PLAYING || m == AUDIO_PAUSED) {
        if (!force && for_capture) {
            return ESP_ERR_INVALID_STATE;
        }
        stop_playback();
    } else if (m == AUDIO_RECORDING) {
        if (!force || for_capture) {
            return ESP_ERR_INVALID_STATE;
        }
        stop_recording();
        atomic_store(&s_live_id, 0);
        end_live_if_monitoring();
    } else if (m == AUDIO_MONITORING && !for_capture) {
        if (!force) {
            return ESP_ERR_INVALID_STATE;
        }
        atomic_store(&s_live_id, 0);
        end_live_if_monitoring();
    }
    return ESP_OK;
}

// CMD_REC_START: validate, make room (busy rule), start the worker job, set the NVS marker,
// then open the microphone at the recording rate.
static esp_err_t do_rec_start(const cmd_t *c)
{
    uint32_t rate = c->u.rec.rate ? c->u.rec.rate : AUDIO_REC_DEFAULT_RATE;
    if (!au_codec_rate_ok(rate)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (c->u.rec.path[0]) {
        size_t l = strlen(c->u.rec.path);
        if (l < 5 || strcasecmp(c->u.rec.path + l - 4, ".wav")) {
            return ESP_ERR_INVALID_ARG;
        }
    }
    esp_err_t err = make_room(true, c->force);
    if (err != ESP_OK) {
        return err;
    }
    if (!sd_is_mounted()) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (c->u.rec.gain >= 0) {
        s_mic_gain = c->u.rec.gain > AUDIO_MIC_GAIN_MAX_DB ? AUDIO_MIC_GAIN_MAX_DB : c->u.rec.gain;
        mark_dirty();
        if (s_in_open) {
            esp_codec_dev_set_in_gain(s_rec_dev, s_mic_gain);
        }
    }
    if (!job_idle()) {
        return ESP_ERR_INVALID_STATE;
    }
    s_beep_on = false;               // queued beeps would play after the recording
    s_beep_n = 0;
    au_ring_flush(&s_rec_ring);
    memset(&s_job, 0, sizeof(s_job));
    s_job.type = JOB_REC;
    s_job.rate = rate;
    snprintf(s_job.path, sizeof(s_job.path), "%s", c->u.rec.path);
    int jerr = job_start();
    if (jerr != AU_OK) {
        return au2esp(jerr);
    }
    nvs_set_marker(s_job_res.path);
    err = codec_open(false, rate);
    if (err != ESP_OK) {
        stop_recording();
        return err;
    }
    if (atomic_load(&s_live_id)) {
        live_reset_resampler(rate);
    }
    s_rec_frames = 0;
    s_rec_max_frames = (uint64_t)c->u.rec.max_s * rate;
    s_overruns = 0;
    memset(&s_meter, 0, sizeof(s_meter));
    state_lock();
    snprintf(s_state.path, sizeof(s_state.path), "%s", s_job_res.path);
    s_state.source = "file";
    s_state.format = "wav";
    s_state.src_rate = rate;
    s_state.src_channels = 1;
    s_state.elapsed_ms = 0;
    s_state.duration_ms = c->u.rec.max_s * 1000u;
    s_state.bytes = 0;
    s_state.overruns = 0;
    s_state.last_error[0] = 0;
    state_unlock();
    publish_mode(AUDIO_RECORDING);
    ESP_LOGI(TAG, "recording %s at %lu Hz%s", s_job_res.path, (unsigned long)rate,
             c->u.rec.max_s ? " (time limit)" : "");
    return ESP_OK;
}

// CMD_PLAY: takes the buffer out of the command (the job owns it from here), starts the worker
// job, opens the output at the source's rate and waits up to ~1.5 s for PREFILL_MS of audio.
static esp_err_t do_play(cmd_t *c)
{
    uint8_t *buf = c->u.play.buf;
    c->u.play.buf = NULL;
    esp_err_t err = make_room(false, c->force);
    if (err != ESP_OK) {
        au_free(buf);
        return err;
    }
    if (!buf && !sd_is_mounted()) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!job_idle()) {
        au_free(buf);
        return ESP_ERR_INVALID_STATE;
    }
    s_beep_on = false;
    au_ring_flush(&s_play_ring);
    memset(&s_job, 0, sizeof(s_job));
    s_job.type = JOB_PLAY;
    s_job.buf = buf;
    s_job.len = c->u.play.len;
    snprintf(s_job.path, sizeof(s_job.path), "%s", c->u.play.path);
    snprintf(s_job.save_as, sizeof(s_job.save_as), "%s", c->u.play.save_as);
    int jerr = job_start();     // the job frees buf in every case
    if (jerr != AU_OK) {
        return au2esp(jerr);
    }
    const au_src_info_t *in = &s_job_res.info;
    err = codec_open(true, in->out_rate);
    if (err != ESP_OK) {
        job_wait(true, 3000);
        return err;
    }
    // prefill so the first blocks do not underrun
    const uint32_t want = in->out_rate * PREFILL_MS / 1000u * sizeof(int16_t);
    for (int i = 0; i < 300 && au_ring_used(&s_play_ring) < want && !atomic_load(&s_play_eof); i++) {
        vTaskDelay(pdMS_TO_TICKS(5));
    }
    s_play_samples = 0;
    s_underruns = 0;
    memset(&s_meter, 0, sizeof(s_meter));
    state_lock();
    snprintf(s_state.path, sizeof(s_state.path), "%s", buf ? c->u.play.save_as : c->u.play.path);
    s_state.source = buf ? "buffer" : "file";
    s_state.format = in->kind == AU_KIND_MP3 ? "mp3" : "wav";
    s_state.src_rate = in->in_rate;
    s_state.src_channels = in->channels;
    s_state.duration_ms = in->duration_ms;
    s_state.elapsed_ms = 0;
    s_state.underruns = 0;
    s_state.last_error[0] = 0;
    state_unlock();
    publish_mode(AUDIO_PLAYING);
    ESP_LOGI(TAG, "playing %s (%s, %lu Hz, %u ch, %lu ms) at %lu Hz", buf ? "buffer" : c->u.play.path,
             s_state.format, (unsigned long)in->in_rate, in->channels, (unsigned long)in->duration_ms,
             (unsigned long)in->out_rate);
    return ESP_OK;
}

// Starts the next queued beep when none plays; opens the output at 48 kHz if nothing else runs.
static void beep_next(void)
{
    if (s_beep_on || s_beep_n == 0) {
        return;
    }
    au_beep_req_t r = s_beep_fifo[0];
    memmove(s_beep_fifo, s_beep_fifo + 1, (size_t)(s_beep_n - 1) * sizeof(r));
    s_beep_n--;
    uint32_t rate = s_out_open ? s_rate : 48000;
    if (!s_out_open && codec_open(true, rate) != ESP_OK) {
        return;
    }
    s_beep_on = au_beep_start(&s_beep, &r, rate) == AU_OK;
}

// One output block: playback ring (or silence) + beep, volume, meter, I2S.
static void pump_output(void)
{
    audio_mode_t m = atomic_load(&s_mode);
    beep_next();
    bool playing = m == AUDIO_PLAYING;
    if (!playing && !s_beep_on) {
        return;
    }
    size_t got = 0;
    if (playing) {
        got = au_ring_read(&s_play_ring, s_mono, OUT_BLOCK * sizeof(int16_t)) / sizeof(int16_t);
        au_gain16(s_mono, got, s_vol_q16);
        if (got < OUT_BLOCK && !atomic_load(&s_play_eof)) {
            s_underruns++;
        }
    }
    memset(s_mono + got, 0, (OUT_BLOCK - got) * sizeof(int16_t));
    if (s_beep_on) {
        size_t b = au_beep_render(&s_beep, s_beepbuf, OUT_BLOCK);
        float db = au_volume_db(s_volume) + (float)s_alerts.beep_level_db;
        au_mix16(s_mono, s_beepbuf, b, s_volume ? au_db_to_q16(db) : 0);
        if (!au_beep_active(&s_beep)) {
            s_beep_on = false;
            s_idle_since_ms = now_ms();
        }
    }
    au_meter_feed(&s_meter, s_mono, OUT_BLOCK);
    au_mono_to_stereo(s_mono, OUT_BLOCK, s_out);
    if (!s_out_open || esp_codec_dev_write(s_play_dev, s_out, OUT_BLOCK * 2 * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
        vTaskDelay(pdMS_TO_TICKS(5));   // never spin at this priority
    }
    if (playing) {
        s_play_samples += got;
        if (got == 0 && atomic_load(&s_play_eof) && au_ring_used(&s_play_ring) == 0) {
            job_wait(false, 1000);
            ESP_LOGI(TAG, "playback finished (%lu underruns)", (unsigned long)s_underruns);
            publish_mode(AUDIO_IDLE);
            s_idle_since_ms = now_ms();
        }
    }
}

// Resamples a capture block to 16 kHz and pushes whole 20 ms frames to the live ring.
static void live_push(const int16_t *mono, size_t n)
{
    size_t k = au_rs_process(&s_live_rs, mono, n, s_live_tmp, LIVE_TMP_SAMPLES);
    for (size_t i = 0; i < k; i++) {
        s_live_acc[s_live_n++] = s_live_tmp[i];
        if (s_live_n == AUDIO_LIVE_FRAME_SAMPLES) {
            s_live_n = 0;
            if (au_ring_write_all(&s_live_ring, s_live_acc, sizeof(s_live_acc))) {
                atomic_fetch_add(&s_live_frames, 1);
                xSemaphoreGive(s_live_sem);
            } else {
                atomic_fetch_add(&s_live_dropped, 1);   // consumer too slow: drop, never wait
            }
        }
    }
}

// One input block (10 ms): I2S -> mic slot -> meter -> recording ring / live frames.
static void pump_capture(void)
{
    if (!s_in_open) {
        vTaskDelay(pdMS_TO_TICKS(10));
        return;
    }
    size_t n = s_rate / 100;
    if (n > IN_BLOCK_MAX) {
        n = IN_BLOCK_MAX;
    }
    if (esp_codec_dev_read(s_rec_dev, s_in, (int)(n * 2 * sizeof(int16_t))) != ESP_CODEC_DEV_OK) {
        vTaskDelay(pdMS_TO_TICKS(5));
        return;
    }
    if (s_in_settle) {
        s_in_settle = s_in_settle > n ? s_in_settle - (uint32_t)n : 0;
        return;
    }
    au_pick_slot(s_in, n, MIC_SLOT, s_mono);
    au_meter_feed(&s_meter, s_mono, n);
    if (atomic_load(&s_mode) == AUDIO_RECORDING) {
        if (!au_ring_write_all(&s_rec_ring, s_mono, (uint32_t)(n * sizeof(int16_t)))) {
            s_overruns++;
        }
        s_rec_frames += n;
    }
    if (atomic_load(&s_live_id)) {
        live_push(s_mono, n);
    }
    if (atomic_load(&s_mode) == AUDIO_RECORDING && s_rec_max_frames && s_rec_frames >= s_rec_max_frames) {
        ESP_LOGI(TAG, "recording time limit reached");
        stop_recording();
    }
}

// Every 100 ms: meter reading, counters and position into s_state for audio_svc_get_state().
static void update_state(void)
{
    int64_t t = now_ms();
    if (t - s_meter_ms < 100) {
        return;
    }
    s_meter_ms = t;
    float pk, rms;
    int lvl;
    au_meter_take(&s_meter, &pk, &rms, &lvl);
    audio_mode_t m = atomic_load(&s_mode);
    state_lock();
    s_state.peak_db = pk;
    s_state.rms_db = rms;
    s_state.level = lvl;
    s_state.volume = s_volume;
    s_state.mic_gain_db = s_mic_gain;
    s_state.live_active = atomic_load(&s_live_id) != 0;
    s_state.live_frames = atomic_load(&s_live_frames);
    s_state.live_dropped = atomic_load(&s_live_dropped);
    if (m == AUDIO_PLAYING || m == AUDIO_PAUSED) {
        s_state.elapsed_ms = s_rate ? (uint32_t)(s_play_samples * 1000u / s_rate) : 0;
        s_state.underruns = s_underruns;
    } else if (m == AUDIO_RECORDING) {
        s_state.elapsed_ms = s_rate ? (uint32_t)(s_rec_frames * 1000u / s_rate) : 0;
        s_state.bytes = atomic_load(&s_rec_bytes);
        s_state.overruns = s_overruns;
    }
    state_unlock();
}

// While idle: amplifier off after PA_OFF_MS, codec rail off after POWER_OFF_MS, and the delayed
// NVS save of volume/mic gain (only while idle or paused, so a flash write never interrupts
// playback).
static void housekeeping(void)
{
    int64_t t = now_ms();
    audio_mode_t m = atomic_load(&s_mode);
    bool idle = (m == AUDIO_IDLE || m == AUDIO_PAUSED) && !s_beep_on && s_beep_n == 0;
    if (idle && m == AUDIO_IDLE && (s_out_open || s_in_open) && t - s_idle_since_ms >= PA_OFF_MS) {
        codec_close();                  // amplifier off
    }
    if (m == AUDIO_IDLE && !s_out_open && !s_in_open && s_powered && t - s_idle_since_ms >= POWER_OFF_MS) {
        codec_power_down();             // rail off
    }
    if (idle && s_nvs_dirty && t - s_nvs_dirty_ms >= NVS_SAVE_DELAY_MS) {
        nvs_save_settings();
    }
}

// Runs a repair job for the file named by the NVS marker (at start and on card insert).
static void start_repair(void)
{
    if (!s_rec_marker[0] || s_job_active || atomic_load(&s_mode) == AUDIO_RECORDING || !sd_is_mounted()) {
        return;
    }
    memset(&s_job, 0, sizeof(s_job));
    s_job.type = JOB_REPAIR;
    snprintf(s_job.path, sizeof(s_job.path), "%s", s_rec_marker);
    int err = job_start();
    if (s_job_active) {
        job_wait(false, 5000);
    }
    if (err == AU_OK || err == AU_ERR_NOT_FOUND || err == AU_ERR_FORMAT) {
        nvs_set_marker(NULL);           // repaired, gone, or not a WAV: nothing more to do
    }
}

// ---------------------------------------------------------------------------------------
// Command handling (audio task)
// ---------------------------------------------------------------------------------------
// Answers the waiting API caller (seq 0 = fire-and-forget command, no answer).
static void reply(const cmd_t *c, esp_err_t err, uint32_t value, const audio_rec_result_t *rec)
{
    if (!c->seq) {
        return;
    }
    s_reply.seq = c->seq;
    s_reply.err = err;
    s_reply.value = value;
    if (rec) {
        s_reply.rec = *rec;
    }
    xSemaphoreGive(s_reply_sem);
}

// Executes one command in the audio task. After CMD_SHUTDOWN everything else is refused.
static void handle(cmd_t *c)
{
    audio_mode_t m = atomic_load(&s_mode);
    if (s_shutdown && c->type != CMD_SHUTDOWN) {
        if (c->type == CMD_PLAY) {
            au_free(c->u.play.buf);
        }
        reply(c, ESP_ERR_INVALID_STATE, 0, NULL);
        return;
    }
    switch (c->type) {
    case CMD_REC_START:
        reply(c, do_rec_start(c), 0, NULL);
        break;
    case CMD_REC_STOP:
        if (m != AUDIO_RECORDING) {
            reply(c, ESP_ERR_INVALID_STATE, 0, NULL);
        } else {
            audio_rec_result_t r = stop_recording();
            reply(c, r.err, 0, &r);
        }
        break;
    case CMD_EV_REC_FAILED:
        if (m == AUDIO_RECORDING) {
            set_error("recording stopped", au2esp(atomic_load(&s_rec_fail)));
            stop_recording();
        }
        break;
    case CMD_PLAY:
        reply(c, do_play(c), 0, NULL);
        break;
    case CMD_PAUSE:
        if (m == AUDIO_PLAYING) {
            publish_mode(AUDIO_PAUSED);
        }
        reply(c, m == AUDIO_PLAYING || m == AUDIO_PAUSED ? ESP_OK : ESP_ERR_INVALID_STATE, 0, NULL);
        break;
    case CMD_RESUME:
        if (m == AUDIO_PAUSED) {
            publish_mode(AUDIO_PLAYING);
        }
        reply(c, m == AUDIO_PLAYING || m == AUDIO_PAUSED ? ESP_OK : ESP_ERR_INVALID_STATE, 0, NULL);
        break;
    case CMD_STOP: {
        audio_rec_result_t r = { 0 };
        if (m == AUDIO_PLAYING || m == AUDIO_PAUSED) {
            stop_playback();
        } else if (m == AUDIO_RECORDING) {
            r = stop_recording();
        } else if (m == AUDIO_MONITORING) {
            atomic_store(&s_live_id, 0);
            end_live_if_monitoring();
        }
        s_beep_on = false;
        s_beep_n = 0;
        reply(c, ESP_OK, 0, &r);
        break;
    }
    case CMD_VOLUME:
        s_volume = c->u.volume;
        s_vol_q16 = au_db_to_q16(au_volume_db(s_volume));
        mark_dirty();
        reply(c, ESP_OK, 0, NULL);
        break;
    case CMD_MIC_GAIN:
        s_mic_gain = c->u.gain;
        if (s_in_open) {
            esp_codec_dev_set_in_gain(s_rec_dev, s_mic_gain);
        }
        mark_dirty();
        reply(c, ESP_OK, 0, NULL);
        break;
    case CMD_BEEP:
        if (m == AUDIO_RECORDING || m == AUDIO_MONITORING) {
            reply(c, ESP_ERR_INVALID_STATE, 0, NULL);
        } else if (s_beep_n < BEEP_FIFO) {
            s_beep_fifo[s_beep_n++] = c->u.beep;
            reply(c, ESP_OK, 0, NULL);
        } else {
            reply(c, ESP_ERR_INVALID_STATE, 0, NULL);
        }
        break;
    case CMD_ALERTS:
        s_alerts = c->u.alerts;
        nvs_save_settings();
        reply(c, ESP_OK, 0, NULL);
        break;
    case CMD_LIVE_OPEN: {
        if (atomic_load(&s_live_id) && !c->force) {
            reply(c, ESP_ERR_INVALID_STATE, 0, NULL);
            break;
        }
        esp_err_t err = ESP_OK;
        if (m == AUDIO_PLAYING || m == AUDIO_PAUSED) {
            err = c->force ? (stop_playback(), ESP_OK) : ESP_ERR_INVALID_STATE;
        }
        m = atomic_load(&s_mode);
        if (err == ESP_OK && m == AUDIO_IDLE) {
            s_beep_on = false;
            s_beep_n = 0;
            err = codec_open(false, AUDIO_LIVE_RATE);
            if (err == ESP_OK) {
                live_reset_resampler(AUDIO_LIVE_RATE);
                memset(&s_meter, 0, sizeof(s_meter));
                publish_mode(AUDIO_MONITORING);
            }
        } else if (err == ESP_OK) {
            live_reset_resampler(s_rate);      // joining a recording
        }
        if (err == ESP_OK) {
            if (++s_live_gen == 0) {
                s_live_gen = 1;
            }
            atomic_store(&s_live_flush, true);
            atomic_store(&s_live_id, s_live_gen);
            ESP_LOGI(TAG, "live listen %lu started", (unsigned long)s_live_gen);
        }
        reply(c, err, err == ESP_OK ? s_live_gen : 0, NULL);
        break;
    }
    case CMD_LIVE_CLOSE:
        if (c->u.live_id && c->u.live_id == atomic_load(&s_live_id)) {
            atomic_store(&s_live_id, 0);
            xSemaphoreGive(s_live_sem);
            end_live_if_monitoring();
            ESP_LOGI(TAG, "live listen %lu closed", (unsigned long)c->u.live_id);
        }
        reply(c, ESP_OK, 0, NULL);
        break;
    case CMD_SHUTDOWN: {
        audio_rec_result_t r = { 0 };
        if (m == AUDIO_RECORDING) {
            r = stop_recording();
        } else if (m == AUDIO_PLAYING || m == AUDIO_PAUSED) {
            stop_playback();
        }
        atomic_store(&s_live_id, 0);
        xSemaphoreGive(s_live_sem);
        publish_mode(AUDIO_IDLE);
        codec_close();
        codec_power_down();
        if (s_nvs_dirty) {
            nvs_save_settings();
        }
        s_shutdown = true;
        reply(c, ESP_OK, 0, &r);
        break;
    }
    case CMD_REPAIR:
        start_repair();
        break;
    }
}

// "audio" task loop: drain the command queue (without waiting while busy), then pump one I2S
// block (capture or output) or do the idle housekeeping, then refresh the state copy. While
// busy the blocking I2S read/write paces the loop.
static void ctrl_task(void *arg)
{
    (void)arg;
    start_repair();                     // a recording cut by a power loss
    for (;;) {
        audio_mode_t m = atomic_load(&s_mode);
        bool busy = m == AUDIO_PLAYING || m == AUDIO_RECORDING || m == AUDIO_MONITORING || s_beep_on || s_beep_n > 0;
        TickType_t wait = busy ? 0 : pdMS_TO_TICKS(50);
        while (xQueueReceive(s_q, &s_cmd, wait) == pdTRUE) {
            handle(&s_cmd);
            wait = 0;
        }
        m = atomic_load(&s_mode);
        if (m == AUDIO_RECORDING || m == AUDIO_MONITORING) {
            pump_capture();
        } else if (m == AUDIO_PLAYING || s_beep_on || s_beep_n > 0) {
            pump_output();
        } else {
            housekeeping();
        }
        update_state();
    }
}

// ---------------------------------------------------------------------------------------
// API (any task)
// ---------------------------------------------------------------------------------------
// A CMD_PLAY buffer belongs to the audio task once queued; on every other path it is freed
// here (audio_svc_play_buffer() always takes ownership).
static esp_err_t not_sent(cmd_t *c, esp_err_t err)
{
    if (c->type == CMD_PLAY) {
        au_free(c->u.play.buf);
        c->u.play.buf = NULL;
    }
    return err;
}

// Sends c to the audio task and waits for the reply with the same seq (a late reply to an
// earlier, timed-out call is skipped). Refused from the audio task itself (it would wait for
// itself) and before audio_svc_start().
static esp_err_t call(cmd_t *c, uint32_t *value, audio_rec_result_t *rec)
{
    if (!s_started) {
        return not_sent(c, ESP_ERR_INVALID_STATE);
    }
    if (xTaskGetCurrentTaskHandle() == s_ctrl_task) {
        return not_sent(c, ESP_ERR_INVALID_STATE);   // would wait for itself
    }
    if (xSemaphoreTake(s_api_lock, pdMS_TO_TICKS(AUDIO_CMD_TIMEOUT_MS)) != pdTRUE) {
        return not_sent(c, ESP_ERR_TIMEOUT);
    }
    if (++s_seq == 0) {
        s_seq = 1;
    }
    c->seq = s_seq;
    xSemaphoreTake(s_reply_sem, 0);
    esp_err_t err = ESP_ERR_TIMEOUT;
    if (xQueueSend(s_q, c, pdMS_TO_TICKS(1000)) == pdTRUE) {
        int64_t deadline = now_ms() + AUDIO_CMD_TIMEOUT_MS;
        while (now_ms() < deadline) {
            if (xSemaphoreTake(s_reply_sem, pdMS_TO_TICKS(deadline - now_ms() + 1)) != pdTRUE) {
                break;
            }
            if (s_reply.seq == c->seq) {
                err = s_reply.err;
                if (value) {
                    *value = s_reply.value;
                }
                if (rec) {
                    *rec = s_reply.rec;
                }
                break;
            }
        }
    } else {
        not_sent(c, err);
    }
    xSemaphoreGive(s_api_lock);
    return err;
}

static cmd_t *cmd_new(cmd_type_t t)
{
    cmd_t *c = au_calloc(1, sizeof(*c));   // ~0.6 KB: off the caller's stack
    if (c) {
        c->type = t;
    }
    return c;
}

static esp_err_t simple(cmd_type_t t)
{
    cmd_t *c = cmd_new(t);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    return err;
}

esp_err_t audio_svc_record_start(const audio_rec_opts_t *o, char *path_out, size_t path_len)
{
    if (o && o->path && strlen(o->path) >= AUDIO_PATH_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_t *c = cmd_new(CMD_REC_START);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->force = o && o->force;
    c->u.rec.rate = o ? o->rate : 0;
    c->u.rec.max_s = o ? o->max_seconds : 0;
    c->u.rec.gain = o && o->set_gain ? o->gain_db : -1.0f;
    if (o && o->set_gain && !(o->gain_db >= 0.0f && o->gain_db <= AUDIO_MIC_GAIN_MAX_DB)) {
        au_free(c);
        return ESP_ERR_INVALID_ARG;
    }
    if (o && o->path) {
        snprintf(c->u.rec.path, sizeof(c->u.rec.path), "%s", o->path);
    }
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    if (err == ESP_OK && path_out && path_len) {
        state_lock();
        snprintf(path_out, path_len, "%s", s_state.path);
        state_unlock();
    }
    return err;
}

esp_err_t audio_svc_record_stop(audio_rec_result_t *out)
{
    cmd_t *c = cmd_new(CMD_REC_STOP);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    audio_rec_result_t r = { 0 };
    esp_err_t err = call(c, NULL, &r);
    au_free(c);
    if (out) {
        *out = r;
    }
    return err;
}

esp_err_t audio_svc_play_file(const char *path, bool force)
{
    if (!path || !path[0] || strlen(path) >= AUDIO_PATH_MAX) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_t *c = cmd_new(CMD_PLAY);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->force = force;
    snprintf(c->u.play.path, sizeof(c->u.play.path), "%s", path);
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    return err;
}

uint8_t *audio_svc_buffer_alloc(size_t len)
{
    return len && len <= AUDIO_MAX_BUFFER ? au_malloc(len) : NULL;
}

void audio_svc_buffer_free(uint8_t *data)
{
    au_free(data);
}

esp_err_t audio_svc_play_buffer(uint8_t *data, size_t len, const char *save_as, bool force)
{
    if (!data || !len || len > AUDIO_MAX_BUFFER || (save_as && strlen(save_as) >= AUDIO_PATH_MAX)) {
        au_free(data);
        return ESP_ERR_INVALID_ARG;
    }
    if (!au_sniff_wav(data, len) && !au_sniff_mp3(data, len)) {
        // MP3 without a tag may start with junk; let the decoder decide unless clearly text
        if (len < 4 || data[0] == '{' || data[0] == '<') {
            au_free(data);
            return ESP_ERR_NOT_SUPPORTED;
        }
    }
    cmd_t *c = cmd_new(CMD_PLAY);
    if (!c) {
        au_free(data);
        return ESP_ERR_NO_MEM;
    }
    c->force = force;
    c->u.play.buf = data;
    c->u.play.len = len;
    if (save_as) {
        snprintf(c->u.play.save_as, sizeof(c->u.play.save_as), "%s", save_as);
    }
    esp_err_t err = call(c, NULL, NULL);   // the audio task owns data from here (or call freed it)
    au_free(c);
    return err;
}

esp_err_t audio_svc_play_base64(const char *b64, size_t b64_len, const char *save_as, bool force)
{
    if (!b64 || !b64_len) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t max = au_b64_max(b64_len);
    if (max > AUDIO_MAX_BUFFER + 3) {
        return ESP_ERR_INVALID_SIZE;
    }
    uint8_t *buf = au_malloc(max);
    if (!buf) {
        return ESP_ERR_NO_MEM;
    }
    long n = au_b64_decode(b64, b64_len, buf);
    if (n <= 0 || (size_t)n > AUDIO_MAX_BUFFER) {
        au_free(buf);
        return n <= 0 ? ESP_ERR_INVALID_ARG : ESP_ERR_INVALID_SIZE;
    }
    return audio_svc_play_buffer(buf, (size_t)n, save_as, force);
}

esp_err_t audio_svc_pause(void) { return simple(CMD_PAUSE); }
esp_err_t audio_svc_resume(void) { return simple(CMD_RESUME); }
esp_err_t audio_svc_stop(void) { return simple(CMD_STOP); }

esp_err_t audio_svc_set_volume(int volume)
{
    if (volume < 0 || volume > 100) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_t *c = cmd_new(CMD_VOLUME);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->u.volume = volume;
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    return err;
}

int audio_svc_get_volume(void)
{
    return s_volume;
}

esp_err_t audio_svc_set_mic_gain(float db)
{
    if (!(db >= 0.0f && db <= AUDIO_MIC_GAIN_MAX_DB)) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_t *c = cmd_new(CMD_MIC_GAIN);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->u.gain = db;
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    return err;
}

float audio_svc_get_mic_gain(void)
{
    return s_mic_gain;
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

esp_err_t audio_svc_beep(const audio_beep_t *b)
{
    if (!b || (unsigned)b->pattern > AUDIO_BEEP_FALLING) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_t *c = cmd_new(CMD_BEEP);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->u.beep = (au_beep_req_t){ (au_beep_pattern_t)b->pattern, b->freq_hz, b->ms, b->count };
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    return err;
}

static const char *const ALERT_NAMES[AUDIO_ALERT_COUNT] = {
    "mcp_command", "battery_20", "battery_10", "sd_inserted", "sd_removed", "wifi_connected", "wifi_lost", "trap_sent",
};

// The pattern each event beeps.
static const au_beep_req_t ALERT_BEEPS[AUDIO_ALERT_COUNT] = {
    [AUDIO_ALERT_MCP_COMMAND] = { AU_BEEP_SINGLE, 2000, 40, 1 },
    [AUDIO_ALERT_BATTERY_20] = { AU_BEEP_DOUBLE, 880, 150, 1 },
    [AUDIO_ALERT_BATTERY_10] = { AU_BEEP_FALLING, 880, 150, 2 },
    [AUDIO_ALERT_SD_INSERTED] = { AU_BEEP_RISING, 1000, 70, 1 },
    [AUDIO_ALERT_SD_REMOVED] = { AU_BEEP_FALLING, 1000, 70, 1 },
    [AUDIO_ALERT_WIFI_CONNECTED] = { AU_BEEP_RISING, 1200, 60, 1 },
    [AUDIO_ALERT_WIFI_LOST] = { AU_BEEP_FALLING, 600, 120, 1 },
    [AUDIO_ALERT_TRAP_SENT] = { AU_BEEP_SINGLE, 1500, 60, 1 },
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
    *out = s_alerts;
}

esp_err_t audio_svc_set_alerts(const audio_alert_cfg_t *cfg)
{
    if (!cfg || cfg->beep_level_db < -40 || cfg->beep_level_db > 6) {
        return ESP_ERR_INVALID_ARG;
    }
    cmd_t *c = cmd_new(CMD_ALERTS);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->u.alerts = *cfg;
    c->u.alerts.enabled &= (1u << AUDIO_ALERT_COUNT) - 1;
    esp_err_t err = call(c, NULL, NULL);
    au_free(c);
    return err;
}

void audio_svc_alert(audio_alert_t ev)
{
    if (!s_started || (unsigned)ev >= AUDIO_ALERT_COUNT || !(s_alerts.enabled & (1u << ev))) {
        return;
    }
    audio_mode_t m = atomic_load(&s_mode);
    if (m == AUDIO_RECORDING || m == AUDIO_MONITORING) {
        return;
    }
    // A zeroed command from au_calloc (off the caller's stack): only the type and the beep matter.
    cmd_t *c = au_calloc(1, sizeof(*c));
    if (!c) {
        return;
    }
    c->type = CMD_BEEP;
    c->u.beep = ALERT_BEEPS[ev];
    xQueueSend(s_q, c, 0);              // full queue: the beep is dropped
    au_free(c);
}

esp_err_t audio_svc_live_open(bool force, uint32_t *id)
{
    cmd_t *c = cmd_new(CMD_LIVE_OPEN);
    if (!c) {
        return ESP_ERR_NO_MEM;
    }
    c->force = force;
    uint32_t v = 0;
    esp_err_t err = call(c, &v, NULL);
    au_free(c);
    if (id) {
        *id = err == ESP_OK ? v : 0;
    }
    return err;
}

int audio_svc_live_read(uint32_t id, int16_t *frame, uint32_t timeout_ms)
{
    int64_t deadline = now_ms() + timeout_ms;
    for (;;) {
        if (!id || id != atomic_load(&s_live_id)) {
            return -1;
        }
        if (atomic_exchange(&s_live_flush, false)) {
            au_ring_flush(&s_live_ring);   // frames of an earlier session
        }
        if (au_ring_read_all(&s_live_ring, frame, AUDIO_LIVE_FRAME_SAMPLES * sizeof(int16_t))) {
            return 1;
        }
        int64_t left = deadline - now_ms();
        if (left <= 0) {
            return 0;
        }
        xSemaphoreTake(s_live_sem, pdMS_TO_TICKS(left) + 1);
    }
}

void audio_svc_live_close(uint32_t id)
{
    if (!id || id != atomic_load(&s_live_id)) {
        return;
    }
    cmd_t *c = cmd_new(CMD_LIVE_CLOSE);
    if (c) {
        c->u.live_id = id;
        call(c, NULL, NULL);
        au_free(c);
    }
}

void audio_svc_get_state(audio_state_t *out)
{
    if (!s_started) {
        memset(out, 0, sizeof(*out));
        out->source = out->format = "";
        return;
    }
    state_lock();
    *out = s_state;
    state_unlock();
}

// ---------------------------------------------------------------------------------------
// Start, shutdown hook, SD events
// ---------------------------------------------------------------------------------------
// board_shutdown_register() hook: stops (and finalises) whatever runs and powers the codec off.
// Registered after sd_service's hook, so it runs before the card is unmounted.
static void shutdown_hook(void *arg)
{
    (void)arg;
    static cmd_t c;                     // the power-off task has a small stack
    memset(&c, 0, sizeof(c));
    c.type = CMD_SHUTDOWN;
    esp_err_t err = call(&c, NULL, NULL);
    ESP_LOGI(TAG, "shutdown: %s", audio_svc_err_str(err));
}

// SD event listener: a card insert with a pending NVS marker queues a repair.
static void on_sd_event(sd_event_t ev, void *arg)
{
    (void)arg;
    if (ev == SD_EVENT_INSERTED && G && s_rec_marker[0]) {
        cmd_t *c = au_calloc(1, sizeof(*c));
        if (c) {
            c->type = CMD_REPAIR;
            xQueueSend(s_q, c, 0);
            au_free(c);
        }
    }
}

esp_err_t audio_svc_start(void)
{
    if (s_started) {
        return ESP_OK;
    }
    G = au_calloc(1, sizeof(*G));
    if (!G) {
        return ESP_ERR_NO_MEM;
    }
    nvs_load();
    s_vol_q16 = au_db_to_q16(au_volume_db(s_volume));
    if (au_ring_init(&s_play_ring, PLAY_RING_SIZE) || au_ring_init(&s_rec_ring, REC_RING_SIZE) ||
        au_ring_init(&s_live_ring, LIVE_RING_SIZE)) {
        return ESP_ERR_NO_MEM;
    }
    s_out = au_malloc(OUT_BLOCK * 2 * sizeof(int16_t));
    s_mono = au_malloc((OUT_BLOCK > IN_BLOCK_MAX ? OUT_BLOCK : IN_BLOCK_MAX) * sizeof(int16_t));
    s_beepbuf = au_malloc(OUT_BLOCK * sizeof(int16_t));
    s_in = au_malloc(IN_BLOCK_MAX * 2 * sizeof(int16_t));
    s_live_tmp = au_malloc(LIVE_TMP_SAMPLES * sizeof(int16_t));
    s_io_buf = au_malloc(IO_CHUNK);
    s_q = xQueueCreateWithCaps(CMD_QUEUE_LEN, sizeof(cmd_t), MALLOC_CAP_SPIRAM);
    s_api_lock = xSemaphoreCreateMutex();
    s_state_lock = xSemaphoreCreateMutex();
    s_reply_sem = xSemaphoreCreateBinary();
    s_job_opened = xSemaphoreCreateBinary();
    s_job_done = xSemaphoreCreateBinary();
    s_live_sem = xSemaphoreCreateBinary();
    if (!s_out || !s_mono || !s_beepbuf || !s_in || !s_live_tmp || !s_io_buf || !s_q || !s_api_lock ||
        !s_state_lock || !s_reply_sem || !s_job_opened || !s_job_done || !s_live_sem) {
        return ESP_ERR_NO_MEM;
    }
    s_state.mode = AUDIO_IDLE;
    s_state.source = s_state.format = "";
    s_state.volume = s_volume;
    s_state.mic_gain_db = s_mic_gain;

    if (xTaskCreatePinnedToCoreWithCaps(io_task, "audio_io", IO_STACK, NULL, IO_PRIO, &s_io_task, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreate(ctrl_task, "audio", CTRL_STACK, NULL, CTRL_PRIO, &s_ctrl_task) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    board_shutdown_register("audio", shutdown_hook, NULL);
    sd_service_on_event(on_sd_event, NULL);
    ESP_LOGI(TAG, "started: volume %d, mic gain %.0f dB, alerts 0x%02lx%s%s", s_volume, s_mic_gain,
             (unsigned long)s_alerts.enabled, s_rec_marker[0] ? ", repairing " : "", s_rec_marker);
    return ESP_OK;
}
#endif  // BOARD_HAS_AUDIO
