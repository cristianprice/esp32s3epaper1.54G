/* IF-MIB: interfaces group (ifNumber, ifTable) and ifMIBObjects (ifXTable, ifTableLastChange,
 * ifStackLastChange) for the two Wi-Fi interfaces. ifIndex 1 = station wlan0, 2 = soft-AP ap0,
 * whatever lwIP's netif numbers are. Counters come from lwIP's per-netif MIB2 counters through
 * sa_ifctr_t accumulators, so they continue across netif re-creation (mode switches) and
 * extend to 64 bits. The getters run under sa_lock and read only the poll's snapshot (g_sa);
 * the accumulators are updated by the 1 s poll (sa_poll.c). Same on every board. */
#include <string.h>
#include "sa_internal.h"

/* ------------------------------------------------------------------ counters */

/* Folds one 32-bit netif sample into the 64-bit accumulators (poll, sa_lock held). */
void sa_ifctr_update(sa_ifctr_t *c, const sa_netif_sample_t *s)
{
    if (!s->present) {
        c->attached = false;   /* keep the totals; the next netif starts from zero */
        return;
    }
    if (!c->attached || s->gen != c->gen) {
        /* (re-)added: lwIP reset the counters to zero at netif_add, so all it counted since
         * then is new */
        for (int i = 0; i < SA_NCTR; i++) {
            c->acc[i] += s->ctr[i];
            c->last[i] = s->ctr[i];
        }
        c->gen = s->gen;
        c->attached = true;
        return;
    }
    for (int i = 0; i < SA_NCTR; i++) {
        c->acc[i] += (uint32_t)(s->ctr[i] - c->last[i]);   /* modulo 2^32: survives a wrap */
        c->last[i] = s->ctr[i];
    }
}

/* Nominal maximum rate of the PHY mode for ifSpeed (HT20: MCS7 with short guard interval,
 * HT40: MCS7 SGI, LR: Espressif long range); 0 = unknown. */
uint32_t sa_phy_speed_bps(sa_phy_t phy)
{
    switch (phy) {
    case SA_PHY_11B:  return 11000000;
    case SA_PHY_11G:  return 54000000;
    case SA_PHY_HT20: return 72200000;
    case SA_PHY_HT40: return 150000000;
    case SA_PHY_LR:   return 1000000;
    default:          return 0;
    }
}

/* ifOperStatus with ifLastChange (sysUpTime of the last change; 0 for the state at start). */
static void set_oper(sa_if_t *i, int oper, uint32_t now_cs)
{
    if (!i->known) {
        i->known = true;
        i->last_change_cs = 0;   /* state entered before the agent started */
    } else if (i->oper != oper) {
        i->last_change_cs = now_cs;
    }
    i->oper = oper;
}

/* Station: up with an IP, dormant(5) while it is enabled and still trying (RFC 2863: waiting
 * for an external event), else down. Soft-AP: up while the AP runs. */
void sa_if_apply_wifi(sa_if_t ifs[2], const sa_wifi_t *w, uint32_t now_cs)
{
    sa_if_t *sta = &ifs[0], *ap = &ifs[1];
    int oper = w->sta_connected ? SA_IF_UP : (w->sta_connecting ? SA_IF_DORMANT : SA_IF_DOWN);
    sta->admin = (w->mode == SA_WIFI_STA || w->sta_connecting) ? SA_IF_UP : SA_IF_DOWN;
    set_oper(sta, oper, now_cs);
    sta->speed_bps = oper == SA_IF_UP ? sa_phy_speed_bps(w->sta_phy) : 0;

    ap->admin = (w->mode == SA_WIFI_AP || w->ap_active) ? SA_IF_UP : SA_IF_DOWN;
    set_oper(ap, w->ap_active ? SA_IF_UP : SA_IF_DOWN, now_cs);
    ap->speed_bps = w->ap_active ? sa_phy_speed_bps(w->ap_phy) : 0;
}

/* ------------------------------------------------------------------ rows */

static size_t if_rows(uint32_t rows[][SA_IDX_MAX], size_t max)
{
    size_t n = 0;
    for (uint32_t i = 1; i <= SNMP_AGENT_IF_COUNT && n < max; i++) {
        rows[n++][0] = i;
    }
    return n;
}

static const sa_if_t *if_of(const uint32_t *idx)
{
    return (idx[0] >= 1 && idx[0] <= SNMP_AGENT_IF_COUNT) ? &g_sa.ifs[idx[0] - 1] : NULL;
}

/* Counter32 columns are the low 32 bits of the 64-bit totals, so ifInOctets always equals
 * ifHCInOctets mod 2^32. */
static uint32_t c32(const sa_if_t *i, int c)
{
    return (uint32_t)i->ctr.acc[c];
}

/* ------------------------------------------------------------------ interfaces group */

static const uint32_t ZERO_DOT_ZERO[] = { 0, 0 };

static bool if_number(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o; (void)col; (void)idx;
    sa_val_int(v, SNMP_AGENT_IF_COUNT);
    return true;
}

