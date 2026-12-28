// WAV reader, crash-safe writer and interrupted-recording repair (portable core, see au_core.h).
//
// Format: RIFF/WAVE (Microsoft/IBM RIFF spec): "RIFF" <size> "WAVE", then chunks of
// <4-byte id> <32-bit little-endian length> <data>, odd lengths padded with one byte. The writer
// always produces the canonical 44-byte header (fmt chunk of 16 bytes, then data last), which is
// what au_wav_repair() relies on. Runs in the audio_io worker on the device (file I/O only).
#include <string.h>
#include "au_core.h"

// Little-endian field helpers (RIFF is little-endian; RIFX big-endian files are refused).
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

bool au_sniff_wav(const uint8_t *p, size_t n)
{
    return n >= 12 && (!memcmp(p, "RIFF", 4) || !memcmp(p, "RIFX", 4)) && !memcmp(p + 8, "WAVE", 4);
}

// Parses a fmt chunk body of len bytes (c holds at most its first 40). Accepts PCM 8/16/24/32
// and IEEE float 32, also behind WAVE_FORMAT_EXTENSIBLE (0xFFFE); anything compressed is
// AU_ERR_FORMAT.
static int parse_fmt(const uint8_t *c, uint32_t len, au_wav_info_t *o)
{
    if (len < 16) {
        return AU_ERR_FORMAT;
    }
    uint16_t tag = rd16(c);
    o->channels = rd16(c + 2);
    o->rate = rd32(c + 4);
    o->block_align = rd16(c + 12);
    o->bits = rd16(c + 14);
    if (tag == 0xFFFE) {          // WAVE_FORMAT_EXTENSIBLE: sub-format GUID at 24
        if (len < 40) {
            return AU_ERR_FORMAT;
        }
        uint16_t valid = rd16(c + 18);
        tag = rd16(c + 24);
        if (valid && valid != o->bits && o->bits != 24 && o->bits != 32) {
            return AU_ERR_FORMAT;   // e.g. 20 valid bits in 24 would still play; others not
        }
    }
    if (tag != AU_WAV_PCM && tag != AU_WAV_FLOAT) {
        return AU_ERR_FORMAT;      // ADPCM, mu-law, ...
    }
    o->format = tag;
    if (o->channels < 1 || o->channels > 8 || o->rate < 1000 || o->rate > 192000) {
        return AU_ERR_FORMAT;
    }
    if (tag == AU_WAV_PCM && o->bits != 8 && o->bits != 16 && o->bits != 24 && o->bits != 32) {
        return AU_ERR_FORMAT;
    }
    if (tag == AU_WAV_FLOAT && o->bits != 32) {
        return AU_ERR_FORMAT;
    }
    uint16_t want = (uint16_t)(o->channels * (o->bits / 8));
    if (o->block_align != want) {
        o->block_align = want;     // some writers get it wrong; the format decides
    }
    return AU_OK;
}

