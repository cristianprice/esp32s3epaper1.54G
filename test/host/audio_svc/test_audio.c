// Host tests for the audio_svc core (run under ASan/UBSan): ring buffer (incl. a two-thread
// stress test), WAV round trips in every supported format, odd/corrupt WAVs and a mutation
// fuzz, interrupted-recording repair, MP3 decode against ffmpeg's reference decode,
// resampler/downmix, volume/mixer clipping, level meter, beep patterns, recording names in
// Europe/Bucharest time, base64.
//
// Usage: test_audio <fixture dir>   (MP3 fixtures from gen_fixtures.sh; skipped if absent)
// Normally run via `make test` in this directory (builds libhelix, generates fixtures, then runs
// this and the TSan ring test). Exit code 1 if any check failed.
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "au_core.h"

// POSIX port hooks (port_posix.c): the fake SD card root and the wall clock.
void au_posix_set_root(const char *root);
void au_posix_set_wall(time_t t, bool valid);

// Non-fatal checks: failures are counted and printed, the test carries on.
static int g_fail, g_checks;
#define CHECK(c, ...) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #c); \
    printf(__VA_ARGS__); printf("\n"); } } while (0)
#define CHECKQ(c) CHECK(c, "%s", "")

static const char *ROOT = "/tmp/au_card_test";   // stands in for the SD card; recreated by main()
static uint32_t rng = 12345;
// Deterministic LCG for test data (24-bit output).
static uint32_t rnd(void) { rng = rng * 1664525u + 1013904223u; return rng >> 8; }

// File helpers: vpath is a card path ("/x.wav") mapped under ROOT; write_file exits on failure.
static void abs_of(const char *vpath, char *out, size_t len) { snprintf(out, len, "%s%s", ROOT, vpath); }

static void write_file(const char *vpath, const void *d, size_t n)
{
    char p[512];
    abs_of(vpath, p, sizeof(p));
    FILE *f = fopen(p, "wb");
    if (!f) { perror(p); exit(2); }
    if (n) fwrite(d, 1, n, f);
    fclose(f);
}

static uint8_t *read_file_abs(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz > 0 ? (size_t)sz : 1);
    *n = fread(b, 1, (size_t)sz, f);
    fclose(f);
    return b;
}

static uint64_t file_size(const char *vpath)
{
    char p[512];
    abs_of(vpath, p, sizeof(p));
    struct stat st;
    return stat(p, &st) == 0 ? (uint64_t)st.st_size : 0;
}

// ---------------------------------------------------------------------------------------
// Ring buffer
// ---------------------------------------------------------------------------------------
// Single-threaded ring semantics: size validation, partial writes/reads, wrap-around.
static void test_ring_basic(void)
{
    au_ring_t r;
    CHECKQ(au_ring_init(&r, 100) == AU_ERR_INVALID);
    CHECKQ(au_ring_init(&r, 64) == AU_OK);
    uint8_t in[100], out[100];
    for (int i = 0; i < 100; i++) in[i] = (uint8_t)i;
    CHECKQ(au_ring_write(&r, in, 100) == 64);
    CHECKQ(au_ring_space(&r) == 0);
    CHECKQ(!au_ring_write_all(&r, in, 1));
    CHECKQ(au_ring_read(&r, out, 40) == 40 && !memcmp(out, in, 40));
    CHECKQ(au_ring_write(&r, in + 64, 30) == 30);   // wraps
    CHECKQ(au_ring_used(&r) == 54);
    CHECKQ(!au_ring_read_all(&r, out, 55));
    CHECKQ(au_ring_read_all(&r, out, 54));
    CHECKQ(!memcmp(out, in + 40, 24) && !memcmp(out + 24, in + 64, 30));
    CHECKQ(au_ring_write_all(&r, in, 64));
    au_ring_flush(&r);
    CHECKQ(au_ring_used(&r) == 0 && au_ring_space(&r) == 64);
    au_ring_deinit(&r);
}

// Two-thread stress: the producer writes a position-derived byte pattern in random-sized pieces,
// the consumer reads random-sized pieces and counts bytes that do not match it.
typedef struct { au_ring_t *r; uint64_t total; int whole; uint64_t bad; } stress_t;

static void *producer(void *arg)
{
    stress_t *s = arg;
    uint64_t sent = 0;
    uint8_t buf[777];
    uint32_t lr = 99;
    while (sent < s->total) {
        lr = lr * 1103515245u + 12345u;
        size_t n = 1 + (lr >> 16) % sizeof(buf);
        if (n > s->total - sent) n = (size_t)(s->total - sent);
        for (size_t i = 0; i < n; i++) buf[i] = (uint8_t)((sent + i) * 7 + ((sent + i) >> 8));
        size_t done = 0;
        while (done < n) {
            done += au_ring_write(s->r, buf + done, (uint32_t)(n - done));
            if (done < n) sched_yield();
        }
        sent += n;
    }
    return NULL;
}

static void *consumer(void *arg)
{
    stress_t *s = arg;
    uint64_t got = 0;
    uint8_t buf[1024];
    uint32_t lr = 7;
    while (got < s->total) {
        lr = lr * 1103515245u + 12345u;
        size_t n = 1 + (lr >> 16) % sizeof(buf);
        uint32_t r = au_ring_read(s->r, buf, (uint32_t)n);
        if (!r) { sched_yield(); continue; }
        for (uint32_t i = 0; i < r; i++) {
            if (buf[i] != (uint8_t)((got + i) * 7 + ((got + i) >> 8))) s->bad++;
        }
        got += r;
    }
    return NULL;
}

// 20 MB through a 4 KB ring with one producer and one consumer thread.
static void test_ring_stress(void)
{
    au_ring_t r;
    au_ring_init(&r, 4096);
    stress_t s = { &r, 20u * 1024 * 1024, 0, 0 };
    pthread_t a, b;
    pthread_create(&a, NULL, producer, &s);
    pthread_create(&b, NULL, consumer, &s);
    pthread_join(a, NULL);
    pthread_join(b, NULL);
    CHECK(s.bad == 0, "%llu corrupted bytes", (unsigned long long)s.bad);
    CHECKQ(au_ring_used(&r) == 0);
    au_ring_deinit(&r);
}

// Frame queue semantics used by live listen: whole 640-byte frames or drop.
static void test_ring_frames(void)
{
    au_ring_t r;
    au_ring_init(&r, 4096);
    int16_t f[320];
    int written = 0, dropped = 0;
    for (int i = 0; i < 10; i++) {
        for (int k = 0; k < 320; k++) f[k] = (int16_t)(i * 1000 + k);
        if (au_ring_write_all(&r, f, sizeof(f))) written++; else dropped++;
    }
    CHECK(written == 6 && dropped == 4, "written %d dropped %d", written, dropped);
    int16_t g[320];
    for (int i = 0; i < written; i++) {
        CHECKQ(au_ring_read_all(&r, g, sizeof(g)));
        CHECKQ(g[0] == i * 1000 && g[319] == i * 1000 + 319);
    }
    CHECKQ(!au_ring_read_all(&r, g, sizeof(g)));
    au_ring_deinit(&r);
}

