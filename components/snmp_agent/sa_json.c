/* JSON front end (snmp_agent_json.h) for REST and MCP.
 *
 * Called from API tasks (httpd, its async workers, the MCP task); the trap jobs run in the
 * agent's "snmp_trap" worker (PSRAM stack, never writes flash or NVS). Request copies, user
 * lists and trap arrays are PSRAM allocations (audit L7), not stack. The job table is guarded
 * by sa_lock. Receiver passwords copied into a trap job are zeroed when the job ends. */
#include <stdio.h>
#include <string.h>
#include "sa_internal.h"
#include "snmp_agent_json.h"

/* String member k, or NULL when missing or not a string. */
static const char *jstr(const cJSON *o, const char *k)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    return cJSON_IsString(j) ? j->valuestring : NULL;
}

static void msgf(char *msg, size_t n, const char *text)
{
    if (msg && n) {
        snprintf(msg, n, "%s", text);
    }
}

/* copies a string field if present; false if present but not a string or too long */
static bool take_str(const cJSON *o, const char *k, char *dst, size_t cap, char *msg, size_t n)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!j) {
        return true;
    }
    if (!cJSON_IsString(j) || strlen(j->valuestring) >= cap) {
        if (msg && n) {
            snprintf(msg, n, "'%s' must be a string of at most %u characters", k, (unsigned)(cap - 1));
        }
        return false;
    }
    snprintf(dst, cap, "%s", j->valuestring);
    return true;
}

static bool take_bool(const cJSON *o, const char *k, bool *dst, char *msg, size_t n)
{
    const cJSON *j = cJSON_GetObjectItemCaseSensitive(o, k);
    if (!j) {
        return true;
    }
    if (!cJSON_IsBool(j)) {
        if (msg && n) {
            snprintf(msg, n, "'%s' must be true or false", k);
        }
        return false;
    }
    *dst = cJSON_IsTrue(j);
    return true;
}

/* ------------------------------------------------------------------ config */

cJSON *snmp_agent_json_config(void)
{
    /* the 0.9 KB copy in PSRAM, not on the caller's stack (httpd, audit L7) */
    snmp_agent_config_t *c = sa_malloc_big(sizeof(*c));
    cJSON *o = c ? cJSON_CreateObject() : NULL;
    if (!o) {
        sa_free(c);
        return NULL;
    }
    snmp_agent_get_config(c);
    char buf[SNMP_AGENT_OID_STR_MAX];
    cJSON *v = cJSON_AddObjectToObject(o, "versions");
    cJSON_AddBoolToObject(v, "v1", false);
    cJSON_AddBoolToObject(v, "v2c", c->v2c_enabled);
    cJSON_AddBoolToObject(v, "v3", c->v3_enabled);
    cJSON_AddStringToObject(o, "community", c->community);
    cJSON_AddStringToObject(o, "enterprise_oid", c->enterprise_oid);
    snmp_agent_get_sys_object_id(buf, sizeof(buf));
    cJSON_AddStringToObject(o, "sys_object_id", buf);
    snmp_agent_get_sys_descr(buf, sizeof(buf));
    cJSON_AddStringToObject(o, "sys_descr", buf);
    cJSON_AddStringToObject(o, "sys_name", c->sys_name);
    cJSON_AddStringToObject(o, "sys_contact", c->sys_contact);
    cJSON_AddStringToObject(o, "sys_location", c->sys_location);
    cJSON_AddStringToObject(o, "engine_id", c->engine_id_hex);
    cJSON *ifs = cJSON_AddArrayToObject(o, "interfaces");
    cJSON *ents = cJSON_AddArrayToObject(o, "entities");
    sa_free(c);
    if (!ifs || !ents) {   /* audit L9: never add children to a parent that does not exist */
        cJSON_Delete(o);
        return NULL;
    }
    for (int i = 1; i <= SNMP_AGENT_IF_COUNT; i++) {
        char alias[SNMP_AGENT_IF_ALIAS_MAX + 1];
        snmp_agent_get_if_alias(i, alias, sizeof(alias));
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "if_index", i);
        cJSON_AddStringToObject(e, "name", i == 1 ? "wlan0" : "ap0");
        cJSON_AddStringToObject(e, "alias", alias);
        cJSON_AddItemToArray(ifs, e);
    }
    for (int i = 1; i <= SNMP_AGENT_ENT_ROWS; i++) {
        char alias[SNMP_AGENT_ENT_STR_MAX + 1], asset[SNMP_AGENT_ENT_STR_MAX + 1];
        snmp_agent_get_entity_alias(i, alias, sizeof(alias), asset, sizeof(asset));
        cJSON *e = cJSON_CreateObject();
        cJSON_AddNumberToObject(e, "index", i);
        /* NULL for a row this board lacks: cJSON then adds no "name" key for that entry */
        cJSON_AddStringToObject(e, "name", snmp_agent_entity_name(i));
        cJSON_AddStringToObject(e, "alias", alias);
        cJSON_AddStringToObject(e, "asset_id", asset);
        cJSON_AddItemToArray(ents, e);
    }
    return o;
}

