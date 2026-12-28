// Sample conversion, linear resampler, volume, mixer, level meter, beep generator.
// Portable core (see au_core.h); pure computation on caller buffers, no allocation, no locks.
// On the device all of it runs in the audio task except the playback conversion and
// resampling, which au_src calls from the audio_io worker.
#include <math.h>
#include <string.h>
#include "au_core.h"

static inline int16_t sat16(int32_t v)
{
    return v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)v;
}

// ---------------------------------------------------------------------------------------
// Conversion
// ---------------------------------------------------------------------------------------
// One little-endian sample -> s16 range: 8-bit WAV is unsigned (offset 128), 24/32-bit keep
// their top 16 bits, float is scaled by 32768 and clamped (NaN -> 0).
static int32_t sample_at(const uint8_t *p, uint16_t format, uint16_t bits)
{
    switch (bits) {
    case 8:
        return ((int32_t)p[0] - 128) * 256;
    case 16:
        return (int16_t)(p[0] | (p[1] << 8));
    case 24: {
        int32_t v = (int32_t)((uint32_t)p[0] << 8 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 24);
        return v >> 16;
    }
    default: {   // 32
        uint32_t u = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
        if (format == AU_WAV_FLOAT) {
            float f;
            memcpy(&f, &u, sizeof(f));
            if (!(f == f)) {
                return 0;   // NaN
            }
            float s = f * 32768.0f;
            return s >= 32767.0f ? 32767 : s <= -32768.0f ? -32768 : (int32_t)lrintf(s);
        }
        return (int32_t)u >> 16;
    }
    }
}

size_t au_to_mono16(const uint8_t *in, size_t frames, uint16_t format, uint16_t bits,
                    uint16_t channels, int16_t *out)
{
    const size_t bps = bits / 8u;
    for (size_t i = 0; i < frames; i++) {
        int32_t acc = 0;
        for (uint16_t c = 0; c < channels; c++) {
            acc += sample_at(in, format, bits);
            in += bps;
        }
        out[i] = sat16(channels == 1 ? acc : acc / channels);
    }
    return frames;
}

void au_downmix16(const int16_t *in, size_t frames, uint16_t channels, int16_t *out)
{
    if (channels <= 1) {
        if (out != in) {
            memmove(out, in, frames * sizeof(int16_t));
        }
        return;
    }
    for (size_t i = 0; i < frames; i++) {
        int32_t acc = 0;
        for (uint16_t c = 0; c < channels; c++) {
            acc += in[i * channels + c];
        }
        out[i] = (int16_t)(acc / channels);
    }
}

void au_mono_to_stereo(const int16_t *in, size_t frames, int16_t *out)
{
    // backwards, so in == out works
    for (size_t i = frames; i-- > 0;) {
        int16_t s = in[i];
        out[2 * i] = s;
        out[2 * i + 1] = s;
    }
}

void au_pick_slot(const int16_t *in, size_t frames, int slot, int16_t *out)
{
    for (size_t i = 0; i < frames; i++) {
        out[i] = in[2 * i + (slot ? 1 : 0)];
    }
}

// ---------------------------------------------------------------------------------------
// Resampler. t is the Q32 position of the next output sample, measured from the last sample
// of the previous block. Starting at t = 1.0 makes the first output exactly the first input.
// ---------------------------------------------------------------------------------------
void au_rs_init(au_rs_t *rs, uint32_t in_rate, uint32_t out_rate)
{
    rs->in_rate = in_rate;
    rs->out_rate = out_rate;
    rs->step = out_rate ? ((uint64_t)in_rate << 32) / out_rate : (1ull << 32);
    rs->t = (int64_t)1 << 32;
    rs->last = 0;
}

size_t au_rs_max_out(const au_rs_t *rs, size_t n_in)
{
    if (rs->in_rate == rs->out_rate) {
        return n_in;
    }
    return (size_t)(((uint64_t)n_in * rs->out_rate) / rs->in_rate) + 2;
}

size_t au_rs_max_in(const au_rs_t *rs, size_t out_cap)
{
    if (rs->in_rate == rs->out_rate) {
        return out_cap;
    }
    if (out_cap <= 2 || rs->out_rate == 0) {
        return 0;
    }
    // max_out(n) = floor(n * out / in) + 2 <= out_cap  <=>  n <= (out_cap - 2) * in / out
    return (size_t)(((uint64_t)(out_cap - 2) * rs->in_rate) / rs->out_rate);
}

