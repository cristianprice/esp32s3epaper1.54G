/* Agent configuration (NVS namespace "snmp"), engine ID and boots, v3 users with localized
 * keys, ifAlias and entity aliases. Portable: storage goes through sa_kv_*.
 *
 * Callers: snmp_agent_init() from app_main, the setters from API callers (httpd, MCP) whose
 * stacks are internal, because they write NVS. g_sa is guarded by sa_lock; NVS writes are
 * ordered by sa_save_lock and done after sa_unlock (see "persistence" below). The state
 * (about 5 KB) and the NVS blobs are PSRAM allocations. Key localization (about 1 MB of
 * hashing per key) runs in the caller's task without sa_lock.
 *
 * NVS keys: "cfg", "alias", "u0".."u7" (one per user slot), and "boots" (a bare u32). The
 * cfg, alias and user blobs start with a version word; one with another version or size is
 * ignored (defaults stay). */
#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sa_internal.h"

/* sysName default and sysDescr of the board the firmware is built for (build-wide
 * SIMSTATION_BOARD_<NAME>; the host tests use the e-paper board) */
#if defined(SIMSTATION_BOARD_GEEK)
#define SA_DEFAULT_SYSNAME "simstation-geek"
#define SA_BOARD_DESCR     "Waveshare ESP32-S3-GEEK"
#else
#define SA_DEFAULT_SYSNAME "simstation-154g"
#define SA_BOARD_DESCR     "Waveshare ESP32-S3-ePaper-1.54G"
#endif

static sa_state_t *s_state;

/* Allocated on first use (snmp_agent_init in practice); without it nothing in the agent
 * works, so failing that early allocation aborts. */
sa_state_t *sa_state(void)
{
    if (!s_state) {
        s_state = sa_calloc_big(1, sizeof(*s_state));
        if (!s_state) {
            abort();   /* about 5 KB at boot */
        }
    }
    return s_state;
}

#define CFG_VER   0x53410001u   /* "SA" v1 */
#define ALIAS_VER 0x53410101u
#define USER_VER  0x53410201u

typedef struct {
    uint32_t ver;
    snmp_agent_config_t cfg;
} cfg_blob_t;

typedef struct {
    uint32_t ver;
    char if_alias[SNMP_AGENT_IF_COUNT][SNMP_AGENT_IF_ALIAS_MAX + 1];
    char ent_alias[SNMP_AGENT_ENT_ROWS][SNMP_AGENT_ENT_STR_MAX + 1];
    char ent_asset[SNMP_AGENT_ENT_ROWS][SNMP_AGENT_ENT_STR_MAX + 1];
} alias_blob_t;

typedef struct {
    uint32_t ver;
    sa_user_t user;
} user_blob_t;

/* ------------------------------------------------------------------ helpers */

void sa_hex(const uint8_t *p, size_t n, char *out)
{
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out[2 * i] = hx[p[i] >> 4];
        out[2 * i + 1] = hx[p[i] & 15];
    }
    out[2 * n] = 0;
}

static void copy(char *dst, size_t cap, const char *src)
{
    snprintf(dst, cap, "%s", src ? src : "");
}

static void set_msg(char *msg, size_t n, const char *text)
{
    if (msg && n) {
        snprintf(msg, n, "%s", text);
    }
}

__attribute__((format(printf, 3, 4))) static void set_msgf(char *msg, size_t n, const char *fmt, ...)
{
    if (msg && n) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(msg, n, fmt, ap);
        va_end(ap);
    }
}

bool sa_validate_name(const char *s, size_t max)
{
    size_t n = s ? strlen(s) : 0;
    if (n < 1 || n > max) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!(isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-')) {
            return false;
        }
    }
    return true;
}

bool sa_validate_text(const char *s, size_t max, bool allow_empty)
{
    size_t n = s ? strlen(s) : 0;
    if (n > max || (!n && !allow_empty)) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20 || c == 0x7F) {
            return false;
        }
    }
    return true;
}

/* Community: printable ASCII without spaces, 1..32 bytes (no NUL tricks, see sa_peek.c). */
static bool valid_community(const char *s)
{
    size_t n = s ? strlen(s) : 0;
    if (n < 1 || n > SNMP_AGENT_NAME_MAX) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        if ((unsigned char)s[i] <= 0x20 || (unsigned char)s[i] >= 0x7F) {
            return false;
        }
    }
    return true;
}

/* Enterprise OID: below 1.3.6.1.4.1 (enterprises), 7..20 arcs; arc 7 is the PEN used in the
 * automatic engine ID. */
static bool parse_enterprise(const char *s, sa_oid_t *out)
{
    static const uint32_t pfx[] = { 1, 3, 6, 1, 4, 1 };
    return sa_oid_parse(s, out) && out->len >= 7 && out->len <= 20 && !memcmp(out->v, pfx, sizeof(pfx));
}

