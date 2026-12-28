/* Internal interfaces of the SNMP agent. Everything here is portable C (no lwIP, no ESP-IDF):
 * it is built both into the firmware and into the host unit tests.
 * Locking: g_sa (configuration, users, live snapshot, counters) is guarded by sa_lock(); see
 * sa_port.h for the other three locks. */
#pragma once
#include "snmp_agent.h"
#include "sa_port.h"
#include "sa_types.h"

typedef snmp_agent_value_t sa_val_t;

#define SA_ARRAY_LEN(a) (sizeof(a) / sizeof((a)[0]))

/* ------------------------------------------------------------------ values (sa_mib.c) */

void sa_val_int(sa_val_t *v, int32_t i);
void sa_val_u32(sa_val_t *v, uint8_t type, uint32_t u);   /* Counter32, Gauge32, TimeTicks */
void sa_val_u64(sa_val_t *v, uint64_t u);                 /* Counter64 */
void sa_val_str(sa_val_t *v, const char *s);
void sa_val_bytes(sa_val_t *v, const void *p, size_t n);
void sa_val_oid(sa_val_t *v, const uint32_t *oid, size_t n);
void sa_val_ip(sa_val_t *v, uint32_t ip_net_order);
void sa_val_truth(sa_val_t *v, bool b);                   /* TruthValue: true(1) false(2) */

/* ------------------------------------------------------------------ generic MIB engine */

#define SA_IDX_MAX   2    /* index sub-identifiers per table row */
#define SA_ROWS_MAX  32

typedef struct sa_mib_obj sa_mib_obj_t;
/* Fills v for column col (0 for a scalar) of the row idx (NULL for a scalar). false = no
 * value (the instance does not exist). Called with sa_lock() held. */
typedef bool (*sa_get_fn)(const sa_mib_obj_t *o, uint32_t col, const uint32_t *idx, sa_val_t *v);
/* Writes the current rows, sorted ascending, and returns their number. */
typedef size_t (*sa_rows_fn)(uint32_t rows[][SA_IDX_MAX], size_t max);

struct sa_mib_obj {
    uint32_t sub[6];       /* path below the module base: a scalar object, or a table entry */
    uint8_t sub_len;
    const uint8_t *cols;   /* table: accessible columns, ascending; NULL = scalar */
    uint8_t ncols;
    uint8_t idx_len;
    sa_rows_fn rows;
    sa_get_fn get;
    uint32_t tag;          /* free for the getter */
};

typedef struct {
    const char *name;
    sa_oid_t base;
    const sa_mib_obj_t *objs;  /* ascending by sub */
    size_t nobjs;
} sa_mib_module_t;

/* Exact instance below the module base. */
bool sa_mib_get(const sa_mib_module_t *m, const uint32_t *sub, size_t len, sa_val_t *v);
/* First instance strictly after sub (any length, also empty) below the module base. */
bool sa_mib_next(const sa_mib_module_t *m, const uint32_t *sub, size_t len, sa_oid_t *next, sa_val_t *v);

/* The agent's own modules, ascending by base OID (private last). */
size_t sa_mib_modules(const sa_mib_module_t **out, size_t max);
/* Whole-OID access across our modules (not lwIP's MIB-II). */
bool sa_mib_read(const uint32_t *oid, size_t len, sa_val_t *v);
bool sa_mib_read_next(const uint32_t *oid, size_t len, sa_oid_t *next, sa_val_t *v);

extern const sa_mib_module_t sa_mod_interfaces; /* 1.3.6.1.2.1.2   */
extern const sa_mib_module_t sa_mod_ifmib; /* 1.3.6.1.2.1.31  */
extern const sa_mib_module_t sa_mod_entity; /* 1.3.6.1.2.1.47  */
extern const sa_mib_module_t sa_mod_sensor; /* 1.3.6.1.2.1.99  */
extern sa_mib_module_t sa_mod_private;      /* <enterprise>.2   */

/* ------------------------------------------------------------------ interfaces (sa_mib_if.c) */

enum { SA_IF_UP = 1, SA_IF_DOWN = 2, SA_IF_DORMANT = 5 };
enum { SA_C_INOCT, SA_C_INUCAST, SA_C_INNUCAST, SA_C_INDISC, SA_C_INERR, SA_C_INUNK,
       SA_C_OUTOCT, SA_C_OUTUCAST, SA_C_OUTNUCAST, SA_C_OUTDISC, SA_C_OUTERR };

typedef struct {
    uint64_t acc[SA_NCTR];    /* continuous since agent start */
    uint32_t last[SA_NCTR];
    uint32_t gen;
    bool attached;
} sa_ifctr_t;

typedef struct {
    int admin, oper;
    uint32_t speed_bps;
    uint32_t last_change_cs;
    bool known;               /* oper state seen at least once */
    sa_ifctr_t ctr;
} sa_if_t;

