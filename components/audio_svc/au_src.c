// Player source (WAV or MP3 sniffed by content -> s16 mono at the output rate), recording
// names and base64. Portable core (see au_core.h). On the device a source is opened, read and
// closed by the audio_io worker only; its buffers come from au_malloc() (PSRAM).
//
// Pipeline per au_src_read(): decode_block() (one WAV chunk or one MP3 frame, mixed to mono at
// the input rate) -> au_rs_process() into s->res -> copied out to the caller as asked.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "au_core.h"

#define WAV_CHUNK_FRAMES 1024

// Rates the ES8311 clock table supports with MCLK = 256 fs (see au_core.h).
static const uint32_t CODEC_RATES[] = { 8000, 11025, 12000, 16000, 22050, 24000, 32000, 44100, 48000 };

bool au_codec_rate_ok(uint32_t rate)
{
    for (size_t i = 0; i < sizeof(CODEC_RATES) / sizeof(CODEC_RATES[0]); i++) {
        if (CODEC_RATES[i] == rate) {
            return true;
        }
    }
    return false;
}

uint32_t au_pick_out_rate(uint32_t in_rate)
{
    if (au_codec_rate_ok(in_rate)) {
        return in_rate;
    }
    return in_rate < 16000 ? 16000 : 48000;
}

struct au_src {
    au_io_t io;
    au_src_info_t info;
    // WAV
    au_wav_info_t wav;
    uint64_t wav_left;
    uint8_t *raw;            // WAV_CHUNK_FRAMES * block_align
    // MP3
    au_mp3_t *mp3;
    // decoded mono at the input rate, not yet resampled
    int16_t *mono;           // AU_MP3_MAX_FRAME_SAMPLES * 2 (also the MP3 PCM buffer)
    size_t mono_len, mono_pos;   // decoded block, and how much of it is already resampled
    // resampled, waiting for the reader
    int16_t *res;
    size_t res_len, res_pos, res_cap;
    au_rs_t rs;
    uint32_t cur_in_rate;
    uint64_t samples_out;
    bool eof;
};

// Sniffs the first 16 bytes: RIFF/WAVE -> WAV parser, anything else is tried as MP3 (a tagless
// MP3 may start with junk; au_mp3_open() resyncs or rejects it).
int au_src_open(au_io_t *io, au_src_t **out, au_src_info_t *info)
{
    *out = NULL;
    memset(info, 0, sizeof(*info));
    au_src_t *s = au_calloc(1, sizeof(*s));
    if (!s) {
        au_io_close(io);
        return AU_ERR_NO_MEM;
    }
    s->io = *io;
    uint8_t head[16] = { 0 };
    long n = 0;
    if (s->io.seek(&s->io, 0) == AU_OK) {
        n = s->io.read(&s->io, head, sizeof(head));
    }
    int err = AU_ERR_FORMAT;
    if (n > 0 && au_sniff_wav(head, (size_t)n)) {
        err = au_wav_parse(&s->io, &s->wav);
        if (err == AU_OK) {
            s->info.kind = AU_KIND_WAV;
            s->info.in_rate = s->wav.rate;
            s->info.channels = s->wav.channels;
            s->info.bits = s->wav.bits;
            s->info.bitrate = s->wav.rate * s->wav.block_align * 8u;
            s->info.duration_ms = (uint32_t)(s->wav.data_size * 1000u / ((uint64_t)s->wav.rate * s->wav.block_align));
            s->wav_left = s->wav.data_size;
            s->raw = au_malloc((size_t)WAV_CHUNK_FRAMES * s->wav.block_align);
            if (!s->raw) {
                err = AU_ERR_NO_MEM;
            }
        }
    } else if (n > 0) {
        au_mp3_info_t mi;
        err = au_mp3_open(&s->io, &s->mp3, &mi);
        if (err == AU_OK) {
            s->info.kind = AU_KIND_MP3;
            s->info.in_rate = mi.rate;
            s->info.channels = mi.channels;
            s->info.bits = 16;
            s->info.bitrate = mi.bitrate;
            s->info.duration_ms = mi.duration_ms;
        }
    }
    if (err == AU_OK) {
        s->mono = au_malloc(AU_MP3_MAX_FRAME_SAMPLES * 2 * sizeof(int16_t));
        // Sized for one MP3 frame or WAV chunk upsampled x6 (+2). Larger ratios (a WAV down to
        // the 1000 Hz au_wav accepts, resampled to 16 kHz, is x16) are not a problem: a decoded
        // block is resampled in pieces that fit (au_rs_max_in), see au_src_read().
        s->res_cap = AU_MP3_MAX_FRAME_SAMPLES * 6 + 8;
        if (WAV_CHUNK_FRAMES * 6 + 8 > s->res_cap) {
            s->res_cap = WAV_CHUNK_FRAMES * 6 + 8;
        }
        s->res = au_malloc(s->res_cap * sizeof(int16_t));
        if (!s->mono || !s->res) {
            err = AU_ERR_NO_MEM;
        }
    }
    if (err != AU_OK) {
        au_src_close(s);
        return err;
    }
    s->info.out_rate = au_pick_out_rate(s->info.in_rate);
    s->cur_in_rate = s->info.in_rate;
    au_rs_init(&s->rs, s->cur_in_rate, s->info.out_rate);
    *info = s->info;
    *out = s;
    return AU_OK;
}