/* RFC 3411 SnmpEngineID, new format: bit 7 set + 31-bit PEN, format octet 3 (MAC), 6 bytes
 * of the station MAC: 11 bytes. */
void sa_engine_id_auto(uint32_t pen, const uint8_t mac[6], uint8_t out[12], uint8_t *len)
{
    out[0] = (uint8_t)(0x80 | ((pen >> 24) & 0x7F));
    out[1] = (uint8_t)(pen >> 16);
    out[2] = (uint8_t)(pen >> 8);
    out[3] = (uint8_t)pen;
    out[4] = 3;   /* format: MAC address */
    memcpy(out + 5, mac, 6);
    *len = 11;
}

bool sa_engine_id_from_hex(const char *hex, uint8_t *out, uint8_t *len)
{
    size_t n = strlen(hex);
    if (n % 2 || n < 10 || n > 2 * SNMP_AGENT_ENGINE_ID_MAX) {
        return false;
    }
    bool zero = true, ff = true;
    for (size_t i = 0; i < n / 2; i++) {
        unsigned v = 0;
        for (int k = 0; k < 2; k++) {
            char c = (char)tolower((unsigned char)hex[2 * i + k]);
            if (!isxdigit((unsigned char)c)) {
                return false;
            }
            v = v * 16 + (unsigned)(isdigit((unsigned char)c) ? c - '0' : c - 'a' + 10);
        }
        out[i] = (uint8_t)v;
        zero &= v == 0;
        ff &= v == 0xFF;
    }
    *len = (uint8_t)(n / 2);
    return !zero && !ff;   /* RFC 3411: all zeros and all 0xFF are reserved */
}

/* Engine ID and enterprise from a configuration (validated). */
static void derive(const snmp_agent_config_t *c, sa_oid_t *ent, uint8_t *eid, uint8_t *elen)
{
    if (!parse_enterprise(c->enterprise_oid, ent)) {
        parse_enterprise(SNMP_AGENT_DEFAULT_ENTERPRISE, ent);
    }
    if (!c->engine_id_hex[0] || !sa_engine_id_from_hex(c->engine_id_hex, eid, elen)) {
        sa_engine_id_auto(ent->v[6], g_sa.board.mac_sta, eid, elen);
    }
}

/* sa_lock held: recomputes engine ID and enterprise, moves the private MIB module base to
 * <enterprise>.2 and bumps cfg_version (sa_lwip.c re-applies to lwIP on the next packet). */
static void apply_derived(void)
{
    derive(&g_sa.cfg, &g_sa.enterprise, g_sa.eid, &g_sa.eid_len);
    if (g_sa.enterprise.len + 1 <= SA_OID_MAX) {
        memcpy(sa_mod_private.base.v, g_sa.enterprise.v, g_sa.enterprise.len * 4);
        sa_mod_private.base.v[g_sa.enterprise.len] = 2;
        sa_mod_private.base.len = (uint8_t)(g_sa.enterprise.len + 1);
    }
    g_sa.cfg_version++;
}

const sa_user_t *sa_user_find(const char *name)
{
    for (int i = 0; i < SNMP_AGENT_MAX_USERS; i++) {
        if (g_sa.users[i].used && !strcmp(g_sa.users[i].name, name)) {
            return &g_sa.users[i];
        }
    }
    return NULL;
}

bool sa_user_keys_ok(const sa_user_t *u)
{
    if (u->auth == SNMP_AGENT_AUTH_NONE) {
        return true;   /* no keys */
    }
    return u->key_eid_len == g_sa.eid_len && !memcmp(u->key_eid, g_sa.eid, g_sa.eid_len);
}

bool sa_user_name_fits(size_t name_len, size_t eid_len)
{
    return name_len >= 1 && name_len + eid_len <= SNMP_AGENT_USM_INDEX_MAX;
}

bool sa_user_usable(const sa_user_t *u)
{
    /* Security (H6): a longer name would overflow lwIP's usmUserTable walk on any read of
     * 1.3.6.1.6.3.15.1.2.2. Users stored before this limit, or made too long by a later
     * engine ID change, stay stored but disabled (name_too_long). */
    return sa_user_keys_ok(u) && sa_user_name_fits(strnlen(u->name, sizeof(u->name)), g_sa.eid_len);
}

/* ------------------------------------------------------------------ persistence */

/* Audit L13: NVS writes take tens to hundreds of ms, and the SNMP task takes sa_lock for every
 * request, so they happen after sa_unlock(). Each writer first takes sa_save_lock(), then
 * sa_lock(): it changes RAM and copies the blob under both, and writes it with only the save
 * lock held, so writes reach NVS in the order the changes were made (never an older blob
 * over a newer one). Audit L7: the blobs (about 1 KB each) are in PSRAM, not on the caller's
 * stack (httpd, mcp), and are allocated before anything changes (no memory: nothing changes). */
