/* snmp_sim benchmark (-O2, no sanitizers): index build time, bytes per OID, GET/GETNEXT latency
 * for full and sparse indexes on a generated 100k-OID dataset. Host numbers, not ESP32 numbers. */
#include "test_common.h"
/* Built and run by `make test` in this directory (bench_snmp_sim, after test_snmp_sim). Prints one
 * line per format (snmprec, walk) and index mode (full, sparse); it fails only if a lookup fails. */

#define DIR "/tmp/snmp_sim_bench" /* scratch dataset dir, recreated per format */

/* Indexes DIR/b.* (synchronously, no background task or file watch), then times 100k random GETs,
 * 100k random GETNEXTs and one full GETNEXT walk, and prints the stats from snmp_sim_info(). */
static void run(snmp_sim_format_t fmt, bool sparse)
{
    snmp_sim_config_t c;
    snmp_sim_default_config(&c);
    c.dir = DIR;
    c.background = false;
    c.watch_interval_ms = 0;
    if (sparse) c.index_budget = 256 * 1024; /* budget below the full index size forces a sparse index */
    snmp_sim_init(&c);
    snmp_sim_reindex("b", true);
    snmp_sim_info_t in;
    snmp_sim_info("b", &in);
    const uint32_t cols = 20, rows = 5000, N = 100000;
    uint32_t o[16], nx[SNMP_SIM_OID_MAX];
    size_t n, nl;
    snmp_sim_value_t v;
    srand(1);
    double t0 = now_us();
    for (uint32_t i = 0; i < N; i++) {
        gen_oid(1 + (uint32_t)rand() % cols, 1 + (uint32_t)rand() % rows, o, &n);
        if (snmp_sim_get("b", o, n, &v) != SNMP_SIM_OK) { printf("get failed\n"); exit(1); }
    }
    double get_us = (now_us() - t0) / N;
    t0 = now_us();
    for (uint32_t i = 0; i < N; i++) {
        gen_oid(1 + (uint32_t)rand() % cols, 1 + (uint32_t)rand() % rows, o, &n);
        /* GETNEXT past the last generated row/column may legitimately hit end of view */
        if (snmp_sim_getnext("b", o, n, nx, &nl, &v) != SNMP_SIM_OK && !(o[9] == cols && o[10] == rows)) {
            printf("getnext failed\n");
            exit(1);
        }
    }
    double gn_us = (now_us() - t0) / N;
    t0 = now_us();
    /* full walk: start from the empty OID and follow GETNEXT to the end */
    size_t cl = 0;
    uint32_t cnt = 0;
    while (snmp_sim_getnext("b", o, cl, nx, &nl, &v) == SNMP_SIM_OK) {
        memcpy(o, nx, nl * 4);
        cl = nl;
        cnt++;
    }
    double walk_ms = (now_us() - t0) / 1000;
    printf("%-7s %-6s: %u OIDs, file %llu B, index %u B = %.1f B/OID, build %u ms, "
           "GET %.2f us, GETNEXT random %.2f us, full walk %u OIDs %.0f ms (%.2f us/OID)\n",
           fmt == SNMP_SIM_FMT_WALK ? "walk" : "snmprec", sparse ? "sparse" : "full", in.oid_count,
           (unsigned long long)in.file_size, in.index_bytes, (double)in.index_bytes / in.oid_count,
           in.index_ms, get_us, gn_us, cnt, walk_ms, walk_ms * 1000 / cnt);
    snmp_sim_deinit();
}

/* Generates the 20 x 5000 dataset in each format and benchmarks it with a full and a sparse index. */
int main(void)
{
    for (int f = 0; f < 2; f++) {
        snmp_sim_format_t fmt = f ? SNMP_SIM_FMT_WALK : SNMP_SIM_FMT_SNMPREC;
        sh("rm -rf %s && mkdir -p %s", DIR, DIR);
        gen_file(fmt == SNMP_SIM_FMT_WALK ? DIR "/b.walk" : DIR "/b.snmprec", fmt, 20, 5000);
        run(fmt, false);
        run(fmt, true);
    }
    return 0;
}
