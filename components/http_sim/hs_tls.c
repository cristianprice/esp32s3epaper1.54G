// HTTPS identity with mbedTLS: profile tls/ pair check, device ECDSA P-256 self-signed
// certificate (generated once, kept in the key/value store), fingerprint and validity.
// Portable: builds against ESP-IDF's mbedTLS and a host build of the same mbedTLS sources.
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hs_core.h"
#include "mbedtls/build_info.h"
#include "mbedtls/asn1.h"
#include "mbedtls/ecp.h"
#include "mbedtls/oid.h"
#include "mbedtls/pk.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"
#include "mbedtls/x509_crt.h"
#if defined(MBEDTLS_PSA_CRYPTO_C)
#include "psa/crypto.h"
#endif

#define PEM_FILE_MAX   16384
#define CERT_BUF       2048
#define KEY_BUF        512
#define VALID_YEARS    10
#define TIME_MIN       1735689600   // 2025-01-01: earlier means the clock is not set

bool hs_time_valid(time_t now)
{
    return now >= TIME_MIN;
}

static int rng(void *ctx, unsigned char *out, size_t n)
{
    (void)ctx;
    hs_random(out, n);
    return 0;
}

static void crypto_init(void)
{
#if defined(MBEDTLS_PSA_CRYPTO_C)
    psa_crypto_init();
#endif
}

static int fail(char *err, size_t n, int code, const char *fmt, ...) __attribute__((format(printf, 4, 5)));
static int fail(char *err, size_t n, int code, const char *fmt, ...)
{
    if (err && n) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(err, n, fmt, ap);
        va_end(ap);
    }
    return code;
}

void hs_pem_pair_free(hs_pem_pair_t *p)
{
    if (p->key) mbedtls_platform_zeroize(p->key, p->key_len);
    hs_free(p->key);
    hs_free(p->cert);
    memset(p, 0, sizeof(*p));
}

// Days since 1970-01-01 for a civil date (proleptic Gregorian).
static int64_t days_from_civil(int y, int m, int d)
{
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400;
    int64_t yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}

static int64_t x509_epoch(const mbedtls_x509_time *t)
{
    return days_from_civil(t->year, t->mon, t->day) * 86400 + t->hour * 3600 + t->min * 60 + t->sec;
}

static void fmt_time(const mbedtls_x509_time *t, char *out, size_t n)
{
    snprintf(out, n, "%04d-%02d-%02dT%02d:%02d:%02dZ", t->year, t->mon, t->day, t->hour, t->min, t->sec);
}

static void fill_info(const mbedtls_x509_crt *crt, hs_tls_info_t *info)
{
    unsigned char hash[32];
    mbedtls_sha256(crt->raw.p, crt->raw.len, hash, 0);
    for (int i = 0; i < 32; i++) snprintf(info->fingerprint + i * 3, 4, "%02X%s", hash[i], i < 31 ? ":" : "");
    fmt_time(&crt->valid_from, info->not_before, sizeof(info->not_before));
    fmt_time(&crt->valid_to, info->not_after, sizeof(info->not_after));
    if (mbedtls_x509_dn_gets(info->subject, sizeof(info->subject), &crt->subject) < 0) info->subject[0] = 0;
    size_t len = 0;
    info->sans[0] = 0;
    for (const mbedtls_x509_sequence *s = &crt->subject_alt_names; s && s->buf.p; s = s->next) {
        mbedtls_x509_subject_alternative_name san;
        if (mbedtls_x509_parse_subject_alt_name(&s->buf, &san) != 0) continue;
        int w = 0;
        const mbedtls_x509_buf *u = &san.san.unstructured_name;
        if (san.type == MBEDTLS_X509_SAN_DNS_NAME) {
            w = snprintf(info->sans + len, sizeof(info->sans) - len, "%sDNS:%.*s", len ? ", " : "", (int)u->len, u->p);
        } else if (san.type == MBEDTLS_X509_SAN_IP_ADDRESS && u->len == 4) {
            w = snprintf(info->sans + len, sizeof(info->sans) - len, "%sIP:%u.%u.%u.%u", len ? ", " : "",
                         u->p[0], u->p[1], u->p[2], u->p[3]);
        }
        mbedtls_x509_free_subject_alt_name(&san);
        if (w < 0 || (size_t)w >= sizeof(info->sans) - len) break;
        len += (size_t)w;
    }
}

