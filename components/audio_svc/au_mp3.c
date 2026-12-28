// MP3 stream decoder on libhelix: ID3v2 skip, validated frame sync with resync after
// garbage, Xing/Info/VBRI header (frame count for VBR duration; the header frame is not
// played), CBR duration estimate. Portable core (see au_core.h); used through au_src by the
// audio_io worker. All buffers, including libhelix's own decoder state (~28 KB, its malloc is
// redirected to au_malloc() in CMakeLists.txt), are PSRAM on the device.
#include <string.h>
#include "au_core.h"
#include "mp3dec.h"

#define IN_BUF_SIZE      8192      // > 2 max frames (1441 bytes at 320 kbit/s 32 kHz)
// Give up (AU_ERR_FORMAT) after this many bytes without a valid frame, or this many corrupt
// frames in a row: a non-MP3 file must not keep the worker busy for its whole length.
#define MAX_GARBAGE      (256 * 1024)
#define MAX_BAD_FRAMES   64

struct au_mp3 {
    au_io_t *io;
    HMP3Decoder dec;
    uint8_t *buf;
    size_t len;              // bytes valid from rd
    uint8_t *rd;
    bool eof;
    bool skip_first;         // the Xing/Info/VBRI frame
    uint32_t errors;
    int bad_run;
    uint64_t garbage;
    uint32_t rate;           // stream rate (from the first frame), for frame validation
    int version;
};

typedef struct {
    int version;             // 0 = MPEG1, 1 = MPEG2, 2 = MPEG2.5
    int channels;
    uint32_t rate;
    uint32_t bitrate;        // bit/s
    uint32_t len;            // frame bytes
    uint32_t samples;        // per frame
} hdr_t;

// Bitrate (kbit/s) by index for MPEG-1 / MPEG-2 Layer III, and sample rates by version
// (ISO/IEC 11172-3 and 13818-3). Frame bytes = 144 (MPEG-1) or 72 (MPEG-2) * bitrate / rate + pad.
static const uint16_t BR_V1[16] = { 0, 32, 40, 48, 56, 64, 80, 96, 112, 128, 160, 192, 224, 256, 320, 0 };
static const uint16_t BR_V2[16] = { 0, 8, 16, 24, 32, 40, 48, 56, 64, 80, 96, 112, 128, 144, 160, 0 };
static const uint32_t SR[3][3] = { { 44100, 48000, 32000 }, { 22050, 24000, 16000 }, { 11025, 12000, 8000 } };

// MPEG-1/2 Layer III frame header (free-format bitrate not supported). Every header that
// passes gives libhelix a non-negative main-data size (it trusts the header blindly).
static bool parse_hdr(const uint8_t *p, hdr_t *h)
{
    if (p[0] != 0xFF || (p[1] & 0xE0) != 0xE0) {
        return false;
    }
    int vbits = (p[1] >> 3) & 3;          // 3 = MPEG1, 2 = MPEG2, 0 = MPEG2.5, 1 reserved
    int layer = (p[1] >> 1) & 3;          // 1 = Layer III
    int bri = p[2] >> 4;
    int sri = (p[2] >> 2) & 3;
    // MPEG 2.5 (vbits 0) is not enabled in libhelix (12-bit sync word build): rejected here
    // so it is never handed to MP3Decode.
    if (vbits <= 1 || layer != 1 || bri == 0 || bri == 15 || sri == 3) {
        return false;
    }
    h->version = vbits == 3 ? 0 : vbits == 2 ? 1 : 2;
    h->rate = SR[h->version][sri];
    h->bitrate = (h->version == 0 ? BR_V1[bri] : BR_V2[bri]) * 1000u;
    h->channels = ((p[3] >> 6) == 3) ? 1 : 2;
    int pad = (p[2] >> 1) & 1;
    h->samples = h->version == 0 ? 1152 : 576;
    h->len = (h->version == 0 ? 144u : 72u) * h->bitrate / h->rate + (uint32_t)pad;
    return true;
}

bool au_sniff_mp3(const uint8_t *p, size_t n)
{
    if (n >= 10 && !memcmp(p, "ID3", 3)) {
        return true;
    }
    hdr_t h;
    return n >= 4 && parse_hdr(p, &h);
}

// Finds a frame header in p[0..n) whose successor (if it fits in the buffer) is a header of
// the same stream. Returns the offset or -1. When the successor lies beyond the buffer the
// candidate is accepted only if allow_unverified (end of file or a near-full buffer).
static long find_frame(const uint8_t *p, size_t n, bool allow_unverified, uint32_t want_rate,
                       size_t *pending)
{
    for (size_t i = 0; i + 4 <= n; i++) {
        hdr_t h, h2;
        if (p[i] != 0xFF || !parse_hdr(p + i, &h)) {
            continue;
        }
        if (want_rate && h.rate != want_rate) {
            continue;
        }
        size_t next = i + h.len;
        if (next + 4 <= n) {
            if (parse_hdr(p + next, &h2) && h2.version == h.version && h2.rate == h.rate) {
                return (long)i;
            }
            continue;
        }
        if (allow_unverified || next == n) {
            return (long)i;
        }
        *pending = i;
        return -2;   // need more data to verify the candidate at i
    }
    return -1;
}

