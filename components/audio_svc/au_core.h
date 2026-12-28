// Portable audio core: ring buffer, byte sources, WAV reader/writer/repair, MP3 stream decoder
// (libhelix), sample conversion, linear resampler, volume, mixer, level meter, beep generator,
// recording names and base64. No ESP-IDF headers: everything here also builds on Linux for
// the host tests in test/host/audio_svc. Platform services come from au_port.h.
//
// Sample format inside the core: signed 16-bit mono ("s16 mono") unless a function says
// otherwise. The device duplicates mono to both I2S slots on output (the ES8311 is a mono
// codec) and takes the microphone slot on input.
#pragma once

#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>
#include "au_port.h"

#ifdef __cplusplus
extern "C" {
#endif

// =====================================================================================
// Lock-free single-producer / single-consumer byte ring (storage from au_malloc: PSRAM).
// One task writes, one task reads; no locks. head/tail are free-running counters.
// =====================================================================================
typedef struct {
    uint8_t *buf;
    uint32_t size;               // power of two
    _Atomic uint32_t head;       // total bytes written (producer)
    _Atomic uint32_t tail;       // total bytes read (consumer)
} au_ring_t;

int au_ring_init(au_ring_t *r, uint32_t size_pow2);
void au_ring_deinit(au_ring_t *r);
uint32_t au_ring_used(const au_ring_t *r);    // consumer view
uint32_t au_ring_space(const au_ring_t *r);   // producer view
// Producer: copies up to n bytes, returns the count (may be short).
uint32_t au_ring_write(au_ring_t *r, const void *src, uint32_t n);
// Producer: all n bytes or nothing (frames that must not be split). Returns true if written.
bool au_ring_write_all(au_ring_t *r, const void *src, uint32_t n);
// Consumer: up to n bytes.
uint32_t au_ring_read(au_ring_t *r, void *dst, uint32_t n);
// Consumer: all n bytes or nothing.
bool au_ring_read_all(au_ring_t *r, void *dst, uint32_t n);
// Consumer: drop everything currently buffered.
void au_ring_flush(au_ring_t *r);

// =====================================================================================
// Byte sources: a file (au_port) or a memory buffer, behind one read/seek interface.
// =====================================================================================
typedef struct au_io {
    long (*read)(struct au_io *io, void *buf, size_t n);  // bytes, 0 = end, < 0 error
    int (*seek)(struct au_io *io, uint64_t off);
    uint64_t size;
    uint64_t pos;
    // file
    au_file_t *f;
    // memory
    const uint8_t *mem;
} au_io_t;

int au_io_open_file(au_io_t *io, const char *vpath);
void au_io_open_mem(au_io_t *io, const void *data, size_t len);
void au_io_close(au_io_t *io);            // closes the file; memory is not freed
// Reads exactly n bytes (loops over short reads). AU_OK, AU_EOF (short) or error.
int au_io_read_full(au_io_t *io, void *buf, size_t n);

// =====================================================================================
// WAV
// =====================================================================================
#define AU_WAV_HEADER_SIZE   44
#define AU_WAV_PLACEHOLDER   0xFFFFFFFFu   // "size unknown" (streaming/interrupted recording)
#define AU_WAV_MAX_DATA      0xFFFFFF00u   // stop a recording before the 4 GB RIFF limit

typedef enum {
    AU_WAV_PCM = 1,
    AU_WAV_FLOAT = 3,
} au_wav_format_t;

typedef struct {
    uint16_t format;         // AU_WAV_PCM or AU_WAV_FLOAT (extensible is resolved)
    uint16_t channels;       // 1..8
    uint16_t bits;           // PCM 8/16/24/32, float 32
    uint16_t block_align;    // bytes per frame
    uint32_t rate;
    uint64_t data_offset;    // first sample byte
    uint64_t data_size;      // bytes of whole frames that are really in the file
    uint32_t header_data_size;  // the data chunk's size field as written
    bool size_repaired;      // header size was a placeholder/too big: taken from the file size
} au_wav_info_t;

// Parses RIFF/WAVE: fmt (incl. WAVE_FORMAT_EXTENSIBLE), data; skips LIST, fact, cue, etc.,
// honours odd-size padding, accepts fmt after data. Leaves io at data_offset.
int au_wav_parse(au_io_t *io, au_wav_info_t *out);
// 44-byte canonical PCM header. data_bytes = AU_WAV_PLACEHOLDER writes placeholders.
void au_wav_header(uint8_t out[AU_WAV_HEADER_SIZE], uint32_t rate, uint16_t channels,
                   uint16_t bits, uint32_t data_bytes);

// Crash-safe recorder file: a valid header with placeholder sizes is written first,
// au_wavw_checkpoint() patches the real size and syncs (call every 1-2 s), au_wavw_close()
// patches the final size. After a power loss au_wav_repair() fixes the header from the
// file size.
typedef struct {
    au_file_t *f;
    uint32_t rate;
    uint16_t channels, bits;
    uint64_t data_bytes;
    uint64_t max_bytes;      // AU_WAV_MAX_DATA rounded down to whole frames
} au_wavw_t;

int au_wavw_open(au_wavw_t *w, const char *vpath, uint32_t rate, uint16_t channels, uint16_t bits);
// Writes whole frames. AU_ERR_FULL once the 4 GB limit is reached (nothing written then).
int au_wavw_write(au_wavw_t *w, const void *pcm, size_t bytes);
int au_wavw_checkpoint(au_wavw_t *w);
int au_wavw_close(au_wavw_t *w);
double au_wavw_seconds(const au_wavw_t *w);

// Fixes the RIFF and data sizes of an interrupted recording from the file size (the data
// chunk must be the last chunk, as in our recordings). *changed tells whether it wrote.
int au_wav_repair(const char *vpath, bool *changed, uint64_t *data_bytes);

// =====================================================================================
// Sample conversion and DSP
// =====================================================================================
// Interleaved frames of any au_wav format -> s16 mono (channels averaged). Returns frames.
size_t au_to_mono16(const uint8_t *in, size_t frames, uint16_t format, uint16_t bits,
                    uint16_t channels, int16_t *out);
// s16 interleaved -> mono (average), in place allowed (out may equal in).
void au_downmix16(const int16_t *in, size_t frames, uint16_t channels, int16_t *out);
// mono -> stereo (both slots), out must hold 2*frames.
void au_mono_to_stereo(const int16_t *in, size_t frames, int16_t *out);
// One slot of interleaved stereo -> mono.
void au_pick_slot(const int16_t *in, size_t frames, int slot, int16_t *out);

// Linear-interpolation resampler, streaming (phase carried across blocks).
typedef struct {
    uint32_t in_rate, out_rate;
    uint64_t step;           // Q32 input samples per output sample
    int64_t t;               // Q32 position relative to the last sample of the previous block
    int16_t last;
} au_rs_t;
void au_rs_init(au_rs_t *rs, uint32_t in_rate, uint32_t out_rate);
// Upper bound of output samples for n input samples.
size_t au_rs_max_out(const au_rs_t *rs, size_t n_in);
// Largest n_in whose au_rs_max_out() fits in out_cap samples (0 if none does).
size_t au_rs_max_in(const au_rs_t *rs, size_t out_cap);
// Consumes all n_in samples and writes at most out_cap samples. Returns samples written.
// Size n_in with au_rs_max_in(out_cap): if out_cap is reached early the rest of the block's
// output is dropped rather than written past the buffer.
size_t au_rs_process(au_rs_t *rs, const int16_t *in, size_t n_in, int16_t *out, size_t out_cap);

// Volume 0..100 in 0.5 dB steps: 100 = 0 dB, 1 = -49.5 dB, 0 = mute.
float au_volume_db(int volume);
// Linear gain in Q16 (65536 = 1.0) for a dB value; <= -120 dB gives 0.
int32_t au_db_to_q16(float db);
// pcm *= gain (Q16), saturating.
void au_gain16(int16_t *pcm, size_t n, int32_t gain_q16);
// dst = sat(dst + src * gain_q16). Returns the number of clipped samples.
size_t au_mix16(int16_t *dst, const int16_t *src, size_t n, int32_t gain_q16);

// Level meter (peak and RMS, dBFS). Feed blocks, take a reading for the UI.
typedef struct {
    int32_t peak;
    uint64_t sumsq;
    uint32_t n;
} au_meter_t;
void au_meter_feed(au_meter_t *m, const int16_t *pcm, size_t n);
// Reads and resets. dBFS with a floor of -96. level = 0..100 (-60..0 dBFS RMS).
void au_meter_take(au_meter_t *m, float *peak_db, float *rms_db, int *level);

// =====================================================================================
// Beeps: sine tones with 5 ms fades
// =====================================================================================
typedef enum {
    AU_BEEP_SINGLE,      // one tone
    AU_BEEP_DOUBLE,      // two tones, gap = ms
    AU_BEEP_RISING,      // freq, x1.25, x1.5; each ms long, 30 ms gaps
    AU_BEEP_FALLING,     // reverse of rising
} au_beep_pattern_t;

typedef struct {
    au_beep_pattern_t pattern;
    uint16_t freq_hz;    // 100..8000 (clamped below rate/2)
    uint16_t ms;         // 10..2000 per tone
    uint8_t count;       // 1..10 repetitions of the pattern, gap = max(ms, 80) between them
} au_beep_req_t;

#define AU_BEEP_MAX_SEGS 64
typedef struct {
    uint32_t rate;
    struct { uint16_t freq; uint32_t frames; } seg[AU_BEEP_MAX_SEGS];
    int nseg, cur;
    uint32_t pos;        // frames into the current segment
    float phase;
    int16_t amp;
} au_beep_t;

// Validates and clamps req (returns AU_ERR_INVALID on an unknown pattern).
int au_beep_start(au_beep_t *b, const au_beep_req_t *req, uint32_t rate);
bool au_beep_active(const au_beep_t *b);
// Renders up to n samples (tones and gaps). Returns samples written (< n only at the end).
size_t au_beep_render(au_beep_t *b, int16_t *out, size_t n);
uint32_t au_beep_total_frames(const au_beep_t *b);

// =====================================================================================
// MP3 (libhelix): MPEG-1 and MPEG-2 Layer III (32/44.1/48 and 16/22.05/24 kHz; MPEG 2.5 is
// not supported by libhelix's build), ID3v2 skip, frame sync with resync, Xing/Info/VBRI
// =====================================================================================
typedef struct {
    uint32_t rate;
    uint16_t channels;
    uint32_t bitrate;        // first frame, bit/s
    bool vbr;                // Xing/VBRI header present
    uint32_t frames;         // from Xing/VBRI, 0 = unknown
    uint32_t duration_ms;    // exact with Xing/VBRI, estimated from the bitrate for CBR
    uint64_t audio_offset;   // first audio frame
} au_mp3_info_t;

typedef struct au_mp3 au_mp3_t;
int au_mp3_open(au_io_t *io, au_mp3_t **out, au_mp3_info_t *info);
// Decodes the next frame into pcm (interleaved, up to 1152 frames x 2 channels).
// AU_OK with *frames > 0, AU_EOF at the end, AU_ERR_FORMAT after too much garbage.
int au_mp3_decode(au_mp3_t *m, int16_t *pcm, size_t *frames, uint16_t *channels, uint32_t *rate);
void au_mp3_close(au_mp3_t *m);
uint32_t au_mp3_errors(const au_mp3_t *m);   // frames skipped by resync
#define AU_MP3_MAX_FRAME_SAMPLES 1152

// True if the first bytes look like MP3 (ID3v2 tag or a valid Layer III frame header).
bool au_sniff_mp3(const uint8_t *p, size_t n);
bool au_sniff_wav(const uint8_t *p, size_t n);

// =====================================================================================
// Player source: WAV or MP3 (sniffed by content) -> s16 mono at the output rate
// =====================================================================================
typedef enum { AU_KIND_NONE, AU_KIND_WAV, AU_KIND_MP3 } au_kind_t;

typedef struct {
    au_kind_t kind;
    uint32_t in_rate;
    uint16_t channels;
    uint16_t bits;
    uint32_t out_rate;       // what the I2S runs at for this source
    uint32_t duration_ms;
    uint32_t bitrate;
} au_src_info_t;

// The ES8311 rate table (MCLK = 256 fs): a source at one of these rates plays without
// resampling; any other rate is resampled to 48 kHz (16 kHz when the source is below it).
bool au_codec_rate_ok(uint32_t rate);
uint32_t au_pick_out_rate(uint32_t in_rate);

typedef struct au_src au_src_t;
// Takes ownership of io (closed by au_src_close).
int au_src_open(au_io_t *io, au_src_t **out, au_src_info_t *info);
// Up to max mono samples at info.out_rate. Returns count, 0 at the end, < 0 error.
long au_src_read(au_src_t *s, int16_t *out, size_t max);
uint64_t au_src_samples_out(const au_src_t *s);
void au_src_close(au_src_t *s);

// =====================================================================================
// Recording names, base64
// =====================================================================================
// "rec-YYYYMMDD-HHMMSS.wav" in local time (TZ must be set) when time_valid, else
// "rec-NNNNN.wav" from counter. A clash gets "-2", "-3"... before ".wav". out gets the full
// virtual path dir + "/" + name. exists() checks a virtual path.
int au_rec_name(char *out, size_t len, const char *dir, time_t now, bool time_valid,
                uint32_t counter, bool (*exists)(const char *vpath, void *arg), void *arg);
// Highest NNNNN of "rec-NNNNN.wav" in dir + 1 (1 if none). Uses au_list().
uint32_t au_rec_next_counter(const char *dir);

// Standard base64 (RFC 4648, '=' padding optional, whitespace ignored). Returns the decoded
// length or -1 on bad input. out must hold au_b64_max(len) bytes. In place allowed.
size_t au_b64_max(size_t len);
long au_b64_decode(const char *in, size_t len, uint8_t *out);

#ifdef __cplusplus
}
#endif
