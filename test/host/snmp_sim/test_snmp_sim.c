/* Host tests for components/snmp_sim (run under ASan/UBSan). Usage: test_snmp_sim <fixtures dir>
 * [real data dir]. Normally run by `make test` in this directory (see the Makefile for REAL=).
 *
 * The simulator runs on its POSIX port with datasets in per-test directories under TMP; most tests
 * use synchronous mode (no background worker, no file watch: snmp_sim_poll() drives changes) and a
 * fixed sysUpTime. Covered: OID sort keys, value text conversions, the .snmprec and .walk fixtures,
 * long records, CRLF files, the upload protocol, 100k-OID round trips with full and sparse indexes,
 * unsorted files with duplicates, overlays and save, conflicts with external changes, async save,
 * overlay budget, SNMP SET and uptime, dataset discovery, index LRU and file handle limits, change
 * detection, file replacement during a walk, and optional real recordings. */
#include "test_common.h"
#include "sim_internal.h"

static const char *FIX;
#define TMP "/tmp/snmp_sim_test"   /* each test uses its own subdirectory */

/* Fixed sysUpTime (centiseconds) for datasets that serve a live uptime. */
static uint32_t fake_uptime(void) { return 4242; }

/* Empties and recreates TMP/sub. */
static void setup_dir(const char *sub)
{
    sh("rm -rf %s/%s && mkdir -p %s/%s", TMP, sub, TMP, sub);
}

/* Default config on TMP/sub with no file watch and the fixed uptime (static dir buffer: one at a time). */
static snmp_sim_config_t cfg_for(const char *sub, bool background)
{
    static char dir[256];
    snprintf(dir, sizeof dir, "%s/%s", TMP, sub);
    snmp_sim_config_t c;
    snmp_sim_default_config(&c);
    c.dir = dir;
    c.background = background;
    c.watch_interval_ms = 0;
    c.uptime_cs = fake_uptime;
    return c;
}

/* GET by dotted OID string. */
static snmp_sim_err_t get_s(const char *ds, const char *oidt, snmp_sim_value_t *v)
{
    uint32_t oid[SNMP_SIM_OID_MAX];
    size_t n = oidp(oidt, oid);
    return snmp_sim_get(ds, oid, n, v);
}

/* Value is an OCTET STRING equal to s. */
static bool val_str(const snmp_sim_value_t *v, const char *s)
{
    return v->type == SNMP_SIM_T_OCTETS && v->len == strlen(s) && memcmp(v->v.bytes, s, v->len) == 0;
}

/* Value has the given type and bytes (hex string, two digits per byte). */
static bool val_hex(const snmp_sim_value_t *v, uint8_t type, const char *hex)
{
    uint8_t b[600];
    size_t n = 0;
    for (const char *p = hex; p[0] && p[1]; p += 2) {
        unsigned x;
        sscanf(p, "%2x", &x);
        b[n++] = (uint8_t)x;
    }
    return v->type == type && v->len == n && memcmp(v->v.bytes, b, n) == 0;
}

/* The dataset's parse messages contain needle (on the given line, or any line if 0). */
static bool has_msg(const char *ds, uint32_t line, const char *needle)
{
    snmp_sim_msg_t m[SNMP_SIM_MSG_MAX];
    size_t n = snmp_sim_messages(ds, m, SNMP_SIM_MSG_MAX);
    for (size_t i = 0; i < n; i++)
        if ((line == 0 || m[i].line == line) && strstr(m[i].text, needle)) return true;
    return false;
}

/* Prints a dataset's parse warnings/errors (debug aid). */
static void dump_msgs(const char *ds)
{
    snmp_sim_msg_t m[SNMP_SIM_MSG_MAX];
    size_t n = snmp_sim_messages(ds, m, SNMP_SIM_MSG_MAX);
    for (size_t i = 0; i < n; i++)
        printf("    %s line %u: %s\n", m[i].error ? "error" : "warn ", m[i].line, m[i].text);
}

/* ------------------------------------------------------------------ */

/* Index key encoding of OIDs: byte-wise key order must equal OID order (sub-id boundaries of the
 * variable-length encoding, prefixes, random OIDs), and keys must decode back. */
static void test_keys(void)
{
    uint32_t vals[] = {0, 1, 127, 128, 255, 16383, 16384, 2097151, 2097152, 268435455, 268435456, 4294967295u};
    size_t nv = sizeof vals / sizeof vals[0];
    for (size_t i = 0; i < nv; i++) {
        for (size_t j = 0; j < nv; j++) {
            uint32_t a[3] = {1, vals[i], 5}, b[3] = {1, vals[j], 5};
            uint8_t ka[32], kb[32];
            size_t la = sim_key_encode(a, 3, ka), lb = sim_key_encode(b, 3, kb);
            int c = sim_key_cmp(ka, la, kb, lb);
            int e = vals[i] < vals[j] ? -1 : vals[i] > vals[j];
            CHECK((c < 0 ? -1 : c > 0) == e);
            uint32_t d[8];
            CHECK_EQ(sim_key_decode(ka, la, d, 8), 3);
            CHECK_EQ(d[1], vals[i]);
        }
    }
    /* prefix: shorter OID sorts first */
    uint32_t p[2] = {1, 3}, q[3] = {1, 3, 0};
    uint8_t kp[16], kq[16];
    size_t lp = sim_key_encode(p, 2, kp), lq = sim_key_encode(q, 3, kq);
    CHECK(sim_key_cmp(kp, lp, kq, lq) < 0);
    /* random OIDs: key order == OID order */
    srand(7);
    for (int t = 0; t < 20000; t++) {
        uint32_t a[6], b[6];
        size_t na = 1 + (size_t)rand() % 6, nb = 1 + (size_t)rand() % 6;
        for (size_t i = 0; i < 6; i++) {
            uint32_t r = (uint32_t)rand();
            a[i] = (r & 3) == 0 ? r : r % 300;
            b[i] = (i < 3 && (rand() & 1)) ? a[i] : ((r & 12) == 0 ? (uint32_t)rand() * 3u : (uint32_t)rand() % 300);
        }
        int e = 0;
        for (size_t i = 0; i < na && i < nb && !e; i++) e = a[i] < b[i] ? -1 : a[i] > b[i];
        if (!e) e = na < nb ? -1 : na > nb;
        uint8_t ka[40], kb[40];
        size_t la = sim_key_encode(a, na, ka), lb = sim_key_encode(b, nb, kb);
        int c = sim_key_cmp(ka, la, kb, lb);
        CHECK((c < 0 ? -1 : c > 0) == e);
    }
}

