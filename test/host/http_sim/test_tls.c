// TLS identity tests against a host build of ESP-IDF's mbedTLS sources (same code path as
// the device). The generated PEM files are left in out_dir for `openssl x509 -text`.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include "hs_core.h"
#include "hs_port_posix.h"
// Compiled into test_http_sim only when the Makefile finds the host mbedTLS libraries (HAVE_TLS);
// otherwise tls_stub.c replaces it. test_tls() runs last, from test_http_sim.c main(); `make run` then
// checks out_dir/cert.pem and key.pem with openssl (openssl-check target).

// Defined in test_http_sim.c: shared check/failure counters and the temporary card root.
int hs_test_checks(int add, int fail);
const char *hs_test_root(void);

// Same as CHECK in test_http_sim.c, but counting through hs_test_checks(); non-fatal.
#define CHECK(cond, ...) do { \
    hs_test_checks(1, 0); \
    if (!(cond)) { \
        hs_test_checks(0, 1); \
        fprintf(stderr, "FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond); \
        fprintf(stderr, __VA_ARGS__); \
        fputc('\n', stderr); \
    } \
} while (0)

// Writes data to out_dir/name (for the openssl check after the run).
static void write_out(const char *dir, const char *name, const char *data)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, name);
    FILE *f = fopen(p, "w");
    if (!f) { perror(p); return; }
    fputs(data, f);
    fclose(f);
}

// Writes data to a path relative to the fake SD card root.
static void put_card(const char *rel, const char *data)
{
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", hs_test_root(), rel);
    FILE *f = fopen(p, "w");
    if (!f) { perror(p); return; }
    fputs(data, f);
    fclose(f);
}