// ---------------------------------------------------------------------------------------
// WAV building helpers
// ---------------------------------------------------------------------------------------
// Growable byte buffer with little-endian writers and RIFF chunk helper (id, size, data, pad byte).
typedef struct { uint8_t *b; size_t n, cap; } buf_t;
static void put(buf_t *b, const void *d, size_t n)
{
    if (b->n + n > b->cap) { b->cap = (b->n + n) * 2 + 64; b->b = realloc(b->b, b->cap); }
    memcpy(b->b + b->n, d, n);
    b->n += n;
}
static void put16(buf_t *b, uint16_t v) { uint8_t t[2] = { (uint8_t)v, (uint8_t)(v >> 8) }; put(b, t, 2); }
static void put32(buf_t *b, uint32_t v) { uint8_t t[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) }; put(b, t, 4); }
static void chunk(buf_t *b, const char *id, const void *d, uint32_t n)
{
    put(b, id, 4); put32(b, n); put(b, d, n);
    if (n & 1) { uint8_t z = 0; put(b, &z, 1); }
}

// Reference sample value (s16 domain) for frame i, channel c.
static int16_t ref_s16(size_t i, int c)
{
    double v = 0.6 * sin(2 * M_PI * 440.0 * (double)i / 16000.0 + c) + 0.2 * sin((double)i * 0.37 + c * 2);
    return (int16_t)lrint(v * 32767.0);
}

// Encodes the reference into fmt/bits; returns the s16 value the decoder must produce.
static int16_t enc_sample(uint8_t *p, int16_t s, uint16_t format, uint16_t bits)
{
    switch (bits) {
    case 8: { uint8_t u = (uint8_t)((s >> 8) + 128); p[0] = u; return (int16_t)(((int)u - 128) * 256); }
    case 16: p[0] = (uint8_t)s; p[1] = (uint8_t)(s >> 8); return s;
    case 24: { int32_t v = (int32_t)s * 256 + 0x55; p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); return s; }
    default:
        if (format == AU_WAV_FLOAT) { float f = (float)s / 32768.0f; memcpy(p, &f, 4); return s; }
        { int32_t v = (int32_t)s * 65536 + 0x1234; memcpy(p, &v, 4); return s; }
    }
}

// WAV to build: format tag (1 PCM, 3 float), layout, and flags for unusual chunk layouts
// (WAVE_FORMAT_EXTENSIBLE, LIST/fact chunks, odd-sized junk, data before fmt, bad block align).
typedef struct {
    uint16_t format, bits, channels;
    uint32_t rate;
    int extensible, list_before_fmt, fact, odd_junk, data_before_fmt, trailing_list, bad_align;
} wavspec_t;

// Builds a WAV and the expected mono s16 output (average of channels, integer division as
// in au_to_mono16).
static buf_t build_wav(const wavspec_t *w, size_t frames, int16_t **expect)
{
    buf_t b = { 0 }, fmt = { 0 }, data = { 0 };
    uint16_t align = (uint16_t)(w->channels * w->bits / 8);
    put16(&fmt, w->extensible ? 0xFFFE : w->format);
    put16(&fmt, w->channels);
    put32(&fmt, w->rate);
    put32(&fmt, w->rate * align);
    put16(&fmt, w->bad_align ? (uint16_t)(align + 3) : align);
    put16(&fmt, w->bits);
    if (w->extensible) {
        put16(&fmt, 22); put16(&fmt, w->bits); put32(&fmt, w->channels == 2 ? 3 : 4);
        uint8_t guid[16] = { (uint8_t)w->format, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xAA, 0, 0x38, 0x9B, 0x71 };
        put(&fmt, guid, 16);
    }
    *expect = malloc(frames * sizeof(int16_t) + 2);
    for (size_t i = 0; i < frames; i++) {
        int32_t acc = 0;
        for (int c = 0; c < w->channels; c++) {
            uint8_t s[4];
            acc += enc_sample(s, ref_s16(i, c), w->format, w->bits);
            put(&data, s, w->bits / 8);
        }
        (*expect)[i] = (int16_t)(w->channels == 1 ? acc : acc / w->channels);
    }
    buf_t body = { 0 };
    put(&body, "WAVE", 4);
    if (w->list_before_fmt) chunk(&body, "LIST", "INFOISFT\x05\0\0\0test\0", 17);  // odd size
    if (w->odd_junk) chunk(&body, "junk", "abc", 3);
    if (w->data_before_fmt) {
        chunk(&body, "data", data.b, (uint32_t)data.n);
        chunk(&body, "fmt ", fmt.b, (uint32_t)fmt.n);
    } else {
        chunk(&body, "fmt ", fmt.b, (uint32_t)fmt.n);
        if (w->fact) { uint8_t f4[4] = { (uint8_t)frames, (uint8_t)(frames >> 8), 0, 0 }; chunk(&body, "fact", f4, 4); }
        chunk(&body, "data", data.b, (uint32_t)data.n);
    }
    if (w->trailing_list) chunk(&body, "LIST", "INFOICMT\x03\0\0\0hi\0", 15);
    put(&b, "RIFF", 4);
    put32(&b, (uint32_t)body.n);
    put(&b, body.b, body.n);
    free(fmt.b); free(data.b); free(body.b);
    return b;
}

// Plays a WAV through au_src (mono at the native rate if the codec has it).
static int16_t *decode_src(const char *vpath, au_src_info_t *info, size_t *n, int *err)
{
    au_io_t io;
    *n = 0;
    *err = au_io_open_file(&io, vpath);
    if (*err) return NULL;
    au_src_t *s;
    *err = au_src_open(&io, &s, info);
    if (*err) return NULL;
    size_t cap = 4096, len = 0;
    int16_t *out = malloc(cap * sizeof(int16_t));
    for (;;) {
        if (len + 1000 > cap) { cap *= 2; out = realloc(out, cap * sizeof(int16_t)); }
        long r = au_src_read(s, out + len, 1000);
        if (r < 0) { *err = (int)r; break; }
        if (r == 0) break;
        len += (size_t)r;
    }
    au_src_close(s);
    *n = len;
    return out;
}

// Every supported PCM/float format x mono/stereo x common rates x chunk-layout variants, decoded
// through au_src and compared with the expected samples.
static void test_wav_formats(void)
{
    const struct { uint16_t fmt, bits; } F[] = { { 1, 8 }, { 1, 16 }, { 1, 24 }, { 1, 32 }, { 3, 32 } };
    const uint32_t rates[] = { 8000, 11025, 16000, 22050, 32000, 44100, 48000 };
    int cases = 0;
    for (size_t fi = 0; fi < 5; fi++) {
        for (int ch = 1; ch <= 2; ch++) {
            for (size_t ri = 0; ri < 7; ri++) {
                for (int variant = 0; variant < 4; variant++) {
                    wavspec_t w = { F[fi].fmt, F[fi].bits, (uint16_t)ch, rates[ri], 0, 0, 0, 0, 0, 0, 0 };
                    if (variant == 1) { w.list_before_fmt = 1; w.fact = 1; }
                    if (variant == 2) { w.extensible = 1; w.odd_junk = 1; w.trailing_list = 1; }
                    if (variant == 3) { w.data_before_fmt = 1; w.bad_align = 1; }
                    size_t frames = 1000 + rnd() % 3000;
                    if (w.bits == 8 && ch == 1) frames |= 1;   // odd data chunk -> pad byte
                    int16_t *exp;
                    buf_t b = build_wav(&w, frames, &exp);
                    write_file("/t.wav", b.b, b.n);
                    au_src_info_t info;
                    size_t n;
                    int err;
                    int16_t *got = decode_src("/t.wav", &info, &n, &err);
                    cases++;
                    CHECK(err == AU_OK && got, "fmt %u/%u ch %d rate %u variant %d: %s", w.format, w.bits, ch,
                          w.rate, variant, au_err_str(err));
                    if (got) {
                        CHECK(info.kind == AU_KIND_WAV && info.in_rate == w.rate && info.out_rate == w.rate &&
                              info.channels == ch, "info");
                        CHECK(n == frames, "frames %zu want %zu (fmt %u/%u ch %d v%d)", n, frames, w.format, w.bits, ch, variant);
                        size_t bad = 0;
                        for (size_t i = 0; i < n && i < frames; i++) {
                            int d = got[i] - exp[i];
                            if (d > 1 || d < -1) bad++;
                        }
                        CHECK(bad == 0, "%zu samples differ (fmt %u/%u ch %d v%d)", bad, w.format, w.bits, ch, variant);
                        uint32_t want_ms = (uint32_t)(frames * 1000 / w.rate);
                        CHECK(info.duration_ms == want_ms, "duration %u want %u", info.duration_ms, want_ms);
                    }
                    free(got); free(exp); free(b.b);
                }
            }
        }
    }
    printf("  wav formats: %d cases\n", cases);
}