// Next block of mono samples at the input rate into s->mono. 0 = end.
static int decode_block(au_src_t *s, size_t *got, uint32_t *rate)
{
    *got = 0;
    *rate = s->cur_in_rate;
    if (s->info.kind == AU_KIND_WAV) {
        if (s->wav_left == 0) {
            return AU_EOF;
        }
        uint64_t want = (uint64_t)WAV_CHUNK_FRAMES * s->wav.block_align;
        if (want > s->wav_left) {
            want = s->wav_left;
        }
        long n = 0;
        while ((uint64_t)n < want) {
            long r = s->io.read(&s->io, s->raw + n, (size_t)(want - (uint64_t)n));
            if (r < 0) {
                return (int)r;
            }
            if (r == 0) {
                break;
            }
            n += r;
        }
        size_t frames = (size_t)n / s->wav.block_align;
        if (frames == 0) {
            s->wav_left = 0;
            return AU_EOF;
        }
        s->wav_left -= (uint64_t)frames * s->wav.block_align;
        if ((uint64_t)n < want) {
            s->wav_left = 0;   // file shorter than its header said
        }
        au_to_mono16(s->raw, frames, s->wav.format, s->wav.bits, s->wav.channels, s->mono);
        *got = frames;
        return AU_OK;
    }
    uint16_t ch = 1;
    size_t frames = 0;
    int err = au_mp3_decode(s->mp3, s->mono, &frames, &ch, rate);
    if (err) {
        return err;
    }
    au_downmix16(s->mono, frames, ch, s->mono);
    *got = frames;
    return AU_OK;
}

// Refills s->res from the decoded block, in pieces whose resampled size fits res_cap (a block
// at a low input rate expands up to x16 and is split), decoding the next block when the
// current one is used up. An MP3 whose frames change rate mid-stream re-initialises the
// resampler (the output rate stays the one chosen at open). A decode error after some samples
// ends the stream there instead of failing the read.
long au_src_read(au_src_t *s, int16_t *out, size_t max)
{
    size_t done = 0;
    while (done < max) {
        if (s->res_pos < s->res_len) {
            size_t take = s->res_len - s->res_pos;
            if (take > max - done) {
                take = max - done;
            }
            memcpy(out + done, s->res + s->res_pos, take * sizeof(int16_t));
            s->res_pos += take;
            done += take;
            continue;
        }
        if (s->mono_pos >= s->mono_len) {
            if (s->eof) {
                break;
            }
            size_t got;
            uint32_t rate;
            int err = decode_block(s, &got, &rate);
            if (err == AU_EOF) {
                s->eof = true;
                break;
            }
            if (err < 0) {
                if (done) {
                    s->eof = true;   // deliver what we have, end there
                    break;
                }
                return err;
            }
            if (rate != s->cur_in_rate && rate) {
                s->cur_in_rate = rate;
                au_rs_init(&s->rs, rate, s->info.out_rate);
            }
            s->mono_len = got;
            s->mono_pos = 0;
        }
        size_t n = s->mono_len - s->mono_pos;
        size_t fit = au_rs_max_in(&s->rs, s->res_cap);
        if (fit == 0) {
            return AU_ERR_INVALID;   // cannot happen: the worst ratio (1000 Hz -> 16 kHz) still fits 432
        }
        if (n > fit) {
            n = fit;
        }
        s->res_len = au_rs_process(&s->rs, s->mono + s->mono_pos, n, s->res, s->res_cap);
        s->res_pos = 0;
        s->mono_pos += n;
    }
    s->samples_out += done;
    return (long)done;
}