// Drops n bytes from the front of the input window.
static void consume(au_mp3_t *m, size_t n)
{
    m->rd += n;
    m->len -= n;
}

// Moves the unread bytes to the start of buf and tops it up to IN_BUF_SIZE from io; sets eof
// when the source has no more data.
static int refill(au_mp3_t *m)
{
    if (m->eof) {
        return AU_OK;
    }
    if (m->rd != m->buf) {
        memmove(m->buf, m->rd, m->len);
        m->rd = m->buf;
    }
    while (m->len < IN_BUF_SIZE) {
        long got = m->io->read(m->io, m->buf + m->len, IN_BUF_SIZE - m->len);
        if (got < 0) {
            return (int)got;
        }
        if (got == 0) {
            m->eof = true;
            break;
        }
        m->len += (size_t)got;
    }
    return AU_OK;
}

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

// Xing/Info (LAME) or VBRI header in the first frame. Returns true if this frame is one.
// Xing/Info sits right after the 4-byte header and the side info (17/32 bytes for MPEG-1
// mono/stereo, 9/17 for MPEG-2); flag bit 0 = frame count present. VBRI is at a fixed offset 36.
static bool parse_vbr_header(const uint8_t *f, const hdr_t *h, size_t avail, au_mp3_info_t *info)
{
    size_t side = h->version == 0 ? (h->channels == 1 ? 17 : 32) : (h->channels == 1 ? 9 : 17);
    size_t x = 4 + side;
    if (x + 12 <= avail && x + 12 <= h->len && (!memcmp(f + x, "Xing", 4) || !memcmp(f + x, "Info", 4))) {
        uint32_t flags = be32(f + x + 4);
        if (flags & 1) {
            info->frames = be32(f + x + 8);
        }
        info->vbr = !memcmp(f + x, "Xing", 4);
        return true;
    }
    if (36 + 18 <= avail && 36 + 18 <= h->len && !memcmp(f + 36, "VBRI", 4)) {
        info->frames = be32(f + 36 + 14);
        info->vbr = true;
        return true;
    }
    return false;
}

// Skips ID3v2 tags (there may be several) from the current position. The tag size is a 28-bit
// "syncsafe" integer (7 bits per byte); flag 0x10 means a 10-byte footer follows.
static int skip_id3v2(au_io_t *io, uint64_t *pos)
{
    for (int i = 0; i < 4; i++) {
        uint8_t t[10];
        if (io->seek(io, *pos) != AU_OK) {
            return AU_ERR_IO;
        }
        if (au_io_read_full(io, t, 10) != AU_OK || memcmp(t, "ID3", 3) ||
            (t[6] | t[7] | t[8] | t[9]) & 0x80) {
            break;
        }
        uint32_t sz = ((uint32_t)t[6] << 21) | ((uint32_t)t[7] << 14) | ((uint32_t)t[8] << 7) | t[9];
        *pos += 10u + sz + ((t[5] & 0x10) ? 10u : 0u);
    }
    return io->seek(io, *pos);
}

int au_mp3_open(au_io_t *io, au_mp3_t **out, au_mp3_info_t *info)
{
    *out = NULL;
    memset(info, 0, sizeof(*info));
    au_mp3_t *m = au_calloc(1, sizeof(*m));
    if (!m) {
        return AU_ERR_NO_MEM;
    }
    m->io = io;
    m->buf = au_malloc(IN_BUF_SIZE);
    if (!m->buf) {
        au_free(m);
        return AU_ERR_NO_MEM;
    }
    m->rd = m->buf;
    uint64_t pos = 0;
    int err = skip_id3v2(io, &pos);
    if (err) {
        goto fail;
    }
    // first validated frame
    long off;
    uint64_t skipped = 0;
    for (;;) {
        if ((err = refill(m)) != AU_OK) {
            goto fail;
        }
        size_t pend = 0;
        off = find_frame(m->rd, m->len, m->eof, 0, &pend);
        if (off >= 0) {
            break;
        }
        if (off == -2 && pend > 0) {
            consume(m, pend);
            skipped += pend;
            continue;
        }
        if (off == -2) {
            off = 0;       // a full buffer that still cannot hold two frames: accept
            break;
        }
        if (m->eof || skipped > MAX_GARBAGE) {
            err = AU_ERR_FORMAT;
            goto fail;
        }
        size_t drop = m->len > 3 ? m->len - 3 : 0;
        consume(m, drop);
        skipped += drop;
    }
    consume(m, (size_t)off);
    info->audio_offset = pos + skipped + (uint64_t)off;
    hdr_t h;
    parse_hdr(m->rd, &h);
    m->rate = h.rate;
    m->version = h.version;
    info->rate = h.rate;
    info->channels = (uint16_t)h.channels;
    info->bitrate = h.bitrate;
    m->skip_first = parse_vbr_header(m->rd, &h, m->len, info);

    if (info->frames) {
        info->duration_ms = (uint32_t)((uint64_t)info->frames * h.samples * 1000u / h.rate);
    } else {
        uint64_t end = io->size;
        uint64_t save = io->pos;
        uint8_t tag[3];
        if (end >= info->audio_offset + 128 && io->seek(io, end - 128) == AU_OK &&
            au_io_read_full(io, tag, 3) == AU_OK && !memcmp(tag, "TAG", 3)) {
            end -= 128;
        }
        io->seek(io, save);
        uint64_t bytes = end > info->audio_offset ? end - info->audio_offset : 0;
        if (m->skip_first) {
            bytes = bytes > h.len ? bytes - h.len : 0;
        }
        info->duration_ms = (uint32_t)(bytes * 8000u / h.bitrate);
    }
    m->dec = MP3InitDecoder();
    if (!m->dec) {
        err = AU_ERR_NO_MEM;
        goto fail;
    }
    *out = m;
    return AU_OK;
fail:
    au_free(m->buf);
    au_free(m);
    return err;
}