int au_wav_parse(au_io_t *io, au_wav_info_t *out)
{
    uint8_t h[12];
    memset(out, 0, sizeof(*out));
    if (io->seek(io, 0) != AU_OK || au_io_read_full(io, h, 12) != AU_OK) {
        return AU_ERR_FORMAT;
    }
    if (memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4)) {
        return AU_ERR_FORMAT;      // RIFX (big-endian) is not supported
    }
    bool have_fmt = false, have_data = false;
    uint64_t pos = 12;
    uint64_t data_chunk = 0;
    uint32_t data_len = 0;
    while (pos + 8 <= io->size) {
        uint8_t ch[8];
        if (io->seek(io, pos) != AU_OK || au_io_read_full(io, ch, 8) != AU_OK) {
            break;
        }
        uint32_t len = rd32(ch + 4);
        if (!memcmp(ch, "fmt ", 4)) {
            uint8_t fmt[40];
            uint32_t take = len < sizeof(fmt) ? len : sizeof(fmt);
            if (au_io_read_full(io, fmt, take) != AU_OK) {
                return AU_ERR_FORMAT;
            }
            int err = parse_fmt(fmt, len, out);
            if (err) {
                return err;
            }
            have_fmt = true;
        } else if (!memcmp(ch, "data", 4)) {
            have_data = true;
            data_chunk = pos;
            data_len = len;
            if (have_fmt) {
                break;              // the usual order; nothing after data matters
            }
            // data before fmt: only possible to continue if the size is real
            if (len == AU_WAV_PLACEHOLDER || len == 0 || pos + 8 + len > io->size) {
                return AU_ERR_FORMAT;
            }
        }
        uint64_t next = pos + 8 + (uint64_t)len + (len & 1);   // odd chunks are padded
        if (next <= pos) {
            break;
        }
        pos = next;
    }
    if (!have_fmt || !have_data) {
        return AU_ERR_FORMAT;
    }
    out->data_offset = data_chunk + 8;
    out->header_data_size = data_len;
    uint64_t avail = io->size > out->data_offset ? io->size - out->data_offset : 0;
    uint64_t size = data_len;
    if (data_len == AU_WAV_PLACEHOLDER || data_len == 0 || size > avail) {
        // interrupted or streamed recording: trust the file size
        out->size_repaired = (size != avail);
        size = avail;
    }
    out->data_size = size - size % out->block_align;
    if (io->seek(io, out->data_offset) != AU_OK) {
        return AU_ERR_IO;
    }
    return AU_OK;
}

void au_wav_header(uint8_t h[AU_WAV_HEADER_SIZE], uint32_t rate, uint16_t channels,
                   uint16_t bits, uint32_t data_bytes)
{
    uint16_t align = (uint16_t)(channels * bits / 8);
    memcpy(h, "RIFF", 4);
    wr32(h + 4, data_bytes == AU_WAV_PLACEHOLDER ? AU_WAV_PLACEHOLDER : 36 + data_bytes + (data_bytes & 1));
    memcpy(h + 8, "WAVEfmt ", 8);
    wr32(h + 16, 16);
    wr16(h + 20, AU_WAV_PCM);
    wr16(h + 22, channels);
    wr32(h + 24, rate);
    wr32(h + 28, rate * align);
    wr16(h + 32, align);
    wr16(h + 34, bits);
    memcpy(h + 36, "data", 4);
    wr32(h + 40, data_bytes);
}

int au_wavw_open(au_wavw_t *w, const char *vpath, uint32_t rate, uint16_t channels, uint16_t bits)
{
    memset(w, 0, sizeof(*w));
    if (!vpath || rate < 1000 || channels < 1 || channels > 2 || (bits != 8 && bits != 16)) {
        return AU_ERR_INVALID;
    }
    int err = au_fopen(vpath, AU_OPEN_WRITE, &w->f);
    if (err) {
        return err;
    }
    w->rate = rate;
    w->channels = channels;
    w->bits = bits;
    uint32_t align = channels * bits / 8u;
    w->max_bytes = AU_WAV_MAX_DATA - AU_WAV_MAX_DATA % align;
    uint8_t h[AU_WAV_HEADER_SIZE];
    au_wav_header(h, rate, channels, bits, AU_WAV_PLACEHOLDER);
    if (au_fwrite(w->f, h, sizeof(h)) != (long)sizeof(h) || au_fsync(w->f) != AU_OK) {
        au_fclose(w->f);
        w->f = NULL;
        return AU_ERR_IO;
    }
    return AU_OK;
}

int au_wavw_write(au_wavw_t *w, const void *pcm, size_t bytes)
{
    if (!w->f) {
        return AU_ERR_STATE;
    }
    uint32_t align = w->channels * w->bits / 8u;
    bytes -= bytes % align;
    if (w->data_bytes + bytes > w->max_bytes) {
        return AU_ERR_FULL;
    }
    const uint8_t *p = pcm;
    while (bytes) {
        long n = au_fwrite(w->f, p, bytes);
        if (n <= 0) {
            return n < 0 ? (int)n : AU_ERR_IO;
        }
        p += n;
        bytes -= (size_t)n;
        w->data_bytes += (uint64_t)n;
    }
    return AU_OK;
}

