/* ENTITY-MIB (RFC 6933): entPhysicalTable (PLAN 12, 18 rows; row 7 only while an SD card is
 * mounted), entAliasMappingTable, entPhysicalContainsTable, entLastChangeTime; and
 * ENTITY-SENSOR-MIB (RFC 3433): entPhySensorTable for rows 12, 13, 16, 17.
 *
 * The table describes the real hardware of the board the firmware is built for (the build-wide
 * SIMSTATION_BOARD_<NAME> define; the host tests build the e-paper table). Indexes are the same
 * on every board; rows of hardware a board lacks have no name and do not exist (ESP32-S3-GEEK:
 * no codec, microphone, speaker, SHTC3, RTC or battery, so rows 8-16 are absent). */
#include <stdio.h>
#include <string.h>
#include "sa_internal.h"

/* IANAPhysicalClass values used by the tables below. Row fields: name, class, parent
 * (entPhysicalContainedIn), relative position, manufacturer, model, description, FRU. */
enum { CL_OTHER = 1, CL_CHASSIS = 3, CL_CONTAINER = 5, CL_SENSOR = 8, CL_MODULE = 9, CL_PORT = 10,
       CL_CPU = 12, CL_BATTERY = 14, CL_STORAGE = 15 };

#if defined(SIMSTATION_BOARD_GEEK)
const sa_ent_row_t sa_ent_rows[SNMP_AGENT_ENT_ROWS] = {
    /*  1 */ { "Waveshare ESP32-S3-GEEK", CL_CHASSIS, 0, -1, "Waveshare", "ESP32-S3-GEEK",
               "Waveshare ESP32-S3-GEEK development board (USB-A, 1.14 inch LCD, TF slot)", false },
    /*  2 */ { "ESP32-S3R2", CL_MODULE, 1, 1, "Espressif", "ESP32-S3R2",
               "ESP32-S3R2 SoC (2 MB quad PSRAM in package), 16 MB QIO flash", false },
    /*  3 */ { "CPU", CL_CPU, 2, 1, "Espressif", "ESP32-S3", "Xtensa LX7 dual-core 240 MHz", false },
    /*  4 */ { "Wi-Fi radio", CL_PORT, 2, 2, "Espressif", "ESP32-S3", "IEEE 802.11 b/g/n 2.4 GHz radio", false },
    /*  5 */ { "LCD 1.14in ST7789", CL_OTHER, 1, 2, "Waveshare", "1.14inch LCD (ST7789)",
               "1.14 inch IPS LCD, 240x135, RGB565 colour, SPI", false },
    /*  6 */ { "TF card slot", CL_CONTAINER, 1, 3, "Waveshare", "", "microSD (TF) card slot, SDMMC 1-bit", false },
    /*  7 */ { "SD card", CL_STORAGE, 6, 1, "", "", NULL, true },
    /*  8 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },   /* no audio codec */
    /*  9 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },   /* no microphone */
    /* 10 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },   /* no speaker */
    /* 11 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },   /* no SHTC3 */
    /* 12 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },
    /* 13 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },
    /* 14 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },   /* no RTC */
    /* 15 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },   /* no battery */
    /* 16 */ { NULL, 0, 0, 0, NULL, NULL, NULL, false },
    /* 17 */ { "Wi-Fi RSSI", CL_SENSOR, 4, 1, "Espressif", "ESP32-S3", "Wi-Fi station signal strength", false },
    /* 18 */ { "USB-A port", CL_PORT, 1, 4, "Waveshare", "", "USB-A plug (power, USB Serial/JTAG console)", false },
};
#else
const sa_ent_row_t sa_ent_rows[SNMP_AGENT_ENT_ROWS] = {
    /*  1 */ { "Waveshare ESP32-S3-ePaper-1.54G", CL_CHASSIS, 0, -1, "Waveshare", "ESP32-S3-ePaper-1.54G",
               "Waveshare ESP32-S3-ePaper-1.54G e-paper board", false },
    /*  2 */ { "ESP32-S3-PICO-1-N8R8", CL_MODULE, 1, 1, "Espressif", "ESP32-S3-PICO-1-N8R8", NULL, false },
    /*  3 */ { "CPU", CL_CPU, 2, 1, "Espressif", "ESP32-S3", "Xtensa LX7 dual-core 240 MHz", false },
    /*  4 */ { "Wi-Fi radio", CL_PORT, 2, 2, "Espressif", "ESP32-S3", "IEEE 802.11 b/g/n 2.4 GHz radio", false },
    /*  5 */ { "e-Paper 1.54in G", CL_OTHER, 1, 2, "Waveshare", "1.54inch e-Paper G",
               "1.54 inch e-paper, 200x200, 4 colours (black, white, yellow, red)", false },
    /*  6 */ { "TF card slot", CL_CONTAINER, 1, 3, "Waveshare", "", "microSD (TF) card slot, SDMMC 1-bit", false },
    /*  7 */ { "SD card", CL_STORAGE, 6, 1, "", "", NULL, true },
    /*  8 */ { "ES8311 audio codec", CL_MODULE, 1, 4, "Everest", "ES8311", "ES8311 mono audio codec", false },
    /*  9 */ { "Microphone", CL_OTHER, 8, 1, "", "", "Microphone (codec ADC input)", false },
    /* 10 */ { "Speaker", CL_OTHER, 8, 2, "", "", "Speaker (codec output, amplified)", false },
    /* 11 */ { "SHTC3 sensor", CL_MODULE, 1, 5, "Sensirion", "SHTC3", "SHTC3 temperature and humidity sensor", false },
    /* 12 */ { "Temperature", CL_SENSOR, 11, 1, "Sensirion", "SHTC3", "SHTC3 temperature", false },
    /* 13 */ { "Humidity", CL_SENSOR, 11, 2, "Sensirion", "SHTC3", "SHTC3 relative humidity", false },
    /* 14 */ { "PCF85063 RTC", CL_MODULE, 1, 6, "NXP", "PCF85063", "PCF85063 real-time clock", false },
    /* 15 */ { "Battery", CL_BATTERY, 1, 7, "", "", "LiPo battery", true },
    /* 16 */ { "Battery voltage", CL_SENSOR, 15, 1, "", "", "Battery voltage (ADC, x2 divider)", false },
    /* 17 */ { "Wi-Fi RSSI", CL_SENSOR, 4, 1, "Espressif", "ESP32-S3", "Wi-Fi station signal strength", false },
    /* 18 */ { "USB-C port", CL_PORT, 1, 8, "Waveshare", "", "USB-C port (power, USB Serial/JTAG console)", false },
};
#endif