size_t au_rs_process(au_rs_t *rs, const int16_t *in, size_t n_in, int16_t *out, size_t out_cap)
{
    if (n_in == 0 || out_cap == 0) {
        return 0;
    }
    if (rs->in_rate == rs->out_rate) {
        size_t n = n_in < out_cap ? n_in : out_cap;
        memmove(out, in, n * sizeof(int16_t));
        rs->last = in[n_in - 1];
        return n;
    }
    size_t n_out = 0;
    const int64_t end = (int64_t)n_in << 32;
    int64_t t = rs->t;
    // Extended input: e[0] = last, e[k] = in[k-1]. Output at t = lerp(e[i], e[i+1], frac).
    // out_cap is a hard bound: callers size n_in with au_rs_max_in() so it is never reached;
    // if it is, the rest of this block's output is dropped (the phase restarts at its end).
    while (t < end && n_out < out_cap) {
        const int64_t i = t >> 32;        // 0..n_in-1
        const uint32_t frac = (uint32_t)t;
        const int32_t a = i == 0 ? rs->last : in[i - 1];
        const int32_t b = in[i];
        out[n_out++] = (int16_t)(a + (((int64_t)(b - a) * frac) >> 32));
        t += (int64_t)rs->step;
    }
    rs->t = t < end ? 0 : t - end;
    rs->last = in[n_in - 1];
    return n_out;
}

// ---------------------------------------------------------------------------------------
// Volume and mixing
// ---------------------------------------------------------------------------------------
float au_volume_db(int volume)
{
    if (volume <= 0) {
        return -200.0f;
    }
    if (volume > 100) {
        volume = 100;
    }
    return (float)(volume - 100) * 0.5f;
}

int32_t au_db_to_q16(float db)
{
    if (db <= -120.0f) {
        return 0;
    }
    if (db > 24.0f) {
        db = 24.0f;
    }
    return (int32_t)lrintf(65536.0f * powf(10.0f, db / 20.0f));
}

void au_gain16(int16_t *pcm, size_t n, int32_t g)
{
    if (g == 65536) {
        return;
    }
    for (size_t i = 0; i < n; i++) {
        pcm[i] = sat16((int32_t)(((int64_t)pcm[i] * g) >> 16));
    }
}

size_t au_mix16(int16_t *dst, const int16_t *src, size_t n, int32_t g)
{
    size_t clipped = 0;
    for (size_t i = 0; i < n; i++) {
        int32_t v = dst[i] + (int32_t)(((int64_t)src[i] * g) >> 16);
        if (v > 32767 || v < -32768) {
            clipped++;
        }
        dst[i] = sat16(v);
    }
    return clipped;
}

// ---------------------------------------------------------------------------------------
// Level meter
// ---------------------------------------------------------------------------------------
void au_meter_feed(au_meter_t *m, const int16_t *pcm, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        int32_t v = pcm[i];
        int32_t a = v < 0 ? -v : v;
        if (a > m->peak) {
            m->peak = a;
        }
        m->sumsq += (uint64_t)((int64_t)v * v);
    }
    m->n += (uint32_t)n;
}

static float to_db(double lin)
{
    if (lin <= 0.0) {
        return -96.0f;
    }
    double db = 20.0 * log10(lin / 32768.0);
    return db < -96.0 ? -96.0f : (float)db;
}

void au_meter_take(au_meter_t *m, float *peak_db, float *rms_db, int *level)
{
    float p = to_db(m->peak);
    float r = m->n ? to_db(sqrt((double)m->sumsq / m->n)) : -96.0f;
    if (peak_db) {
        *peak_db = p;
    }
    if (rms_db) {
        *rms_db = r;
    }
    if (level) {
        int l = (int)lrintf((r + 60.0f) * 100.0f / 60.0f);
        *level = l < 0 ? 0 : l > 100 ? 100 : l;
    }
    memset(m, 0, sizeof(*m));
}

// ---------------------------------------------------------------------------------------
// Beeps
// ---------------------------------------------------------------------------------------
#define BEEP_FADE_MS 5
#define BEEP_STEP_GAP_MS 30

static bool add_seg(au_beep_t *b, uint16_t freq, uint32_t ms)
{
    if (b->nseg >= AU_BEEP_MAX_SEGS) {
        return false;
    }
    b->seg[b->nseg].freq = freq;
    b->seg[b->nseg].frames = (uint32_t)((uint64_t)ms * b->rate / 1000u);
    b->nseg++;
    return true;
}

