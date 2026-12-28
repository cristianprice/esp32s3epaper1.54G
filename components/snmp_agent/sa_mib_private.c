/* Private MIB (EPAPER154G-MIB, docs/EPAPER154G-MIB.txt): application state below
 * <enterprise>.2.1 (ssObjects). <enterprise>.1.1 is the product OID (sysObjectID and the
 * chassis entPhysicalVendorType). The module base follows the configured enterprise OID. */
#include <string.h>
#include "sa_internal.h"

enum { G_WIFI = 1, G_STORAGE = 2, G_FTP = 3, G_DISPLAY = 4, G_AUDIO = 5, G_MEMORY = 6 };
/* sa_mib_obj_t.tag of a private object: group in bits 8.., object in bits 0..7 */
#define TAG(g, o) ((uint32_t)((g) << 8 | (o)))

/* All private objects are scalars read from the poll snapshot; enumerations are shifted to the
 * MIB's values (docs/EPAPER154G-MIB.txt). Same objects on every board; on a board without
 * audio the hook reports 5, read as notAvailable(6). */
static bool priv_get(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)col; (void)idx;
    const sa_wifi_t *w = &g_sa.wifi;
    switch (o->tag) {
    case TAG(G_WIFI, 1): sa_val_int(v, w->mode == SA_WIFI_AP ? 2 : 1); break;
    case TAG(G_WIFI, 2): sa_val_str(v, w->ssid); break;
    case TAG(G_WIFI, 3): sa_val_int(v, w->channel); break;
    case TAG(G_WIFI, 4): sa_val_truth(v, w->sta_connected); break;
    case TAG(G_WIFI, 5): sa_val_u32(v, ASN_GAUGE32, w->ap_clients); break;
    case TAG(G_WIFI, 6): sa_val_ip(v, w->ip); break;
    case TAG(G_WIFI, 7): sa_val_int(v, w->sta_connected ? w->rssi : 0); break;

    case TAG(G_STORAGE, 1): sa_val_truth(v, g_sa.sd.present); break;
    case TAG(G_STORAGE, 2): sa_val_u32(v, ASN_GAUGE32, g_sa.sd.present ? (uint32_t)(g_sa.sd.total_bytes / 1024) : 0); break;
    case TAG(G_STORAGE, 3): sa_val_u32(v, ASN_GAUGE32, g_sa.sd.present ? (uint32_t)(g_sa.sd.free_bytes / 1024) : 0); break;
    case TAG(G_STORAGE, 4): sa_val_str(v, g_sa.sd.present ? g_sa.sd.type : ""); break;

    case TAG(G_FTP, 1): sa_val_truth(v, g_sa.ftp.enabled); break;
    case TAG(G_FTP, 2): sa_val_truth(v, g_sa.ftp.running); break;
    case TAG(G_FTP, 3): sa_val_truth(v, g_sa.ftp.read_only); break;
    case TAG(G_FTP, 4): sa_val_u32(v, ASN_GAUGE32, (uint32_t)g_sa.ftp.sessions); break;

    case TAG(G_DISPLAY, 1): sa_val_int(v, g_sa.display.refreshing ? 2 : 1); break;
    case TAG(G_DISPLAY, 2): sa_val_int(v, g_sa.display.screen == 2 ? 2 : 1); break;
    case TAG(G_DISPLAY, 3): sa_val_str(v, g_sa.image_path); break;
    case TAG(G_DISPLAY, 4): sa_val_u32(v, ASN_COUNTER32, g_sa.display.refresh_count); break;

    case TAG(G_AUDIO, 1): {
        int a = g_sa.audio_state;
        /* unknown(1) idle(2) recording(3) playing(4) paused(5) notAvailable(6) */
        sa_val_int(v, (a >= 1 && a <= 5) ? a + 1 : 1);
        break;
    }

    case TAG(G_MEMORY, 1): sa_val_u32(v, ASN_GAUGE32, g_sa.mem.heap_free); break;
    case TAG(G_MEMORY, 2): sa_val_u32(v, ASN_GAUGE32, g_sa.mem.heap_min_free); break;
    case TAG(G_MEMORY, 3): sa_val_u32(v, ASN_GAUGE32, g_sa.mem.internal_free); break;
    case TAG(G_MEMORY, 4): sa_val_u32(v, ASN_GAUGE32, g_sa.mem.internal_min_free); break;
    case TAG(G_MEMORY, 5): sa_val_u32(v, ASN_GAUGE32, g_sa.mem.psram_free); break;
    case TAG(G_MEMORY, 6): sa_val_u32(v, ASN_GAUGE32, g_sa.mem.psram_total); break;
    default: return false;
    }
    return true;
}

/* base = <enterprise>.2 (ssMIB); objects at 1.<group>.<object> (ssObjects.group.object) */
#define S(g, o) { .sub = { 1, g, o }, .sub_len = 3, .get = priv_get, .tag = TAG(g, o) }

static const sa_mib_obj_t PRIV_OBJS[] = {
    S(G_WIFI, 1), S(G_WIFI, 2), S(G_WIFI, 3), S(G_WIFI, 4), S(G_WIFI, 5), S(G_WIFI, 6), S(G_WIFI, 7),
    S(G_STORAGE, 1), S(G_STORAGE, 2), S(G_STORAGE, 3), S(G_STORAGE, 4),
    S(G_FTP, 1), S(G_FTP, 2), S(G_FTP, 3), S(G_FTP, 4),
    S(G_DISPLAY, 1), S(G_DISPLAY, 2), S(G_DISPLAY, 3), S(G_DISPLAY, 4),
    S(G_AUDIO, 1),
    S(G_MEMORY, 1), S(G_MEMORY, 2), S(G_MEMORY, 3), S(G_MEMORY, 4), S(G_MEMORY, 5), S(G_MEMORY, 6),
};

/* Not const (unlike the other modules): the base follows the enterprise OID (apply_derived). */
sa_mib_module_t sa_mod_private = {
    .name = "private",
    .base = { .v = { 1, 3, 6, 1, 4, 1, 99999, 2 }, .len = 8 },   /* set from the enterprise OID */
    .objs = PRIV_OBJS,
    .nobjs = SA_ARRAY_LEN(PRIV_OBJS),
};