/* A row exists when this board has the hardware, and the SD card row only while a card is
 * mounted (entLastChangeTime moves with it, sa_poll.c). */
bool sa_ent_present(int idx)
{
    if (idx < 1 || idx > SNMP_AGENT_ENT_ROWS) {
        return false;
    }
    if (sa_ent_rows[idx - 1].name == NULL) {
        return false;   /* not on this board */
    }
    return idx != SA_ENT_SD || g_sa.sd.present;
}

/* ------------------------------------------------------------------ entPhysicalTable */

static size_t phys_rows(uint32_t rows[][SA_IDX_MAX], size_t max)
{
    size_t n = 0;
    for (int i = 1; i <= SNMP_AGENT_ENT_ROWS && n < max; i++) {
        if (sa_ent_present(i)) {
            rows[n++][0] = (uint32_t)i;
        }
    }
    return n;
}

static void fmt_mac(const uint8_t *m, char *out, size_t len)
{
    snprintf(out, len, "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void fmt_size(uint64_t bytes, char *out, size_t len)
{
    if (bytes >= 1000000000ULL) {
        snprintf(out, len, "%u.%u GB", (unsigned)(bytes / 1000000000ULL),
                 (unsigned)((bytes % 1000000000ULL) / 100000000ULL));
    } else {
        snprintf(out, len, "%u MB", (unsigned)(bytes / 1000000ULL));
    }
}

/* entPhysicalDescr: the static text, or built from the board (module) or the card (SD). */
static void descr_of(int idx, char *out, size_t len)
{
    const sa_ent_row_t *r = &sa_ent_rows[idx - 1];
    if (r->descr) {
        snprintf(out, len, "%s", r->descr);
    } else if (idx == SA_ENT_MODULE) {
        snprintf(out, len, "ESP32-S3 SiP module, %u MB flash, %u MB PSRAM",
                 (unsigned)g_sa.board.flash_mb, (unsigned)g_sa.board.psram_mb);
    } else if (idx == SA_ENT_SD) {
        char sz[24];
        fmt_size(g_sa.sd.capacity_bytes, sz, sizeof(sz));
        snprintf(out, len, "%s card, %s", g_sa.sd.type[0] ? g_sa.sd.type : "SD", sz);
    } else {
        out[0] = 0;
    }
}

/* entPhysicalEntry columns 2..18 (RFC 6933): Descr, VendorType, ContainedIn, Class,
 * ParentRelPos, Name, HardwareRev, FirmwareRev, SoftwareRev, SerialNum, MfgName, ModelName,
 * Alias, AssetID, IsFRU, MfgDate, Uris. */
static bool phys_table(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o;
    int i = (int)idx[0];
    if (!sa_ent_present(i)) {
        return false;
    }
    const sa_ent_row_t *r = &sa_ent_rows[i - 1];
    char buf[96];
    buf[0] = 0;
    switch (col) {
    case 2:
        descr_of(i, buf, sizeof(buf));
        sa_val_str(v, buf);
        break;
    case 3: /* entPhysicalVendorType */
        if (i == SA_ENT_CHASSIS && g_sa.enterprise.len + 2 <= SA_OID_MAX) {
            uint32_t p[SA_OID_MAX];
            memcpy(p, g_sa.enterprise.v, g_sa.enterprise.len * 4);
            p[g_sa.enterprise.len] = 1;
            p[g_sa.enterprise.len + 1] = 1;
            sa_val_oid(v, p, g_sa.enterprise.len + 2u);
        } else {
            static const uint32_t zz[] = { 0, 0 };
            sa_val_oid(v, zz, 2);
        }
        break;
    case 4:  sa_val_int(v, r->parent); break;
    case 5:  sa_val_int(v, r->cls); break;
    case 6:  sa_val_int(v, r->relpos); break;
    case 7:  sa_val_str(v, r->name); break;
    case 8: /* HardwareRev */
        if (i == SA_ENT_MODULE || i == 3) {
            snprintf(buf, sizeof(buf), "%s", g_sa.board.chip_rev);
        } else if (i == SA_ENT_SD) {
            snprintf(buf, sizeof(buf), "%d.%d", (g_sa.sd.revision >> 4) & 0xF, g_sa.sd.revision & 0xF);
        }
        sa_val_str(v, buf);
        break;
    case 9:  sa_val_str(v, i == SA_ENT_CHASSIS ? g_sa.board.fw_version : ""); break;
    case 10: sa_val_str(v, i == SA_ENT_CHASSIS ? g_sa.board.idf_version : ""); break;
    case 11: /* SerialNum */
        if (i == SA_ENT_CHASSIS) {
            fmt_mac(g_sa.board.mac_base, buf, sizeof(buf));
        } else if (i == SA_ENT_RADIO) {
            fmt_mac(g_sa.board.mac_sta, buf, sizeof(buf));
        } else if (i == SA_ENT_SD) {
            snprintf(buf, sizeof(buf), "%08X", (unsigned)g_sa.sd.serial);
        } else if (i == SA_ENT_SHTC3 && g_sa.sensors.shtc3_id) {
            snprintf(buf, sizeof(buf), "0x%04X", (unsigned)g_sa.sensors.shtc3_id);
        }
        sa_val_str(v, buf);
        break;
    case 12:
        if (i == SA_ENT_SD && g_sa.sd.mfg_id) {
            snprintf(buf, sizeof(buf), "MID 0x%02X", (unsigned)g_sa.sd.mfg_id);
            sa_val_str(v, buf);
        } else {
            sa_val_str(v, r->mfg);
        }
        break;
    case 13: sa_val_str(v, i == SA_ENT_SD ? g_sa.sd.name : r->model); break;
    case 14: sa_val_str(v, g_sa.ent_alias[i - 1]); break;
    case 15: sa_val_str(v, g_sa.ent_asset[i - 1]); break;
    case 16: sa_val_truth(v, r->fru); break;
    case 17: { /* entPhysicalMfgDate: DateAndTime, all zero = unknown */
        uint8_t d[8] = { 0 };
        if (i == SA_ENT_SD && g_sa.sd.mfg_year >= 2000 && g_sa.sd.mfg_month >= 1 && g_sa.sd.mfg_month <= 12) {
            d[0] = (uint8_t)(g_sa.sd.mfg_year >> 8);
            d[1] = (uint8_t)g_sa.sd.mfg_year;
            d[2] = (uint8_t)g_sa.sd.mfg_month;
            d[3] = 1;
        }
        sa_val_bytes(v, d, sizeof(d));
        break;
    }
    case 18: sa_val_str(v, ""); break;   /* entPhysicalUris */
    default: return false;
    }
    return true;
}

/* ------------------------------------------------------------------ mapping tables */

static size_t alias_rows(uint32_t rows[][SA_IDX_MAX], size_t max)
{
    if (!max) {
        return 0;
    }
    rows[0][0] = SA_ENT_RADIO;   /* (entPhysicalIndex, entAliasLogicalIndexOrZero) */
    rows[0][1] = 0;
    return 1;
}

static bool alias_table(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o;
    if (col != 2 || idx[0] != SA_ENT_RADIO || idx[1] != 0) {
        return false;
    }
    /* RowPointer to ifIndex.1: the index allows one mapping per physical entity without
     * logical entities, so the radio maps to the station interface */
    static const uint32_t if_index_1[] = { 1, 3, 6, 1, 2, 1, 2, 2, 1, 1, 1 };
    sa_val_oid(v, if_index_1, SA_ARRAY_LEN(if_index_1));
    return true;
}

/* entPhysicalContainsTable: one row per (parent, child) pair of rows present on this board. */
static size_t contains_rows(uint32_t rows[][SA_IDX_MAX], size_t max)
{
    size_t n = 0;
    /* sorted by (parent, child) */
    for (int p = 1; p <= SNMP_AGENT_ENT_ROWS; p++) {
        if (!sa_ent_present(p)) {
            continue;
        }
        for (int c = 1; c <= SNMP_AGENT_ENT_ROWS && n < max; c++) {
            if (sa_ent_rows[c - 1].parent == p && sa_ent_present(c)) {
                rows[n][0] = (uint32_t)p;
                rows[n][1] = (uint32_t)c;
                n++;
            }
        }
    }
    return n;
}

static bool contains_table(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o;
    if (col != 1) {
        return false;
    }
    sa_val_int(v, (int32_t)idx[1]);   /* entPhysicalChildIndex */
    return true;
}

static bool last_change(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o; (void)col; (void)idx;
    sa_val_u32(v, ASN_TIMETICKS, g_sa.ent_last_change_cs);
    return true;
}

static const uint8_t PHYS_COLS[] = { 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18 };
static const uint8_t ALIAS_COLS[] = { 2 };
static const uint8_t CONTAINS_COLS[] = { 1 };

static const sa_mib_obj_t ENT_OBJS[] = {
    { .sub = { 1, 1, 1, 1 }, .sub_len = 4, .cols = PHYS_COLS, .ncols = sizeof(PHYS_COLS), .idx_len = 1,
      .rows = phys_rows, .get = phys_table },                       /* entPhysicalEntry */
    { .sub = { 1, 3, 2, 1 }, .sub_len = 4, .cols = ALIAS_COLS, .ncols = 1, .idx_len = 2,
      .rows = alias_rows, .get = alias_table },                     /* entAliasMappingEntry */
    { .sub = { 1, 3, 3, 1 }, .sub_len = 4, .cols = CONTAINS_COLS, .ncols = 1, .idx_len = 2,
      .rows = contains_rows, .get = contains_table },               /* entPhysicalContainsEntry */
    { .sub = { 1, 4, 1 }, .sub_len = 3, .get = last_change },       /* entLastChangeTime */
};

const sa_mib_module_t sa_mod_entity = {   /* flash, not DRAM (audit L8) */
    .name = "entityMIB",
    .base = { .v = { 1, 3, 6, 1, 2, 1, 47 }, .len = 7 },
    .objs = ENT_OBJS,
    .nobjs = SA_ARRAY_LEN(ENT_OBJS),
};

/* ------------------------------------------------------------------ entPhySensorTable */

/* Sensor type, scale and status values (EntitySensorDataType, EntitySensorDataScale,
 * EntitySensorStatus of RFC 3433). RFC 3433's EntitySensorDataType ends at truthvalue(12):
 * dBm(14) exists only in vendor MIBs (CISCO-ENTITY-SENSOR-MIB), so the RSSI row reports
 * other(1) with entPhySensorUnitsDisplay "dBm". A value reads with its scale and precision:
 * 235 with units(9) and precision 1 = 23.5 C, 3987 with milli(8) and precision 0 = 3.987 V. */
enum { ST_OTHER = 1, ST_CELSIUS = 8, ST_PERCENT_RH = 9, ST_VOLTS_DC = 4 };
enum { SC_MILLI = 8, SC_UNITS = 9 };
enum { SS_OK = 1, SS_UNAVAILABLE = 2, SS_NONOPERATIONAL = 3 };

int32_t sa_c100_to_c10(int32_t c100)
{
    return c100 >= 0 ? (c100 + 5) / 10 : -((-c100 + 5) / 10);
}

static uint32_t us_to_cs(int64_t us)
{
    return us > 0 ? (uint32_t)(us / 10000) : 0;
}

void sa_sensor_reading(int idx, int32_t *value, int *status, uint32_t *stamp_cs)
{
    *value = 0;
    *status = SS_UNAVAILABLE;
    *stamp_cs = 0;
    switch (idx) {
    case SA_ENT_TEMP:
    case SA_ENT_HUM:
        if (g_sa.sensors.updated_us) {
            *value = sa_c100_to_c10(idx == SA_ENT_TEMP ? g_sa.sensors.temp_c100 : g_sa.sensors.rh_c100);
            *stamp_cs = us_to_cs(g_sa.sensors.updated_us);
        }
        *status = g_sa.sensors.status == 1 ? SS_OK : SS_UNAVAILABLE;
        break;
    case SA_ENT_BATT_V:
        if (g_sa.battery.valid) {
            *value = g_sa.battery.mv;
            *status = SS_OK;
            *stamp_cs = us_to_cs(g_sa.battery.updated_us);
        }
        break;
    case SA_ENT_RSSI:
        if (g_sa.wifi.sta_connected && g_sa.wifi.rssi) {
            *value = g_sa.wifi.rssi;
            *status = SS_OK;
            *stamp_cs = g_sa.rssi_stamp_cs;
        }
        break;
    default:
        *status = SS_NONOPERATIONAL;
        break;
    }
}

/* Sensor rows of present entities only: on the ESP32-S3-GEEK just the RSSI row (17). */
static size_t sensor_rows(uint32_t rows[][SA_IDX_MAX], size_t max)
{
    static const uint32_t idx[] = { SA_ENT_TEMP, SA_ENT_HUM, SA_ENT_BATT_V, SA_ENT_RSSI };
    size_t n = 0;
    for (size_t i = 0; i < SA_ARRAY_LEN(idx) && n < max; i++) {
        if (sa_ent_present((int)idx[i])) {
            rows[n++][0] = idx[i];
        }
    }
    return n;
}

static bool sensor_table(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v)
{
    (void)o;
    int i = (int)idx[0];
    if (!sa_ent_present(i)) {
        return false;
    }
    int type, scale, prec;
    const char *units;
    uint32_t rate_ms = 10000;
    switch (i) {
    case SA_ENT_TEMP:   type = ST_CELSIUS;    scale = SC_UNITS; prec = 1; units = "C"; break;
    case SA_ENT_HUM:    type = ST_PERCENT_RH; scale = SC_UNITS; prec = 1; units = "%RH"; break;
    case SA_ENT_BATT_V: type = ST_VOLTS_DC;   scale = SC_MILLI; prec = 0; units = "V"; rate_ms = 300000; break;
    case SA_ENT_RSSI:   type = ST_OTHER;      scale = SC_UNITS; prec = 0; units = "dBm"; break;
    default: return false;
    }
    int32_t value;
    int status;
    uint32_t stamp;
    sa_sensor_reading(i, &value, &status, &stamp);
    switch (col) {
    case 1: sa_val_int(v, type); break;
    case 2: sa_val_int(v, scale); break;
    case 3: sa_val_int(v, prec); break;
    case 4: sa_val_int(v, value); break;
    case 5: sa_val_int(v, status); break;
    case 6: sa_val_str(v, units); break;
    case 7: sa_val_u32(v, ASN_TIMETICKS, stamp); break;
    case 8: sa_val_u32(v, ASN_GAUGE32, rate_ms); break;
    default: return false;
    }
    return true;
}

static const uint8_t SENSOR_COLS[] = { 1, 2, 3, 4, 5, 6, 7, 8 };

static const sa_mib_obj_t SENSOR_OBJS[] = {
    { .sub = { 1, 1, 1 }, .sub_len = 3, .cols = SENSOR_COLS, .ncols = sizeof(SENSOR_COLS), .idx_len = 1,
      .rows = sensor_rows, .get = sensor_table },                   /* entPhySensorEntry */
};

const sa_mib_module_t sa_mod_sensor = {   /* flash, not DRAM (audit L8) */
    .name = "entitySensorMIB",
    .base = { .v = { 1, 3, 6, 1, 2, 1, 99 }, .len = 7 },
    .objs = SENSOR_OBJS,
    .nobjs = SA_ARRAY_LEN(SENSOR_OBJS),
};