int hs_tls_check_pair(const hs_pem_pair_t *p, hs_tls_info_t *info, char *err, size_t n)
{
    crypto_init();
    mbedtls_x509_crt crt;
    mbedtls_pk_context key;
    mbedtls_x509_crt_init(&crt);
    mbedtls_pk_init(&key);
    int e = HS_OK;
    if (!p->cert || !p->key) {
        e = fail(err, n, HS_ERR_INVALID, "missing certificate or key");
    } else if (mbedtls_x509_crt_parse(&crt, (const unsigned char *)p->cert, p->cert_len) != 0) {
        e = fail(err, n, HS_ERR_INVALID, "certificate is not a valid PEM X.509 certificate");
    } else if (mbedtls_pk_parse_key(&key, (const unsigned char *)p->key, p->key_len, NULL, 0, rng, NULL) != 0) {
        e = fail(err, n, HS_ERR_INVALID, "private key is not a valid unencrypted PEM key");
    } else if (mbedtls_pk_check_pair(&crt.pk, &key, rng, NULL) != 0) {
        e = fail(err, n, HS_ERR_INVALID, "private key does not match the certificate");
    } else {
        time_t now = hs_wall_time();
        if (hs_time_valid(now) && x509_epoch(&crt.valid_to) < (int64_t)now) {
            char t[24];
            fmt_time(&crt.valid_to, t, sizeof(t));
            e = fail(err, n, HS_ERR_INVALID, "certificate expired on %s", t);
        }
        if (info) fill_info(&crt, info);
    }
    mbedtls_pk_free(&key);
    mbedtls_x509_crt_free(&crt);
    return e;
}