static bool if_table(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o;
    const sa_if_t *i = if_of(idx);
    if (!i) {
        return false;
    }
    bool sta = idx[0] == 1;
    switch (col) {
    case 1:  sa_val_int(v, (int32_t)idx[0]); break;
    case 2:  sa_val_str(v, sta ? "ESP32-S3 Wi-Fi station" : "ESP32-S3 Wi-Fi soft-AP"); break;
    case 3:  sa_val_int(v, 71); break;                                   /* ieee80211 */
    case 4:  sa_val_int(v, 1500); break;
    case 5:  sa_val_u32(v, ASN_GAUGE32, i->speed_bps); break;
    case 6:  sa_val_bytes(v, sta ? g_sa.board.mac_sta : g_sa.board.mac_ap, 6); break;
    case 7:  sa_val_int(v, i->admin ? i->admin : SA_IF_DOWN); break;
    case 8:  sa_val_int(v, i->oper ? i->oper : SA_IF_DOWN); break;
    case 9:  sa_val_u32(v, ASN_TIMETICKS, i->last_change_cs); break;
    case 10: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_INOCT)); break;
    case 11: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_INUCAST)); break;
    case 12: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_INNUCAST)); break;
    case 13: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_INDISC)); break;
    case 14: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_INERR)); break;
    case 15: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_INUNK)); break;
    case 16: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_OUTOCT)); break;
    case 17: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_OUTUCAST)); break;
    case 18: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_OUTNUCAST)); break;
    case 19: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_OUTDISC)); break;
    case 20: sa_val_u32(v, ASN_COUNTER32, c32(i, SA_C_OUTERR)); break;
    case 21: sa_val_u32(v, ASN_GAUGE32, 0); break;                       /* ifOutQLen */
    case 22: sa_val_oid(v, ZERO_DOT_ZERO, 2); break;                     /* ifSpecific */
    default: return false;
    }
    return true;
}

static const uint8_t IF_COLS[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22 };

static const sa_mib_obj_t IF_OBJS[] = {
    { .sub = { 1 }, .sub_len = 1, .get = if_number },                                   /* ifNumber */
    { .sub = { 2, 1 }, .sub_len = 2, .cols = IF_COLS, .ncols = sizeof(IF_COLS), .idx_len = 1,
      .rows = if_rows, .get = if_table },                                               /* ifEntry */
};

const sa_mib_module_t sa_mod_interfaces = {   /* flash, not DRAM (audit L8) */
    .name = "interfaces",
    .base = { .v = { 1, 3, 6, 1, 2, 1, 2 }, .len = 7 },
    .objs = IF_OBJS,
    .nobjs = SA_ARRAY_LEN(IF_OBJS),
};

/* ------------------------------------------------------------------ ifMIB (ifXTable) */

static bool ifx_table(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o;
    const sa_if_t *i = if_of(idx);
    if (!i) {
        return false;
    }
    const uint64_t *a = i->ctr.acc;
    switch (col) {
    case 1:  sa_val_str(v, idx[0] == 1 ? "wlan0" : "ap0"); break;
    /* lwIP counts multicast and broadcast together (NUcast): reported as multicast */
    case 2:  sa_val_u32(v, ASN_COUNTER32, (uint32_t)a[SA_C_INNUCAST]); break;
    case 3:  sa_val_u32(v, ASN_COUNTER32, 0); break;
    case 4:  sa_val_u32(v, ASN_COUNTER32, (uint32_t)a[SA_C_OUTNUCAST]); break;
    case 5:  sa_val_u32(v, ASN_COUNTER32, 0); break;
    case 6:  sa_val_u64(v, a[SA_C_INOCT]); break;
    case 7:  sa_val_u64(v, a[SA_C_INUCAST]); break;
    case 8:  sa_val_u64(v, a[SA_C_INNUCAST]); break;
    case 9:  sa_val_u64(v, 0); break;
    case 10: sa_val_u64(v, a[SA_C_OUTOCT]); break;
    case 11: sa_val_u64(v, a[SA_C_OUTUCAST]); break;
    case 12: sa_val_u64(v, a[SA_C_OUTNUCAST]); break;
    case 13: sa_val_u64(v, 0); break;
    case 14: sa_val_int(v, 2); break;                                    /* linkUpDownTrap disabled */
    case 15: sa_val_u32(v, ASN_GAUGE32, (i->speed_bps + 500000) / 1000000); break;
    case 16: sa_val_truth(v, false); break;
    case 17: sa_val_truth(v, false); break;
    case 18: sa_val_str(v, g_sa.if_alias[idx[0] - 1]); break;
    case 19: sa_val_u32(v, ASN_TIMETICKS, 0); break;                     /* ifCounterDiscontinuityTime */
    default: return false;
    }
    return true;
}

static bool ifmib_scalar(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o; (void)col; (void)idx;
    sa_val_u32(v, ASN_TIMETICKS, 0);   /* rows never come or go: ifTableLastChange = 0 */
    return true;
}

static const uint8_t IFX_COLS[] = { 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19 };

static const sa_mib_obj_t IFMIB_OBJS[] = {
    { .sub = { 1, 1, 1 }, .sub_len = 3, .cols = IFX_COLS, .ncols = sizeof(IFX_COLS), .idx_len = 1,
      .rows = if_rows, .get = ifx_table },                                              /* ifXEntry */
    { .sub = { 1, 5 }, .sub_len = 2, .get = ifmib_scalar },                             /* ifTableLastChange */
    { .sub = { 1, 6 }, .sub_len = 2, .get = ifmib_scalar },                             /* ifStackLastChange */
};

const sa_mib_module_t sa_mod_ifmib = {   /* flash, not DRAM (audit L8) */
    .name = "ifMIB",
    .base = { .v = { 1, 3, 6, 1, 2, 1, 31 }, .len = 7 },
    .objs = IFMIB_OBJS,
    .nobjs = SA_ARRAY_LEN(IFMIB_OBJS),
};