typedef struct {
    cfg_blob_t *cfg;
    alias_blob_t *alias;
    user_blob_t *user;
    bool want_cfg, want_alias, want_user;   /* set under sa_lock when the blob must be written */
    int user_slot;
} pend_t;

static bool pend_alloc(pend_t *p, bool cfg, bool alias, bool user)
{
    memset(p, 0, sizeof(*p));
    p->cfg = cfg ? sa_calloc_big(1, sizeof(*p->cfg)) : NULL;
    p->alias = alias ? sa_calloc_big(1, sizeof(*p->alias)) : NULL;
    p->user = user ? sa_calloc_big(1, sizeof(*p->user)) : NULL;
    if ((cfg && !p->cfg) || (alias && !p->alias) || (user && !p->user)) {
        sa_free(p->user);
        sa_free(p->alias);
        sa_free(p->cfg);
        return false;
    }
    return true;
}

/* sa_lock held */
static void pend_cfg(pend_t *p)
{
    p->cfg->ver = CFG_VER;
    p->cfg->cfg = g_sa.cfg;
    p->want_cfg = true;
}

/* sa_lock held */
static void pend_alias(pend_t *p)
{
    p->alias->ver = ALIAS_VER;
    memcpy(p->alias->if_alias, g_sa.if_alias, sizeof(p->alias->if_alias));
    memcpy(p->alias->ent_alias, g_sa.ent_alias, sizeof(p->alias->ent_alias));
    memcpy(p->alias->ent_asset, g_sa.ent_asset, sizeof(p->alias->ent_asset));
    p->want_alias = true;
}

/* sa_lock held */
static void pend_user(pend_t *p, int slot)
{
    p->user->ver = USER_VER;
    p->user->user = g_sa.users[slot];
    p->user_slot = slot;
    p->want_user = true;
}

/* sa_save_lock held, sa_lock not held: writes what was copied, frees the blobs */
static void pend_write(pend_t *p)
{
    if (p->want_cfg) {
        sa_kv_set("cfg", p->cfg, sizeof(*p->cfg));
    }
    if (p->want_alias) {
        sa_kv_set("alias", p->alias, sizeof(*p->alias));
    }
    if (p->want_user) {
        char key[16];
        snprintf(key, sizeof(key), "u%d", p->user_slot & 7);
        if (p->user->user.used) {
            sa_kv_set(key, p->user, sizeof(*p->user));
        } else {
            sa_kv_erase(key);
        }
    }
    if (p->user) {
        memset(p->user, 0, sizeof(*p->user));   /* localized keys */
    }
    sa_free(p->user);
    sa_free(p->alias);
    sa_free(p->cfg);
}

void sa_config_defaults(sa_state_t *s, const sa_board_t *b)
{
    memset(s, 0, sizeof(*s));
    s->board = *b;
    s->cfg.v2c_enabled = true;
    s->cfg.v3_enabled = true;
    copy(s->cfg.community, sizeof(s->cfg.community), "public");
    copy(s->cfg.enterprise_oid, sizeof(s->cfg.enterprise_oid), SNMP_AGENT_DEFAULT_ENTERPRISE);
    copy(s->cfg.sys_name, sizeof(s->cfg.sys_name), b->hostname[0] ? b->hostname : SA_DEFAULT_SYSNAME);
    snprintf(s->sys_descr, sizeof(s->sys_descr), SA_BOARD_DESCR ", firmware %s, ESP-IDF %s",
             b->fw_version, b->idf_version);
}

/* Called from snmp_agent_init (sa_lock held, app_main stack): loads every blob over the
 * defaults, then increments and saves snmpEngineBoots. */
esp_err_t sa_config_load(void)
{
    /* the blobs in PSRAM, not on the 4 KB app_main stack (audit L7) */
    pend_t b;
    if (!pend_alloc(&b, true, true, true)) {
        return ESP_ERR_NO_MEM;
    }
    size_t len = sizeof(*b.cfg);
    if (sa_kv_get("cfg", b.cfg, &len) && len == sizeof(*b.cfg) && b.cfg->ver == CFG_VER) {
        b.cfg->cfg.community[SNMP_AGENT_NAME_MAX] = 0;
        g_sa.cfg = b.cfg->cfg;
    }
    len = sizeof(*b.alias);
    if (sa_kv_get("alias", b.alias, &len) && len == sizeof(*b.alias) && b.alias->ver == ALIAS_VER) {
        memcpy(g_sa.if_alias, b.alias->if_alias, sizeof(g_sa.if_alias));
        memcpy(g_sa.ent_alias, b.alias->ent_alias, sizeof(g_sa.ent_alias));
        memcpy(g_sa.ent_asset, b.alias->ent_asset, sizeof(g_sa.ent_asset));
    }
    for (int i = 0; i < SNMP_AGENT_MAX_USERS; i++) {
        char key[16];
        user_blob_t *ub = b.user;
        snprintf(key, sizeof(key), "u%d", i & 7);
        len = sizeof(*ub);
        if (sa_kv_get(key, ub, &len) && len == sizeof(*ub) && ub->ver == USER_VER && ub->user.used) {
            g_sa.users[i] = ub->user;
            g_sa.users[i].name[SNMP_AGENT_NAME_MAX] = 0;
            g_sa.users[i].view[SNMP_AGENT_NAME_MAX] = 0;
        }
    }
    pend_write(&b);   /* nothing wanted: wipes and frees */
    /* snmpEngineBoots: incremented once per boot and saved (RFC 3414 2.2.2) */
    uint32_t boots = 0;
    len = sizeof(boots);
    if (!sa_kv_get("boots", &boots, &len) || len != sizeof(boots)) {
        boots = 0;
    }
    if (boots < 2147483647u) {
        boots++;
    }
    g_sa.boots = boots;
    bool saved = sa_kv_set("boots", &boots, sizeof(boots));
    apply_derived();
    return saved ? ESP_OK : ESP_FAIL;
}