int hs_tls_generate(const char *const *dns, const uint8_t *ip, time_t now, hs_pem_pair_t *out, char *err, size_t n)
{
    memset(out, 0, sizeof(*out));
    if (!hs_time_valid(now)) {
        return fail(err, n, HS_ERR_STATE, "system time is not set: cannot generate the device certificate");
    }
    if (!dns || !dns[0]) return fail(err, n, HS_ERR_INVALID, "no host name for the certificate");
    crypto_init();
    // Subject alternative names: every DNS name, then the IPv4 address.
    mbedtls_x509_san_list sans[5];
    int ns = 0;
    memset(sans, 0, sizeof(sans));
    for (int i = 0; dns[i] && ns < 4; i++, ns++) {
        sans[ns].node.type = MBEDTLS_X509_SAN_DNS_NAME;
        sans[ns].node.san.unstructured_name.p = (unsigned char *)dns[i];
        sans[ns].node.san.unstructured_name.len = strlen(dns[i]);
    }
    uint8_t ipb[4];
    if (ip) {
        memcpy(ipb, ip, 4);
        sans[ns].node.type = MBEDTLS_X509_SAN_IP_ADDRESS;
        sans[ns].node.san.unstructured_name.p = ipb;
        sans[ns].node.san.unstructured_name.len = 4;
        ns++;
    }
    // mbedTLS writes the list back to front: link it reversed so the certificate keeps this order.
    for (int i = ns - 1; i > 0; i--) sans[i].next = &sans[i - 1];
    const mbedtls_x509_san_list *san_head = &sans[ns - 1];

    char subject[96], before[16], after[16];
    snprintf(subject, sizeof(subject), "CN=%.60s,O=SimStation", dns[0]);
    time_t start = now - 3600;
    struct tm a, b;
    gmtime_r(&start, &a);
    b = a;
    b.tm_year += VALID_YEARS;
    if (b.tm_mon == 1 && b.tm_mday == 29) b.tm_mday = 28;   // 29 Feb + 10 years may not exist
    strftime(before, sizeof(before), "%Y%m%d%H%M%S", &a);
    strftime(after, sizeof(after), "%Y%m%d%H%M%S", &b);

    unsigned char serial[16];
    hs_random(serial, sizeof(serial));
    serial[0] = (serial[0] & 0x7f) | 0x01;   // positive, 16 bytes

    static const char server_auth_oid[] = MBEDTLS_OID_SERVER_AUTH;
    mbedtls_asn1_sequence eku = {
        .buf = {.tag = MBEDTLS_ASN1_OID, .len = sizeof(server_auth_oid) - 1, .p = (unsigned char *)server_auth_oid},
        .next = NULL,
    };

    mbedtls_pk_context key;
    mbedtls_x509write_cert crt;
    mbedtls_pk_init(&key);
    mbedtls_x509write_crt_init(&crt);
    out->cert = hs_calloc(1, CERT_BUF);
    out->key = hs_calloc(1, KEY_BUF);
    int step = 0, ret = -1;
    if (out->cert && out->key) {
        mbedtls_x509write_crt_set_md_alg(&crt, MBEDTLS_MD_SHA256);
        mbedtls_x509write_crt_set_version(&crt, MBEDTLS_X509_CRT_VERSION_3);
        if ((ret = mbedtls_pk_setup(&key, mbedtls_pk_info_from_type(MBEDTLS_PK_ECKEY))) == 0 && ++step &&
            (ret = mbedtls_ecp_gen_key(MBEDTLS_ECP_DP_SECP256R1, mbedtls_pk_ec(key), rng, NULL)) == 0 && ++step) {
            mbedtls_x509write_crt_set_subject_key(&crt, &key);
            mbedtls_x509write_crt_set_issuer_key(&crt, &key);
            if ((ret = mbedtls_x509write_crt_set_subject_name(&crt, subject)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_issuer_name(&crt, subject)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_serial_raw(&crt, serial, sizeof(serial))) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_validity(&crt, before, after)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_basic_constraints(&crt, 0, -1)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_key_usage(&crt, MBEDTLS_X509_KU_DIGITAL_SIGNATURE)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_ext_key_usage(&crt, &eku)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_set_subject_alternative_name(&crt, san_head)) == 0 && ++step &&
                (ret = mbedtls_x509write_crt_pem(&crt, (unsigned char *)out->cert, CERT_BUF, rng, NULL)) == 0 && ++step &&
                (ret = mbedtls_pk_write_key_pem(&key, (unsigned char *)out->key, KEY_BUF)) == 0) {
                step = -1;
            }
        }
    }
    mbedtls_x509write_crt_free(&crt);
    mbedtls_pk_free(&key);
    if (step != -1) {
        hs_pem_pair_free(out);
        return fail(err, n, HS_ERR_IO, "certificate generation failed (step %d, mbedTLS -0x%04x)", step, (unsigned)-ret);
    }
    out->cert_len = strlen(out->cert) + 1;
    out->key_len = strlen(out->key) + 1;
    return HS_OK;
}

static int read_pem(const char *vpath, char **out, size_t *len)
{
    hs_file_t *f;
    uint64_t size;
    int e = hs_fs_open(vpath, &f, &size);
    if (e != HS_OK) return e;
    if (size == 0 || size > PEM_FILE_MAX) { hs_fs_close(f); return HS_ERR_INVALID; }
    char *buf = hs_malloc((size_t)size + 1);
    if (!buf) { hs_fs_close(f); return HS_ERR_NO_MEM; }
    size_t got = 0;
    while (got < size) {
        size_t want = (size_t)size - got;
        if (want > 4096) want = 4096;              // small reads: no SD bounce buffer (port_idf)
        long r = hs_fs_read(f, buf + got, want);
        if (r <= 0) break;
        got += (size_t)r;
    }
    hs_fs_close(f);
    if (got != size) { hs_free(buf); return HS_ERR_IO; }
    buf[got] = 0;
    *out = buf;
    *len = got + 1;
    return HS_OK;
}

static int kv_get_pem(const char *key, char **out, size_t *len)
{
    char *buf = hs_malloc(CERT_BUF);
    if (!buf) return HS_ERR_NO_MEM;
    size_t l = CERT_BUF;
    if (hs_kv_get(key, buf, &l) != HS_OK || l == 0 || buf[l - 1] != 0) { hs_free(buf); return HS_ERR_NOT_FOUND; }
    *out = buf;
    *len = l;
    return HS_OK;
}