// Writer -> parser round trip (8/16-bit, mono/stereo), incl. odd 8-bit mono pad byte.
static void test_wav_writer_roundtrip(void)
{
    const uint32_t rates[] = { 8000, 16000, 22050, 44100, 48000 };
    for (int bits = 8; bits <= 16; bits += 8) {
        for (int ch = 1; ch <= 2; ch++) {
            for (size_t ri = 0; ri < 5; ri++) {
                au_wavw_t w;
                CHECKQ(au_wavw_open(&w, "/rt.wav", rates[ri], (uint16_t)ch, (uint16_t)bits) == AU_OK);
                size_t frames = 777 + (size_t)ri * 333;
                size_t align = (size_t)ch * bits / 8;
                uint8_t *d = malloc(frames * align);
                for (size_t i = 0; i < frames * align; i++) d[i] = (uint8_t)(i * 31 + 7);
                // in odd-sized pieces, with a checkpoint in the middle
                size_t off = 0, step = align * 13;
                while (off < frames * align) {
                    size_t n = frames * align - off < step ? frames * align - off : step;
                    CHECKQ(au_wavw_write(&w, d + off, n) == AU_OK);
                    off += n;
                    if (off > frames * align / 2 && off - n <= frames * align / 2) CHECKQ(au_wavw_checkpoint(&w) == AU_OK);
                }
                CHECKQ(fabs(au_wavw_seconds(&w) - (double)frames / rates[ri]) < 1e-9);
                CHECKQ(au_wavw_close(&w) == AU_OK);
                uint64_t fs = file_size("/rt.wav");
                CHECK(fs == 44 + frames * align + ((frames * align) & 1), "file size %llu", (unsigned long long)fs);
                au_io_t io;
                au_io_open_file(&io, "/rt.wav");
                au_wav_info_t wi;
                CHECKQ(au_wav_parse(&io, &wi) == AU_OK);
                CHECKQ(wi.rate == rates[ri] && wi.channels == ch && wi.bits == bits && wi.data_offset == 44);
                CHECKQ(wi.data_size == frames * align && !wi.size_repaired && wi.header_data_size == frames * align);
                uint8_t *back = malloc(frames * align);
                CHECKQ(au_io_read_full(&io, back, frames * align) == AU_OK && !memcmp(back, d, frames * align));
                au_io_close(&io);
                bool changed = true;
                CHECKQ(au_wav_repair("/rt.wav", &changed, NULL) == AU_OK && !changed);
                free(back); free(d);
            }
        }
    }
    au_wavw_t w;
    CHECKQ(au_wavw_open(&w, "/x.wav", 16000, 3, 16) == AU_ERR_INVALID);
    CHECKQ(au_wavw_open(&w, "/nodir/x.wav", 16000, 1, 16) != AU_OK);
}

// Truncated, malformed and hostile WAV headers must fail cleanly; then random mutations of valid
// files (ASan/UBSan catch any out-of-bounds access).
static void test_wav_corrupt(void)
{
    au_io_t io;
    au_wav_info_t wi;
    const char *bad[] = {
        "",                                       // empty
        "RIFF",                                   // short
        "RIFF\x10\0\0\0WAVE",                     // no chunks
        "RIFF\x10\0\0\0AVI fmt ",                 // not WAVE
    };
    for (size_t i = 0; i < 4; i++) {
        write_file("/c.wav", bad[i], strlen(bad[i]) + (i == 2 || i == 3 ? 0 : 0));
        au_io_open_file(&io, "/c.wav");
        CHECK(au_wav_parse(&io, &wi) == AU_ERR_FORMAT, "case %zu", i);
        au_io_close(&io);
    }
    // ADPCM, 0 channels, 12-bit, absurd rate, no data, chunk size past EOF
    const struct { uint16_t tag, ch, bits; uint32_t rate; } fm[] = {
        { 2, 1, 4, 16000 }, { 1, 0, 16, 16000 }, { 1, 1, 12, 16000 }, { 1, 1, 16, 500 }, { 1, 9, 16, 16000 }, { 3, 1, 64, 16000 },
    };
    for (size_t i = 0; i < 6; i++) {
        buf_t b = { 0 }, f = { 0 };
        put16(&f, fm[i].tag); put16(&f, fm[i].ch); put32(&f, fm[i].rate); put32(&f, 0); put16(&f, 2); put16(&f, fm[i].bits);
        put(&b, "RIFF\0\0\0\0WAVE", 12);
        chunk(&b, "fmt ", f.b, (uint32_t)f.n);
        chunk(&b, "data", "\0\0\0\0", 4);
        write_file("/c.wav", b.b, b.n);
        au_io_open_file(&io, "/c.wav");
        CHECK(au_wav_parse(&io, &wi) == AU_ERR_FORMAT, "fmt case %zu", i);
        au_io_close(&io);
        free(b.b); free(f.b);
    }
    // a LIST chunk claiming 4 GB before fmt: parse must stop at EOF, not hang or read garbage
    {
        buf_t b = { 0 };
        put(&b, "RIFF\0\0\0\0WAVE", 12);
        put(&b, "LIST", 4); put32(&b, 0xFFFFFFF0u); put(&b, "xxxxxxxx", 8);
        write_file("/c.wav", b.b, b.n);
        au_io_open_file(&io, "/c.wav");
        CHECKQ(au_wav_parse(&io, &wi) == AU_ERR_FORMAT);
        au_io_close(&io);
        free(b.b);
    }
    // data size bigger than the file (truncated download) and the placeholder: play what's there
    for (int k = 0; k < 2; k++) {
        wavspec_t w = { 1, 16, 2, 16000, 0, 0, 0, 0, 0, 0, 0 };
        int16_t *exp;
        buf_t b = build_wav(&w, 1000, &exp);
        uint32_t claim = k ? AU_WAV_PLACEHOLDER : 999999;
        memcpy(b.b + 40, &claim, 4);
        b.n -= 3;    // also cut a partial frame
        write_file("/c.wav", b.b, b.n);
        au_io_open_file(&io, "/c.wav");
        CHECKQ(au_wav_parse(&io, &wi) == AU_OK);
        CHECK(wi.data_size == 999 * 4 && wi.size_repaired, "data_size %llu", (unsigned long long)wi.data_size);
        au_io_close(&io);
        free(b.b); free(exp);
    }
    // mutation fuzz: random byte flips and truncations of valid files; must never crash
    int ok = 0, rej = 0;
    for (int it = 0; it < 1500; it++) {
        wavspec_t w = { (uint16_t)(it % 5 == 4 ? 3 : 1), (uint16_t)(it % 5 == 4 ? 32 : 8 * (1 + it % 4)), (uint16_t)(1 + it % 2),
                        16000, it % 3 == 0, it % 7 == 0, it % 2, it % 5 == 0, 0, it % 11 == 0, 0 };
        int16_t *exp;
        buf_t b = build_wav(&w, 200, &exp);
        int flips = 1 + (int)(rnd() % 6);
        for (int k = 0; k < flips; k++) b.b[rnd() % (b.n < 80 ? b.n : 80)] = (uint8_t)rnd();
        if (rnd() % 3 == 0) b.n = rnd() % b.n;
        write_file("/f.wav", b.b, b.n);
        au_src_info_t info;
        size_t n;
        int err;
        int16_t *got = decode_src("/f.wav", &info, &n, &err);
        if (err == AU_OK) ok++; else rej++;
        free(got); free(exp); free(b.b);
    }
    printf("  wav fuzz: %d played, %d rejected\n", ok, rej);
}

