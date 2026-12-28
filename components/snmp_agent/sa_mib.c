/* Generic MIB engine: scalars and conceptual tables described by sa_mib_obj_t, with exact and
 * next-instance lookups in lexicographic OID order (tables column by column, rows ascending).
 * The lwIP glue (sa_lwip.c) and the host test responder both sit on top of it.
 * Lookups take sa_lock for the whole call, so getters see one consistent poll snapshot; they
 * run in the SNMP task, or in the caller of snmp_agent_read_oid. No allocation: row lists are
 * built on the stack (SA_ROWS_MAX x SA_IDX_MAX words). */
#include <string.h>
#include "sa_internal.h"

/* ------------------------------------------------------------------ values
 * Setters fill a value in lwIP's raw layout (see snmp_agent_value_t); strings and OIDs are
 * truncated to SNMP_AGENT_VALUE_MAX bytes. */

void sa_val_int(sa_val_t *v, int32_t i)
{
    v->type = ASN_INTEGER;
    v->len = 4;
    v->v.i32 = i;
}

void sa_val_u32(sa_val_t *v, uint8_t type, uint32_t u)
{
    v->type = type;
    v->len = 4;
    v->v.u32 = u;
}

void sa_val_u64(sa_val_t *v, uint64_t u)
{
    v->type = ASN_COUNTER64;
    v->len = 8;
    v->v.u64 = u;
}

void sa_val_bytes(sa_val_t *v, const void *p, size_t n)
{
    if (n > SNMP_AGENT_VALUE_MAX) {
        n = SNMP_AGENT_VALUE_MAX;
    }
    v->type = ASN_OCTET_STR;
    v->len = (uint16_t)n;
    if (n) {
        memcpy(v->v.bytes, p, n);
    }
}

void sa_val_str(sa_val_t *v, const char *s)
{
    sa_val_bytes(v, s ? s : "", s ? strlen(s) : 0);
}

void sa_val_oid(sa_val_t *v, const uint32_t *oid, size_t n)
{
    if (n > SNMP_AGENT_VALUE_MAX / 4) {
        n = SNMP_AGENT_VALUE_MAX / 4;
    }
    v->type = ASN_OID;
    v->len = (uint16_t)(n * 4);
    memcpy(v->v.oid, oid, n * 4);
}

void sa_val_ip(sa_val_t *v, uint32_t ip_net_order)
{
    v->type = ASN_IPADDR;
    v->len = 4;
    memcpy(v->v.bytes, &ip_net_order, 4);
}

void sa_val_truth(sa_val_t *v, bool b)
{
    sa_val_int(v, b ? 1 : 2);
}

/* ------------------------------------------------------------------ engine */

/* Lexicographic OID compare (a shorter prefix sorts first): -1, 0, 1. */
static int cmp_raw(const uint32_t *a, size_t al, const uint32_t *b, size_t bl)
{
    size_t n = al < bl ? al : bl;
    for (size_t i = 0; i < n; i++) {
        if (a[i] != b[i]) {
            return a[i] < b[i] ? -1 : 1;
        }
    }
    return al == bl ? 0 : (al < bl ? -1 : 1);
}

static bool row_exists(const sa_mib_obj_t *o, const uint32_t *idx, size_t idx_len)
{
    if (idx_len != o->idx_len) {
        return false;
    }
    uint32_t rows[SA_ROWS_MAX][SA_IDX_MAX];
    size_t n = o->rows(rows, SA_ROWS_MAX);
    for (size_t r = 0; r < n; r++) {
        if (!memcmp(rows[r], idx, idx_len * 4)) {
            return true;
        }
    }
    return false;
}

static bool has_col(const sa_mib_obj_t *o, uint32_t col)
{
    for (size_t i = 0; i < o->ncols; i++) {
        if (o->cols[i] == col) {
            return true;
        }
    }
    return false;
}

/* Scalar: <obj>.0; table: <entry>.<column>.<index>, column accessible and row present. */
bool sa_mib_get(const sa_mib_module_t *m, const uint32_t *sub, size_t len, sa_val_t *v)
{
    bool ok = false;
    sa_lock();
    for (size_t i = 0; i < m->nobjs && !ok; i++) {
        const sa_mib_obj_t *o = &m->objs[i];
        if (len <= o->sub_len || memcmp(sub, o->sub, o->sub_len * 4)) {
            continue;
        }
        const uint32_t *rest = sub + o->sub_len;
        size_t rl = len - o->sub_len;
        if (!o->cols) {
            ok = rl == 1 && rest[0] == 0 && o->get(o, 0, NULL, v);
        } else if (rl >= 2 && has_col(o, rest[0]) && row_exists(o, rest + 1, rl - 1)) {
            ok = o->get(o, rest[0], rest + 1, v);
        }
        break;
    }
    sa_unlock();
    return ok;
}