// Each loop pass: keep at least two max-size frames buffered, find the next verified frame of
// the same rate, then pass the buffer from that frame on to MP3Decode(). Underflow results
// are normal at the start and after a resync (empty bit reservoir); other errors skip the frame.
int au_mp3_decode(au_mp3_t *m, int16_t *pcm, size_t *frames, uint16_t *channels, uint32_t *rate)
{
    *frames = 0;
    for (;;) {
        if (m->len < 2 * 1441 && !m->eof) {
            int err = refill(m);
            if (err) {
                return err;
            }
        }
        if (m->len < 4) {
            return AU_EOF;
        }
        size_t pend = 0;
        long off = find_frame(m->rd, m->len, m->eof, m->rate, &pend);
        if (off == -2) {
            if (pend > 0) {
                consume(m, pend);
                m->garbage += pend;
                m->errors++;
            }
            if (m->len < IN_BUF_SIZE) {
                int err = refill(m);
                if (err) {
                    return err;
                }
                continue;
            }
            off = 0;       // full buffer: decode the candidate unverified
        }
        if (off < 0) {
            if (m->eof) {
                return AU_EOF;     // trailing tag or junk
            }
            size_t drop = m->len > 3 ? m->len - 3 : 0;
            consume(m, drop);
            m->garbage += drop;
            if (m->garbage > MAX_GARBAGE) {
                return AU_ERR_FORMAT;
            }
            continue;
        }
        if (off > 0) {
            consume(m, (size_t)off);
            m->garbage += (uint64_t)off;
            m->errors++;
            if (m->garbage > MAX_GARBAGE) {
                return AU_ERR_FORMAT;
            }
        }
        hdr_t h;
        parse_hdr(m->rd, &h);
        if (h.len > m->len) {
            if (m->eof) {
                return AU_EOF;     // truncated last frame
            }
            refill(m);
            continue;
        }
        if (m->skip_first) {
            m->skip_first = false;
            consume(m, h.len);
            continue;
        }
        uint8_t *p = m->rd;
        int left = (int)m->len;
        int r = MP3Decode(m->dec, &p, &left, pcm, 0);
        size_t used = m->len - (size_t)left;
        if (r == ERR_MP3_NONE) {
            consume(m, used);
            MP3FrameInfo fi;
            MP3GetLastFrameInfo(m->dec, &fi);
            if (fi.nChans < 1 || fi.outputSamps <= 0) {
                continue;
            }
            *frames = (size_t)(fi.outputSamps / fi.nChans);
            *channels = (uint16_t)fi.nChans;
            *rate = (uint32_t)fi.samprate;
            m->bad_run = 0;
            m->garbage = 0;
            return AU_OK;
        }
        if (r == ERR_MP3_MAINDATA_UNDERFLOW) {
            consume(m, used ? used : h.len);   // bit reservoir not filled yet (start/resync)
            continue;
        }
        if (r == ERR_MP3_INDATA_UNDERFLOW) {
            consume(m, h.len);
            continue;
        }
        // corrupt frame: skip it and resync
        m->errors++;
        consume(m, used ? used : 1);
        if (++m->bad_run > MAX_BAD_FRAMES) {
            return AU_ERR_FORMAT;
        }
    }
}

uint32_t au_mp3_errors(const au_mp3_t *m)
{
    return m->errors;
}

void au_mp3_close(au_mp3_t *m)
{
    if (!m) {
        return;
    }
    if (m->dec) {
        MP3FreeDecoder(m->dec);
    }
    au_free(m->buf);
    au_free(m);
}
