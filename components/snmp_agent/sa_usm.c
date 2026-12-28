/* USM primitives (RFC 3414, RFC 3826), ported from esp32SnmpEmulator usm.c onto the crypto
 * port: password to localized key (A.2), HMAC-MD5-96 / HMAC-SHA-96, DES-CBC and AES-128-CFB
 * encryption of outgoing scoped PDUs. Incoming requests are handled by lwIP's own USM. */
#include <string.h>
#include "sa_internal.h"

/* Small LRU cache of localized keys, so repeated traps or informs with the same inline password
 * and engine ID skip the 1 MB password hash. Keyed by a SHA-1 tag, not by the password itself;
 * guarded by sa_lock (the hashing itself runs without it). */
#define KEY_CACHE_N 4

typedef struct {
    bool used;
    uint8_t tag[20];   /* SHA1(auth | password | engine ID) */
    uint8_t key[20];
    uint32_t stamp;
} key_cache_t;

static key_cache_t s_cache[KEY_CACHE_N];
static uint32_t s_stamp;
static uint64_t s_salt;    /* privacy salt counter, random start (sa_lock) */

static int hash_alg(int auth)
{
    return auth == SNMP_AGENT_AUTH_MD5 ? SA_HASH_MD5 : SA_HASH_SHA1;
}

/* RFC 3414 A.2.1 / A.2.2: hash 1 MB of the repeated password, then localize. false (key
 * zeroed) when a hash step failed (out of memory). */
static bool localize(int auth, const char *pass, size_t plen, const uint8_t *eid, size_t elen, uint8_t key[20])
{
    int alg = hash_alg(auth);
    size_t dlen = alg == SA_HASH_MD5 ? 16 : 20;
    uint8_t buf[256], ku[20];
    void *h = sa_hash_begin(alg);
    if (!h) {
        memset(key, 0, 20);
        return false;
    }
    size_t idx = 0;
    for (size_t count = 0; count < 1048576; count += sizeof(buf)) {
        for (size_t i = 0; i < sizeof(buf); i++) {
            buf[i] = (uint8_t)pass[idx++ % plen];
        }
        sa_hash_update(h, buf, sizeof(buf));
    }
    if (!sa_hash_end(h, ku)) {
        memset(key, 0, 20);
        return false;
    }
    h = sa_hash_begin(alg);
    sa_hash_update(h, ku, dlen);
    sa_hash_update(h, eid, elen);
    sa_hash_update(h, ku, dlen);
    bool ok = sa_hash_end(h, key);   /* false also when h is NULL */
    memset(ku, 0, sizeof(ku));
    return ok;
}

/* Cached front end of localize(). Runs in the caller's task (API caller or trap worker). */
bool sa_usm_localize(int auth, const char *pass, size_t plen, const uint8_t *eid, size_t elen, uint8_t key[20])
{
    memset(key, 0, 20);
    if (auth == SNMP_AGENT_AUTH_NONE || !pass || !plen) {
        return true;   /* no key */
    }
    uint8_t tag[20];
    uint8_t a = (uint8_t)auth;
    void *h = sa_hash_begin(SA_HASH_SHA1);
    sa_hash_update(h, &a, 1);
    sa_hash_update(h, pass, plen);
    sa_hash_update(h, "\0", 1);
    sa_hash_update(h, eid, elen);
    if (!sa_hash_end(h, tag)) {
        return false;   /* a zeroed tag must never be looked up or cached */
    }

    sa_lock();
    for (int i = 0; i < KEY_CACHE_N; i++) {
        if (s_cache[i].used && !memcmp(s_cache[i].tag, tag, 20)) {
            memcpy(key, s_cache[i].key, 20);
            s_cache[i].stamp = ++s_stamp;
            sa_unlock();
            return true;
        }
    }
    sa_unlock();

    if (!localize(auth, pass, plen, eid, elen, key)) {
        return false;   /* never cached: the next call derives it again */
    }

    sa_lock();
    int victim = 0;
    for (int i = 0; i < KEY_CACHE_N; i++) {
        if (!s_cache[i].used) {
            victim = i;
            break;
        }
        if (s_cache[i].stamp < s_cache[victim].stamp) {
            victim = i;
        }
    }
    s_cache[victim].used = true;
    memcpy(s_cache[victim].tag, tag, 20);
    memcpy(s_cache[victim].key, key, 20);
    s_cache[victim].stamp = ++s_stamp;
    sa_unlock();
    return true;
}

/* RFC 3414 6.3.1 / 7.3.1: HMAC over the whole message, the first 12 bytes are the
 * msgAuthenticationParameters. MD5 keys are 16 bytes, SHA-1 keys 20. */
bool sa_usm_hmac96(int auth, const uint8_t key[20], const uint8_t *msg, size_t len, uint8_t out[12])
{
    uint8_t full[20];
    int alg = hash_alg(auth);
    bool ok = sa_hmac(alg, key, alg == SA_HASH_MD5 ? 16 : 20, msg, len, full);
    memcpy(out, full, 12);
    return ok;
}

static void put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)v;
}

/* Encrypts an outgoing scoped PDU; salt receives msgPrivacyParameters. DES pads the plaintext
 * with zeros to a multiple of 8 (out needs room for it). */
bool sa_usm_encrypt(int priv, const uint8_t key[20], uint32_t boots, uint32_t etime,
                    const uint8_t *in, size_t len, uint8_t *out, size_t *out_len, uint8_t salt[8])
{
    sa_lock();
    if (!s_salt) {
        s_salt = ((uint64_t)sa_random32() << 32) | sa_random32();
    }
    uint64_t sv = s_salt++;
    sa_unlock();

    if (priv == SNMP_AGENT_PRIV_DES) {
        /* RFC 3414 8.1.1.1: salt = boots | local counter; IV = pre-IV xor salt */
        put_u32(salt, boots);
        put_u32(salt + 4, (uint32_t)sv);
        uint8_t iv[8];
        for (int i = 0; i < 8; i++) {
            iv[i] = key[8 + i] ^ salt[i];
        }
        size_t plen = (len + 7) & ~(size_t)7;
        memcpy(out, in, len);
        memset(out + len, 0, plen - len);
        *out_len = plen;
        return sa_des_cbc_encrypt(key, iv, out, out, plen);
    }
    if (priv == SNMP_AGENT_PRIV_AES) {
        /* RFC 3826 3.1.2.1: IV = boots | time | 64-bit salt */
        put_u32(salt, (uint32_t)(sv >> 32));
        put_u32(salt + 4, (uint32_t)sv);
        uint8_t iv[16];
        put_u32(iv, boots);
        put_u32(iv + 4, etime);
        memcpy(iv + 8, salt, 8);
        *out_len = len;
        return sa_aes128_cfb_encrypt(key, iv, in, out, len);
    }
    return false;
}