/* Starts from the current config in c, overlays the keys present in `in`, collects alias
 * changes, then hands both to sa_config_apply (which validates everything before changing
 * anything). */
static esp_err_t set_config_with(const cJSON *in, snmp_agent_config_t *c, char *msg, size_t n)
{
    if (!cJSON_IsObject(in)) {
        msgf(msg, n, "expected a JSON object");
        return ESP_ERR_INVALID_ARG;
    }
    snmp_agent_get_config(c);
    const cJSON *ver = cJSON_GetObjectItemCaseSensitive(in, "versions");
    if (ver) {
        if (!cJSON_IsObject(ver) || !take_bool(ver, "v2c", &c->v2c_enabled, msg, n) ||
            !take_bool(ver, "v3", &c->v3_enabled, msg, n)) {
            if (!cJSON_IsObject(ver)) {
                msgf(msg, n, "'versions' must be an object {v2c, v3}");
            }
            return ESP_ERR_INVALID_ARG;
        }
        if (cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(ver, "v1"))) {
            msgf(msg, n, "SNMPv1 is always off");
            return ESP_ERR_INVALID_ARG;
        }
    }
    if (!take_str(in, "community", c->community, sizeof(c->community), msg, n) ||
        !take_str(in, "enterprise_oid", c->enterprise_oid, sizeof(c->enterprise_oid), msg, n) ||
        !take_str(in, "engine_id", c->engine_id_hex, sizeof(c->engine_id_hex), msg, n) ||
        !take_str(in, "sys_name", c->sys_name, sizeof(c->sys_name), msg, n) ||
        !take_str(in, "sys_contact", c->sys_contact, sizeof(c->sys_contact), msg, n) ||
        !take_str(in, "sys_location", c->sys_location, sizeof(c->sys_location), msg, n)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* aliases: validate all first */
    const cJSON *ifs = cJSON_GetObjectItemCaseSensitive(in, "interfaces");
    const cJSON *ents = cJSON_GetObjectItemCaseSensitive(in, "entities");
    const cJSON *e;
    if (ifs && !cJSON_IsArray(ifs)) {
        msgf(msg, n, "'interfaces' must be an array of {if_index, alias}");
        return ESP_ERR_INVALID_ARG;
    }
    /* audit M8: at most one entry per row (each used to rewrite the alias blob in flash) */
    if (cJSON_GetArraySize(ifs) > SNMP_AGENT_IF_COUNT) {
        msgf(msg, n, "'interfaces': at most 2 entries (if_index 1 and 2)");
        return ESP_ERR_INVALID_ARG;
    }
    sa_alias_update_t al;
    memset(&al, 0, sizeof(al));
    cJSON_ArrayForEach(e, ifs) {
        const cJSON *ix = cJSON_GetObjectItemCaseSensitive(e, "if_index");
        const char *a = jstr(e, "alias");
        if (!cJSON_IsNumber(ix) || ix->valueint < 1 || ix->valueint > SNMP_AGENT_IF_COUNT || !a ||
            !sa_validate_text(a, SNMP_AGENT_IF_ALIAS_MAX, true)) {
            msgf(msg, n, "interfaces: {if_index: 1|2, alias: 0..64 characters}");
            return ESP_ERR_INVALID_ARG;
        }
        al.if_alias[ix->valueint - 1] = a;
    }
    if (ents && !cJSON_IsArray(ents)) {
        msgf(msg, n, "'entities' must be an array of {index, alias, asset_id}");
        return ESP_ERR_INVALID_ARG;
    }
    if (cJSON_GetArraySize(ents) > SNMP_AGENT_ENT_ROWS) {
        msgf(msg, n, "'entities': at most 18 entries (index 1..18)");
        return ESP_ERR_INVALID_ARG;
    }
    cJSON_ArrayForEach(e, ents) {
        const cJSON *ix = cJSON_GetObjectItemCaseSensitive(e, "index");
        const char *a = jstr(e, "alias"), *s = jstr(e, "asset_id");
        if (!cJSON_IsNumber(ix) || ix->valueint < 1 || ix->valueint > SNMP_AGENT_ENT_ROWS ||
            (a && !sa_validate_text(a, SNMP_AGENT_ENT_STR_MAX, true)) ||
            (s && !sa_validate_text(s, SNMP_AGENT_ENT_STR_MAX, true))) {
            msgf(msg, n, "entities: {index: 1..18, alias and asset_id: 0..32 characters}");
            return ESP_ERR_INVALID_ARG;
        }
        if (a) {
            al.ent_alias[ix->valueint - 1] = a;
        }
        if (s) {
            al.ent_asset[ix->valueint - 1] = s;
        }
    }
    /* one validation, one RAM update, at most one write per NVS blob (and none if unchanged) */
    return sa_config_apply(c, &al, msg, n);
}