/* Once per boot, from app_main (writes NVS): defaults, NVS load, boots + 1. */
esp_err_t snmp_agent_init(void)
{
    sa_board_t b;
    sa_port_board(&b);
    sa_lock();
    sa_config_defaults(&g_sa, &b);
    esp_err_t err = sa_config_load();
    g_sa.initialised = true;
    sa_unlock();
    return err;
}

/* ------------------------------------------------------------------ configuration API */

void snmp_agent_get_config(snmp_agent_config_t *out)
{
    sa_lock();
    *out = g_sa.cfg;
    sa_unlock();
}

/* Validates a whole configuration without changing anything; msg says what is wrong. */
static esp_err_t check_cfg(const snmp_agent_config_t *cfg, char *msg, size_t n)
{
    sa_oid_t ent;
    uint8_t eid[SNMP_AGENT_ENGINE_ID_MAX], elen;
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!valid_community(cfg->community)) {
        set_msg(msg, n, "community: 1..32 printable characters without spaces");
        return ESP_ERR_INVALID_ARG;
    }
    if (!parse_enterprise(cfg->enterprise_oid, &ent)) {
        set_msg(msg, n, "enterprise_oid: 1.3.6.1.4.1.<number>[...], at most 20 arcs");
        return ESP_ERR_INVALID_ARG;
    }
    if (cfg->engine_id_hex[0] && !sa_engine_id_from_hex(cfg->engine_id_hex, eid, &elen)) {
        set_msg(msg, n, "engine_id: 5..32 bytes as hex (not all 00 or FF), or empty for automatic");
        return ESP_ERR_INVALID_ARG;
    }
    if (!cfg->engine_id_hex[0]) {
        sa_engine_id_auto(0, g_sa.board.mac_sta, eid, &elen);   /* only the length matters here */
    }
    /* an engine ID change must leave room for every existing user name (H6) */
    sa_lock();
    const char *too_long = NULL;
    for (int i = 0; i < SNMP_AGENT_MAX_USERS && !too_long; i++) {
        const sa_user_t *u = &g_sa.users[i];
        if (u->used && sa_user_name_fits(strnlen(u->name, sizeof(u->name)), g_sa.eid_len) &&
            !sa_user_name_fits(strnlen(u->name, sizeof(u->name)), elen)) {
            too_long = u->name;
            set_msgf(msg, n, "engine_id: %u bytes leaves room for v3 user names of at most %d characters; "
                     "rename or remove user '%s' first",
                     (unsigned)elen, SNMP_AGENT_USM_INDEX_MAX - (int)elen, u->name);
        }
    }
    sa_unlock();
    if (too_long) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!sa_validate_text(cfg->sys_name, SNMP_AGENT_SYS_STR_MAX, true) ||
        !sa_validate_text(cfg->sys_contact, SNMP_AGENT_SYS_STR_MAX, true) ||
        !sa_validate_text(cfg->sys_location, SNMP_AGENT_SYS_STR_MAX, true)) {
        set_msg(msg, n, "system strings: at most 255 characters, no control characters");
        return ESP_ERR_INVALID_ARG;
    }
    if (!cfg->v2c_enabled && !cfg->v3_enabled) {
        set_msg(msg, n, "at least one of v2c and v3 must stay enabled");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

static bool cfg_same(const snmp_agent_config_t *a, const snmp_agent_config_t *b)
{
    return a->v2c_enabled == b->v2c_enabled && a->v3_enabled == b->v3_enabled && !strcmp(a->community, b->community) &&
           !strcmp(a->enterprise_oid, b->enterprise_oid) && !strcmp(a->engine_id_hex, b->engine_id_hex) &&
           !strcmp(a->sys_name, b->sys_name) && !strcmp(a->sys_contact, b->sys_contact) &&
           !strcmp(a->sys_location, b->sys_location);
}

/* Copies src into dst when they differ; true if it did. */
static bool put_text(char *dst, size_t cap, const char *src)
{
    if (!src || !strcmp(dst, src)) {
        return false;
    }
    copy(dst, cap, src);
    return true;
}

/* Audit M8: a request applies everything in RAM first, then writes each NVS blob at most once,
 * and only when its content changed (flash wear). */
esp_err_t sa_config_apply(const snmp_agent_config_t *cfg, const sa_alias_update_t *al, char *msg, size_t n)
{
    if (cfg) {
        esp_err_t err = check_cfg(cfg, msg, n);
        if (err != ESP_OK) {
            return err;
        }
    }
    for (int i = 0; al && i < SNMP_AGENT_IF_COUNT; i++) {
        if (al->if_alias[i] && !sa_validate_text(al->if_alias[i], SNMP_AGENT_IF_ALIAS_MAX, true)) {
            set_msg(msg, n, "interfaces: alias 0..64 printable characters");
            return ESP_ERR_INVALID_ARG;
        }
    }
    for (int i = 0; al && i < SNMP_AGENT_ENT_ROWS; i++) {
        if ((al->ent_alias[i] && !sa_validate_text(al->ent_alias[i], SNMP_AGENT_ENT_STR_MAX, true)) ||
            (al->ent_asset[i] && !sa_validate_text(al->ent_asset[i], SNMP_AGENT_ENT_STR_MAX, true))) {
            set_msg(msg, n, "entities: alias and asset_id 0..32 printable characters");
            return ESP_ERR_INVALID_ARG;
        }
    }
    pend_t p;
    if (!pend_alloc(&p, cfg != NULL, al != NULL, false)) {
        set_msg(msg, n, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    sa_save_lock();
    sa_lock();
    if (cfg && !cfg_same(&g_sa.cfg, cfg)) {
        g_sa.cfg = *cfg;
        apply_derived();
        pend_cfg(&p);
    }
    bool alias_changed = false;
    for (int i = 0; al && i < SNMP_AGENT_IF_COUNT; i++) {
        alias_changed |= put_text(g_sa.if_alias[i], sizeof(g_sa.if_alias[0]), al->if_alias[i]);
    }
    for (int i = 0; al && i < SNMP_AGENT_ENT_ROWS; i++) {
        alias_changed |= put_text(g_sa.ent_alias[i], sizeof(g_sa.ent_alias[0]), al->ent_alias[i]);
        alias_changed |= put_text(g_sa.ent_asset[i], sizeof(g_sa.ent_asset[0]), al->ent_asset[i]);
    }
    if (alias_changed) {
        pend_alias(&p);
    }
    sa_unlock();
    pend_write(&p);
    sa_save_unlock();
    set_msg(msg, n, "");
    return ESP_OK;
}

esp_err_t snmp_agent_set_config(const snmp_agent_config_t *cfg, char *msg, size_t n)
{
    if (!cfg) {
        return ESP_ERR_INVALID_ARG;
    }
    return sa_config_apply(cfg, NULL, msg, n);
}

void snmp_agent_get_sys_descr(char *out, size_t len)
{
    sa_lock();
    snprintf(out, len, "%s", g_sa.sys_descr);
    sa_unlock();
}

void snmp_agent_get_sys_object_id(char *out, size_t len)
{
    sa_lock();
    sa_oid_t o = g_sa.enterprise;
    sa_unlock();
    sa_oid_append(&o, 1);
    sa_oid_append(&o, 1);
    sa_oid_format(&o, out, len);
}

esp_err_t snmp_agent_set_if_alias(int if_index, const char *alias)
{
    if (if_index < 1 || if_index > SNMP_AGENT_IF_COUNT) {
        return ESP_ERR_NOT_FOUND;
    }
    if (!sa_validate_text(alias, SNMP_AGENT_IF_ALIAS_MAX, true)) {
        return ESP_ERR_INVALID_ARG;
    }
    sa_alias_update_t al = { 0 };
    al.if_alias[if_index - 1] = alias;
    return sa_config_apply(NULL, &al, NULL, 0);
}

esp_err_t snmp_agent_get_if_alias(int if_index, char *out, size_t len)
{
    if (if_index < 1 || if_index > SNMP_AGENT_IF_COUNT) {
        return ESP_ERR_NOT_FOUND;
    }
    sa_lock();
    snprintf(out, len, "%s", g_sa.if_alias[if_index - 1]);
    sa_unlock();
    return ESP_OK;
}

esp_err_t snmp_agent_set_entity_alias(int idx, const char *alias, const char *asset)
{
    if (idx < 1 || idx > SNMP_AGENT_ENT_ROWS) {
        return ESP_ERR_NOT_FOUND;
    }
    if ((alias && !sa_validate_text(alias, SNMP_AGENT_ENT_STR_MAX, true)) ||
        (asset && !sa_validate_text(asset, SNMP_AGENT_ENT_STR_MAX, true))) {
        return ESP_ERR_INVALID_ARG;
    }
    sa_alias_update_t al = { 0 };
    al.ent_alias[idx - 1] = alias;
    al.ent_asset[idx - 1] = asset;
    return sa_config_apply(NULL, &al, NULL, 0);
}

esp_err_t snmp_agent_get_entity_alias(int idx, char *alias, size_t alen, char *asset, size_t slen)
{
    if (idx < 1 || idx > SNMP_AGENT_ENT_ROWS) {
        return ESP_ERR_NOT_FOUND;
    }
    sa_lock();
    if (alias) {
        snprintf(alias, alen, "%s", g_sa.ent_alias[idx - 1]);
    }
    if (asset) {
        snprintf(asset, slen, "%s", g_sa.ent_asset[idx - 1]);
    }
    sa_unlock();
    return ESP_OK;
}

const char *snmp_agent_entity_name(int idx)
{
    return (idx >= 1 && idx <= SNMP_AGENT_ENT_ROWS) ? sa_ent_rows[idx - 1].name : NULL;
}

/* ------------------------------------------------------------------ users */

const char *snmp_agent_auth_name(snmp_agent_auth_t a)
{
    return a == SNMP_AGENT_AUTH_MD5 ? "md5" : a == SNMP_AGENT_AUTH_SHA ? "sha" : "none";
}

const char *snmp_agent_priv_name(snmp_agent_priv_t p)
{
    return p == SNMP_AGENT_PRIV_DES ? "des" : p == SNMP_AGENT_PRIV_AES ? "aes" : "none";
}

static bool ieq(const char *a, const char *b)
{
    while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) {
        a++;
        b++;
    }
    return !*a && !*b;
}

bool snmp_agent_auth_from_name(const char *s, snmp_agent_auth_t *out)
{
    if (!s || !*s || ieq(s, "none")) {
        *out = SNMP_AGENT_AUTH_NONE;
    } else if (ieq(s, "md5")) {
        *out = SNMP_AGENT_AUTH_MD5;
    } else if (ieq(s, "sha") || ieq(s, "sha1")) {
        *out = SNMP_AGENT_AUTH_SHA;
    } else {
        return false;
    }
    return true;
}

bool snmp_agent_priv_from_name(const char *s, snmp_agent_priv_t *out)
{
    if (!s || !*s || ieq(s, "none")) {
        *out = SNMP_AGENT_PRIV_NONE;
    } else if (ieq(s, "des")) {
        *out = SNMP_AGENT_PRIV_DES;
    } else if (ieq(s, "aes") || ieq(s, "aes128")) {
        *out = SNMP_AGENT_PRIV_AES;
    } else {
        return false;
    }
    return true;
}

static void user_out(const sa_user_t *u, snmp_agent_user_t *o)
{
    memset(o, 0, sizeof(*o));
    copy(o->name, sizeof(o->name), u->name);
    o->auth = (snmp_agent_auth_t)u->auth;
    o->priv = (snmp_agent_priv_t)u->priv;
    o->rw = u->rw;
    copy(o->view, sizeof(o->view), u->view);
    o->needs_password = !sa_user_keys_ok(u);
    o->name_too_long = !sa_user_name_fits(strnlen(u->name, sizeof(u->name)), g_sa.eid_len);
}

size_t snmp_agent_list_users(snmp_agent_user_t *out, size_t max)
{
    size_t n = 0;
    sa_lock();
    for (int i = 0; i < SNMP_AGENT_MAX_USERS && n < max; i++) {
        if (g_sa.users[i].used) {
            user_out(&g_sa.users[i], &out[n++]);
        }
    }
    sa_unlock();
    return n;
}

esp_err_t snmp_agent_get_user(const char *name, snmp_agent_user_t *out)
{
    esp_err_t err = ESP_ERR_NOT_FOUND;
    sa_lock();
    const sa_user_t *u = name ? sa_user_find(name) : NULL;
    if (u) {
        user_out(u, out);
        err = ESP_OK;
    }
    sa_unlock();
    return err;
}

static bool valid_pass(const char *p)
{
    size_t n = p ? strlen(p) : 0;
    return n >= SNMP_AGENT_PASS_MIN && n <= SNMP_AGENT_PASS_MAX;
}

/* Common validation of add and update: name (and its length with the current engine ID),
 * protocols, view. */
static esp_err_t check_user(const snmp_agent_user_t *u, char *msg, size_t n)
{
    if (!sa_validate_name(u->name, SNMP_AGENT_NAME_MAX)) {
        set_msg(msg, n, "name: 1..32 characters [A-Za-z0-9._-]");
        return ESP_ERR_INVALID_ARG;
    }
    sa_lock();
    uint8_t elen = g_sa.eid_len;
    sa_unlock();
    if (!sa_user_name_fits(strlen(u->name), elen)) {
        set_msgf(msg, n, "name: at most %d characters with this %u-byte engine ID (engine ID + name <= %d bytes)",
                 SNMP_AGENT_USM_INDEX_MAX - (int)elen, (unsigned)elen, SNMP_AGENT_USM_INDEX_MAX);
        return ESP_ERR_INVALID_ARG;
    }
    if (u->auth > SNMP_AGENT_AUTH_SHA || u->priv > SNMP_AGENT_PRIV_AES) {
        set_msg(msg, n, "auth must be none|md5|sha, priv none|des|aes");
        return ESP_ERR_INVALID_ARG;
    }
    if (u->priv != SNMP_AGENT_PRIV_NONE && u->auth == SNMP_AGENT_AUTH_NONE) {
        set_msg(msg, n, "privacy needs authentication (authPriv)");
        return ESP_ERR_INVALID_ARG;
    }
    if (u->view[0] && strcmp(u->view, SNMP_AGENT_VIEW_DEVICE) && !sa_validate_name(u->view, SNMP_AGENT_NAME_MAX)) {
        set_msg(msg, n, "view: \"device\" or a dataset name [A-Za-z0-9._-]{1,32}");
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

/* Builds a stored user from u and passwords; keeps keys from old when allowed. */
static esp_err_t make_user(const snmp_agent_user_t *u, const char *ap, const char *pp, const sa_user_t *old,
                           sa_user_t *out, char *msg, size_t n)
{
    bool keep_auth = (!ap || !*ap) && old && old->auth == u->auth && sa_user_keys_ok(old);
    /* the privacy key depends on the priv password and the auth hash, not on the auth password */
    bool keep_priv = (!pp || !*pp) && old && old->priv == u->priv && old->auth == u->auth && sa_user_keys_ok(old);
    if (u->auth != SNMP_AGENT_AUTH_NONE && !keep_auth && !valid_pass(ap)) {
        set_msg(msg, n, "auth password: 8..64 characters");
        return ESP_ERR_INVALID_ARG;
    }
    if (u->priv != SNMP_AGENT_PRIV_NONE && !keep_priv && !valid_pass(pp)) {
        set_msg(msg, n, "priv password: 8..64 characters");
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));
    out->used = true;
    copy(out->name, sizeof(out->name), u->name);
    out->auth = (uint8_t)u->auth;
    out->priv = (uint8_t)u->priv;
    out->rw = u->rw;
    copy(out->view, sizeof(out->view), u->view[0] ? u->view : SNMP_AGENT_VIEW_DEVICE);

    sa_lock();
    uint8_t eid[SNMP_AGENT_ENGINE_ID_MAX];
    uint8_t elen = g_sa.eid_len;
    memcpy(eid, g_sa.eid, elen);
    sa_unlock();

    memcpy(out->key_eid, eid, elen);
    out->key_eid_len = elen;
    bool ok = true;
    if (u->auth != SNMP_AGENT_AUTH_NONE) {
        if (keep_auth) {
            memcpy(out->auth_key, old->auth_key, 20);
        } else {
            ok = sa_usm_localize(u->auth, ap, strlen(ap), eid, elen, out->auth_key);
        }
    }
    if (ok && u->priv != SNMP_AGENT_PRIV_NONE) {
        if (keep_priv) {
            memcpy(out->priv_key, old->priv_key, 20);
        } else {
            /* the privacy key is localized with the authentication hash (RFC 3414 / 3826) */
            ok = sa_usm_localize(u->auth, pp, strlen(pp), eid, elen, out->priv_key);
        }
    }
    if (!ok) {
        /* a wrong key is never stored: the user stays as it was (audit M10) */
        memset(out, 0, sizeof(*out));
        set_msg(msg, n, "out of memory while deriving the keys; nothing was changed");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

/* Keys are derived before any lock is taken; whether the name exists and a slot is free is
 * checked under the lock, at the moment the user is stored. */
esp_err_t snmp_agent_add_user(const snmp_agent_user_t *u, const char *ap, const char *pp, char *msg, size_t n)
{
    if (!u) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = check_user(u, msg, n);
    if (err != ESP_OK) {
        return err;
    }
    sa_user_t nu;
    err = make_user(u, ap, pp, NULL, &nu, msg, n);
    pend_t p;
    if (err == ESP_OK && !pend_alloc(&p, false, false, true)) {
        set_msg(msg, n, "out of memory");
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        memset(&nu, 0, sizeof(nu));
        return err;
    }
    sa_save_lock();
    sa_lock();
    int slot = -1;
    if (sa_user_find(u->name)) {
        err = ESP_ERR_INVALID_STATE;
        set_msg(msg, n, "user exists");
    } else {
        for (int i = 0; i < SNMP_AGENT_MAX_USERS && slot < 0; i++) {
            if (!g_sa.users[i].used) {
                slot = i;
            }
        }
        if (slot < 0) {
            err = ESP_ERR_NO_MEM;
            set_msg(msg, n, "8 users already exist");
        } else {
            g_sa.users[slot] = nu;
            pend_user(&p, slot);
            g_sa.cfg_version++;
            set_msg(msg, n, "");
        }
    }
    sa_unlock();
    pend_write(&p);
    sa_save_unlock();
    memset(&nu, 0, sizeof(nu));
    return err;
}

esp_err_t snmp_agent_update_user(const snmp_agent_user_t *u, const char *ap, const char *pp, char *msg, size_t n)
{
    if (!u) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = check_user(u, msg, n);
    if (err != ESP_OK) {
        return err;
    }
    sa_lock();
    const sa_user_t *cur = sa_user_find(u->name);
    sa_user_t old;
    if (cur) {
        old = *cur;
    }
    sa_unlock();
    if (!cur) {
        set_msg(msg, n, "no such user");
        return ESP_ERR_NOT_FOUND;
    }
    sa_user_t nu;
    err = make_user(u, ap, pp, &old, &nu, msg, n);
    pend_t p;
    if (err == ESP_OK && !pend_alloc(&p, false, false, true)) {
        set_msg(msg, n, "out of memory");
        err = ESP_ERR_NO_MEM;
    }
    if (err != ESP_OK) {
        memset(&nu, 0, sizeof(nu));
        return err;
    }
    sa_save_lock();
    sa_lock();
    err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < SNMP_AGENT_MAX_USERS; i++) {
        if (g_sa.users[i].used && !strcmp(g_sa.users[i].name, u->name)) {
            g_sa.users[i] = nu;
            pend_user(&p, i);
            g_sa.cfg_version++;
            err = ESP_OK;
            break;
        }
    }
    sa_unlock();
    pend_write(&p);
    sa_save_unlock();
    memset(&nu, 0, sizeof(nu));
    set_msg(msg, n, err == ESP_OK ? "" : "no such user");
    return err;
}

esp_err_t snmp_agent_remove_user(const char *name)
{
    esp_err_t err = ESP_ERR_NOT_FOUND;
    pend_t p;
    if (!pend_alloc(&p, false, false, true)) {
        return ESP_ERR_NO_MEM;
    }
    sa_save_lock();
    sa_lock();
    for (int i = 0; i < SNMP_AGENT_MAX_USERS && name; i++) {
        if (g_sa.users[i].used && !strcmp(g_sa.users[i].name, name)) {
            memset(&g_sa.users[i], 0, sizeof(g_sa.users[i]));
            pend_user(&p, i);   /* no longer used: erased */
            g_sa.cfg_version++;
            err = ESP_OK;
            break;
        }
    }
    sa_unlock();
    pend_write(&p);
    sa_save_unlock();
    return err;
}

/* ------------------------------------------------------------------ engine, counters */

/* snmpEngineTime: seconds since snmpEngineBoots last changed, from the 64-bit uptime
 * (sa_now_us(); the 32-bit centisecond sysUpTime wraps after 497 days and must not be used
 * here). RFC 3414 2.2.2: when it would reach 2147483647, snmpEngineBoots is incremented as if
 * the engine had rebooted and the time restarts at 0. The new boots value stays in RAM: the
 * callers (SNMP task, trap worker) have PSRAM stacks and must not write NVS; the next boot
 * increments the stored value as usual. Read the time before boots when both are needed. */
uint32_t sa_engine_time(void)
{
    const int64_t up_s = sa_now_us() / 1000000;
    sa_lock();
    int64_t t = up_s - g_sa.time_offset_s;
    if (t < 0) {
        t = 0;
    }
    if (t >= SA_ENGINE_TIME_MAX) {
        g_sa.time_offset_s = up_s;
        if (g_sa.boots < SA_ENGINE_TIME_MAX) {
            g_sa.boots++;
        }
        t = 0;
    }
    sa_unlock();
    return (uint32_t)t;
}

void snmp_agent_get_engine(snmp_agent_engine_t *out)
{
    memset(out, 0, sizeof(*out));
    sa_lock();
    memcpy(out->id, g_sa.eid, g_sa.eid_len);
    out->id_len = g_sa.eid_len;
    sa_hex(g_sa.eid, g_sa.eid_len, out->id_hex);
    out->configured = g_sa.cfg.engine_id_hex[0] != 0;
    out->time_s = sa_engine_time();   /* first: it may increment boots (wrap) */
    out->boots = g_sa.boots;
    out->max_msg = 1472;   /* 1500-byte Ethernet MTU minus IP and UDP headers */
    sa_unlock();
}

void snmp_agent_get_counters(snmp_agent_counters_t *out)
{
    sa_lock();
    *out = g_sa.ctr;
    sa_unlock();
    sa_lwip_counters(out);
}