void sa_ifctr_update(sa_ifctr_t *c, const sa_netif_sample_t *s);
uint32_t sa_phy_speed_bps(sa_phy_t phy);
/* Applies a Wi-Fi snapshot to both interfaces (admin/oper/speed, ifLastChange). */
void sa_if_apply_wifi(sa_if_t ifs[2], const sa_wifi_t *w, uint32_t now_cs);

/* ------------------------------------------------------------------ entity (sa_mib_entity.c) */

typedef struct {
    const char *name;
    uint8_t cls;              /* IANAPhysicalClass */
    uint8_t parent;
    int8_t relpos;
    const char *mfg;
    const char *model;
    const char *descr;        /* static description, NULL = built at runtime */
    bool fru;
} sa_ent_row_t;

extern const sa_ent_row_t sa_ent_rows[SNMP_AGENT_ENT_ROWS];
enum { SA_ENT_CHASSIS = 1, SA_ENT_MODULE = 2, SA_ENT_RADIO = 4, SA_ENT_SD_SLOT = 6, SA_ENT_SD = 7,
       SA_ENT_SHTC3 = 11, SA_ENT_TEMP = 12, SA_ENT_HUM = 13, SA_ENT_BATT_V = 16, SA_ENT_RSSI = 17 };
bool sa_ent_present(int idx);
/* Sensor value of an entPhySensor row (12, 13, 16, 17): value, status 1 ok 2 unavailable 3 nonoperational. */
void sa_sensor_reading(int idx, int32_t *value, int *status, uint32_t *stamp_cs);
/* 23.47 C -> 235 (0.01 units to 0.1 units, rounded half away from zero) */
int32_t sa_c100_to_c10(int32_t c100);

/* ------------------------------------------------------------------ configuration and state */

typedef struct {
    bool used;
    char name[SNMP_AGENT_NAME_MAX + 1];
    uint8_t auth, priv;
    bool rw;
    char view[SNMP_AGENT_NAME_MAX + 1];
    uint8_t auth_key[20], priv_key[20];
    uint8_t key_eid[SNMP_AGENT_ENGINE_ID_MAX];   /* engine ID the keys are localized to */
    uint8_t key_eid_len;
} sa_user_t;

typedef struct {
    snmp_agent_config_t cfg;
    sa_oid_t enterprise;
    uint8_t eid[SNMP_AGENT_ENGINE_ID_MAX];
    uint8_t eid_len;
    uint32_t boots;
    int64_t time_offset_s;      /* 64-bit uptime (s) at which snmpEngineTime was last 0 */
    sa_user_t users[SNMP_AGENT_MAX_USERS];
    char if_alias[SNMP_AGENT_IF_COUNT][SNMP_AGENT_IF_ALIAS_MAX + 1];
    char ent_alias[SNMP_AGENT_ENT_ROWS][SNMP_AGENT_ENT_STR_MAX + 1];
    char ent_asset[SNMP_AGENT_ENT_ROWS][SNMP_AGENT_ENT_STR_MAX + 1];
    sa_board_t board;
    char sys_descr[160];
    uint32_t cfg_version;        /* bumped on every change (lwIP glue re-applies) */

    /* live state (sa_poll) */
    sa_if_t ifs[SNMP_AGENT_IF_COUNT];
    sa_wifi_t wifi;
    sa_sensors_t sensors;
    sa_battery_t battery;
    sa_sd_t sd;
    sa_ftp_t ftp;
    sa_display_t display;
    sa_mem_t mem;
    uint32_t rssi_stamp_cs;
    bool sd_known;
    uint32_t ent_last_change_cs;
    char image_path[128];
    int audio_state;

    snmp_agent_counters_t ctr;   /* agent and trap counters (lwIP's are read live) */
    bool initialised;
} sa_state_t;

/* The state lives in PSRAM on the device (allocated on first use, from snmp_agent_init). */
sa_state_t *sa_state(void);
#define g_sa (*sa_state())

/* sa_config.c */
void sa_config_defaults(sa_state_t *s, const sa_board_t *b);
esp_err_t sa_config_load(void);                 /* NVS -> g_sa (+ boots++) */
bool sa_validate_name(const char *s, size_t max);           /* [A-Za-z0-9._-]{1,max} */
bool sa_validate_text(const char *s, size_t max, bool allow_empty);  /* printable, <= max */
/* Engine ID: configured hex, or 80 00 <PEN> 03 <MAC> with bit 7 set in the first byte. */
void sa_engine_id_auto(uint32_t pen, const uint8_t mac[6], uint8_t out[12], uint8_t *len);
bool sa_engine_id_from_hex(const char *hex, uint8_t *out, uint8_t *len);
void sa_hex(const uint8_t *p, size_t n, char *out);   /* out: 2n + 1 */
const sa_user_t *sa_user_find(const char *name);       /* lock held */
bool sa_user_keys_ok(const sa_user_t *u);               /* keys match the engine ID */
/* engine ID + name fit lwIP's usmUserTable index (SNMP_AGENT_USM_INDEX_MAX) */
bool sa_user_name_fits(size_t name_len, size_t eid_len);
/* Visible to lwIP (and so able to authenticate): keys match and the name fits. Every lwIP USM
 * callback goes through this one check. */