// Crash-safe recording: header with placeholders, checkpoints, power loss, repair.
static void test_wav_repair(void)
{
    for (int scenario = 0; scenario < 4; scenario++) {
        au_wavw_t w;
        CHECKQ(au_wavw_open(&w, "/rec.wav", 16000, 1, 16) == AU_OK);
        // freshly opened: valid header with placeholder sizes
        uint64_t data = 0, ckpt = 0;
        int16_t blk[1600];
        for (int i = 0; i < 1600; i++) blk[i] = (int16_t)(i * 13);
        for (int s = 0; s < 10; s++) {
            CHECKQ(au_wavw_write(&w, blk, sizeof(blk)) == AU_OK);
            data += sizeof(blk);
            if (scenario >= 1 && s == 4) { CHECKQ(au_wavw_checkpoint(&w) == AU_OK); ckpt = data; }
        }
        if (scenario == 3) {    // half a sample written when the power went
            uint8_t z = 0x11;
            au_fwrite(w.f, &z, 1);
        }
        // power loss: the file is closed by the OS, the header is never finalised
        au_fclose(w.f);
        w.f = NULL;
        au_io_t io;
        au_io_open_file(&io, "/rec.wav");
        au_wav_info_t wi;
        CHECKQ(au_wav_parse(&io, &wi) == AU_OK);   // playable even before the repair
        au_io_close(&io);
        // placeholder: everything in the file; stale checkpoint: up to the checkpoint
        CHECK(wi.data_size == (scenario == 0 ? data : ckpt), "scenario %d pre-repair %llu", scenario,
              (unsigned long long)wi.data_size);
        bool changed = false;
        uint64_t got = 0;
        CHECKQ(au_wav_repair("/rec.wav", &changed, &got) == AU_OK);
        CHECK(changed && got == data, "scenario %d changed %d got %llu want %llu", scenario, changed,
              (unsigned long long)got, (unsigned long long)data);
        au_io_open_file(&io, "/rec.wav");
        CHECKQ(au_wav_parse(&io, &wi) == AU_OK);
        CHECKQ(wi.header_data_size == data && !wi.size_repaired);
        au_io_close(&io);
        // RIFF size consistent
        char p[512];
        abs_of("/rec.wav", p, sizeof(p));
        size_t n;
        uint8_t *f = read_file_abs(p, &n);
        uint32_t riff;
        memcpy(&riff, f + 4, 4);
        CHECK(riff == 36 + data, "riff %u", riff);
        free(f);
        CHECKQ(au_wav_repair("/rec.wav", &changed, NULL) == AU_OK && !changed);   // idempotent
    }
    // header only (power lost right after start)
    au_wavw_t w;
    au_wavw_open(&w, "/rec0.wav", 16000, 1, 16);
    au_fclose(w.f);
    bool changed;
    uint64_t got = 1;
    CHECKQ(au_wav_repair("/rec0.wav", &changed, &got) == AU_OK && changed && got == 0);
    CHECKQ(au_wav_repair("/missing.wav", &changed, &got) == AU_ERR_NOT_FOUND);
    write_file("/junk.wav", "hello world, not a wav at all.....................", 50);
    CHECKQ(au_wav_repair("/junk.wav", &changed, &got) == AU_ERR_FORMAT);
}

// ---------------------------------------------------------------------------------------
// DSP
// ---------------------------------------------------------------------------------------
// Magnitude of frequency f in x (Goertzel algorithm), normalised to roughly the sine amplitude.
static double goertzel_mag(const int16_t *x, size_t n, double f, double rate)
{
    double w = 2 * M_PI * f / rate, c = 2 * cos(w), s1 = 0, s2 = 0;
    for (size_t i = 0; i < n; i++) { double s0 = x[i] + c * s1 - s2; s2 = s1; s1 = s0; }
    return sqrt(s1 * s1 + s2 * s2 - c * s1 * s2) / (n / 2.0);
}

// Resampler on 1 s 1 kHz tones for up/down/identity rate pairs: output length, chunked == one shot,
// tone kept with little energy elsewhere.
static void test_resampler(void)
{
    const uint32_t pairs[][2] = { { 44100, 16000 }, { 16000, 48000 }, { 48000, 44100 }, { 22050, 16000 }, { 8000, 48000 },
                                  { 96000, 48000 }, { 16000, 16000 }, { 11025, 16000 } };
    for (size_t p = 0; p < 8; p++) {
        uint32_t in_r = pairs[p][0], out_r = pairs[p][1];
        size_t n = in_r;   // 1 s
        int16_t *in = malloc(n * 2);
        double f = 1000.0;
        for (size_t i = 0; i < n; i++) in[i] = (int16_t)lrint(16000 * sin(2 * M_PI * f * i / in_r));
        au_rs_t rs;
        au_rs_init(&rs, in_r, out_r);
        size_t cap = au_rs_max_out(&rs, n);
        int16_t *one = malloc(cap * 2);
        size_t n1 = au_rs_process(&rs, in, n, one, cap);
        CHECK(n1 <= cap, "cap");
        double want = (double)n * out_r / in_r;
        CHECK(fabs((double)n1 - want) <= (double)out_r / in_r + 2, "%u->%u: %zu outputs, want ~%.1f", in_r, out_r, n1, want);
        // chunked in random sizes == one shot (phase carried across blocks)
        au_rs_init(&rs, in_r, out_r);
        int16_t *ch = malloc((cap + 64) * 2);
        size_t pos = 0, n2 = 0;
        while (pos < n) {
            size_t k = 1 + rnd() % 700;
            if (k > n - pos) k = n - pos;
            size_t mo = au_rs_max_out(&rs, k);
            int16_t tmp[4300];
            size_t got = au_rs_process(&rs, in + pos, k, tmp, sizeof(tmp) / sizeof(tmp[0]));
            CHECK(got <= mo, "chunk bound %zu > %zu", got, mo);
            memcpy(ch + n2, tmp, got * 2);
            n2 += got;
            pos += k;
        }
        CHECK(n2 == n1 && !memcmp(one, ch, n1 * 2), "%u->%u chunked %zu vs %zu", in_r, out_r, n2, n1);
        // first output is exactly the first input; the tone is at 1 kHz with ~ the same amplitude
        CHECKQ(one[0] == in[0]);
        double m = goertzel_mag(one + 100, n1 - 200, f, out_r);
        double off = goertzel_mag(one + 100, n1 - 200, f * 1.37, out_r);
        CHECK(m > 15000 && m < 16500 && off < 400, "%u->%u: 1 kHz mag %.0f, off-tone %.0f", in_r, out_r, m, off);
        free(in); free(one); free(ch);
    }
    // out_cap is a hard bound: a block that would expand past it writes exactly out_cap samples
    // (canary after the buffer intact), and au_rs_max_in() sizes blocks that always fit
    au_rs_t rs;
    au_rs_init(&rs, 1000, 16000);
    int16_t in[1024] = { 0 }, out[108];
    out[100] = 0x5a5a;
    CHECKQ(au_rs_process(&rs, in, 1024, out, 100) == 100 && out[100] == 0x5a5a);
    size_t mi = au_rs_max_in(&rs, 6920);
    CHECK(mi > 0 && au_rs_max_out(&rs, mi) <= 6920 && au_rs_max_out(&rs, mi + 1) > 6920, "max_in %zu", mi);
    au_rs_init(&rs, 16000, 16000);
    CHECKQ(au_rs_max_in(&rs, 77) == 77 && au_rs_process(&rs, in, 1024, out, 100) == 100 && out[100] == 0x5a5a);
}