static int device_identity(bool regenerate, hs_pem_pair_t *out, hs_tls_info_t *info, char *err, size_t n)
{
    char why[160];
    if (!regenerate && kv_get_pem("tls_cert", &out->cert, &out->cert_len) == HS_OK &&
        kv_get_pem("tls_key", &out->key, &out->key_len) == HS_OK &&
        hs_tls_check_pair(out, info, why, sizeof(why)) == HS_OK) {
        return HS_OK;
    }
    hs_pem_pair_free(out);
    char host[64], local[72];
    hs_net_hostname(host, sizeof(host));
    snprintf(local, sizeof(local), "%s.local", host);
    const char *dns[] = {host, local, NULL};
    uint8_t ip[4];
    bool has_ip = hs_net_ipv4(ip);
    int e = hs_tls_generate(dns, has_ip ? ip : NULL, hs_wall_time(), out, err, n);
    if (e != HS_OK) return e;
    if (hs_kv_set("tls_cert", out->cert, out->cert_len) != HS_OK ||
        hs_kv_set("tls_key", out->key, out->key_len) != HS_OK) {
        hs_log(1, "device certificate generated but not stored; it will change after a reboot");
    }
    hs_log(2, "generated the device HTTPS certificate for %s", host);
    return hs_tls_check_pair(out, info, err, n);
}

int hs_tls_identity(const char *profile_base, bool regenerate, hs_pem_pair_t *out, hs_tls_info_t *info,
                    char *err, size_t n)
{
    memset(out, 0, sizeof(*out));
    memset(info, 0, sizeof(*info));
    snprintf(info->source, sizeof(info->source), "none");
    char profile_err[256] = "";
    if (profile_base && *profile_base) {
        char cp[HS_VPATH_MAX + 16], kp[HS_VPATH_MAX + 16];
        snprintf(cp, sizeof(cp), "%s/tls/cert.pem", profile_base);
        snprintf(kp, sizeof(kp), "%s/tls/key.pem", profile_base);
        hs_stat_t st;
        bool has_cert = hs_fs_stat(cp, &st) == HS_OK, has_key = hs_fs_stat(kp, &st) == HS_OK;
        if (has_cert || has_key) {
            char why[160] = "";
            int ce = has_cert ? read_pem(cp, &out->cert, &out->cert_len) : HS_ERR_NOT_FOUND;
            int ke = has_key ? read_pem(kp, &out->key, &out->key_len) : HS_ERR_NOT_FOUND;
            if (ce != HS_OK || ke != HS_OK) {
                snprintf(why, sizeof(why), "%s", ce != HS_OK ? (has_cert ? "cannot read tls/cert.pem" : "tls/cert.pem is missing")
                                                             : (has_key ? "cannot read tls/key.pem" : "tls/key.pem is missing"));
            } else if (hs_tls_check_pair(out, info, why, sizeof(why)) == HS_OK) {
                snprintf(info->source, sizeof(info->source), "profile");
                if (regenerate) {
                    // Refresh the stored device certificate too, but keep serving the profile pair.
                    hs_pem_pair_t dev = {0};
                    hs_tls_info_t dinfo;
                    int e = device_identity(true, &dev, &dinfo, err, n);
                    hs_pem_pair_free(&dev);
                    if (e != HS_OK) {
                        hs_pem_pair_free(out);   // errors never hand out a pair (the caller retries)
                        return e;
                    }
                }
                return HS_OK;
            }
            hs_pem_pair_free(out);
            memset(info, 0, sizeof(*info));
            snprintf(profile_err, sizeof(profile_err), "profile TLS pair not used (%s); using the device certificate", why);
        }
    }
    int e = device_identity(regenerate, out, info, err, n);
    snprintf(info->source, sizeof(info->source), e == HS_OK ? "device" : "none");
    snprintf(info->error, sizeof(info->error), "%s", profile_err[0] ? profile_err : (e == HS_OK ? "" : err));
    if (e != HS_OK) hs_pem_pair_free(out);
    return e;
}
