/* Minimal BER encoder/decoder (ported from esp32SnmpEmulator ber.h). */
#pragma once
#include "sa_types.h"

typedef struct {
    uint8_t *buf;
    size_t cap;
    size_t pos;
    bool overflow;
} sa_ber_w_t;

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} sa_ber_r_t;

void   sa_ber_w_init(sa_ber_w_t *w, uint8_t *buf, size_t cap);
/* Constructed types: writes tag + fixed 3-byte length (0x82 hh ll); returns a mark for sa_ber_seq_end. */
size_t sa_ber_seq_begin(sa_ber_w_t *w, uint8_t tag);
void   sa_ber_seq_end(sa_ber_w_t *w, size_t mark);
void   sa_ber_put_tl(sa_ber_w_t *w, uint8_t tag, size_t len);
void   sa_ber_put_raw(sa_ber_w_t *w, const void *data, size_t len);
void   sa_ber_put_int(sa_ber_w_t *w, uint8_t tag, int64_t v);
void   sa_ber_put_uint(sa_ber_w_t *w, uint8_t tag, uint64_t v);
void   sa_ber_put_str(sa_ber_w_t *w, uint8_t tag, const void *data, size_t len);
void   sa_ber_put_null(sa_ber_w_t *w, uint8_t tag);
void   sa_ber_put_oid(sa_ber_w_t *w, const sa_oid_t *oid);
bool   sa_ber_put_val(sa_ber_w_t *w, const sa_bval_t *v);

void   sa_ber_r_init(sa_ber_r_t *r, const uint8_t *p, size_t len);
bool   sa_ber_read_tl(sa_ber_r_t *r, uint8_t *tag, size_t *len);
/* Enter a constructed element: on success *inner spans its content and r is advanced past it. */
bool   sa_ber_enter(sa_ber_r_t *r, uint8_t expect_tag, sa_ber_r_t *inner);
bool   sa_ber_get_int(sa_ber_r_t *r, int64_t *v);
bool   sa_ber_get_str(sa_ber_r_t *r, uint8_t expect_tag, const uint8_t **s, size_t *len);
bool   sa_ber_get_oid(sa_ber_r_t *r, sa_oid_t *oid);
bool   sa_ber_get_val(sa_ber_r_t *r, sa_bval_t *v);
bool   sa_ber_decode_oid(const uint8_t *p, size_t len, sa_oid_t *oid);