// Downmix, mono conversion, volume and mixer saturation, level meter.
static void test_convert_mix(void)
{
    int16_t st[8] = { 1000, -1000, 32767, 32767, -32768, -32768, 100, 300 };
    int16_t mono[4];
    au_downmix16(st, 4, 2, mono);
    CHECKQ(mono[0] == 0 && mono[1] == 32767 && mono[2] == -32768 && mono[3] == 200);
    int16_t m2[6] = { 1, 2, 3 };
    au_mono_to_stereo(m2, 3, m2);
    CHECKQ(m2[0] == 1 && m2[1] == 1 && m2[4] == 3 && m2[5] == 3);
    int16_t slot[2];
    au_pick_slot(st, 2, 1, slot);
    CHECKQ(slot[0] == -1000 && slot[1] == 32767);
    // volume
    CHECKQ(au_db_to_q16(0) == 65536);
    CHECK(abs(au_db_to_q16(-6.0206f) - 32768) < 3, "%d", au_db_to_q16(-6.0206f));
    CHECKQ(au_db_to_q16(-200) == 0);
    CHECKQ(au_volume_db(100) == 0.0f && au_volume_db(50) == -25.0f && au_volume_db(1) == -49.5f && au_volume_db(0) < -120);
    int16_t g[3] = { 20000, -20000, 7 };
    au_gain16(g, 3, au_db_to_q16(6.0206f));
    CHECKQ(g[0] == 32767 && g[1] == -32768 && g[2] == 14);
    // mixer: saturation and clip count
    int16_t d[4] = { 30000, -30000, 100, 0 };
    int16_t s[4] = { 30000, -30000, 100, -32768 };
    size_t clipped = au_mix16(d, s, 4, 65536);
    CHECKQ(d[0] == 32767 && d[1] == -32768 && d[2] == 200 && d[3] == -32768 && clipped == 2);
    int16_t d2[2] = { 1000, 1000 }, s2[2] = { 32767, -32768 };
    clipped = au_mix16(d2, s2, 2, au_db_to_q16(-20));
    CHECK(clipped == 0 && abs(d2[0] - (1000 + 3277)) <= 1 && abs(d2[1] - (1000 - 3277)) <= 1, "%d %d", d2[0], d2[1]);
    // meter
    au_meter_t mt = { 0 };
    int16_t sine[4800];
    for (int i = 0; i < 4800; i++) sine[i] = (int16_t)lrint(32767 * sin(2 * M_PI * 1000 * i / 48000.0));
    au_meter_feed(&mt, sine, 4800);
    float pk, rms;
    int lvl;
    au_meter_take(&mt, &pk, &rms, &lvl);
    CHECK(fabsf(pk) < 0.01f && fabsf(rms + 3.01f) < 0.05f && lvl == 95, "pk %.2f rms %.2f lvl %d", pk, rms, lvl);
    au_meter_take(&mt, &pk, &rms, &lvl);
    CHECKQ(pk == -96.0f && rms == -96.0f && lvl == 0);
}

// Counts the frequency of a tone segment by zero crossings.
static double zc_freq(const int16_t *x, size_t n, uint32_t rate)
{
    int zc = 0;
    for (size_t i = 1; i < n; i++) if ((x[i - 1] < 0) != (x[i] < 0)) zc++;
    return zc * (double)rate / (2.0 * n);
}

// Beep patterns: number of tones, their frequencies (zero crossings) and durations.
static void test_beeps(void)
{
    const uint32_t rate = 48000;
    struct { au_beep_pattern_t p; uint16_t f, ms; uint8_t count; int tones; double fr[3]; } T[] = {
        { AU_BEEP_SINGLE, 1000, 100, 1, 1, { 1000 } },
        { AU_BEEP_DOUBLE, 2000, 80, 1, 2, { 2000, 2000 } },
        { AU_BEEP_RISING, 800, 100, 1, 3, { 800, 1000, 1200 } },
        { AU_BEEP_FALLING, 800, 100, 2, 3, { 1200, 1000, 800 } },
    };
    for (size_t t = 0; t < 4; t++) {
        au_beep_t b;
        au_beep_req_t rq = { T[t].p, T[t].f, T[t].ms, T[t].count };
        CHECKQ(au_beep_start(&b, &rq, rate) == AU_OK);
        uint32_t total = au_beep_total_frames(&b);
        int16_t *pcm = calloc(total + 100, 2);
        size_t got = 0;
        while (au_beep_active(&b)) {
            size_t k = au_beep_render(&b, pcm + got, 333);
            got += k;
            if (k < 333) break;
        }
        CHECK(got == total, "pattern %zu: %zu of %u", t, got, total);
        CHECKQ(au_beep_render(&b, pcm, 10) == 0 && !au_beep_active(&b));
        // find tone segments (runs of non-silence)
        int tones = 0;
        size_t i = 0;
        double fr[8] = { 0 };
        while (i < got) {
            while (i < got && pcm[i] == 0 && (i + 1 >= got || pcm[i + 1] == 0)) i++;
            size_t st = i;
            while (i < got && !(pcm[i] == 0 && (i + 1 >= got || pcm[i + 1] == 0))) i++;
            if (i - st > rate / 200) { if (tones < 8) fr[tones] = zc_freq(pcm + st, i - st, rate); tones++; }
        }
        int want = T[t].tones * T[t].count;
        CHECK(tones == want, "pattern %zu: %d tones, want %d", t, tones, want);
        for (int k = 0; k < T[t].tones && k < tones; k++) {
            CHECK(fabs(fr[k] - T[t].fr[k]) < T[t].fr[k] * 0.03, "pattern %zu tone %d: %.0f Hz want %.0f", t, k, fr[k], T[t].fr[k]);
        }
        int peak = 0;
        for (size_t k = 0; k < got; k++) if (abs(pcm[k]) > peak) peak = abs(pcm[k]);
        CHECK(peak > 16000 && peak <= 16384, "peak %d", peak);
        CHECK(abs(pcm[0]) < 200, "fade-in start %d", pcm[0]);
        // expected length
        uint32_t ms = T[t].ms, gap = ms < 80 ? 80 : ms;
        uint32_t per = T[t].p == AU_BEEP_SINGLE ? ms : T[t].p == AU_BEEP_DOUBLE ? 3 * ms : 3 * ms + 60;
        uint32_t want_ms = per * T[t].count + gap * (T[t].count - 1);
        CHECK(abs((int)(total * 1000 / rate) - (int)want_ms) <= 1, "pattern %zu: %u ms want %u", t, total * 1000 / rate, want_ms);
        free(pcm);
    }
    // clamps: 0 -> defaults, huge values clamped, frequency below Nyquist at 8 kHz
    au_beep_t b;
    au_beep_req_t rq = { AU_BEEP_RISING, 7000, 5000, 50 };
    CHECKQ(au_beep_start(&b, &rq, 8000) == AU_OK);
    CHECKQ(b.nseg <= AU_BEEP_MAX_SEGS);
    for (int i = 0; i < b.nseg; i++) CHECK(b.seg[i].freq < 4000, "seg %d freq %u", i, b.seg[i].freq);
    au_beep_req_t bad = { (au_beep_pattern_t)9, 1000, 100, 1 };
    CHECKQ(au_beep_start(&b, &bad, 48000) == AU_ERR_INVALID);
    // beep mixed into playback: music at -6 dBFS + beep at 0 dB gain never wraps around
    au_beep_req_t one = { AU_BEEP_SINGLE, 1000, 50, 1 };
    au_beep_start(&b, &one, 48000);
    int16_t music[2400], beep[2400];
    for (int i = 0; i < 2400; i++) music[i] = (int16_t)(i % 2 ? 30000 : -30000);
    au_beep_render(&b, beep, 2400);
    au_mix16(music, beep, 2400, 65536);
    int wrap = 0;
    for (int i = 0; i < 2400; i++) if ((i % 2 && music[i] < 0) || (!(i % 2) && music[i] > 0)) wrap++;
    CHECKQ(wrap == 0);
}