// TLS test group: certificate generation, pair checks, device identity storage, profile pairs and
// fallback, expiry, no-clock behaviour and the public tls_info API.
void test_tls(const char *out_dir)
{
    mkdir(out_dir, 0755);
    hs_posix_kv_clear();
    hs_posix_set_wall(1798761600);   // 2027-01-01
    char err[256];
    hs_pem_pair_t a = {0}, b = {0};
    const char *dns[] = {"simstation-154g", "simstation-154g.local", NULL};
    const uint8_t ip[4] = {192, 168, 1, 222};

    // A timestamp before 2025-01-01 counts as "clock not set" (hs_time_valid).
    CHECK(hs_tls_generate(dns, ip, 1000, &a, err, sizeof(err)) == HS_ERR_STATE, "generated without a clock");
    CHECK(!strcmp(err, "system time is not set: cannot generate the device certificate"), "%s", err);

    CHECK(hs_tls_generate(dns, ip, hs_wall_time(), &a, err, sizeof(err)) == HS_OK, "generate: %s", err);
    CHECK(a.cert && strstr(a.cert, "-----BEGIN CERTIFICATE-----"), "PEM cert");
    CHECK(a.key && strstr(a.key, "-----BEGIN EC PRIVATE KEY-----"), "PEM EC key");
    hs_tls_info_t info;
    CHECK(hs_tls_check_pair(&a, &info, err, sizeof(err)) == HS_OK, "pair: %s", err);
    // SHA-256 fingerprint as 32 colon-separated hex bytes: 32 * 2 + 31 = 95 chars.
    CHECK(strlen(info.fingerprint) == 95 && info.fingerprint[2] == ':', "fingerprint %s", info.fingerprint);
    CHECK(!strcmp(info.sans, "DNS:simstation-154g, DNS:simstation-154g.local, IP:192.168.1.222"), "sans %s", info.sans);
    CHECK(!strcmp(info.not_after, "2036-12-31T23:00:00Z"), "not_after %s", info.not_after);
    CHECK(!strcmp(info.not_before, "2026-12-31T23:00:00Z"), "not_before %s", info.not_before);
    CHECK(strstr(info.subject, "CN=simstation-154g") != NULL, "subject %s", info.subject);
    write_out(out_dir, "cert.pem", a.cert);
    write_out(out_dir, "key.pem", a.key);

    // A key from another certificate does not match.
    CHECK(hs_tls_generate(dns, NULL, hs_wall_time(), &b, err, sizeof(err)) == HS_OK, "second: %s", err);
    hs_pem_pair_t mixed = {a.cert, a.cert_len, b.key, b.key_len};
    CHECK(hs_tls_check_pair(&mixed, NULL, err, sizeof(err)) == HS_ERR_INVALID, "mismatch accepted");
    CHECK(!strcmp(err, "private key does not match the certificate"), "%s", err);
    hs_pem_pair_t junk = {"not a cert", 11, b.key, b.key_len};
    CHECK(hs_tls_check_pair(&junk, NULL, err, sizeof(err)) == HS_ERR_INVALID, "junk accepted");

    // Device identity: generated once and stored, then reused.
    hs_tls_info_t i1, i2, i3;
    hs_pem_pair_t p = {0};
    CHECK(hs_tls_identity("/http/lab-tls", false, &p, &i1, err, sizeof(err)) == HS_OK, "identity: %s", err);
    CHECK(!strcmp(i1.source, "device"), "source %s", i1.source);
    CHECK(i1.error[0] == 0, "error %s", i1.error);
    hs_pem_pair_free(&p);
    char kv[4096];
    size_t kl = sizeof(kv);
    CHECK(hs_kv_get("tls_cert", kv, &kl) == HS_OK && strstr(kv, "BEGIN CERTIFICATE"), "stored in kv");
    kl = sizeof(kv);
    CHECK(hs_kv_get("tls_key", kv, &kl) == HS_OK, "key stored in kv");
    CHECK(hs_tls_identity("/http/lab-tls", false, &p, &i2, err, sizeof(err)) == HS_OK, "again: %s", err);
    CHECK(!strcmp(i1.fingerprint, i2.fingerprint), "reused, not regenerated");
    hs_pem_pair_free(&p);
    CHECK(hs_tls_identity("/http/lab-tls", true, &p, &i3, err, sizeof(err)) == HS_OK, "regenerate: %s", err);
    CHECK(strcmp(i1.fingerprint, i3.fingerprint) != 0, "regenerated");
    hs_pem_pair_free(&p);

    // Profile pair: used when valid.
    char d[512];
    snprintf(d, sizeof(d), "%s/http/lab-tls/tls", hs_test_root());
    char cmd[600];
    snprintf(cmd, sizeof(cmd), "mkdir -p '%s'", d);
    if (system(cmd) != 0) fprintf(stderr, "mkdir failed\n");
    put_card("http/lab-tls/tls/cert.pem", a.cert);
    put_card("http/lab-tls/tls/key.pem", a.key);
    CHECK(hs_tls_identity("/http/lab-tls", false, &p, &i1, err, sizeof(err)) == HS_OK, "profile: %s", err);
    CHECK(!strcmp(i1.source, "profile"), "source %s", i1.source);
    CHECK(!strcmp(i1.fingerprint, info.fingerprint), "profile fingerprint");
    CHECK(p.cert && !strcmp(p.cert, a.cert), "profile cert served");
    hs_pem_pair_free(&p);

    // Valid profile pair, but regenerating the device certificate fails (no clock): the error
    // must not hand out the profile pair (https_task retries every 5 s; ASan reports a leak).
    hs_posix_kv_clear();
    hs_posix_set_wall(1000);
    CHECK(hs_tls_identity("/http/lab-tls", true, &p, &i1, err, sizeof(err)) == HS_ERR_STATE, "regenerate without a clock");
    CHECK(p.cert == NULL && p.key == NULL, "no pair returned with an error");
    hs_pem_pair_free(&p);
    hs_posix_set_wall(1798761600);
    CHECK(hs_tls_identity(NULL, false, &p, &i3, err, sizeof(err)) == HS_OK, "device identity again: %s", err);
    hs_pem_pair_free(&p);

    // Broken pair: falls back to the device certificate with an error.
    put_card("http/lab-tls/tls/key.pem", b.key);
    CHECK(hs_tls_identity("/http/lab-tls", false, &p, &i1, err, sizeof(err)) == HS_OK, "fallback: %s", err);
    CHECK(!strcmp(i1.source, "device"), "fallback source %s", i1.source);
    CHECK(!strcmp(i1.error, "profile TLS pair not used (private key does not match the certificate); using the device certificate"),
          "fallback error %s", i1.error);
    CHECK(!strcmp(i1.fingerprint, i3.fingerprint), "device certificate after fallback");
    hs_pem_pair_free(&p);
    char rm[600];
    snprintf(rm, sizeof(rm), "%s/http/lab-tls/tls/key.pem", hs_test_root());
    remove(rm);
    CHECK(hs_tls_identity("/http/lab-tls", false, &p, &i1, err, sizeof(err)) == HS_OK, "half pair: %s", err);
    CHECK(strstr(i1.error, "tls/key.pem is missing") != NULL, "half pair error %s", i1.error);
    hs_pem_pair_free(&p);

    // Expired device certificate is replaced.
    hs_posix_set_wall(2240524800);   // 2041
    CHECK(hs_tls_identity(NULL, false, &p, &i2, err, sizeof(err)) == HS_OK, "expired: %s", err);
    CHECK(strcmp(i2.fingerprint, i3.fingerprint) != 0, "expired certificate regenerated");
    hs_pem_pair_free(&p);

    // No clock and nothing stored: HTTPS cannot start yet.
    hs_posix_kv_clear();
    hs_posix_set_wall(1000);
    CHECK(hs_tls_identity(NULL, false, &p, &i1, err, sizeof(err)) == HS_ERR_STATE, "no clock");
    CHECK(!strcmp(i1.source, "none"), "source none");
    hs_posix_set_wall(0);

    // Core API: tls_info never shows the key.
    hs_posix_set_wall(1798761600);
    http_sim_init_t init = {.reserved_ports = {8080}};
    hs_core_init(&init);
    CHECK(http_sim_tls_regenerate(err, sizeof(err)) == HS_OK, "api regenerate: %s", err);
    cJSON *ti = http_sim_tls_info();
    char *s = cJSON_PrintUnformatted(ti);
    CHECK(strstr(s, "sha256_fingerprint") && !strstr(s, "PRIVATE"), "tls_info %s", s);
    cJSON_free(s);
    cJSON_Delete(ti);
    hs_posix_set_wall(0);

    hs_pem_pair_free(&a);
    hs_pem_pair_free(&b);
    printf("TLS: generated certificate in %s/cert.pem\n", out_dir);
}
