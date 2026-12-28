/* Helpers shared by the snmp_sim host tests and the benchmark: non-fatal CHECK macros (failures are
 * counted in g_fail and printed, the test carries on), timing, shell and file helpers, and a generator
 * for a synthetic column x row table used for the large-dataset tests and bench.c. Header-only, so
 * every helper is static (inline). */
#pragma once
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "snmp_sim.h"

/* Defined in the component's port_posix.c: added to the port clock so tests can move time forward
 * (idle eviction, watch intervals) instead of sleeping. */
extern uint32_t ssp_test_clock_offset_ms;

/* Failed / total CHECK counts; the test's main() reports them and sets the exit code. */
static int g_fail __attribute__((unused)), g_checks __attribute__((unused));
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { long long _a = (long long)(a), _b = (long long)(b); g_checks++; \
    if (_a != _b) { g_fail++; fprintf(stderr, "FAIL %s:%d: %s == %s (%lld != %lld)\n", __FILE__, __LINE__, #a, #b, _a, _b); } } while (0)

/* Monotonic time in microseconds (for benchmarks and timing checks). */
static inline double now_us(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e6 + ts.tv_nsec / 1e3;
}

/* Runs a printf-formatted shell command; a non-zero exit is only reported, not fatal. */
static inline void sh(const char *fmt, ...)
{
    char cmd[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(cmd, sizeof cmd, fmt, ap);
    va_end(ap);
    if (system(cmd) != 0) fprintf(stderr, "command failed: %s\n", cmd);
}

/* Writes text to path (truncating); exits with status 2 if the file cannot be opened. */
static inline void write_text(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    fputs(text, f);
    fclose(f);
}

/* Reads a whole file into a NUL-terminated malloc'd buffer (caller frees); NULL if it cannot be opened. */
static inline char *read_all(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *b = malloc((size_t)n + 1);
    size_t got = fread(b, 1, (size_t)n, f);
    fclose(f);
    b[got] = 0;
    if (len) *len = got;
    return b;
}

/* Parses a dotted OID string into oid[] and returns its length; exits with status 2 on a bad OID. */
static inline size_t oidp(const char *text, uint32_t *oid)
{
    size_t n = 0;
    if (!snmp_sim_oid_parse(text, oid, &n)) { fprintf(stderr, "bad oid %s\n", text); exit(2); }
    return n;
}

/* Generated table: column c (1..cols), row r (1..rows) under 1.3.6.1.4.1.99999.2.1, in OID order.
 * Value kind depends on the column. */
static inline void gen_oid(uint32_t c, uint32_t r, uint32_t *oid, size_t *n)
{
    static const uint32_t base[] = {1, 3, 6, 1, 4, 1, 99999, 2, 1};
    memcpy(oid, base, sizeof base);
    oid[9] = c;
    oid[10] = r;
    oid[11] = r % 7; /* extra sub-id to make keys longer */
    *n = 12;
}

/* Deterministic value for cell (c, r): the type cycles with c % 6 (OCTET STRING text, INTEGER,
 * Counter32, Gauge32, 6-byte binary OCTET STRING, Counter64), so tests can recompute the expected value. */
static inline void gen_value(uint32_t c, uint32_t r, snmp_sim_value_t *v)
{
    memset(v, 0, sizeof(*v));
    switch (c % 6) {
    case 0: v->type = SNMP_SIM_T_OCTETS; v->len = (uint16_t)snprintf((char *)v->v.bytes, 64, "port-%u/%u", c, r); break;
    case 1: v->type = SNMP_SIM_T_INTEGER; v->len = 4; v->v.i32 = (int32_t)(r * 7) - 1000; break;
    case 2: v->type = SNMP_SIM_T_COUNTER32; v->len = 4; v->v.u32 = r * 2654435761u; break;
    case 3: v->type = SNMP_SIM_T_GAUGE32; v->len = 4; v->v.u32 = r; break;
    case 4: v->type = SNMP_SIM_T_OCTETS; v->len = 6;
        for (int i = 0; i < 6; i++) v->v.bytes[i] = (uint8_t)(r >> (i * 3)) ^ (uint8_t)(0x80 | c);
        break;
    default: v->type = SNMP_SIM_T_COUNTER64; v->len = 8; v->v.u64 = (uint64_t)r << 33 | c; break;
    }
}

/* Writes a rows x cols generated dataset in the given format (.walk or .snmprec), one line per OID, in OID order. */
static inline void gen_file(const char *path, snmp_sim_format_t fmt, uint32_t cols, uint32_t rows)
{
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    static char line[4096];
    for (uint32_t c = 1; c <= cols; c++) {
        for (uint32_t r = 1; r <= rows; r++) {
            uint32_t oid[16];
            size_t n;
            snmp_sim_value_t v;
            gen_oid(c, r, oid, &n);
            gen_value(c, r, &v);
            size_t l = fmt == SNMP_SIM_FMT_WALK ? snmp_sim_format_walk(oid, n, &v, line, sizeof line)
                                                : snmp_sim_format_snmprec(oid, n, &v, line, sizeof line);
            fwrite(line, 1, l, f);
            fputc('\n', f);
        }
    }
    fclose(f);
}

/* True if two values have the same type, length and bytes. */
static inline bool value_eq(const snmp_sim_value_t *a, const snmp_sim_value_t *b)
{
    return a->type == b->type && a->len == b->len && memcmp(a->v.bytes, b->v.bytes, a->len) == 0;
}