bool sa_user_usable(const sa_user_t *u);
/* sa_peek.c: pre-parse of a request (fails closed; see the file comment) */
#define SA_PEEK_V2C 1
#define SA_PEEK_V3 3
#define SA_PEEK_ENGINE_ID_MAX 32
#define SA_PEEK_USER_MAX 31
#define SA_PEEK_AUTH_PARAM_MAX 12
#define SA_PEEK_PRIV_PARAM_MAX 8
typedef struct {
    int ver;                               /* SA_PEEK_V2C or SA_PEEK_V3; -1 malformed, -2 other version */
    char name[SNMP_AGENT_NAME_MAX + 1];    /* community (v2c) or msgUserName (v3, may be "") */
} sa_peek_t;
bool sa_peek(const uint8_t *buf, size_t len, sa_peek_t *out);

/* Alias changes of one request (NULL = keep). */
typedef struct {
    const char *if_alias[SNMP_AGENT_IF_COUNT];
    const char *ent_alias[SNMP_AGENT_ENT_ROWS];
    const char *ent_asset[SNMP_AGENT_ENT_ROWS];
} sa_alias_update_t;
/* Validates cfg (NULL = keep) and al (NULL = none) first, then applies both in RAM and writes
 * each NVS blob once, only if it changed. */
esp_err_t sa_config_apply(const snmp_agent_config_t *cfg, const sa_alias_update_t *al, char *msg, size_t n);

/* sa_usm.c (RFC 3414 / 3826) */
/* false (key zeroed, nothing cached) when key derivation failed (out of memory) */
bool sa_usm_localize(int auth, const char *pass, size_t pass_len, const uint8_t *eid, size_t elen, uint8_t key[20]);
bool sa_usm_hmac96(int auth, const uint8_t key[20], const uint8_t *msg, size_t len, uint8_t out[12]);
bool sa_usm_encrypt(int priv, const uint8_t key[20], uint32_t boots, uint32_t etime,
                    const uint8_t *in, size_t len, uint8_t *out, size_t *out_len, uint8_t salt[8]);

/* sa_poll.c */
void sa_poll_once(void);                     /* sample everything, update state (no lock held on entry) */
void sa_poll_sd_event(bool inserted);        /* from the sd_service listener */

/* names for trap varbind refs (sa_names.c) */
bool sa_ref_parse(const char *ref, sa_oid_t *out);
/* notification OID: numeric, a known name, or coldStart..authenticationFailure */
bool sa_trap_oid_parse(const char *s, sa_oid_t *o);

/* sa_trap.c: pacing state is internal */
esp_err_t sa_trap_check(const snmp_agent_trap_t *req, char *err, size_t n);   /* no live reads, no I/O */
/* snmp_agent_send_trap() with a progress callback (receivers finished so far). sock and work
 * are the trap worker's long-lived UDP socket and SA_TRAP_WORK_SIZE buffer (PSRAM); with
 * sock < 0 or work NULL the call makes its own and frees them before it returns (direct
 * callers, which may run concurrently). */
#define SA_TRAP_WORK_SIZE (1472 * 3)
esp_err_t sa_trap_run(const snmp_agent_trap_t *req, snmp_agent_trap_result_t *results, uint32_t *uptime_out,
                      char *err, size_t n, void (*progress)(void *ctx, size_t done), void *ctx, int sock,
                      uint8_t *work);
/* The trap worker's socket: one UDP socket bound to an ephemeral port, kept for the worker's
 * lifetime (fragmentation: a socket per job put lwIP's mailbox queue in internal RAM between
 * other allocations, and the first one the task's netconn semaphore). -1 if none. */
int sa_trap_socket_open(void);
/* Drops datagrams queued on the worker's socket (late acks, strays), so none keeps an RX
 * buffer between jobs. Never blocks. */
void sa_trap_socket_drain(int sock);
extern int sa_trap_call_max_ms;   /* wall-clock cap of one call (SNMP_AGENT_TRAP_CALL_MAX_MS; tests lower it) */
/* RFC 3414 maximum of snmpEngineTime and snmpEngineBoots */
#define SA_ENGINE_TIME_MAX 2147483647
uint32_t sa_engine_time(void);

/* dataset dispatcher registered by snmp_sim (sa_trap.c), or NULL */
const snmp_agent_dataset_ops_t *sa_dataset_ops(void);

/* snmpOutTraps (sa_lwip.c on the device, no-op on the host) */
void sa_lwip_count_trap(void);

/* lwIP snmp_stats snapshot (sa_lwip.c on the device, zeros on the host) */
void sa_lwip_counters(snmp_agent_counters_t *c);