// ---------------------------------------------------------------------------------------
// MP3
// ---------------------------------------------------------------------------------------
// Decodes a whole MP3 file with au_mp3 at its native rate/channels (interleaved s16, caller frees);
// errs gets the decoder's count of skipped/bad frames.
static int16_t *decode_mp3_native(const char *path_abs, au_mp3_info_t *info, size_t *frames, uint16_t *chans, uint32_t *errs,
                                  int *err)
{
    size_t n;
    uint8_t *d = read_file_abs(path_abs, &n);
    if (!d) { *err = AU_ERR_NOT_FOUND; return NULL; }
    au_io_t io;
    au_io_open_mem(&io, d, n);
    au_mp3_t *m;
    *err = au_mp3_open(&io, &m, info);
    if (*err) { free(d); return NULL; }
    size_t cap = 1 << 16, len = 0;
    int16_t *out = malloc(cap * 2);
    int16_t pcm[AU_MP3_MAX_FRAME_SAMPLES * 2];
    *chans = info->channels;
    for (;;) {
        size_t fr; uint16_t ch; uint32_t rate;
        int r = au_mp3_decode(m, pcm, &fr, &ch, &rate);
        if (r == AU_EOF) break;
        if (r) { *err = r; break; }
        if (len + fr * ch > cap) { cap *= 2; out = realloc(out, cap * 2); }
        memcpy(out + len, pcm, fr * ch * 2);
        len += fr * ch;
        *chans = ch;
    }
    *errs = au_mp3_errors(m);
    au_mp3_close(m);
    free(d);
    *frames = len / (*chans ? *chans : 1);
    return out;
}

// Best lag (b shifted by lag vs a) by normalised cross-correlation of the first channel.
static int best_lag(const int16_t *a, size_t na, const int16_t *b, size_t nb, int ch, int maxlag)
{
    double best = -1e300;
    int bl = 0;
    size_t win = 8192;
    size_t start = 6000;
    for (int lag = -maxlag; lag <= maxlag; lag++) {
        double s = 0, ea = 1, eb = 1;
        for (size_t i = start; i < start + win; i++) {
            long j = (long)i + lag;
            if (i >= na || j < 0 || (size_t)j >= nb) continue;
            double x = a[i * ch], y = b[(size_t)j * ch];
            s += x * y; ea += x * x; eb += y * y;
        }
        s /= sqrt(ea * eb);
        if (s > best) { best = s; bl = lag; }
    }
    return bl;
}