uint64_t au_src_samples_out(const au_src_t *s)
{
    return s->samples_out;
}

void au_src_close(au_src_t *s)
{
    if (!s) {
        return;
    }
    au_mp3_close(s->mp3);
    au_io_close(&s->io);
    au_free(s->raw);
    au_free(s->mono);
    au_free(s->res);
    au_free(s);
}

// ---------------------------------------------------------------------------------------
// Recording names
// ---------------------------------------------------------------------------------------
int au_rec_name(char *out, size_t len, const char *dir, time_t now, bool time_valid,
                uint32_t counter, bool (*exists)(const char *vpath, void *arg), void *arg)
{
    char base[48];
    if (time_valid) {
        struct tm tm;
        if (!localtime_r(&now, &tm)) {
            return AU_ERR_INVALID;
        }
        strftime(base, sizeof(base), "rec-%Y%m%d-%H%M%S", &tm);
    } else {
        snprintf(base, sizeof(base), "rec-%05lu", (unsigned long)counter);
    }
    for (int k = 1; k < 1000; k++) {
        int n = k == 1 ? snprintf(out, len, "%s/%s.wav", dir, base)
                       : snprintf(out, len, "%s/%s-%d.wav", dir, base, k);
        if (n < 0 || (size_t)n >= len) {
            return AU_ERR_INVALID;
        }
        if (!exists || !exists(out, arg)) {
            return AU_OK;
        }
    }
    return AU_ERR_FULL;
}

// au_list() callback of au_rec_next_counter(): tracks the highest undated counter + 1.
static bool counter_cb(const char *name, bool is_dir, uint64_t size, void *arg)
{
    (void)size;
    uint32_t *max = arg;
    if (is_dir || strncmp(name, "rec-", 4) != 0) {
        return true;
    }
    const char *p = name + 4;
    char *end;
    unsigned long v = strtoul(p, &end, 10);
    // "rec-NNNNN.wav" or "rec-NNNNN-k.wav" only (not the dated "rec-YYYYMMDD-HHMMSS")
    if (end - p == 5 && (!strcmp(end, ".wav") || (end[0] == '-' && strlen(end) < 9 && strchr(end, '.'))) && v + 1 > *max) {
        *max = (uint32_t)v + 1;
    }
    return true;
}

uint32_t au_rec_next_counter(const char *dir)
{
    uint32_t next = 1;
    au_list(dir, counter_cb, &next);
    return next;
}

// ---------------------------------------------------------------------------------------
// Base64
// ---------------------------------------------------------------------------------------
size_t au_b64_max(size_t len)
{
    return len / 4 * 3 + 3;
}

// Also accepts the URL-safe alphabet of RFC 4648 section 5 ('-' and '_').
static int b64v(unsigned char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+' || c == '-') return 62;
    if (c == '/' || c == '_') return 63;
    return -1;
}

// Streams 6 bits per character into acc and emits a byte per 8 bits. A data character after
// a '=' is an error. In-place decoding works because the output never overtakes the input.
long au_b64_decode(const char *in, size_t len, uint8_t *out)
{
    uint32_t acc = 0;
    int bits = 0;
    size_t o = 0;
    bool pad = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') {
            continue;
        }
        if (c == '=') {
            pad = true;
            continue;
        }
        int v = b64v(c);
        if (v < 0 || pad) {
            return -1;
        }
        acc = (acc << 6) | (uint32_t)v;
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out[o++] = (uint8_t)(acc >> bits);
        }
    }
    if (bits >= 6) {
        return -1;      // a single dangling character
    }
    return (long)o;
}