/* Objects are scanned in ascending order and the first candidate after sub that has a value
 * wins. A table is walked column by column, rows ascending, which is its OID order. A getter
 * that answers false (no value) is skipped, so holes do not end a walk. */
bool sa_mib_next(const sa_mib_module_t *m, const uint32_t *sub, size_t len, sa_oid_t *next, sa_val_t *v)
{
    uint32_t cand[16];
    bool ok = false;
    sa_lock();
    for (size_t i = 0; i < m->nobjs && !ok; i++) {
        const sa_mib_obj_t *o = &m->objs[i];
        memcpy(cand, o->sub, o->sub_len * 4);
        if (!o->cols) {
            cand[o->sub_len] = 0;
            size_t cl = o->sub_len + 1u;
            if (cmp_raw(cand, cl, sub, len) > 0 && o->get(o, 0, NULL, v)) {
                memcpy(next->v, cand, cl * 4);
                next->len = (uint8_t)cl;
                ok = true;
            }
            continue;
        }
        /* skip a whole table that lies before the start point */
        uint32_t end[8];
        memcpy(end, o->sub, o->sub_len * 4);
        end[o->sub_len] = 0xFFFFFFFFu;
        if (cmp_raw(end, o->sub_len + 1u, sub, len) < 0) {
            continue;
        }
        uint32_t rows[SA_ROWS_MAX][SA_IDX_MAX];
        size_t nrows = o->rows(rows, SA_ROWS_MAX);
        for (size_t c = 0; c < o->ncols && !ok; c++) {
            for (size_t r = 0; r < nrows && !ok; r++) {
                cand[o->sub_len] = o->cols[c];
                memcpy(cand + o->sub_len + 1, rows[r], o->idx_len * 4);
                size_t cl = o->sub_len + 1u + o->idx_len;
                if (cmp_raw(cand, cl, sub, len) > 0 && o->get(o, o->cols[c], rows[r], v)) {
                    memcpy(next->v, cand, cl * 4);
                    next->len = (uint8_t)cl;
                    ok = true;
                }
            }
        }
    }
    sa_unlock();
    return ok;
}

/* ------------------------------------------------------------------ module registry */

size_t sa_mib_modules(const sa_mib_module_t **out, size_t max)
{
    const sa_mib_module_t *all[] = { &sa_mod_interfaces, &sa_mod_ifmib, &sa_mod_entity, &sa_mod_sensor,
                                     &sa_mod_private };
    size_t n = SA_ARRAY_LEN(all) < max ? SA_ARRAY_LEN(all) : max;
    memcpy(out, all, n * sizeof(all[0]));
    return n;
}

bool sa_mib_read(const uint32_t *oid, size_t len, sa_val_t *v)
{
    const sa_mib_module_t *mods[8];
    size_t n = sa_mib_modules(mods, 8);
    for (size_t i = 0; i < n; i++) {
        const sa_oid_t *b = &mods[i]->base;
        if (len > b->len && !memcmp(oid, b->v, b->len * 4)) {
            return sa_mib_get(mods[i], oid + b->len, len - b->len, v);
        }
    }
    return false;
}

/* Next instance across the agent's modules: continue inside the module that contains oid, or
 * start at the first module after it. */
bool sa_mib_read_next(const uint32_t *oid, size_t len, sa_oid_t *next, sa_val_t *v)
{
    const sa_mib_module_t *mods[8];
    size_t n = sa_mib_modules(mods, 8);
    for (size_t i = 0; i < n; i++) {
        const sa_oid_t *b = &mods[i]->base;
        sa_oid_t rel;
        bool found;
        if (len >= b->len && !memcmp(oid, b->v, b->len * 4)) {
            found = sa_mib_next(mods[i], oid + b->len, len - b->len, &rel, v);
        } else if (cmp_raw(oid, len, b->v, b->len) < 0) {
            found = sa_mib_next(mods[i], NULL, 0, &rel, v);
        } else {
            continue;
        }
        if (found && b->len + rel.len <= SA_OID_MAX) {
            memcpy(next->v, b->v, b->len * 4);
            memcpy(next->v + b->len, rel.v, rel.len * 4);
            next->len = (uint8_t)(b->len + rel.len);
            return true;
        }
    }
    return false;
}