// For each fixture in manifest.txt: decode with libhelix and compare with ffmpeg's reference decode
// after aligning by cross-correlation. Skipped when the fixtures are missing.
static void test_mp3(const char *fix)
{
    char man[512];
    snprintf(man, sizeof(man), "%s/manifest.txt", fix);
    FILE *mf = fopen(man, "r");
    if (!mf) { printf("  mp3: SKIPPED (no fixtures in %s)\n", fix); return; }
    char name[128];
    unsigned rate, ch, vbr, ms;
    int count = 0;
    while (fscanf(mf, "%127s %u %u %u %u", name, &rate, &ch, &vbr, &ms) == 5) {
        char p[512], rp[512];
        snprintf(p, sizeof(p), "%s/%s.mp3", fix, name);
        snprintf(rp, sizeof(rp), "%s/%s.ref.raw", fix, name);
        au_mp3_info_t info;
        size_t frames;
        uint16_t chans;
        uint32_t errs;
        int err;
        int16_t *got = decode_mp3_native(p, &info, &frames, &chans, &errs, &err);
        if (rate < 16000) {
            // MPEG 2.5 (8/11.025/12 kHz): libhelix is built without it -> a clean format error
            CHECK(err == AU_ERR_FORMAT && !got, "%s: MPEG 2.5 must be rejected, got %s", name, au_err_str(err));
            printf("  mp3 %-16s %5u Hz MPEG 2.5: rejected (%s)\n", name, rate, au_err_str(err));
            free(got);
            count++;
            continue;
        }
        CHECK(err == AU_OK && got, "%s: %s", name, au_err_str(err));
        if (!got) continue;
        count++;
        CHECK(info.rate == rate && info.channels == ch && chans == ch, "%s: rate %u ch %u", name, info.rate, info.channels);
        CHECK(info.vbr == (vbr != 0), "%s: vbr %d", name, info.vbr);
        CHECK(abs((int)info.duration_ms - (int)ms) <= (int)(ms / 25 + 60), "%s: duration %u want %u", name, info.duration_ms, ms);
        CHECK(errs == 0, "%s: %u resyncs on a clean file", name, errs);
        size_t rn;
        uint8_t *rb = read_file_abs(rp, &rn);
        const int16_t *ref = (const int16_t *)rb;
        size_t rframes = rn / 2 / ch;
        CHECK(fabs((double)frames - rframes) < 2.0 * 1152 + 1200, "%s: %zu frames vs ref %zu", name, frames, rframes);
        int lag = best_lag(ref, rframes, got, frames, (int)ch, 2400);
        double sig = 0, noise = 0;
        size_t cmp = 0;
        for (size_t i = 2000; i + 2000 < rframes; i++) {
            long j = (long)i + lag;
            if (j < 0 || (size_t)j >= frames) continue;
            for (unsigned c = 0; c < ch; c++) {
                double r = ref[i * ch + c], g = got[(size_t)j * ch + c];
                sig += r * r;
                noise += (r - g) * (r - g);
            }
            cmp++;
        }
        double snr = noise > 0 ? 10 * log10(sig / noise) : 200;
        printf("  mp3 %-16s %5u Hz %u ch %s %5u ms, lag %+d, SNR vs ffmpeg %.1f dB over %zu frames\n", name, info.rate,
               info.channels, info.vbr ? "VBR" : "CBR", info.duration_ms, lag, snr, cmp);
        CHECK(snr > 40 && cmp > rframes / 2, "%s: SNR %.1f dB", name, snr);
        free(rb);

        // garbage before the stream, a corrupted frame in the middle, a cut tail: still decodes
        size_t n;
        uint8_t *d = read_file_abs(p, &n);
        size_t pre = 3000;
        uint8_t *g = malloc(n + pre);
        for (size_t i = 0; i < pre; i++) g[i] = (uint8_t)(rnd() & 0xFE);   // no 0xFF
        memcpy(g + pre, d, n);
        for (size_t i = 0; i < 64; i++) g[pre + n / 2 + i] = (uint8_t)rnd();
        size_t gn = pre + n - n / 7;
        au_io_t io;
        au_io_open_mem(&io, g, gn);
        au_mp3_t *m;
        au_mp3_info_t gi;
        int e = au_mp3_open(&io, &m, &gi);
        CHECK(e == AU_OK, "%s garbled: %s", name, au_err_str(e));
        if (e == AU_OK) {
            CHECKQ(gi.rate == rate && gi.audio_offset >= pre);
            int16_t pcm[AU_MP3_MAX_FRAME_SAMPLES * 2];
            size_t tot = 0;
            for (;;) {
                size_t fr; uint16_t c2; uint32_t r2;
                int r = au_mp3_decode(m, pcm, &fr, &c2, &r2);
                if (r) { CHECK(r == AU_EOF, "%s garbled decode: %s", name, au_err_str(r)); break; }
                tot += fr;
            }
            CHECK(tot > frames * 6 / 10, "%s garbled: %zu of %zu frames", name, tot, frames);
            au_mp3_close(m);
        }
        free(g);

        // through au_src: mono at the output rate (resampled when the codec lacks the rate)
        snprintf(name + strlen(name), 8, "%s", "");
        char vp[160];
        snprintf(vp, sizeof(vp), "/m%d.mp3", count);
        write_file(vp, d, n);
        au_src_info_t si;
        size_t sn;
        int16_t *mono = decode_src(vp, &si, &sn, &e);
        CHECK(e == AU_OK && si.kind == AU_KIND_MP3 && si.out_rate == au_pick_out_rate(rate), "%s src", name);
        if (mono) {
            double want = (double)frames * si.out_rate / rate;
            CHECK(fabs(sn - want) < 4, "%s src samples %zu want %.0f", name, sn, want);
        }
        free(mono);
        free(d);
        free(got);
    }
    fclose(mf);
    CHECK(count >= 7, "only %d mp3 fixtures", count);

    // not MP3 at all / tiny / random: clean error, no crash
    uint8_t junk[20000];
    for (size_t i = 0; i < sizeof(junk); i++) junk[i] = (uint8_t)rnd();
    for (size_t len = 0; len < sizeof(junk); len += 4999) {
        au_io_t io;
        au_io_open_mem(&io, junk, len);
        au_mp3_t *m = NULL;
        au_mp3_info_t mi;
        int e = au_mp3_open(&io, &m, &mi);
        if (e == AU_OK) {   // random data can contain a valid-looking frame pair
            int16_t pcm[AU_MP3_MAX_FRAME_SAMPLES * 2];
            size_t fr; uint16_t c2; uint32_t r2;
            while (au_mp3_decode(m, pcm, &fr, &c2, &r2) == AU_OK) {}
            au_mp3_close(m);
        }
    }
    // mutation fuzz on a real MP3
    char p[512];
    snprintf(p, sizeof(p), "%s/cbr32_22k_mono.mp3", fix);
    size_t n;
    uint8_t *d = read_file_abs(p, &n);
    if (d) {
        for (int it = 0; it < 150; it++) {
            uint8_t *c = malloc(n);
            memcpy(c, d, n);
            for (int k = 0; k < 40; k++) c[rnd() % n] = (uint8_t)rnd();
            au_io_t io;
            au_io_open_mem(&io, c, n - rnd() % (n / 2));
            au_mp3_t *m;
            au_mp3_info_t mi;
            if (au_mp3_open(&io, &m, &mi) == AU_OK) {
                int16_t pcm[AU_MP3_MAX_FRAME_SAMPLES * 2];
                size_t fr; uint16_t c2; uint32_t r2;
                int r;
                while ((r = au_mp3_decode(m, pcm, &fr, &c2, &r2)) == AU_OK) {
                    CHECKQ(fr <= AU_MP3_MAX_FRAME_SAMPLES && c2 >= 1 && c2 <= 2);
                }
                au_mp3_close(m);
            }
            free(c);
        }
        free(d);
    }
}

// ---------------------------------------------------------------------------------------
// Sources at odd rates, names, base64
// ---------------------------------------------------------------------------------------
// Output rate choice for unusual input rates, 96 kHz stereo WAV resampled to 48 kHz, non-audio input.
static void test_src_rates(void)
{
    CHECKQ(au_pick_out_rate(44100) == 44100 && au_pick_out_rate(11025) == 11025);
    CHECKQ(au_pick_out_rate(96000) == 48000 && au_pick_out_rate(37800) == 48000 && au_pick_out_rate(6000) == 16000);
    wavspec_t w = { 1, 16, 2, 96000, 0, 0, 0, 0, 0, 0, 0 };
    int16_t *exp;
    buf_t b = build_wav(&w, 96000, &exp);
    write_file("/r.wav", b.b, b.n);
    au_src_info_t info;
    size_t n;
    int err;
    int16_t *got = decode_src("/r.wav", &info, &n, &err);
    CHECKQ(err == AU_OK && info.out_rate == 48000 && info.in_rate == 96000);
    CHECK(abs((int)n - 48000) <= 2, "%zu", n);
    free(got); free(exp); free(b.b);
    // memory source with an empty / unknown buffer
    au_io_t io;
    au_io_open_mem(&io, "", 0);
    au_src_t *s;
    CHECKQ(au_src_open(&io, &s, &info) == AU_ERR_FORMAT);
    au_io_open_mem(&io, "Hello, I am a text file, not audio", 34);
    CHECKQ(au_src_open(&io, &s, &info) == AU_ERR_FORMAT);
}