int au_beep_start(au_beep_t *b, const au_beep_req_t *req, uint32_t rate)
{
    memset(b, 0, sizeof(*b));
    if (!req || rate < 8000 || req->pattern > AU_BEEP_FALLING) {
        return AU_ERR_INVALID;
    }
    b->rate = rate;
    b->amp = 16384;          // -6 dBFS before the beep gain
    uint32_t f = req->freq_hz ? req->freq_hz : 1000;
    uint32_t nyq = rate / 2 - rate / 16;   // keep the top tone of a rising pattern below Nyquist
    if (f < 100) {
        f = 100;
    }
    if (req->pattern == AU_BEEP_RISING || req->pattern == AU_BEEP_FALLING) {
        if (f * 3 / 2 > nyq) {
            f = nyq * 2 / 3;
        }
    } else if (f > nyq) {
        f = nyq;
    }
    if (f > 8000) {
        f = 8000;
    }
    uint32_t ms = req->ms ? req->ms : 120;
    ms = ms < 10 ? 10 : ms > 2000 ? 2000 : ms;
    uint32_t count = req->count ? req->count : 1;
    count = count > 10 ? 10 : count;
    uint32_t rep_gap = ms < 80 ? 80 : ms;

    for (uint32_t r = 0; r < count; r++) {
        if (r) {
            add_seg(b, 0, rep_gap);
        }
        switch (req->pattern) {
        case AU_BEEP_SINGLE:
            add_seg(b, (uint16_t)f, ms);
            break;
        case AU_BEEP_DOUBLE:
            add_seg(b, (uint16_t)f, ms);
            add_seg(b, 0, ms);
            add_seg(b, (uint16_t)f, ms);
            break;
        case AU_BEEP_RISING:
        case AU_BEEP_FALLING: {
            uint16_t steps[3] = { (uint16_t)f, (uint16_t)(f * 5 / 4), (uint16_t)(f * 3 / 2) };
            for (int k = 0; k < 3; k++) {
                if (k) {
                    add_seg(b, 0, BEEP_STEP_GAP_MS);
                }
                add_seg(b, steps[req->pattern == AU_BEEP_RISING ? k : 2 - k], ms);
            }
            break;
        }
        }
    }
    return AU_OK;
}

bool au_beep_active(const au_beep_t *b)
{
    return b->cur < b->nseg;
}

uint32_t au_beep_total_frames(const au_beep_t *b)
{
    uint32_t t = 0;
    for (int i = 0; i < b->nseg; i++) {
        t += b->seg[i].frames;
    }
    return t;
}

// Renders segment by segment; each tone gets a linear BEEP_FADE_MS fade in and out (shorter for
// very short tones) so it starts and ends without a click. Phase restarts at each segment.
size_t au_beep_render(au_beep_t *b, int16_t *out, size_t n)
{
    size_t done = 0;
    const uint32_t fade = b->rate * BEEP_FADE_MS / 1000u;
    while (done < n && b->cur < b->nseg) {
        const uint32_t len = b->seg[b->cur].frames;
        const uint16_t freq = b->seg[b->cur].freq;
        if (b->pos >= len) {
            b->cur++;
            b->pos = 0;
            b->phase = 0.0f;
            continue;
        }
        size_t take = len - b->pos;
        if (take > n - done) {
            take = n - done;
        }
        if (freq == 0) {
            memset(out + done, 0, take * sizeof(int16_t));
        } else {
            const float inc = 2.0f * (float)M_PI * freq / (float)b->rate;
            uint32_t f = fade * 2 > len ? len / 2 : fade;
            for (size_t i = 0; i < take; i++) {
                uint32_t p = b->pos + (uint32_t)i;
                float env = 1.0f;
                if (f && p < f) {
                    env = (float)p / f;
                } else if (f && p >= len - f) {
                    env = (float)(len - 1 - p) / f;
                }
                out[done + i] = (int16_t)lrintf(sinf(b->phase) * b->amp * env);
                b->phase += inc;
                if (b->phase > 2.0f * (float)M_PI) {
                    b->phase -= 2.0f * (float)M_PI;
                }
            }
        }
        b->pos += (uint32_t)take;
        done += take;
    }
    return done;
}