esp_err_t snmp_agent_json_set_config(const cJSON *in, char *msg, size_t n)
{
    snmp_agent_config_t *c = sa_malloc_big(sizeof(*c));   /* PSRAM, not the httpd stack (audit L7) */
    if (!c) {
        msgf(msg, n, "out of memory");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = set_config_with(in, c, msg, n);
    sa_free(c);
    return err;
}

/* ------------------------------------------------------------------ users */

static const char *level_of(const snmp_agent_user_t *u)
{
    return u->priv ? "authPriv" : u->auth ? "authNoPriv" : "noAuthNoPriv";
}

cJSON *snmp_agent_json_users(void)
{
    snmp_agent_user_t *u = sa_malloc_big(SNMP_AGENT_MAX_USERS * sizeof(*u));   /* 0.6 KB: PSRAM (L7) */
    cJSON *a = u ? cJSON_CreateArray() : NULL;
    if (!a) {
        sa_free(u);
        return NULL;
    }
    size_t n = snmp_agent_list_users(u, SNMP_AGENT_MAX_USERS);
    for (size_t i = 0; i < n; i++) {
        cJSON *o = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(a, o)) {
            cJSON_Delete(o);
            continue;
        }
        cJSON_AddStringToObject(o, "name", u[i].name);
        cJSON_AddStringToObject(o, "auth", snmp_agent_auth_name(u[i].auth));
        cJSON_AddStringToObject(o, "priv", snmp_agent_priv_name(u[i].priv));
        cJSON_AddStringToObject(o, "level", level_of(&u[i]));
        cJSON_AddStringToObject(o, "access", u[i].rw ? "rw" : "ro");
        cJSON_AddStringToObject(o, "view", u[i].view);
        cJSON_AddBoolToObject(o, "needs_password", u[i].needs_password);
        cJSON_AddBoolToObject(o, "name_too_long", u[i].name_too_long);
    }
    sa_free(u);
    return a;
}

/* Overlays auth, priv, access and view from `in` onto u (missing keys keep u's values). */
static esp_err_t user_fields(const cJSON *in, snmp_agent_user_t *u, char *msg, size_t n)
{
    const char *a = jstr(in, "auth"), *p = jstr(in, "priv"), *acc = jstr(in, "access");
    if (a && !snmp_agent_auth_from_name(a, &u->auth)) {
        msgf(msg, n, "auth must be none|md5|sha");
        return ESP_ERR_INVALID_ARG;
    }
    if (p && !snmp_agent_priv_from_name(p, &u->priv)) {
        msgf(msg, n, "priv must be none|des|aes");
        return ESP_ERR_INVALID_ARG;
    }
    if (acc) {
        if (strcmp(acc, "ro") && strcmp(acc, "rw")) {
            msgf(msg, n, "access must be ro|rw");
            return ESP_ERR_INVALID_ARG;
        }
        u->rw = !strcmp(acc, "rw");
    }
    if (!take_str(in, "view", u->view, sizeof(u->view), msg, n)) {
        return ESP_ERR_INVALID_ARG;
    }
    return ESP_OK;
}