/* Value parsing from and formatting to text for every type, and dataset name validation. */
static void test_conversions(void)
{
    snmp_sim_value_t v;
    char buf[256];
    CHECK_EQ(snmp_sim_value_from_text("i", "-42", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_INTEGER && v.v.i32 == -42);
    CHECK_EQ(snmp_sim_value_from_text("C", "18446744073709551615", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_COUNTER64 && v.v.u64 == UINT64_MAX);
    CHECK_EQ(snmp_sim_value_from_text("c", "4294967296", &v), SNMP_SIM_ERR_BAD_VALUE);
    CHECK_EQ(snmp_sim_value_from_text("x", "00 1a:2B", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "001a2b"));
    CHECK_EQ(snmp_sim_value_from_text("ipaddress", "10.1.2.3", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_IPADDR, "0a010203"));
    CHECK_EQ(snmp_sim_value_from_text("oid", ".1.3.6.1.4.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_OID && v.len == 24 && v.v.oid[5] == 1);
    CHECK_EQ(snmp_sim_value_from_text("bogus", "1", &v), SNMP_SIM_ERR_BAD_VALUE);

    uint32_t oid[4] = {1, 3, 6, 1};
    snmp_sim_value_from_text("t", "8640123", &v);
    snmp_sim_format_walk(oid, 4, &v, buf, sizeof buf);
    CHECK(strcmp(buf, ".1.3.6.1 = Timeticks: (8640123) 1 day, 0:00:01.23") == 0);
    snmp_sim_value_from_text("t", "17280000", &v);
    snmp_sim_format_walk(oid, 4, &v, buf, sizeof buf);
    CHECK(strcmp(buf, ".1.3.6.1 = Timeticks: (17280000) 2 days, 0:00:00.00") == 0);
    snmp_sim_value_from_text("s", "a \"q\" \\b", &v);
    snmp_sim_format_walk(oid, 4, &v, buf, sizeof buf);
    CHECK(strcmp(buf, ".1.3.6.1 = STRING: \"a \\\"q\\\" \\\\b\"") == 0);
    snmp_sim_value_from_text("x", "000102030405060708090a0b0c0d0e0f1011", &v);
    snmp_sim_format_walk(oid, 4, &v, buf, sizeof buf);
    CHECK(strcmp(buf, ".1.3.6.1 = Hex-STRING: 00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F \n10 11 ") == 0);
    snmp_sim_format_snmprec(oid, 4, &v, buf, sizeof buf);
    CHECK(strcmp(buf, "1.3.6.1|4x|000102030405060708090a0b0c0d0e0f1011") == 0);
    snmp_sim_value_from_text("s", "", &v);
    snmp_sim_format_walk(oid, 4, &v, buf, sizeof buf);
    CHECK(strcmp(buf, ".1.3.6.1 = \"\"") == 0);
    CHECK(snmp_sim_valid_name("core-switch_1.v2"));
    CHECK(!snmp_sim_valid_name("bad name"));
    CHECK(!snmp_sim_valid_name("abcdefghijabcdefghijabcdefghijabc")); /* 33 */
    CHECK(!snmp_sim_valid_name(""));
}

/* fixtures/device.snmprec: types, live uptime, duplicates, variation records, per-line parse messages. */
static void test_snmprec_fixture(void)
{
    setup_dir("rec");
    sh("cp %s/device.snmprec %s/rec/sw01.snmprec", FIX, TMP);
    snmp_sim_config_t c = cfg_for("rec", false);
    CHECK_EQ(snmp_sim_init(&c), SNMP_SIM_OK);
    snmp_sim_value_t v;
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "Lab switch SW-01, firmware 2.3.4 | pipes | inside"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.2.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_OID && v.len == 4 * 9 && v.v.oid[8] == 1208);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.3.0", &v), SNMP_SIM_OK); /* live uptime */
    CHECK(v.type == SNMP_SIM_T_TIMETICKS && v.v.u32 == 4242);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.4.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, ""));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.5.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "sw-01.lab"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.7.0", &v), SNMP_SIM_OK); /* duplicate: later wins */
    CHECK(v.type == SNMP_SIM_T_INTEGER && v.v.i32 == 74);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.8.0", &v), SNMP_SIM_OK); /* variation: initial= */
    CHECK(v.type == SNMP_SIM_T_TIMETICKS && v.v.u32 == 42);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.2.1.0", &v), SNMP_SIM_OK);
    CHECK(v.v.i32 == -5);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.2.2.1.6.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "001a2b3c4d5e"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.2.2.1.10.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_COUNTER32 && v.v.u32 == 4294967295u);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.2.2.1.5.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_GAUGE32 && v.v.u32 == 1000000000u);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.4.20.1.1.10.0.0.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_IPADDR, "0a000001"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.4.20.1.1.10.0.0.2", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_IPADDR, "0a000002"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.4.22.1.3.2.103.134.50.241", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_IPADDR, "33325646")); /* "32VF" raw bytes */
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.31.1.1.1.6.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_COUNTER64 && v.v.u64 == UINT64_MAX);
    CHECK_EQ(get_s("sw01", "1.3.6.1.4.1.2021.10.1.6.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OPAQUE, "9f78043eeb851f"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.4.1.99999.1.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_NULL && v.len == 0);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.99.3.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "edited text"));
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.99.4.0", &v), SNMP_SIM_OK); /* no usable arg: zero */
    CHECK(v.type == SNMP_SIM_T_COUNTER32 && v.v.u32 == 0);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.99.1.0", &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    CHECK_EQ(get_s("sw01", "1.3.6.1.2.1.1.6.0", &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);

    snmp_sim_info_t in;
    CHECK_EQ(snmp_sim_info("sw01", &in), SNMP_SIM_OK);
    CHECK_EQ(in.state, SNMP_SIM_ST_READY);
    CHECK_EQ(in.index_mode, SNMP_SIM_IDX_FULL);
    CHECK_EQ(in.oid_count, 19);
    CHECK_EQ(in.duplicates, 1);
    CHECK_EQ(in.errors, 3);
    CHECK(in.format == SNMP_SIM_FMT_SNMPREC);
    CHECK(has_msg("sw01", 21, "missing '|'"));
    CHECK(has_msg("sw01", 22, "unsupported type"));
    CHECK(has_msg("sw01", 23, "bad INTEGER"));
    CHECK(has_msg("sw01", 9, "variation module 'numeric'"));
    CHECK(has_msg("sw01", 0, "1 more duplicate OIDs (not adjacent"));
    CHECK(has_msg("sw01", 0, "not sorted"));
    printf("  snmprec fixture: %u OIDs, %u warnings, %u errors\n", in.oid_count, in.warnings, in.errors);
    dump_msgs("sw01");

    /* GETNEXT order is sorted although the file is not */
    uint32_t cur[SNMP_SIM_OID_MAX], nx[SNMP_SIM_OID_MAX];
    size_t cl = 0, nl;
    char a[256], b[256];
    int steps = 0;
    a[0] = 0;
    while (snmp_sim_getnext("sw01", cur, cl, nx, &nl, &v) == SNMP_SIM_OK) {
        snmp_sim_oid_format(nx, nl, b, sizeof b);
        uint8_t k1[700], k2[700];
        CHECK(steps == 0 || sim_key_cmp(k1, sim_key_encode(cur, cl, k1), k2, sim_key_encode(nx, nl, k2)) < 0);
        memcpy(cur, nx, nl * 4);
        cl = nl;
        steps++;
        strcpy(a, b);
    }
    CHECK_EQ(steps, 19);
    CHECK(strcmp(a, "1.3.6.1.4.1.99999.1.0") == 0);
    snmp_sim_deinit();
}

/* Walk callbacks: raw_cb copies the first record's raw text into ctx and stops; count_cb accepts
 * everything; replaced_cb counts records and checks each carries the value "replaced". */
static bool raw_cb(void *ctx, const uint32_t *o, size_t ol, const snmp_sim_value_t *val, const char *raw, size_t rl)
{
    (void)o; (void)ol; (void)val;
    memcpy((char *)ctx, raw, rl);
    ((char *)ctx)[rl] = 0;
    return false;
}

static bool count_cb(void *ctx, const uint32_t *a, size_t b, const snmp_sim_value_t *vv, const char *r, size_t rl)
{
    (void)ctx; (void)a; (void)b; (void)vv; (void)r; (void)rl;
    return true;
}

static bool replaced_cb(void *ctx, const uint32_t *a, size_t b, const snmp_sim_value_t *val, const char *raw, size_t rl)
{
    (void)a; (void)b; (void)raw; (void)rl;
    (*(int *)ctx)++;
    CHECK(val_str(val, "replaced"));
    return true;
}

/* fixtures/device.walk (net-snmp snmpwalk output): types, raw records, walks, symbolic OIDs refused. */
static void test_walk_fixture(void)
{
    setup_dir("walk");
    sh("cp %s/device.walk %s/walk/ups-lab.walk", FIX, TMP);
    snmp_sim_config_t c = cfg_for("walk", false);
    c.uptime_cs = NULL; /* recorded sysUpTime */
    CHECK_EQ(snmp_sim_init(&c), SNMP_SIM_OK);
    snmp_sim_value_t v;
    const char *ds = "ups-lab";
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "Linux ups-lab 5.10.0 #1 SMP \"quoted\" and back\\slash"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.2.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_OID && v.len == 40 && v.v.oid[9] == 10);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.3.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_TIMETICKS && v.v.u32 == 8640123);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.4.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "line one\nline two\n.1.3.6.1.2.1.1.5.0 = STRING: not a record, inside the string\nlast line"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.5.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "ups-lab"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.6.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, ""));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.7.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_INTEGER && v.v.i32 == 72);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.1.9.1.4.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_TIMETICKS && v.v.u32 == 0);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.2.2.1.3.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_INTEGER && v.v.i32 == 6);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.2.2.1.6.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "001a2b3c4d5e"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.2.2.1.8.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_INTEGER && v.v.i32 == 1);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.2.2.1.10.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_COUNTER32 && v.v.u32 == 3735928559u);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.2.2.1.5.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_GAUGE32 && v.v.u32 == 1000000000u);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.4.20.1.1.192.168.1.10", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_IPADDR, "c0a8010a"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.4.21.1.7.0.0.0.0", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_IPADDR, "c0a80101"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.25.1.1.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_TIMETICKS && v.v.u32 == 12345);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.31.1.1.1.6.1", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_COUNTER64 && v.v.u64 == UINT64_MAX);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.33.1.1.1.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "Eaton Corporation"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.33.1.2.3.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_GAUGE32 && v.v.u32 == 42);
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.47.1.1.1.1.2.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "000102030405060708090a0b0c0d0e0f1011121314"));
    CHECK_EQ(get_s(ds, "1.3.6.1.2.1.88.1.4.2.1.3.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "80"));
    CHECK_EQ(get_s(ds, "1.3.6.1.4.1.2021.10.1.6.1", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OPAQUE, "9f78043eeb851f"));
    CHECK_EQ(get_s(ds, "1.3.6.1.4.1.8072.1.2.1.1.5.0.1.0.0", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "a0"));
    CHECK_EQ(get_s(ds, "1.3.6.1.4.1.99999.1.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_NULL);
    CHECK_EQ(get_s(ds, "1.3.6.1.4.1.99999.2.0", &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    CHECK_EQ(get_s(ds, "1.3.6.1.4.1.99999.4.0", &v), SNMP_SIM_OK);
    CHECK(v.type == SNMP_SIM_T_INTEGER && v.v.i32 == 7);

    snmp_sim_info_t in;
    snmp_sim_info(ds, &in);
    CHECK_EQ(in.oid_count, 25);
    CHECK_EQ(in.warnings, 2);
    CHECK_EQ(in.skipped, 3);
    CHECK_EQ(in.errors, 2);
    CHECK(in.format == SNMP_SIM_FMT_WALK);
    CHECK(has_msg(ds, 31, "snmpwalk -On"));
    CHECK(has_msg(ds, 32, "unrecognized line"));
    CHECK(has_msg(ds, 33, "units"));
    printf("  walk fixture: %u OIDs, %u skipped, %u warnings, %u errors\n", in.oid_count, in.skipped,
           in.warnings, in.errors);
    dump_msgs(ds);

    /* raw records come back exactly as in the file */
    uint32_t oid[SNMP_SIM_OID_MAX];
    size_t n = oidp("1.3.6.1.2.1.47.1.1.1.1.2.1", oid);
    struct { char raw[512]; } r = {{0}};
    n--; /* walk from the parent: the first result is the record itself */
    CHECK_EQ(snmp_sim_walk(ds, oid, n, 1, raw_cb, r.raw, NULL), SNMP_SIM_OK);
    CHECK(strcmp(r.raw, ".1.3.6.1.2.1.47.1.1.1.1.2.1 = Hex-STRING: 00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F \n10 11 12 13 14 ") == 0);
    snmp_sim_deinit();

    /* symbolic walk: error state with hint and line numbers */
    setup_dir("sym");
    sh("cp %s/symbolic.walk %s/sym/sym.walk", FIX, TMP);
    c = cfg_for("sym", false);
    snmp_sim_init(&c);
    CHECK_EQ(get_s("sym", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    snmp_sim_info("sym", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_ERROR);
    CHECK(has_msg("sym", 1, "-On"));
    CHECK(has_msg("sym", 3, "-On"));
    CHECK(has_msg("sym", 0, "re-record it with snmpwalk -On"));
    snmp_sim_deinit();
}

/* Walk callback that only counts records (ctx is an int). */
static bool nop_cb(void *ctx, const uint32_t *a, size_t b, const snmp_sim_value_t *vv, const char *r, size_t rl)
{
    (void)a; (void)b; (void)vv; (void)r; (void)rl;
    (*(int *)ctx)++;
    return true;
}

/* Records longer than SNMP_SIM_RECORD_MAX are rejected everywhere (build, sparse scan, walk, save). */
static void test_long_records(void)
{
    for (int sparse = 0; sparse < 2; sparse++) {
        setup_dir("long");
        FILE *f = fopen(TMP "/long/l.walk", "wb");
        for (int i = 1; i <= 300; i++) {
            if (i == 150) {
                fprintf(f, ".1.3.6.1.4.1.7.%d = STRING: \"", i);
                for (int k = 0; k < 18000; k++) fputc('a' + k % 26, f); /* 18 KB quoted string */
                fprintf(f, "\"\n");
            } else if (i == 151) {
                fprintf(f, ".1.3.6.1.4.1.7.%d = STRING: \"", i);
                for (int k = 0; k < 2000; k++) fputc('b', f); /* truncated to 1024 with a warning */
                fprintf(f, "\"\n");
            } else {
                fprintf(f, ".1.3.6.1.4.1.7.%d = INTEGER: %d\n", i, i);
            }
        }
        fclose(f);
        snmp_sim_config_t c = cfg_for("long", false);
        if (sparse) c.index_budget = 1024;
        snmp_sim_init(&c);
        snmp_sim_value_t v;
        CHECK_EQ(get_s("l", "1.3.6.1.4.1.7.150", &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
        CHECK(get_s("l", "1.3.6.1.4.1.7.151", &v) == SNMP_SIM_OK && v.len == SNMP_SIM_VALUE_MAX);
        CHECK(get_s("l", "1.3.6.1.4.1.7.152", &v) == SNMP_SIM_OK && v.v.i32 == 152);
        snmp_sim_info_t in;
        snmp_sim_info("l", &in);
        CHECK_EQ(in.index_mode, sparse ? SNMP_SIM_IDX_SPARSE : SNMP_SIM_IDX_FULL);
        CHECK_EQ(in.oid_count, 299);
        CHECK(has_msg("l", 150, "longer than"));
        CHECK(has_msg("l", 151, "truncated"));
        int k = 0;
        uint32_t cnt;
        CHECK_EQ(snmp_sim_walk("l", NULL, 0, UINT32_MAX, nop_cb, &k, &cnt), SNMP_SIM_OK);
        CHECK_EQ(k, 299);
        uint32_t o[16];
        size_t n = oidp("1.3.6.1.4.1.7.1", o);
        snmp_sim_value_from_text("i", "-1", &v);
        snmp_sim_edit_set("l", o, n, &v);
        CHECK_EQ(snmp_sim_save("l"), SNMP_SIM_OK);
        CHECK(get_s("l", "1.3.6.1.4.1.7.1", &v) == SNMP_SIM_OK && v.v.i32 == -1);
        snmp_sim_info("l", &in);
        CHECK_EQ(in.oid_count, 299);
        snmp_sim_deinit();
    }
}

/* Upload protocol: begin_write holds the dataset and closes its file; end_write re-indexes. */
static void test_upload_protocol(void)
{
    setup_dir("up");
    write_text(TMP "/up/u.snmprec", "1.3.6.1.2.1.1.1.0|4|before\n");
    snmp_sim_config_t c = cfg_for("up", false);
    snmp_sim_init(&c);
    snmp_sim_value_t v;
    CHECK(get_s("u", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "before"));
    snmp_sim_file_begin_write(TMP "/up/u.snmprec");
    CHECK_EQ(get_s("u", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_ERR_NOT_READY);
    write_text(TMP "/up/u.snmprec", "1.3.6.1.2.1.1.1.0|4|after!\n");
    snmp_sim_file_end_write(TMP "/up/u.snmprec");
    CHECK(get_s("u", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "after!"));
    /* a new file: end_write discovers it */
    snmp_sim_file_begin_write(TMP "/up/new.walk");
    write_text(TMP "/up/new.walk", ".1.3.6.1.2.1.1.1.0 = STRING: \"fresh\"\n");
    snmp_sim_file_end_write(TMP "/up/new.walk");
    CHECK(get_s("new", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "fresh"));
    snmp_sim_deinit();
}

/* Audit M7: begin_write never waits for a running build (it runs in the writer's task); the
 * build stops, nothing it read is installed, and the uploaded file is indexed afterwards. */
static bool wait_value(const char *ds, const char *oid, const char *want, double max_ms)
{
    snmp_sim_value_t v;
    double t0 = now_us();
    while ((now_us() - t0) / 1000 < max_ms) {
        if (get_s(ds, oid, &v) == SNMP_SIM_OK && val_str(&v, want)) return true;
        usleep(20000);
    }
    return false;
}

static void test_upload_during_build(void)
{
    setup_dir("ub");
    snmp_sim_config_t c = cfg_for("ub", true);
    for (int round = 0; round < 2; round++) {
        /* round 0: the upload is still running when the build stops; round 1: it has ended */
        gen_file(TMP "/ub/u.snmprec", SNMP_SIM_FMT_SNMPREC, 20, 20000);
        snmp_sim_init(&c);
        CHECK_EQ(snmp_sim_reindex("u", false), SNMP_SIM_OK);
        usleep(100000); /* the worker is indexing 400k records now */
        snmp_sim_info_t in;
        snmp_sim_info("u", &in);
        CHECK(in.reindexing);
        double t0 = now_us();
        snmp_sim_file_begin_write(TMP "/ub/u.snmprec");
        double dt = (now_us() - t0) / 1000;
        printf("  upload during build (round %d): begin_write took %.2f ms\n", round, dt);
        CHECK(dt < 50);
        write_text(TMP "/ub/u.snmprec", "1.3.6.1.2.1.1.1.0|4|uploaded\n");
        if (round == 0) {
            usleep(300000);
            snmp_sim_value_t v;
            CHECK_EQ(get_s("u", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_ERR_NOT_READY); /* held */
        }
        snmp_sim_file_end_write(TMP "/ub/u.snmprec");
        CHECK(wait_value("u", "1.3.6.1.2.1.1.1.0", "uploaded", 10000));
        snmp_sim_info("u", &in);
        CHECK_EQ(in.oid_count, 1);
        CHECK_EQ(in.errors, 0);
        CHECK(!in.reindexing);
        snmp_sim_deinit();
    }
}

/* Files with CRLF line endings, including a Hex-STRING continued on the next line. */
static void test_crlf(void)
{
    setup_dir("crlf");
    write_text(TMP "/crlf/w.walk",
               ".1.3.6.1.2.1.1.1.0 = STRING: \"dos\"\r\n"
               ".1.3.6.1.2.1.1.2.0 = Hex-STRING: 00 01 02 03 04 05 06 07 08 09 0A 0B 0C 0D 0E 0F \r\n"
               "10 \r\n"
               ".1.3.6.1.2.1.1.7.0 = INTEGER: 5\r\n");
    write_text(TMP "/crlf/r.snmprec", "1.3.6.1.2.1.1.1.0|4|dos\r\n1.3.6.1.2.1.1.2.0|2|9\r\n");
    snmp_sim_config_t c = cfg_for("crlf", false);
    snmp_sim_init(&c);
    snmp_sim_value_t v;
    CHECK_EQ(get_s("w", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "dos"));
    CHECK_EQ(get_s("w", "1.3.6.1.2.1.1.2.0", &v), SNMP_SIM_OK);
    CHECK(val_hex(&v, SNMP_SIM_T_OCTETS, "000102030405060708090a0b0c0d0e0f10"));
    CHECK_EQ(get_s("w", "1.3.6.1.2.1.1.7.0", &v), SNMP_SIM_OK);
    CHECK(v.v.i32 == 5);
    CHECK_EQ(get_s("r", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    CHECK(val_str(&v, "dos"));
    CHECK_EQ(get_s("r", "1.3.6.1.2.1.1.2.0", &v), SNMP_SIM_OK);
    CHECK(v.v.i32 == 9);
    snmp_sim_deinit();
}

/* ------------------------------------------------------------------ */

/* Walk state for seq_cb: the next expected generated cell (column c, row r), items seen, mismatch. */
typedef struct { uint32_t c, r, cols, rows; uint32_t n; bool bad; } seq_ctx_t;

/* Checks each walked record against the gen_oid()/gen_value() sequence. */
static bool seq_cb(void *ctx, const uint32_t *oid, size_t ol, const snmp_sim_value_t *val, const char *raw, size_t rl)
{
    (void)raw; (void)rl;
    seq_ctx_t *s = ctx;
    uint32_t eo[16];
    size_t en;
    snmp_sim_value_t ev;
    gen_oid(s->c, s->r, eo, &en);
    gen_value(s->c, s->r, &ev);
    if (ol != en || memcmp(oid, eo, en * 4) != 0 || !value_eq(val, &ev)) {
        if (!s->bad) fprintf(stderr, "  sequence mismatch at item %u (col %u row %u)\n", s->n, s->c, s->r);
        s->bad = true;
    }
    s->n++;
    if (++s->r > s->rows) { s->r = 1; s->c++; }
    return true;
}

/* 100k OIDs: walk back through GETNEXT gives the identical sequence, full and sparse. */
static void test_roundtrip_100k(snmp_sim_format_t fmt, bool sparse)
{
    const uint32_t cols = 20, rows = 5000;
    setup_dir("big");
    const char *path = fmt == SNMP_SIM_FMT_WALK ? TMP "/big/big.walk" : TMP "/big/big.snmprec";
    gen_file(path, fmt, cols, rows);
    snmp_sim_config_t c = cfg_for("big", false);
    if (sparse) c.index_budget = 200 * 1024;
    snmp_sim_init(&c);
    /* walk via snmp_sim_getnext (the agent path) */
    seq_ctx_t s = {1, 1, cols, rows, 0, false};
    uint32_t cur[SNMP_SIM_OID_MAX], nx[SNMP_SIM_OID_MAX];
    size_t cl = 0, nl;
    snmp_sim_value_t v;
    double t0 = now_us();
    while (snmp_sim_getnext("big", cur, cl, nx, &nl, &v) == SNMP_SIM_OK) {
        seq_cb(&s, nx, nl, &v, NULL, 0);
        memcpy(cur, nx, nl * 4);
        cl = nl;
    }
    double dt = now_us() - t0;
    CHECK(!s.bad);
    CHECK_EQ(s.n, cols * rows);
    snmp_sim_info_t in;
    snmp_sim_info("big", &in);
    CHECK_EQ(in.oid_count, cols * rows);
    CHECK_EQ(in.index_mode, sparse ? SNMP_SIM_IDX_SPARSE : SNMP_SIM_IDX_FULL);
    printf("  100k %s %s: %u OIDs, index %u B (%.1f B/OID), build %u ms, walk %.0f ms (sanitizer build)\n",
           fmt == SNMP_SIM_FMT_WALK ? "walk" : "snmprec", sparse ? "sparse" : "full", in.oid_count,
           in.index_bytes, (double)in.index_bytes / in.oid_count, in.index_ms, dt / 1000);
    /* and via the pinned management walk */
    seq_ctx_t s2 = {1, 1, cols, rows, 0, false};
    uint32_t cnt;
    CHECK_EQ(snmp_sim_walk("big", NULL, 0, UINT32_MAX, seq_cb, &s2, &cnt), SNMP_SIM_OK);
    CHECK(!s2.bad);
    CHECK_EQ(cnt, cols * rows);
    /* random GETs */
    for (int i = 0; i < 2000; i++) {
        uint32_t cc = 1 + (uint32_t)rand() % cols, rr = 1 + (uint32_t)rand() % rows;
        uint32_t o[16];
        size_t n;
        snmp_sim_value_t ev;
        gen_oid(cc, rr, o, &n);
        gen_value(cc, rr, &ev);
        CHECK(snmp_sim_get("big", o, n, &v) == SNMP_SIM_OK && value_eq(&v, &ev));
        o[11] = 99; /* not present */
        if (snmp_sim_get("big", o, n, &v) != SNMP_SIM_ERR_NO_SUCH_OBJECT) { CHECK(false); break; }
    }
    snmp_sim_deinit();
}

/* Unsorted input with duplicate OIDs: served in OID order, later duplicate wins. */
static void test_unsorted_dups(void)
{
    setup_dir("uns");
    /* shuffled rows with duplicates; the later duplicate carries value 2 */
    FILE *f = fopen(TMP "/uns/u.snmprec", "wb");
    const int N = 3000;
    int *perm = malloc(sizeof(int) * N);
    for (int i = 0; i < N; i++) perm[i] = i;
    srand(3);
    for (int i = N - 1; i > 0; i--) { int j = rand() % (i + 1); int t = perm[i]; perm[i] = perm[j]; perm[j] = t; }
    for (int i = 0; i < N; i++) fprintf(f, "1.3.6.1.4.1.5.%d.0|2|%d\n", perm[i], perm[i] % 10 == 0 ? 1 : 0);
    for (int i = 0; i < N; i += 10) fprintf(f, "1.3.6.1.4.1.5.%d.0|2|2\n", i);
    fclose(f);
    free(perm);
    snmp_sim_config_t c = cfg_for("uns", false);
    snmp_sim_init(&c);
    uint32_t cur[SNMP_SIM_OID_MAX], nx[SNMP_SIM_OID_MAX];
    size_t cl = 0, nl;
    snmp_sim_value_t v;
    int k = 0;
    bool ok = true;
    while (snmp_sim_getnext("u", cur, cl, nx, &nl, &v) == SNMP_SIM_OK) {
        if (nl != 9 || nx[7] != (uint32_t)k || v.v.i32 != (k % 10 == 0 ? 2 : 0)) ok = false;
        memcpy(cur, nx, nl * 4);
        cl = nl;
        k++;
    }
    CHECK(ok);
    CHECK_EQ(k, N);
    snmp_sim_info_t in;
    snmp_sim_info("u", &in);
    CHECK_EQ(in.duplicates, N / 10);
    CHECK(has_msg("u", 0, "not sorted"));
    snmp_sim_deinit();

    /* unsorted and over budget: error with a hint */
    c.index_budget = 4096;
    snmp_sim_init(&c);
    uint32_t o[9];
    size_t n = oidp("1.3.6.1.4.1.5.1.0", o);
    CHECK_EQ(snmp_sim_get("u", o, n, &v), SNMP_SIM_ERR_NOT_READY);
    snmp_sim_info("u", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_ERROR);
    CHECK(has_msg("u", 0, "sort it by OID"));
    snmp_sim_deinit();

    /* sorted with duplicates in sparse mode: later wins, GETNEXT skips the duplicates */
    f = fopen(TMP "/uns/u.snmprec", "wb");
    for (int i = 0; i < N; i++) {
        fprintf(f, "1.3.6.1.4.1.5.%d.0|2|0\n", i);
        if (i % 7 == 0) fprintf(f, "1.3.6.1.4.1.5.%d.0|2|7\n", i);
    }
    fclose(f);
    c.index_budget = 8192;
    snmp_sim_init(&c);
    cl = 0;
    k = 0;
    ok = true;
    while (snmp_sim_getnext("u", cur, cl, nx, &nl, &v) == SNMP_SIM_OK) {
        if (nx[7] != (uint32_t)k || v.v.i32 != (k % 7 == 0 ? 7 : 0)) ok = false;
        memcpy(cur, nx, nl * 4);
        cl = nl;
        k++;
    }
    CHECK(ok);
    CHECK_EQ(k, N);
    for (int i = 0; i < N; i += 13) {
        char t[64];
        snprintf(t, sizeof t, "1.3.6.1.4.1.5.%d.0", i);
        CHECK(get_s("u", t, &v) == SNMP_SIM_OK && v.v.i32 == (i % 7 == 0 ? 7 : 0));
    }
    snmp_sim_info("u", &in);
    CHECK_EQ(in.index_mode, SNMP_SIM_IDX_SPARSE);
    CHECK_EQ(in.oid_count, N);
    CHECK_EQ(in.duplicates, (N + 6) / 7);
    snmp_sim_deinit();
}

/* ------------------------------------------------------------------ */

/* Edits held in the overlay (change, delete, add past the end), then saved into the file in the
 * dataset's own format; run for both formats with full and sparse indexes. */
static void test_overlay_save(snmp_sim_format_t fmt, bool sparse)
{
    setup_dir("ov");
    const char *file = fmt == SNMP_SIM_FMT_WALK ? TMP "/ov/d.walk" : TMP "/ov/d.snmprec";
    if (fmt == SNMP_SIM_FMT_WALK) sh("cp %s/device.walk %s", FIX, file);
    else sh("cp %s/device.snmprec %s", FIX, file);
    if (sparse) {
        /* sparse needs a sorted file: use a generated one */
        gen_file(file, fmt, 4, 400);
    }
    snmp_sim_config_t c = cfg_for("ov", false);
    if (sparse) c.index_budget = 2048;
    snmp_sim_init(&c);
    snmp_sim_info_t in;
    snmp_sim_value_t v, nv;
    uint32_t o[SNMP_SIM_OID_MAX], o2[SNMP_SIM_OID_MAX], o3[SNMP_SIM_OID_MAX];
    size_t n, n2, n3;
    if (sparse) {
        gen_oid(2, 10, o, &n);   /* existing: change */
        gen_oid(3, 20, o2, &n2); /* existing: delete */
        gen_oid(5, 1, o3, &n3);  /* new, past the end */
    } else {
        n = oidp("1.3.6.1.2.1.1.5.0", o);
        n2 = oidp("1.3.6.1.2.1.2.2.1.6.1", o2);
        n3 = oidp("1.3.6.1.2.1.1.5.1", o3);
    }
    uint32_t before_count;
    snmp_sim_get("d", o, n, &v); /* index it */
    snmp_sim_info("d", &in);
    before_count = in.oid_count;
    CHECK_EQ(in.index_mode, sparse ? SNMP_SIM_IDX_SPARSE : SNMP_SIM_IDX_FULL);

    snmp_sim_value_from_text("s", "edited \"name\"", &nv);
    CHECK_EQ(snmp_sim_edit_set("d", o, n, &nv), SNMP_SIM_OK);
    CHECK_EQ(snmp_sim_edit_delete("d", o2, n2), SNMP_SIM_OK);
    CHECK_EQ(snmp_sim_edit_delete("d", o2, n2), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    snmp_sim_value_t gv;
    snmp_sim_value_from_text("g", "77", &gv);
    CHECK_EQ(snmp_sim_edit_set("d", o3, n3, &gv), SNMP_SIM_OK);
    CHECK(snmp_sim_get("d", o, n, &v) == SNMP_SIM_OK && value_eq(&v, &nv));
    CHECK_EQ(snmp_sim_get("d", o2, n2, &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    CHECK(snmp_sim_get("d", o3, n3, &v) == SNMP_SIM_OK && value_eq(&v, &gv));
    /* GETNEXT skips the deleted OID */
    uint32_t prev[SNMP_SIM_OID_MAX], nx[SNMP_SIM_OID_MAX];
    size_t pl = n2, nl;
    memcpy(prev, o2, n2 * 4);
    prev[pl - 1]--; /* a predecessor of o2 */
    CHECK_EQ(snmp_sim_getnext("d", prev, pl, nx, &nl, &v), SNMP_SIM_OK);
    CHECK(!(nl == n2 && memcmp(nx, o2, n2 * 4) == 0));
    snmp_sim_info("d", &in);
    CHECK_EQ(in.overlay_count, 3);

    /* walk count reflects edits */
    uint32_t cnt;
    snmp_sim_walk("d", NULL, 0, UINT32_MAX, count_cb, NULL, &cnt);
    CHECK_EQ(cnt, before_count); /* -1 deleted, +1 added */

    size_t len0;
    char *orig = read_all(file, &len0);
    CHECK_EQ(snmp_sim_save("d"), SNMP_SIM_OK);
    snmp_sim_info("d", &in);
    CHECK_EQ(in.overlay_count, 0);
    CHECK_EQ(in.oid_count, before_count);
    CHECK_EQ(in.state, SNMP_SIM_ST_READY);
    CHECK(snmp_sim_get("d", o, n, &v) == SNMP_SIM_OK && value_eq(&v, &nv));
    CHECK_EQ(snmp_sim_get("d", o2, n2, &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    CHECK(snmp_sim_get("d", o3, n3, &v) == SNMP_SIM_OK && value_eq(&v, &gv));
    char *saved = read_all(file, NULL);
    struct stat st;
    CHECK(stat(TMP "/ov/d.walk.tmp", &st) != 0 && stat(TMP "/ov/d.snmprec.tmp", &st) != 0);
    if (fmt == SNMP_SIM_FMT_WALK) {
        CHECK(strstr(saved, " = STRING: \"edited \\\"name\\\"\"\n") != NULL);
        CHECK(strstr(saved, " = Gauge32: 77\n") != NULL);
        if (!sparse) {
            /* untouched records are copied verbatim (multi-line string, enum labels) */
            CHECK(strstr(saved, ".1.3.6.1.2.1.2.2.1.8.1 = INTEGER: up(1)\n") != NULL);
            CHECK(strstr(saved, "line two\n.1.3.6.1.2.1.1.5.0 = STRING: not a record, inside the string\nlast line\"\n") != NULL);
            CHECK(strstr(saved, "Hex-STRING: 00 1A 2B 3C 4D 5E \n") == NULL); /* deleted */
        }
    } else {
        CHECK(strstr(saved, "|4|edited \"name\"\n") != NULL);
        CHECK(strstr(saved, "|66|77\n") != NULL);
        if (!sparse) CHECK(strstr(saved, "1.3.6.1.2.1.1.8.0|67:numeric|rate=100,initial=42\n") != NULL);
    }
    free(orig);
    free(saved);

    /* re-open from scratch: the saved file alone gives the same data */
    snmp_sim_deinit();
    snmp_sim_init(&c);
    CHECK(snmp_sim_get("d", o, n, &v) == SNMP_SIM_OK && value_eq(&v, &nv));
    CHECK_EQ(snmp_sim_get("d", o2, n2, &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    CHECK(snmp_sim_get("d", o3, n3, &v) == SNMP_SIM_OK && value_eq(&v, &gv));

    /* discard */
    snmp_sim_value_from_text("s", "temporary", &v);
    snmp_sim_edit_set("d", o, n, &v);
    CHECK_EQ(snmp_sim_discard("d"), SNMP_SIM_OK);
    CHECK(snmp_sim_get("d", o, n, &v) == SNMP_SIM_OK && value_eq(&v, &nv));
    snmp_sim_deinit();
}

/* Unsaved edits while the file is replaced externally: conflict flag, overlay kept on the new file,
 * resolved by save (merge) or discard; the simulator's own save is not seen as an external change. */
static void test_conflict(void)
{
    setup_dir("cf");
    write_text(TMP "/cf/c.snmprec", "1.3.6.1.2.1.1.1.0|4|one\n1.3.6.1.2.1.1.5.0|4|name\n");
    snmp_sim_config_t c = cfg_for("cf", false);
    snmp_sim_init(&c);
    snmp_sim_value_t v, nv;
    CHECK_EQ(get_s("c", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    uint32_t o[16];
    size_t n = oidp("1.3.6.1.2.1.1.5.0", o);
    snmp_sim_value_from_text("s", "edited", &nv);
    snmp_sim_edit_set("c", o, n, &nv);
    /* someone uploads a new file (different size) */
    write_text(TMP "/cf/c.snmprec", "1.3.6.1.2.1.1.1.0|4|two!\n1.3.6.1.2.1.1.5.0|4|name\n1.3.6.1.2.1.1.6.0|4|room\n");
    snmp_sim_poll(); /* watcher: detects the change, re-indexes (sync mode) */
    snmp_sim_info_t in;
    snmp_sim_info("c", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_CONFLICT);
    CHECK(in.conflict);
    CHECK_EQ(in.oid_count, 3);
    CHECK(get_s("c", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "two!")); /* new file */
    CHECK(get_s("c", "1.3.6.1.2.1.1.5.0", &v) == SNMP_SIM_OK && val_str(&v, "edited")); /* overlay kept */
    /* save merges the overlay into the new file */
    CHECK_EQ(snmp_sim_save("c"), SNMP_SIM_OK);
    snmp_sim_info("c", &in);
    CHECK(!in.conflict && in.state == SNMP_SIM_ST_READY);
    char *t = read_all(TMP "/cf/c.snmprec", NULL);
    CHECK(strcmp(t, "1.3.6.1.2.1.1.1.0|4|two!\n1.3.6.1.2.1.1.5.0|4|edited\n1.3.6.1.2.1.1.6.0|4|room\n") == 0);
    free(t);
    /* our own save must not look like an external change */
    snmp_sim_poll();
    snmp_sim_info("c", &in);
    CHECK(!in.conflict && !in.reindexing);
    /* conflict resolved by discard */
    snmp_sim_edit_set("c", o, n, &nv);
    write_text(TMP "/cf/c.snmprec", "1.3.6.1.2.1.1.1.0|4|three\n");
    snmp_sim_poll();
    snmp_sim_info("c", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_CONFLICT);
    CHECK_EQ(snmp_sim_discard("c"), SNMP_SIM_OK);
    snmp_sim_info("c", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_READY);
    CHECK_EQ(get_s("c", "1.3.6.1.2.1.1.5.0", &v), SNMP_SIM_ERR_NO_SUCH_OBJECT);
    snmp_sim_deinit();
}

/* snmp_sim_save_async (MCP snmp_sim_save): the save runs in the worker, the caller waits at most
 * wait_ms; a conflict (file replaced while edits exist) is merged by a re-index in the worker
 * itself, which must not wait for its own queue. */
static void wait_saved(const char *ds, snmp_sim_info_t *in)
{
    for (int i = 0; i < 500; i++) {
        snmp_sim_info(ds, in);
        if (!in->saving) return;
        usleep(10000);
    }
}

static void test_save_async(void)
{
    setup_dir("sa");
    write_text(TMP "/sa/a.snmprec", "1.3.6.1.2.1.1.1.0|4|one\n1.3.6.1.2.1.1.5.0|4|name\n");
    snmp_sim_config_t c = cfg_for("sa", true);
    snmp_sim_init(&c);
    snmp_sim_value_t v, nv;
    CHECK(wait_value("a", "1.3.6.1.2.1.1.1.0", "one", 5000));
    uint32_t o[16];
    size_t n = oidp("1.3.6.1.2.1.1.5.0", o);
    snmp_sim_value_from_text("s", "edited", &nv);
    snmp_sim_info_t in;
    snmp_sim_info("a", &in);
    CHECK(!in.saving && in.last_save == -1);
    /* within the wait: the result at once */
    CHECK_EQ(snmp_sim_edit_set("a", o, n, &nv), SNMP_SIM_OK);
    bool pending = true;
    CHECK_EQ(snmp_sim_save_async("a", 5000, &pending), SNMP_SIM_OK);
    CHECK(!pending);
    snmp_sim_info("a", &in);
    CHECK(!in.saving && in.last_save == SNMP_SIM_OK && in.overlay_count == 0);
    char *t = read_all(TMP "/sa/a.snmprec", NULL);
    CHECK(t && strcmp(t, "1.3.6.1.2.1.1.1.0|4|one\n1.3.6.1.2.1.1.5.0|4|edited\n") == 0);
    free(t);
    /* conflict merged in the worker; wait 0: pending, a second save is busy until it ends */
    snmp_sim_value_from_text("s", "again", &nv);
    CHECK_EQ(snmp_sim_edit_set("a", o, n, &nv), SNMP_SIM_OK);
    usleep(1100000);   /* a different mtime second as well as a different size */
    write_text(TMP "/sa/a.snmprec", "1.3.6.1.2.1.1.1.0|4|two!\n1.3.6.1.2.1.1.5.0|4|name\n1.3.6.1.2.1.1.6.0|4|room\n");
    double t0 = now_us();
    CHECK_EQ(snmp_sim_save_async("a", 0, &pending), SNMP_SIM_OK);
    CHECK((now_us() - t0) / 1000 < 50);
    if (pending) {
        snmp_sim_info("a", &in);
        bool busy = snmp_sim_save_async("a", 0, &pending) == SNMP_SIM_ERR_BUSY;
        snmp_sim_info_t in2;
        snmp_sim_info("a", &in2);
        CHECK(busy || !in2.saving);   /* busy unless it finished in between */
    }
    wait_saved("a", &in);
    CHECK(!in.saving && in.last_save == SNMP_SIM_OK && in.overlay_count == 0 && !in.conflict);
    t = read_all(TMP "/sa/a.snmprec", NULL);
    CHECK(t && strcmp(t, "1.3.6.1.2.1.1.1.0|4|two!\n1.3.6.1.2.1.1.5.0|4|again\n1.3.6.1.2.1.1.6.0|4|room\n") == 0);
    free(t);
    CHECK(get_s("a", "1.3.6.1.2.1.1.6.0", &v) == SNMP_SIM_OK && val_str(&v, "room"));
    CHECK_EQ(snmp_sim_save_async("nope", 100, &pending), SNMP_SIM_ERR_NO_DATASET);
    snmp_sim_deinit();
}

/* audit M13: all overlays together stay under overlay_budget bytes */
static void test_overlay_budget(void)
{
    setup_dir("ob");
    write_text(TMP "/ob/a.snmprec", "1.3.6.1.2.1.1.1.0|4|one\n");
    write_text(TMP "/ob/b.snmprec", "1.3.6.1.2.1.1.1.0|4|two\n");
    snmp_sim_config_t c = cfg_for("ob", false);
    c.overlay_budget = 8 * 1024;
    snmp_sim_init(&c);
    snmp_sim_value_t v, big;
    CHECK_EQ(get_s("a", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    CHECK_EQ(get_s("b", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    char text[1001];
    memset(text, 'x', 1000);
    text[1000] = 0;
    snmp_sim_value_from_text("s", text, &big);
    uint32_t o[16];
    size_t n = oidp("1.3.6.1.4.1.99999.1.1", o);
    int ok_a = 0, ok_b = 0;
    snmp_sim_err_t e = SNMP_SIM_OK;
    for (uint32_t i = 1; i <= 20 && e == SNMP_SIM_OK; i++) {   /* the two datasets share the budget */
        o[n - 1] = i;
        e = snmp_sim_edit_set(i & 1 ? "a" : "b", o, n, &big);
        if (e == SNMP_SIM_OK && (i & 1)) ok_a++;
        else if (e == SNMP_SIM_OK) ok_b++;
    }
    CHECK_EQ(e, SNMP_SIM_ERR_NO_MEM);
    CHECK(ok_a + ok_b >= 4 && ok_a + ok_b <= 8);
    CHECK_EQ(snmp_sim_discard("a"), SNMP_SIM_OK);
    o[n - 1] = 99;
    CHECK_EQ(snmp_sim_edit_set("b", o, n, &big), SNMP_SIM_OK);   /* freed budget is usable again */
    CHECK_EQ(snmp_sim_discard("b"), SNMP_SIM_OK);
    snmp_sim_deinit();
}

/* SNMP SET checks (writable, type, no creation), live sysUpTime, sidecar settings, .tmp recovery. */
static void test_snmp_set_and_uptime(void)
{
    setup_dir("set");
    write_text(TMP "/set/s.snmprec", "1.3.6.1.2.1.1.3.0|67|100\n1.3.6.1.2.1.1.5.0|4|name\n1.3.6.1.2.1.1.7.0|2|72\n");
    snmp_sim_config_t c = cfg_for("set", false);
    snmp_sim_init(&c);
    uint32_t o[16];
    size_t n = oidp("1.3.6.1.2.1.1.5.0", o);
    snmp_sim_value_t v, s;
    snmp_sim_value_from_text("s", "new", &s);
    CHECK_EQ(snmp_sim_set_test("s", o, n, &s), SNMP_SIM_ERR_NOT_WRITABLE);
    CHECK_EQ(snmp_sim_configure("s", -1, 1, -1, "lab \"switch\""), SNMP_SIM_OK);
    char *j = read_all(TMP "/set/s.json", NULL);
    CHECK(j && strstr(j, "\"writable\": true") && strstr(j, "lab \\\"switch\\\""));
    free(j);
    CHECK_EQ(snmp_sim_set_test("s", o, n, &s), SNMP_SIM_OK);
    snmp_sim_value_t i;
    snmp_sim_value_from_text("i", "5", &i);
    CHECK_EQ(snmp_sim_set_test("s", o, n, &i), SNMP_SIM_ERR_WRONG_TYPE);
    uint32_t o2[16];
    size_t n2 = oidp("1.3.6.1.2.1.1.99.0", o2);
    CHECK_EQ(snmp_sim_set("s", o2, n2, &s), SNMP_SIM_ERR_NO_CREATION);
    CHECK_EQ(snmp_sim_set("s", o, n, &s), SNMP_SIM_OK);
    CHECK(snmp_sim_get("s", o, n, &v) == SNMP_SIM_OK && val_str(&v, "new"));
    /* live uptime, on getnext too */
    CHECK(get_s("s", "1.3.6.1.2.1.1.3.0", &v) == SNMP_SIM_OK && v.v.u32 == 4242);
    uint32_t p[16], nx[16];
    size_t pn = oidp("1.3.6.1.2.1.1.2", p), nl;
    CHECK(snmp_sim_getnext("s", p, pn, nx, &nl, &v) == SNMP_SIM_OK && v.v.u32 == 4242);
    snmp_sim_configure("s", -1, -1, 0, NULL);
    CHECK(get_s("s", "1.3.6.1.2.1.1.3.0", &v) == SNMP_SIM_OK && v.v.u32 == 100);
    /* sidecar re-read after re-init; disabled dataset is not served */
    snmp_sim_configure("s", 0, -1, -1, NULL);
    snmp_sim_deinit();
    snmp_sim_init(&c);
    snmp_sim_info_t in;
    snmp_sim_info("s", &in);
    CHECK(!in.enabled && in.writable && !in.live_uptime && strcmp(in.description, "lab \"switch\"") == 0);
    CHECK(!snmp_sim_exists("s"));
    CHECK_EQ(get_s("s", "1.3.6.1.2.1.1.5.0", &v), SNMP_SIM_ERR_DISABLED);
    snmp_sim_deinit();
}

/* Dataset discovery: valid/invalid file names, community handling, card removal, removed files. */
static void test_discovery(void)
{
    setup_dir("disc");
    write_text(TMP "/disc/public.snmprec", "1.3.6.1.2.1.1.1.0|4|x\n");
    write_text(TMP "/disc/bad name.snmprec", "1.3.6.1.2.1.1.1.0|4|x\n");
    write_text(TMP "/disc/abcdefghijabcdefghijabcdefghijabc.walk", ".1.3.6.1.2.1.1.1.0 = STRING: x\n");
    write_text(TMP "/disc/both.snmprec", "1.3.6.1.2.1.1.1.0|4|from-snmprec\n");
    write_text(TMP "/disc/both.walk", ".1.3.6.1.2.1.1.1.0 = STRING: from-walk\n");
    write_text(TMP "/disc/UPPER.WALK", ".1.3.6.1.2.1.1.1.0 = STRING: up\n");
    write_text(TMP "/disc/notes.txt", "ignored\n");
    write_text(TMP "/disc/side.snmprec", "1.3.6.1.2.1.1.1.0|4|x\n");
    write_text(TMP "/disc/side.json", "{ \"enabled\": true, \"writable\": true, \"live_uptime\": false,\n \"description\": \"UPS \\\"lab\\\"\" }\n");
    /* an interrupted save left only the .tmp: recovered */
    write_text(TMP "/disc/rec.snmprec.tmp", "1.3.6.1.2.1.1.1.0|4|recovered\n");
    snmp_sim_config_t c = cfg_for("disc", false);
    snmp_sim_init(&c);
    snmp_sim_info_t in[SNMP_SIM_MAX_DATASETS];
    size_t n = snmp_sim_list(in, SNMP_SIM_MAX_DATASETS);
    CHECK_EQ(n, 5); /* public, both, UPPER, side, rec */
    snmp_sim_value_t v;
    CHECK(!snmp_sim_exists("public"));
    CHECK_EQ(get_s("public", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_ERR_NO_DATASET);
    snmp_sim_info_t i1;
    CHECK_EQ(snmp_sim_info("public", &i1), SNMP_SIM_OK);
    CHECK(i1.flagged);
    CHECK(get_s("both", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "from-snmprec"));
    snmp_sim_info("both", &i1);
    CHECK(i1.both_formats && i1.format == SNMP_SIM_FMT_SNMPREC);
    CHECK(get_s("UPPER", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "up"));
    snmp_sim_info("side", &i1);
    CHECK(i1.enabled && i1.writable && !i1.live_uptime && strcmp(i1.description, "UPS \"lab\"") == 0);
    CHECK(get_s("rec", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "recovered"));
    /* the real community changes: public becomes a dataset */
    snmp_sim_set_real_community("private");
    CHECK(snmp_sim_exists("public"));
    CHECK_EQ(get_s("public", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_OK);
    /* SD card removed, then back */
    snmp_sim_set_storage_available(false);
    CHECK(!snmp_sim_exists("both"));
    CHECK_EQ(get_s("both", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_ERR_NO_DATASET);
    snmp_sim_set_storage_available(true);
    CHECK(get_s("both", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK);
    /* file removed */
    sh("rm %s/disc/side.snmprec", TMP);
    snmp_sim_poll();
    CHECK_EQ(get_s("side", "1.3.6.1.2.1.1.1.0", &v), SNMP_SIM_ERR_NO_DATASET);
    CHECK_EQ(snmp_sim_list(in, SNMP_SIM_MAX_DATASETS), 4);
    snmp_sim_deinit();
}

/* index_budget: least recently used datasets fall back to sparse indexes or are evicted after
 * evict_idle_ms; more datasets than max_open_files are reopened on demand. */
static void test_lru(void)
{
    setup_dir("lru");
    gen_file(TMP "/lru/a.snmprec", SNMP_SIM_FMT_SNMPREC, 4, 1000);
    gen_file(TMP "/lru/b.snmprec", SNMP_SIM_FMT_SNMPREC, 4, 1000);
    snmp_sim_config_t c = cfg_for("lru", false);
    c.index_budget = 130 * 1024; /* one full index (~4000 * 24 B) fits, two do not */
    snmp_sim_init(&c);
    uint32_t o[16];
    size_t n;
    snmp_sim_value_t v;
    gen_oid(1, 1, o, &n);
    CHECK_EQ(snmp_sim_get("a", o, n, &v), SNMP_SIM_OK);
    CHECK_EQ(snmp_sim_get("b", o, n, &v), SNMP_SIM_OK); /* a was just used: b goes sparse */
    snmp_sim_info_t ia, ib;
    snmp_sim_info("a", &ia);
    snmp_sim_info("b", &ib);
    CHECK_EQ(ia.index_mode, SNMP_SIM_IDX_FULL);
    CHECK_EQ(ib.index_mode, SNMP_SIM_IDX_SPARSE);
    printf("  lru: a full %u B, b sparse %u B\n", ia.index_bytes, ib.index_bytes);
    /* a idle for longer than evict_idle_ms: re-indexing b drops a (LRU) and b gets a full index */
    ssp_test_clock_offset_ms += c.evict_idle_ms + 1000;
    snmp_sim_reindex("b", true);
    snmp_sim_info("a", &ia);
    snmp_sim_info("b", &ib);
    CHECK_EQ(ia.state, SNMP_SIM_ST_IDLE);
    CHECK_EQ(ia.index_mode, SNMP_SIM_IDX_NONE);
    CHECK_EQ(ib.index_mode, SNMP_SIM_IDX_FULL);
    /* a comes back on use */
    CHECK_EQ(snmp_sim_get("a", o, n, &v), SNMP_SIM_OK);
    snmp_sim_deinit();

    /* more datasets than open file handles: files are reopened on demand */
    setup_dir("fh");
    for (int i = 0; i < 6; i++) {
        char p[128];
        snprintf(p, sizeof p, TMP "/fh/d%d.snmprec", i);
        gen_file(p, SNMP_SIM_FMT_SNMPREC, 2, 50);
    }
    c = cfg_for("fh", false);
    c.max_open_files = 2;
    c.cache_size = 4 * 4096; /* tiny cache: force file reads */
    snmp_sim_init(&c);
    bool ok = true;
    for (int round = 0; round < 3; round++) {
        for (int i = 0; i < 6; i++) {
            char nm[16];
            snprintf(nm, sizeof nm, "d%d", i);
            for (uint32_t r = 1; r <= 50; r += 7) {
                snmp_sim_value_t ev;
                gen_oid(2, r, o, &n);
                gen_value(2, r, &ev);
                if (snmp_sim_get(nm, o, n, &v) != SNMP_SIM_OK || !value_eq(&v, &ev)) ok = false;
            }
        }
    }
    CHECK(ok);
    /* a file replaced while its handle was closed: detected as stale, re-indexed */
    write_text(TMP "/fh/d0.snmprec", "1.3.6.1.2.1.1.1.0|4|replaced while closed\n");
    CHECK_EQ(get_s("d0", "1.3.6.1.4.1.99999.2.1.2.1.1", &v), SNMP_SIM_ERR_NOT_READY);
    snmp_sim_poll();
    CHECK(get_s("d0", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "replaced while closed"));
    snmp_sim_deinit();
}

/* Change detection with the background worker: rate limit and atomic swap. */
static void test_change_detection(void)
{
    setup_dir("chg");
    write_text(TMP "/chg/x.snmprec", "1.3.6.1.2.1.1.1.0|4|old\n");
    snmp_sim_config_t c = cfg_for("chg", true);
    snmp_sim_init(&c);
    snmp_sim_value_t v;
    CHECK(get_s("x", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK && val_str(&v, "old"));
    write_text(TMP "/chg/x.snmprec", "1.3.6.1.2.1.1.1.0|4|new value\n");
    /* within the 1 s rate limit: no stat, old index */
    CHECK(get_s("x", "1.3.6.1.2.1.1.1.0", &v) == SNMP_SIM_OK);
    ssp_test_clock_offset_ms += 1100;
    get_s("x", "1.3.6.1.2.1.1.1.0", &v); /* stat now: change seen, background re-index queued */
    bool seen = false;
    for (int i = 0; i < 400 && !seen; i++) {
        snmp_sim_err_t e = get_s("x", "1.3.6.1.2.1.1.1.0", &v);
        CHECK(e == SNMP_SIM_OK); /* old index keeps serving: never an error */
        seen = val_str(&v, "new value");
        if (!seen) usleep(5000);
    }
    CHECK(seen);
    snmp_sim_deinit();

    /* first index: lookups wait for it */
    setup_dir("chg2");
    gen_file(TMP "/chg2/y.walk", SNMP_SIM_FMT_WALK, 10, 3000);
    c = cfg_for("chg2", true);
    snmp_sim_init(&c);
    uint32_t o[16];
    size_t n;
    gen_oid(10, 3000, o, &n);
    snmp_sim_info_t in;
    snmp_sim_info("y", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_IDLE);
    CHECK_EQ(snmp_sim_prepare("y"), SNMP_SIM_OK); /* waits for the first index */
    snmp_sim_info("y", &in);
    CHECK_EQ(in.state, SNMP_SIM_ST_READY);
    CHECK_EQ(snmp_sim_get("y", o, n, &v), SNMP_SIM_OK);
    CHECK_EQ(snmp_sim_prepare("nope"), SNMP_SIM_ERR_NO_DATASET);
    snmp_sim_deinit();
}

/* Walk state for replace_cb: records seen, whether the file was replaced, mismatches. */
typedef struct { int n; bool replaced; uint32_t bad; } rw_ctx_t;

/* Verifies the walk keeps returning the old file's records after the file is replaced mid-walk. */
static bool replace_cb(void *ctx, const uint32_t *oid, size_t ol, const snmp_sim_value_t *val, const char *raw, size_t rl)
{
    (void)raw; (void)rl;
    rw_ctx_t *r = ctx;
    /* the old file: generated col/row values */
    uint32_t eo[16];
    size_t en;
    snmp_sim_value_t ev;
    gen_oid(1 + (uint32_t)r->n / 500, 1 + (uint32_t)r->n % 500, eo, &en);
    gen_value(1 + (uint32_t)r->n / 500, 1 + (uint32_t)r->n % 500, &ev);
    if (ol != en || memcmp(oid, eo, en * 4) || !value_eq(val, &ev)) r->bad++;
    r->n++;
    if (r->n == 100 && !r->replaced) {
        /* replace the file (new inode) and re-index while the walk is running */
        FILE *f = fopen(TMP "/rw/r.snmprec.new", "wb");
        fprintf(f, "1.3.6.1.2.1.1.1.0|4|replaced\n");
        fclose(f);
        rename(TMP "/rw/r.snmprec.new", TMP "/rw/r.snmprec");
        snmp_sim_reindex("r", true);
        r->replaced = true;
    }
    return true;
}

/* A walk in progress keeps its snapshot when the file is replaced and re-indexed (background mode). */
static void test_replace_during_walk(void)
{
    setup_dir("rw");
    gen_file(TMP "/rw/r.snmprec", SNMP_SIM_FMT_SNMPREC, 4, 500);
    snmp_sim_config_t c = cfg_for("rw", true);
    snmp_sim_init(&c);
    rw_ctx_t r = {0, false, 0};
    uint32_t cnt;
    CHECK_EQ(snmp_sim_walk("r", NULL, 0, UINT32_MAX, replace_cb, &r, &cnt), SNMP_SIM_OK);
    CHECK(r.replaced);
    CHECK_EQ(cnt, 2000); /* completed on the old index */
    CHECK_EQ(r.bad, 0);
    /* the next walk sees the new file */
    int k = 0;
    CHECK_EQ(snmp_sim_walk("r", NULL, 0, UINT32_MAX, replaced_cb, &k, &cnt), SNMP_SIM_OK);
    CHECK_EQ(k, 1);
    snmp_sim_deinit();
}

/* Real recordings (snmpsim's recorded device data, net-snmp walks): byte-identical walk-back of the
 * raw records, plus parse statistics. Skipped when the files are absent. */
typedef struct { FILE *out; uint32_t n, rendered_same, rendered_total; } wb_ctx_t;

static bool wb_cb(void *ctx, const uint32_t *oid, size_t ol, const snmp_sim_value_t *val, const char *raw, size_t rl)
{
    wb_ctx_t *w = ctx;
    if (raw) fwrite(raw, 1, rl, w->out);
    fputc('\n', w->out);
    char line[4096];
    size_t n = snmp_sim_format_walk(oid, ol, val, line, sizeof line);
    w->rendered_total++;
    if (raw && n == rl && memcmp(line, raw, n) == 0) w->rendered_same++;
    w->n++;
    return true;
}

static void test_realdata(const char *dir)
{
    char path[512];
    snprintf(path, sizeof path, "%s", dir);
    struct stat st;
    if (stat(path, &st) != 0) {
        printf("  real data: %s not found, skipped\n", dir);
        return;
    }
    snmp_sim_config_t c;
    snmp_sim_default_config(&c);
    c.dir = dir;
    c.background = false;
    c.watch_interval_ms = 0;
    snmp_sim_init(&c);
    snmp_sim_info_t in[SNMP_SIM_MAX_DATASETS];
    size_t n = snmp_sim_list(in, SNMP_SIM_MAX_DATASETS);
    for (size_t i = 0; i < n; i++) {
        snmp_sim_value_t v;
        uint32_t o[2] = {1, 3};
        uint32_t nx[SNMP_SIM_OID_MAX];
        size_t nl;
        snmp_sim_getnext(in[i].name, o, 2, nx, &nl, &v); /* index it */
        snmp_sim_info(in[i].name, &in[i]);
        char outp[600];
        snprintf(outp, sizeof outp, "%s/%s.walkback", TMP, in[i].name);
        wb_ctx_t w = {fopen(outp, "wb"), 0, 0, 0};
        uint32_t cnt;
        CHECK_EQ(snmp_sim_walk(in[i].name, NULL, 0, UINT32_MAX, wb_cb, &w, &cnt), SNMP_SIM_OK);
        fclose(w.out);
        char src[600];
        snprintf(src, sizeof src, "%s/%s.%s", dir, in[i].name, in[i].format == SNMP_SIM_FMT_WALK ? "walk" : "snmprec");
        /* identical bytes when the source is sorted, without duplicates or skipped lines */
        char cmd[1400];
        snprintf(cmd, sizeof cmd, "grep -v -E ' = (No more variables|No Such Object|No Such Instance)' %s | cmp -s - %s", src, outp);
        int same = system(cmd) == 0;
        printf("  real %-22s %-7s %5u OIDs, %u warn, %u err, %u skipped, dups %u, walk-back %s%s",
               in[i].name, in[i].format == SNMP_SIM_FMT_WALK ? "walk" : "snmprec", in[i].oid_count,
               in[i].warnings, in[i].errors, in[i].skipped, in[i].duplicates,
               same ? "byte-identical" : "DIFFERENT", in[i].format == SNMP_SIM_FMT_WALK ? "" : "\n");
        if (in[i].format == SNMP_SIM_FMT_WALK)
            printf(", re-rendered identical %u/%u\n", w.rendered_same, w.rendered_total);
        CHECK(same);
        CHECK_EQ(cnt, in[i].oid_count);
        CHECK_EQ(in[i].errors, 0);
        if (!same || in[i].errors) dump_msgs(in[i].name);
    }
    snmp_sim_deinit();
}

int main(int argc, char **argv)
{
    FIX = argc > 1 ? argv[1] : "fixtures";
    const char *real = argc > 2 ? argv[2] : "/tmp/snmp_sim_realdata";
    sh("mkdir -p %s", TMP);
    printf("keys\n"); test_keys();
    printf("conversions\n"); test_conversions();
    printf("snmprec fixture\n"); test_snmprec_fixture();
    printf("walk fixture\n"); test_walk_fixture();
    printf("crlf\n"); test_crlf();
    printf("long records\n"); test_long_records();
    printf("upload protocol\n"); test_upload_protocol();
    printf("upload during build\n"); test_upload_during_build();
    printf("roundtrip 100k\n");
    test_roundtrip_100k(SNMP_SIM_FMT_SNMPREC, false);
    test_roundtrip_100k(SNMP_SIM_FMT_WALK, false);
    test_roundtrip_100k(SNMP_SIM_FMT_SNMPREC, true);
    test_roundtrip_100k(SNMP_SIM_FMT_WALK, true);
    printf("unsorted/duplicates\n"); test_unsorted_dups();
    printf("overlay/save\n");
    test_overlay_save(SNMP_SIM_FMT_SNMPREC, false);
    test_overlay_save(SNMP_SIM_FMT_WALK, false);
    test_overlay_save(SNMP_SIM_FMT_SNMPREC, true);
    test_overlay_save(SNMP_SIM_FMT_WALK, true);
    printf("conflict\n"); test_conflict();
    printf("async save (worker)\n"); test_save_async();
    printf("overlay budget\n"); test_overlay_budget();
    printf("snmp set/uptime/sidecar\n"); test_snmp_set_and_uptime();
    printf("discovery\n"); test_discovery();
    printf("lru\n"); test_lru();
    printf("change detection\n"); test_change_detection();
    printf("replace during walk\n"); test_replace_during_walk();
    printf("real data\n"); test_realdata(real);
    printf("%d checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