// Rewrites the RIFF size (offset 4) and the data chunk size (just before data_offset), then
// seeks back to end so the writer can continue. Used by checkpoint, close and repair.
static int patch_sizes(au_file_t *f, uint64_t data_offset, uint32_t data_bytes, uint64_t end)
{
    uint8_t b[4];
    // RIFF size = everything after the first 8 bytes (data assumed last, incl. pad byte)
    uint64_t riff = data_offset - 8 + data_bytes + (data_bytes & 1);
    wr32(b, (uint32_t)riff);
    if (au_fseek(f, 4) || au_fwrite(f, b, 4) != 4) {
        return AU_ERR_IO;
    }
    wr32(b, data_bytes);
    if (au_fseek(f, data_offset - 4) || au_fwrite(f, b, 4) != 4) {
        return AU_ERR_IO;
    }
    return au_fseek(f, end);
}

// Called every CHECKPOINT_MS (2 s) by the recorder: patches the real sizes and syncs, which
// also updates the FAT directory size, so a file cut by a power loss stays repairable.
int au_wavw_checkpoint(au_wavw_t *w)
{
    if (!w->f) {
        return AU_ERR_STATE;
    }
    int err = patch_sizes(w->f, AU_WAV_HEADER_SIZE, (uint32_t)w->data_bytes,
                          AU_WAV_HEADER_SIZE + w->data_bytes);
    if (err == AU_OK) {
        err = au_fsync(w->f);
    }
    return err;
}

int au_wavw_close(au_wavw_t *w)
{
    if (!w->f) {
        return AU_ERR_STATE;
    }
    int err = AU_OK;
    if (w->data_bytes & 1) {      // pad byte for an odd data chunk (8-bit mono)
        uint8_t z = 0;
        if (au_fwrite(w->f, &z, 1) != 1) {
            err = AU_ERR_IO;
        }
    }
    int e2 = patch_sizes(w->f, AU_WAV_HEADER_SIZE, (uint32_t)w->data_bytes,
                         AU_WAV_HEADER_SIZE + w->data_bytes + (w->data_bytes & 1));
    if (!err) {
        err = e2;
    }
    e2 = au_fclose(w->f);
    if (!err) {
        err = e2;
    }
    w->f = NULL;
    return err;
}

double au_wavw_seconds(const au_wavw_t *w)
{
    uint32_t bps = w->rate * w->channels * (w->bits / 8u);
    return bps ? (double)w->data_bytes / bps : 0.0;
}

int au_wav_repair(const char *vpath, bool *changed, uint64_t *data_bytes)
{
    if (changed) {
        *changed = false;
    }
    au_io_t io;
    int err = au_io_open_file(&io, vpath);
    if (err) {
        return err;
    }
    au_wav_info_t wi;
    err = au_wav_parse(&io, &wi);
    uint64_t fsize = io.size;
    au_io_close(&io);
    if (err) {
        return err;
    }
    // The data chunk is the last chunk of a recording: everything after its header is data
    // (whole frames). Consistent when the header says exactly that (plus a pad byte).
    uint64_t avail = fsize - wi.data_offset;
    uint64_t real = avail - avail % wi.block_align;
    uint32_t hdr = wi.header_data_size;
    if (hdr != AU_WAV_PLACEHOLDER && (uint64_t)hdr + (hdr & 1) == avail) {
        real = hdr;
    }
    if (data_bytes) {
        *data_bytes = real;
    }
    if (real > AU_WAV_MAX_DATA) {
        return AU_ERR_FORMAT;
    }
    wi.data_size = real;
    if (hdr == (uint32_t)real) {
        return AU_OK;
    }
    au_file_t *f;
    err = au_fopen(vpath, AU_OPEN_RW, &f);
    if (err) {
        return err;
    }
    uint64_t end = au_fsize(f);
    err = patch_sizes(f, wi.data_offset, (uint32_t)wi.data_size, end);
    if (!err) {
        err = au_fsync(f);
    }
    int e2 = au_fclose(f);
    if (!err) {
        err = e2;
    }
    if (!err && changed) {
        *changed = true;
    }
    return err;
}