esp_err_t snmp_agent_json_add_user(const cJSON *in, char *msg, size_t n)
{
    snmp_agent_user_t u;
    memset(&u, 0, sizeof(u));
    if (!cJSON_IsObject(in) || !take_str(in, "name", u.name, sizeof(u.name), msg, n) || !u.name[0]) {
        msgf(msg, n, "'name' (1..32 characters) is required");
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t err = user_fields(in, &u, msg, n);
    if (err != ESP_OK) {
        return err;
    }
    return snmp_agent_add_user(&u, jstr(in, "auth_pass"), jstr(in, "priv_pass"), msg, n);
}

esp_err_t snmp_agent_json_update_user(const cJSON *in, char *msg, size_t n)
{
    const char *name = cJSON_IsObject(in) ? jstr(in, "name") : NULL;
    snmp_agent_user_t u;
    if (!name || snmp_agent_get_user(name, &u) != ESP_OK) {
        msgf(msg, n, "no such user");
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = user_fields(in, &u, msg, n);
    if (err != ESP_OK) {
        return err;
    }
    return snmp_agent_update_user(&u, jstr(in, "auth_pass"), jstr(in, "priv_pass"), msg, n);
}

/* ------------------------------------------------------------------ engine, counters */

cJSON *snmp_agent_json_engine(void)
{
    snmp_agent_engine_t e;
    snmp_agent_get_engine(&e);
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "engine_id", e.id_hex);
    cJSON_AddBoolToObject(o, "configured", e.configured);
    cJSON_AddNumberToObject(o, "boots", e.boots);
    cJSON_AddNumberToObject(o, "time", e.time_s);
    cJSON_AddNumberToObject(o, "max_message_size", e.max_msg);
    return o;
}

cJSON *snmp_agent_json_counters(void)
{
    snmp_agent_counters_t c;
    snmp_agent_get_counters(&c);
    cJSON *o = cJSON_CreateObject();
#define N(k, f) cJSON_AddNumberToObject(o, k, c.f)
    N("in_pkts", in_pkts);
    N("out_pkts", out_pkts);
    N("in_bad_versions", in_bad_versions);
    N("in_bad_community_names", in_bad_community_names);
    N("in_asn_parse_errs", in_asn_parse_errs);
    N("in_get_requests", in_get_requests);
    N("in_get_nexts", in_get_nexts);
    N("in_set_requests", in_set_requests);
    N("in_total_req_vars", in_total_req_vars);
    N("out_get_responses", out_get_responses);
    N("out_no_such_names", out_no_such_names);
    N("out_gen_errs", out_gen_errs);
    N("out_traps", out_traps);
    N("usm_unsupported_sec_levels", usm_unsupported_sec_levels);
    N("usm_not_in_time_windows", usm_not_in_time_windows);
    N("usm_unknown_user_names", usm_unknown_user_names);
    N("usm_unknown_engine_ids", usm_unknown_engine_ids);
    N("usm_wrong_digests", usm_wrong_digests);
    N("usm_decryption_errors", usm_decryption_errors);
    N("requests_device", requests_device);
    N("requests_dataset", requests_dataset);
    N("dropped", dropped);
    N("traps_sent", traps_sent);
    N("informs_acked", informs_acked);
    N("traps_failed", traps_failed);
    N("traps_paced", traps_paced);
#undef N
    return o;
}

/* ------------------------------------------------------------------ traps */

/* Literal varbind value as text: a string as is, a number as an integer, null as "". */
static bool copy_value(const cJSON *v, char *dst, size_t cap)
{
    if (cJSON_IsString(v)) {
        if (strlen(v->valuestring) >= cap) {
            return false;
        }
        snprintf(dst, cap, "%s", v->valuestring);
    } else if (cJSON_IsNumber(v)) {
        snprintf(dst, cap, "%.0f", v->valuedouble);
    } else if (cJSON_IsNull(v)) {
        dst[0] = 0;
    } else {
        return false;
    }
    return true;
}

/* One trap call: the request and the arrays it owns (PSRAM). */
typedef struct {
    snmp_agent_trap_t req;
    snmp_agent_trap_vb_t *vb;
    snmp_agent_trap_receiver_t *rc;
    snmp_agent_trap_result_t *res;
} trap_call_t;

static void wipe_passwords(trap_call_t *c)
{
    for (size_t i = 0; c->rc && i < c->req.nreceivers; i++) {
        memset(c->rc[i].auth_pass, 0, sizeof(c->rc[i].auth_pass));
        memset(c->rc[i].priv_pass, 0, sizeof(c->rc[i].priv_pass));
    }
}

static void call_free(trap_call_t *c)
{
    wipe_passwords(c);
    sa_free(c->vb);
    sa_free(c->rc);
    sa_free(c->res);
    memset(c, 0, sizeof(*c));
}

/* JSON -> owned request; false + err (nothing allocated) on a bad request. */
static bool parse_trap(const cJSON *args, trap_call_t *call, char *err, size_t n)
{
    memset(call, 0, sizeof(*call));
    if (!cJSON_IsObject(args)) {
        msgf(err, n, "expected a JSON object");
        return false;
    }
    snmp_agent_trap_t req;
    memset(&req, 0, sizeof(req));
    const char *oid = jstr(args, "oid");
    if (!oid) oid = jstr(args, "trap_oid");
    if (!oid) oid = jstr(args, "standard");
    if (!oid || strlen(oid) >= sizeof(req.trap_oid)) {
        msgf(err, n, "'oid': a notification OID or coldStart|warmStart|linkDown|linkUp|authenticationFailure");
        return false;
    }
    snprintf(req.trap_oid, sizeof(req.trap_oid), "%s", oid);
    if (!take_str(args, "dataset", req.dataset, sizeof(req.dataset), err, n)) {
        return false;
    }
    const cJSON *t = cJSON_GetObjectItemCaseSensitive(args, "timeout_ms");
    const cJSON *r = cJSON_GetObjectItemCaseSensitive(args, "retries");
    req.timeout_ms = cJSON_IsNumber(t) ? t->valueint : 0;
    req.retries = cJSON_IsNumber(r) ? r->valueint : -1;

    const cJSON *vbs = cJSON_GetObjectItemCaseSensitive(args, "varbinds");
    const cJSON *rcvs = cJSON_GetObjectItemCaseSensitive(args, "receivers");
    if (vbs && !cJSON_IsArray(vbs)) {
        msgf(err, n, "'varbinds' must be an array");
        return false;
    }
    if (!cJSON_IsArray(rcvs) || cJSON_GetArraySize(rcvs) < 1) {
        msgf(err, n, "'receivers' must be a non-empty array of {host, port, version, ...}");
        return false;
    }
    int nvb = cJSON_GetArraySize(vbs), nr = cJSON_GetArraySize(rcvs);
    if (nvb > SNMP_AGENT_TRAP_MAX_VBS || nr > SNMP_AGENT_TRAP_MAX_RECEIVERS) {
        snprintf(err, n, "at most %d varbinds and %d receivers", SNMP_AGENT_TRAP_MAX_VBS, SNMP_AGENT_TRAP_MAX_RECEIVERS);
        return false;
    }
    snmp_agent_trap_vb_t *vb = nvb ? sa_calloc_big((size_t)nvb, sizeof(*vb)) : NULL;
    snmp_agent_trap_receiver_t *rc = sa_calloc_big((size_t)nr, sizeof(*rc));
    snmp_agent_trap_result_t *res = sa_calloc_big((size_t)nr, sizeof(*res));
    bool good = false;
    if ((nvb && !vb) || !rc || !res) {
        msgf(err, n, "out of memory");
        goto done;
    }
    int i = 0;
    const cJSON *e;
    cJSON_ArrayForEach(e, vbs) {
        snmp_agent_trap_vb_t *d = &vb[i];
        bool ok;
        if (cJSON_IsString(e)) {
            ok = strlen(e->valuestring) < sizeof(d->ref);
            snprintf(d->ref, sizeof(d->ref), "%s", e->valuestring);
        } else {
            const char *ref = jstr(e, "ref");
            if (!ref) ref = jstr(e, "oid");
            ok = cJSON_IsObject(e) && ref && strlen(ref) < sizeof(d->ref) &&
                 take_str(e, "dataset", d->dataset, sizeof(d->dataset), NULL, 0) &&
                 take_str(e, "type", d->type, sizeof(d->type), NULL, 0);
            if (ok) {
                snprintf(d->ref, sizeof(d->ref), "%s", ref);
                const cJSON *val = cJSON_GetObjectItemCaseSensitive(e, "value");
                if (val) {
                    ok = copy_value(val, d->value, sizeof(d->value));
                    if (ok && !d->type[0]) {
                        snprintf(d->type, sizeof(d->type), "%s", cJSON_IsNumber(val) ? "i" : "s");
                    }
                } else if (d->type[0] && strcmp(d->type, "n") && strcmp(d->type, "null")) {
                    ok = false;
                }
            }
        }
        if (!ok) {
            snprintf(err, n, "varbinds[%d]: \"ref\" or {ref|oid, dataset?, type?, value?}", i);
            goto done;
        }
        i++;
    }
    i = 0;
    cJSON_ArrayForEach(e, rcvs) {
        snmp_agent_trap_receiver_t *d = &rc[i];
        const char *ver = jstr(e, "version");
        const cJSON *port = cJSON_GetObjectItemCaseSensitive(e, "port");
        const char *lvl = jstr(e, "security_level");
        bool ok = cJSON_IsObject(e) && take_str(e, "host", d->host, sizeof(d->host), NULL, 0) && d->host[0] &&
                  take_str(e, "community", d->community, sizeof(d->community), NULL, 0) &&
                  take_str(e, "user", d->user, sizeof(d->user), NULL, 0) &&
                  take_str(e, "level", d->level, sizeof(d->level), NULL, 0) &&
                  take_str(e, "auth", d->auth, sizeof(d->auth), NULL, 0) &&
                  take_str(e, "priv", d->priv, sizeof(d->priv), NULL, 0) &&
                  take_str(e, "auth_pass", d->auth_pass, sizeof(d->auth_pass), NULL, 0) &&
                  take_str(e, "priv_pass", d->priv_pass, sizeof(d->priv_pass), NULL, 0) &&
                  take_bool(e, "inform", &d->inform, NULL, 0) &&
                  (!port || (cJSON_IsNumber(port) && port->valueint >= 1 && port->valueint <= 65535)) &&
                  (!ver || !strcmp(ver, "v2c") || !strcmp(ver, "v3")) && (!lvl || strlen(lvl) < sizeof(d->level));
        if (!ok) {
            snprintf(err, n, "receivers[%d]: {host, port 1..65535, version v2c|v3, inform, community | user, "
                             "security_level, auth, auth_pass, priv, priv_pass} (v1 is not supported)", i);
            goto done;
        }
        if (lvl) {
            snprintf(d->level, sizeof(d->level), "%s", lvl);
        }
        d->port = port ? (uint16_t)port->valueint : 162;
        d->v3 = ver && !strcmp(ver, "v3");
        i++;
    }
    req.vbs = vb;
    req.nvb = (size_t)nvb;
    req.receivers = rc;
    req.nreceivers = (size_t)nr;
    call->req = req;
    call->vb = vb;
    call->rc = rc;
    call->res = res;
    good = true;
done:
    if (!good) {
        for (int k = 0; rc && k < nr; k++) {
            memset(rc[k].auth_pass, 0, sizeof(rc[k].auth_pass));
            memset(rc[k].priv_pass, 0, sizeof(rc[k].priv_pass));
        }
        sa_free(vb);
        sa_free(rc);
        sa_free(res);
    }
    return good;
}

/* A receiver counts as sent when the trap left or the inform was acknowledged. */
static bool result_good(const snmp_agent_trap_result_t *r)
{
    return !strcmp(r->status, "sent") || !strcmp(r->status, "acked");
}

/* Fills the send_trap output keys; receivers from `done` on are "pending". */
static void put_results(cJSON *out, const trap_call_t *c, uint32_t uptime, size_t done)
{
    sa_oid_t to;
    char buf[SNMP_AGENT_OID_STR_MAX];
    buf[0] = 0;
    /* report the numeric notification OID */
    if (sa_trap_oid_parse(c->req.trap_oid, &to)) {
        sa_oid_format(&to, buf, sizeof(buf));
    }
    cJSON_AddStringToObject(out, "trap_oid", buf[0] ? buf : c->req.trap_oid);
    cJSON_AddNumberToObject(out, "uptime", uptime);
    int sent = 0, acked = 0, failed = 0;
    cJSON *arr = cJSON_AddArrayToObject(out, "results");
    for (size_t k = 0; k < c->req.nreceivers; k++) {
        const snmp_agent_trap_receiver_t *rc = &c->rc[k];
        const snmp_agent_trap_result_t *res = &c->res[k];
        cJSON *o = cJSON_CreateObject();
        if (!cJSON_AddItemToArray(arr, o)) {   /* no array (out of memory): o would leak (L9) */
            cJSON_Delete(o);
            o = NULL;   /* the cJSON_Add* below are no-ops; the counts stay right */
        }
        cJSON_AddStringToObject(o, "host", rc->host);
        cJSON_AddNumberToObject(o, "port", rc->port);
        cJSON_AddStringToObject(o, "version", rc->v3 ? "v3" : "v2c");
        cJSON_AddBoolToObject(o, "inform", rc->inform);
        if (k >= done) {
            cJSON_AddStringToObject(o, "status", "pending");
            continue;
        }
        cJSON_AddStringToObject(o, "status", res->status);
        if (res->error[0]) cJSON_AddStringToObject(o, "error", res->error);
        if (res->attempts > 1) cJSON_AddNumberToObject(o, "attempts", res->attempts);
        if (!strcmp(res->status, "acked")) cJSON_AddNumberToObject(o, "rtt_ms", res->rtt_ms);
        if (res->engine_id[0]) cJSON_AddStringToObject(o, "engine_id", res->engine_id);
        if (res->level[0]) cJSON_AddStringToObject(o, "security_level", res->level);
        bool good = result_good(res);
        sent += good;
        acked += !strcmp(res->status, "acked");
        failed += !good;
    }
    cJSON_AddNumberToObject(out, "sent", sent);
    cJSON_AddNumberToObject(out, "acked", acked);
    cJSON_AddNumberToObject(out, "failed", failed);
}

cJSON *snmp_agent_json_send_trap(const cJSON *args, char *err, size_t n)
{
    trap_call_t c;
    if (!parse_trap(args, &c, err, n)) {
        return NULL;
    }
    uint32_t uptime = 0;
    cJSON *out = NULL;
    if (snmp_agent_send_trap(&c.req, c.res, &uptime, err, n) == ESP_OK) {
        out = cJSON_CreateObject();
        if (out) {
            put_results(out, &c, uptime, c.req.nreceivers);
        }
    }
    call_free(&c);
    return out;
}

/* ------------------------------------------------------------------ trap jobs (audit H3) */

/* Informs wait for acknowledgements, so REST and MCP (which run in the 8080 server task) never
 * send themselves: they queue a job here and wait a few seconds at most. One worker task runs
 * the jobs in order. The table is guarded by sa_lock(), held only for short reads/updates. */
enum { JOB_FREE = 0, JOB_QUEUED, JOB_RUNNING, JOB_DONE, JOB_ERROR };

typedef struct {
    uint32_t id;             /* 0 = never used */
    int state;
    trap_call_t call;
    uint32_t uptime;
    size_t done;             /* receivers finished (results[0..done) are final) */
    char err[160];
    int64_t end_us;
    void *sig;               /* given when the job ends */
} job_t;

static job_t *s_jobs;        /* SNMP_AGENT_TRAP_JOBS_KEPT slots, PSRAM */
static void *s_job_wake;
static uint32_t s_job_next = 1;
static snmp_agent_trap_done_fn s_done_fn;
static void *s_done_ctx;

void snmp_agent_set_trap_done_hook(snmp_agent_trap_done_fn fn, void *ctx)
{
    sa_lock();
    s_done_fn = fn;
    s_done_ctx = ctx;
    sa_unlock();
}

static const char *job_state_name(int st)
{
    switch (st) {
    case JOB_QUEUED: return "queued";
    case JOB_RUNNING: return "running";
    case JOB_DONE: return "done";
    default: return "error";
    }
}

static bool job_finished(int st)
{
    return st == JOB_DONE || st == JOB_ERROR;
}

static void job_progress(void *ctx, size_t done)
{
    job_t *j = ctx;
    sa_lock();
    j->done = done;
    sa_unlock();
}

/* Long-lived resources of the worker, made once when it starts (at boot, see
 * snmp_agent_json_trap_start): the UDP socket (lwIP's mailbox queue and this task's netconn
 * semaphore are internal RAM) and the message buffers (PSRAM). A job then allocates nothing
 * in internal RAM, so nothing of it stays behind between other allocations (fragmentation). */
static void job_worker(void *arg)
{
    (void)arg;
    int sock = sa_trap_socket_open();
    uint8_t *work = sa_malloc_big(SA_TRAP_WORK_SIZE);
    for (;;) {
        sa_sig_take(s_job_wake, 1000);
        sa_trap_socket_drain(sock);   /* late acks of finished jobs, strays */
        for (;;) {
            job_t *j = NULL;
            sa_lock();
            for (int i = 0; i < SNMP_AGENT_TRAP_JOBS_KEPT; i++) {
                if (s_jobs[i].state == JOB_QUEUED && (!j || s_jobs[i].id < j->id)) {
                    j = &s_jobs[i];
                }
            }
            if (j) {
                j->state = JOB_RUNNING;
            }
            sa_unlock();
            if (!j) {
                break;
            }
            /* a running slot is never reused or freed, so its call is read without the lock */
            char err[sizeof(j->err)] = "";
            uint32_t uptime = 0;
            if (sock < 0) {
                sock = sa_trap_socket_open();   /* none at boot (no free socket): retry per job */
            }
            if (!work) {
                work = sa_malloc_big(SA_TRAP_WORK_SIZE);
            }
            /* sock < 0 / work NULL: sa_trap_run makes and frees its own for this job */
            esp_err_t e = sa_trap_run(&j->call.req, j->call.res, &uptime, err, sizeof(err), job_progress, j, sock,
                                      work);
            sa_trap_socket_drain(sock);
            int sent = 0, acked = 0, failed = 0;
            for (size_t k = 0; e == ESP_OK && k < j->call.req.nreceivers; k++) {
                bool good = result_good(&j->call.res[k]);
                sent += good;
                acked += !strcmp(j->call.res[k].status, "acked");
                failed += !good;
            }
            sa_lock();
            wipe_passwords(&j->call);
            j->uptime = uptime;
            j->done = e == ESP_OK ? j->call.req.nreceivers : j->done;
            snprintf(j->err, sizeof(j->err), "%s", e == ESP_OK ? "" : (err[0] ? err : "send failed"));
            j->state = e == ESP_OK ? JOB_DONE : JOB_ERROR;
            j->end_us = sa_now_us();
            uint32_t id = j->id;
            void *sig = j->sig;
            snmp_agent_trap_done_fn fn = s_done_fn;
            void *fctx = s_done_ctx;
            sa_unlock();
            sa_sig_give(sig);
            if (e == ESP_OK && fn) {
                fn(id, sent, acked, failed, fctx);
            }
        }
    }
}

/* Allocates the table and starts the worker: at boot (snmp_agent_json_trap_start), else on
 * first use. */
static bool jobs_ready(void)
{
    sa_trap_lock();   /* creates the trap and save mutexes now, not at the first job or config write */
    sa_trap_unlock();
    sa_save_lock();
    sa_save_unlock();
    sa_lock();
    bool ok = s_jobs != NULL;
    if (!ok) {
        job_t *t = sa_calloc_big(SNMP_AGENT_TRAP_JOBS_KEPT, sizeof(*t));
        void *wake = sa_sig_create();
        ok = t && wake;
        for (int i = 0; ok && i < SNMP_AGENT_TRAP_JOBS_KEPT; i++) {
            t[i].sig = sa_sig_create();
            ok = t[i].sig != NULL;
        }
        if (ok) {
            s_jobs = t;
            s_job_wake = wake;
            ok = sa_worker_start(job_worker, NULL);
            if (!ok) {
                s_jobs = NULL;   /* the signals stay allocated: tiny, and a retry is rare */
            }
        }
        if (!ok) {
            sa_free(t);
        }
    }
    sa_unlock();
    return ok;
}

esp_err_t snmp_agent_json_trap_start(void)
{
    return jobs_ready() ? ESP_OK : ESP_ERR_NO_MEM;
}

/* Slot of job id, or NULL (unknown, or its slot was reused); sa_lock held. */
static job_t *job_find(uint32_t id)
{
    for (int i = 0; s_jobs && id && i < SNMP_AGENT_TRAP_JOBS_KEPT; i++) {
        if (s_jobs[i].id == id && s_jobs[i].state != JOB_FREE) {
            return &s_jobs[i];
        }
    }
    return NULL;
}

/* The job as JSON; sa_lock() held. */
static cJSON *job_json(const job_t *j)
{
    cJSON *o = cJSON_CreateObject();
    if (!o) {
        return NULL;
    }
    cJSON_AddNumberToObject(o, "job", j->id);
    cJSON_AddStringToObject(o, "state", job_state_name(j->state));
    if (j->state == JOB_ERROR) {
        cJSON_AddStringToObject(o, "error", j->err);
        return o;
    }
    size_t done = j->state == JOB_DONE ? j->call.req.nreceivers : j->done;
    put_results(o, &j->call, j->uptime, done);
    if (j->state != JOB_DONE) {
        cJSON_AddNumberToObject(o, "pending", (double)(j->call.req.nreceivers - done));
    }
    return o;
}

esp_err_t snmp_agent_json_trap_status(uint32_t id, cJSON **out)
{
    *out = NULL;
    sa_lock();
    const job_t *j = job_find(id);
    if (j) {
        *out = job_json(j);
    }
    sa_unlock();
    if (!j) {
        return ESP_ERR_NOT_FOUND;
    }
    return *out ? ESP_OK : ESP_ERR_NO_MEM;
}

/* Validates (no live reads), queues into a free slot or the oldest finished one, wakes the
 * worker, then waits on the slot's signal until the job ends or wait_ms passes. */
esp_err_t snmp_agent_json_trap_submit(const cJSON *args, int wait_ms, cJSON **out, char *err, size_t n)
{
    *out = NULL;
    if (err && n) {
        err[0] = 0;
    }
    trap_call_t c;
    if (!parse_trap(args, &c, err, n)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (sa_trap_check(&c.req, err, n) != ESP_OK) {
        call_free(&c);
        return ESP_ERR_INVALID_ARG;
    }
    if (!jobs_ready()) {
        call_free(&c);
        msgf(err, n, "out of memory (trap worker)");
        return ESP_ERR_NO_MEM;
    }
    sa_lock();
    int active = 0;
    job_t *slot = NULL;
    for (int i = 0; i < SNMP_AGENT_TRAP_JOBS_KEPT; i++) {
        job_t *j = &s_jobs[i];
        if (j->state == JOB_QUEUED || j->state == JOB_RUNNING) {
            active++;
        } else if (!slot || (slot->state != JOB_FREE && (j->state == JOB_FREE || j->end_us < slot->end_us))) {
            slot = j;   /* a free slot, else the finished job that ended first */
        }
    }
    if (active >= SNMP_AGENT_TRAP_JOBS_ACTIVE || !slot) {
        sa_unlock();
        call_free(&c);
        if (err && n) {
            snprintf(err, n, "busy: %d trap jobs are queued or running; retry later", active);
        }
        return ESP_ERR_INVALID_STATE;
    }
    call_free(&slot->call);
    slot->call = c;
    slot->id = s_job_next++;
    if (!s_job_next) {
        s_job_next = 1;
    }
    slot->state = JOB_QUEUED;
    slot->uptime = 0;
    slot->done = 0;
    slot->err[0] = 0;
    slot->end_us = 0;
    uint32_t id = slot->id;
    void *sig = slot->sig;
    while (sa_sig_take(sig, 0)) {
        /* drop a give left over from the slot's previous job */
    }
    sa_unlock();
    sa_sig_give(s_job_wake);

    if (wait_ms < 0) {
        wait_ms = 0;
    }
    if (wait_ms > SNMP_AGENT_TRAP_WAIT_MAX_MS) {
        wait_ms = SNMP_AGENT_TRAP_WAIT_MAX_MS;
    }
    const int64_t until = sa_now_us() + (int64_t)wait_ms * 1000;
    for (;;) {
        sa_lock();
        const job_t *j = job_find(id);
        bool fin = !j || job_finished(j->state);
        sa_unlock();
        int64_t left = until - sa_now_us();
        if (fin || left <= 0) {
            break;
        }
        sa_sig_take(sig, (uint32_t)((left + 999) / 1000));
    }
    esp_err_t e = ESP_OK;
    sa_lock();
    const job_t *j = job_find(id);
    if (j && j->state == JOB_ERROR) {
        msgf(err, n, j->err);
        e = ESP_ERR_INVALID_ARG;
    } else if (j) {
        *out = job_json(j);
        e = *out ? ESP_OK : ESP_ERR_NO_MEM;
        if (!*out && err && n) {
            snprintf(err, n, "out of memory for the answer; job %u was queued: poll it", (unsigned)id);
        }
    } else {
        msgf(err, n, "trap job result no longer available");
        e = ESP_ERR_NOT_FOUND;
    }
    sa_unlock();
    return e;
}