// WAVs at low input rates resampled up to a codec rate: 1000 Hz (the lowest au_wav accepts) and
// 2000 Hz expand x16 / x8 to 16 kHz, more than one decoded chunk fits in the resample buffer,
// so au_src must resample a chunk in pieces (this overflowed the heap before; ASan catches it).
// 8000 Hz is a codec rate and plays unresampled; 6000 Hz goes to 16 kHz.
static void test_src_low_rates(void)
{
    const struct { uint32_t in, out; uint16_t ch; } R[] = { { 1000, 16000, 1 }, { 1000, 16000, 2 }, { 2000, 16000, 1 },
                                                            { 6000, 16000, 2 }, { 8000, 8000, 1 }, { 8000, 8000, 2 } };
    for (size_t i = 0; i < sizeof(R) / sizeof(R[0]); i++) {
        wavspec_t w = { 1, 16, R[i].ch, R[i].in, 0, 0, 0, 0, 0, 0, 0 };
        size_t frames = R[i].in * 3 + 17;   // 3 s, several full WAV chunks and a partial one
        int16_t *exp;
        buf_t b = build_wav(&w, frames, &exp);
        write_file("/low.wav", b.b, b.n);
        au_src_info_t info;
        size_t n;
        int err;
        int16_t *got = decode_src("/low.wav", &info, &n, &err);
        CHECK(err == AU_OK && got, "%u Hz: %s", R[i].in, au_err_str(err));
        if (got) {
            CHECK(info.in_rate == R[i].in && info.out_rate == R[i].out, "%u Hz: out rate %u", R[i].in, info.out_rate);
            double want = (double)frames * R[i].out / R[i].in;
            CHECK(fabs((double)n - want) <= (double)R[i].out / R[i].in + 2, "%u Hz: %zu samples, want ~%.0f", R[i].in, n, want);
            // the first output is the first input; at the same rate every sample matches
            CHECK(abs(got[0] - exp[0]) <= 1, "%u Hz: first sample %d vs %d", R[i].in, got[0], exp[0]);
            if (R[i].in == R[i].out) {
                size_t bad = 0;
                for (size_t k = 0; k < n && k < frames; k++) bad += abs(got[k] - exp[k]) > 1;
                CHECK(bad == 0, "%u Hz: %zu samples differ", R[i].in, bad);
            }
        }
        free(got); free(exp); free(b.b);
    }
}

// au_rec_name() clash check: does the card path exist.
static bool exists_cb(const char *vpath, void *arg)
{
    (void)arg;
    return au_fexists(vpath);
}

// Recording file names: local time with DST, same-second clashes, counter names when the clock is unset.
static void test_names(void)
{
    setenv("TZ", "EET-2EEST,M3.5.0/3,M10.5.0/4", 1);   // Europe/Bucharest
    tzset();
    au_mkdir("/recordings");
    char p[256];
    // winter: UTC+2. 2026-12-21 13:40:00 UTC = 15:40:00 local
    time_t winter = 1797860400;
    CHECKQ(au_rec_name(p, sizeof(p), "/recordings", winter, true, 0, exists_cb, NULL) == AU_OK);
    CHECK(!strcmp(p, "/recordings/rec-20261221-154000.wav"), "%s", p);
    // summer: UTC+3. 2026-07-01 12:00:00 UTC = 15:00:00 local
    time_t summer = 1782907200;
    au_rec_name(p, sizeof(p), "/recordings", summer, true, 0, exists_cb, NULL);
    CHECK(!strcmp(p, "/recordings/rec-20260701-150000.wav"), "%s", p);
    // DST change: 2026-03-29 00:59:59 UTC = 02:59:59 EET; 01:00:00 UTC = 04:00:00 EEST
    au_rec_name(p, sizeof(p), "/recordings", 1774745999, true, 0, exists_cb, NULL);
    CHECK(!strcmp(p, "/recordings/rec-20260329-025959.wav"), "%s", p);
    au_rec_name(p, sizeof(p), "/recordings", 1774746000, true, 0, exists_cb, NULL);
    CHECK(!strcmp(p, "/recordings/rec-20260329-040000.wav"), "%s", p);
    // a clash in the same second gets -2, -3
    write_file("/recordings/rec-20261221-154000.wav", "x", 1);
    au_rec_name(p, sizeof(p), "/recordings", winter, true, 0, exists_cb, NULL);
    CHECK(!strcmp(p, "/recordings/rec-20261221-154000-2.wav"), "%s", p);
    write_file("/recordings/rec-20261221-154000-2.wav", "x", 1);
    au_rec_name(p, sizeof(p), "/recordings", winter, true, 0, exists_cb, NULL);
    CHECK(!strcmp(p, "/recordings/rec-20261221-154000-3.wav"), "%s", p);
    // time not set: counter
    CHECKQ(au_rec_next_counter("/recordings") == 1);
    au_rec_name(p, sizeof(p), "/recordings", 5, false, au_rec_next_counter("/recordings"), exists_cb, NULL);
    CHECK(!strcmp(p, "/recordings/rec-00001.wav"), "%s", p);
    write_file("/recordings/rec-00001.wav", "x", 1);
    write_file("/recordings/rec-00041.wav", "x", 1);
    write_file("/recordings/rec-00007-2.wav", "x", 1);
    write_file("/recordings/other.wav", "x", 1);
    CHECKQ(au_rec_next_counter("/recordings") == 42);
    CHECKQ(au_rec_next_counter("/nonexistent") == 1);
    char tiny[10];
    CHECKQ(au_rec_name(tiny, sizeof(tiny), "/recordings", winter, true, 0, NULL, NULL) == AU_ERR_INVALID);
}

// Base64 decoder against a reference encoder (random data, with and without line breaks), plus
// invalid input.
static void test_b64(void)
{
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    for (int it = 0; it < 200; it++) {
        size_t n = rnd() % 3000;
        uint8_t *d = malloc(n + 1);
        for (size_t i = 0; i < n; i++) d[i] = (uint8_t)rnd();
        char *e = malloc(n * 2 + 8);
        size_t o = 0;
        for (size_t i = 0; i < n; i += 3) {
            uint32_t v = (uint32_t)d[i] << 16 | (i + 1 < n ? (uint32_t)d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
            e[o++] = tbl[v >> 18]; e[o++] = tbl[(v >> 12) & 63];
            e[o++] = i + 1 < n ? tbl[(v >> 6) & 63] : '=';
            e[o++] = i + 2 < n ? tbl[v & 63] : '=';
            if (it % 2 && o % 77 == 76) e[o++] = '\n';
        }
        uint8_t *out = (uint8_t *)e;   // in place
        long r = au_b64_decode(e, o, out);
        CHECK(r == (long)n && !memcmp(out, d, n), "b64 len %zu got %ld", n, r);
        CHECKQ(au_b64_max(o) >= n);
        free(d); free(e);
    }
    uint8_t o[16];
    CHECKQ(au_b64_decode("ab$d", 4, o) == -1);
    CHECKQ(au_b64_decode("abcde", 5, o) == -1);
    CHECKQ(au_b64_decode("QQ==QQ", 6, o) == -1);
    CHECKQ(au_b64_decode("SGk", 3, o) == 2 && o[0] == 'H' && o[1] == 'i');
}

int main(int argc, char **argv)
{
    const char *fix = argc > 1 ? argv[1] : "/tmp/au_fixtures";
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", ROOT, ROOT);
    if (system(cmd) != 0) return 2;
    au_posix_set_root(ROOT);

    struct { const char *name; void (*fn)(void); } T[] = {
        { "ring basic", test_ring_basic }, { "ring frames", test_ring_frames }, { "ring stress", test_ring_stress },
        { "wav formats", test_wav_formats }, { "wav writer round trip", test_wav_writer_roundtrip },
        { "wav corrupt + fuzz", test_wav_corrupt }, { "wav repair", test_wav_repair },
        { "resampler", test_resampler }, { "convert/volume/mixer/meter", test_convert_mix }, { "beeps", test_beeps },
        { "source rates", test_src_rates }, { "source low rates", test_src_low_rates }, { "names", test_names }, { "base64", test_b64 },
    };
    for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) {
        int before = g_fail;
        T[i].fn();
        printf("%s %s\n", g_fail == before ? "ok  " : "FAIL", T[i].name);
    }
    int before = g_fail;
    test_mp3(fix);
    printf("%s mp3\n", g_fail == before ? "ok  " : "FAIL");
    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
