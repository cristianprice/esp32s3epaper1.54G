// Real SNMP agent of the board (PLAN section 12): lwIP SNMP app on UDP 161, v2c and v3 (USM),
// v1 always off. The agent is read-only: every SET on a real object answers notWritable.
//
// MIBs: lwIP MIB-II (system, at, ip, icmp, tcp, udp, snmp), SNMP-FRAMEWORK-MIB and
// SNMP-USM-MIB; our own IF-MIB interfaces group and ifXTable (ifIndex 1 = station wlan0,
// 2 = soft-AP ap0, stable across mode switches, counters continuous across netif re-creation,
// 64-bit HC counters), ENTITY-MIB (up to 18 physical entities, the SD card row only while a card
// is mounted), ENTITY-SENSOR-MIB (temperature, humidity, battery voltage, RSSI) and the private
// application-state branch under the enterprise OID (docs/EPAPER154G-MIB.txt).
//
// Per board (SIMSTATION_BOARD_<NAME>, sa_mib_entity.c, sa_config.c): sysDescr and the
// ENTITY-MIB rows describe the board the firmware is built for. On the ESP32-S3-GEEK the rows of
// hardware it lacks (codec, microphone, speaker, SHTC3, RTC, battery: 8..16) do not exist, so
// ENTITY-SENSOR-MIB has only the RSSI row, and ssAudioState reads notAvailable(6).
//
// Configuration lives in NVS (namespace "snmp") and is changed only through this API (web,
// REST, MCP): versions, read community, enterprise OID, engine ID, sysName/sysContact/
// sysLocation, ifAlias, entPhysicalAlias/AssetID, up to 8 v3 users. User passwords are
// write-only: they are turned into keys localized to the engine ID (RFC 3414 A.2) and only
// the keys are stored. When the engine ID changes, the users keep their settings but are
// flagged `needs_password` and stop working until new passwords are set.
//
// Traps and informs are sent only on request (snmp_agent_send_trap), never automatically.
//
// Threading: every function may be called from any task. Functions that save to NVS must
// not be called from a task whose stack is in PSRAM.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_err.h"
#else
typedef int esp_err_t;
#define ESP_OK                 0
#define ESP_FAIL               -1
#define ESP_ERR_NO_MEM         0x101
#define ESP_ERR_INVALID_ARG    0x102
#define ESP_ERR_INVALID_STATE  0x103
#define ESP_ERR_INVALID_SIZE   0x104
#define ESP_ERR_NOT_FOUND      0x105
#define ESP_ERR_NOT_SUPPORTED  0x106
#define ESP_ERR_TIMEOUT        0x107
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define SNMP_AGENT_PORT            161
#define SNMP_AGENT_MAX_USERS       8
#define SNMP_AGENT_NAME_MAX        32     // community, user name, view/dataset name
#define SNMP_AGENT_SYS_STR_MAX     255    // sysName, sysContact, sysLocation
#define SNMP_AGENT_IF_ALIAS_MAX    64     // IF-MIB ifAlias SIZE(0..64)
#define SNMP_AGENT_ENT_STR_MAX     32     // entPhysicalAlias / AssetID (SnmpAdminString 0..32)
#define SNMP_AGENT_ENT_ROWS        18     // entPhysicalIndex 1..18
#define SNMP_AGENT_IF_COUNT        2      // ifIndex 1 = wlan0 (station), 2 = ap0 (soft-AP)
#define SNMP_AGENT_ENGINE_ID_MAX   32
// A v3 user name plus the engine ID may be at most this long (bytes). lwIP's usmUserTable walk
// builds each row index in a 32-entry array (2 length arcs + engine ID + name), so a longer
// pair would overflow its stack. With the automatic 11-byte engine ID: names up to 19 characters.
#define SNMP_AGENT_USM_INDEX_MAX   30
#define SNMP_AGENT_PASS_MIN        8
#define SNMP_AGENT_PASS_MAX        64
#define SNMP_AGENT_OID_STR_MAX     160
#define SNMP_AGENT_DEFAULT_ENTERPRISE "1.3.6.1.4.1.99999"
#define SNMP_AGENT_VIEW_DEVICE     "device"

// ---------------------------------------------------------------- lifecycle

// Loads the configuration from NVS, increments snmpEngineBoots (saved), derives the engine ID
// and builds the MIB state. Call once from app_main (internal stack: it writes NVS), after
// nvs_flash_init(). Safe before Wi-Fi starts.
esp_err_t snmp_agent_init(void);

// Starts the UDP 161 receive task and the 1 s poll (interface counters, Wi-Fi state, RSSI),
// subscribes to sd_service events. Call after wifi_manager_start() and sd_service_start().
esp_err_t snmp_agent_start(void);

// ---------------------------------------------------------------- configuration

typedef struct {
    bool v2c_enabled;                              // default true
    bool v3_enabled;                               // default true
    char community[SNMP_AGENT_NAME_MAX + 1];       // v2c read community, default "public"
    char enterprise_oid[64];                       // default 1.3.6.1.4.1.99999
    char engine_id_hex[2 * SNMP_AGENT_ENGINE_ID_MAX + 1];  // "" = automatic (RFC 3411 format 3, MAC)
    char sys_name[SNMP_AGENT_SYS_STR_MAX + 1];     // default: the mDNS hostname given at init
    char sys_contact[SNMP_AGENT_SYS_STR_MAX + 1];
    char sys_location[SNMP_AGENT_SYS_STR_MAX + 1];
} snmp_agent_config_t;

void snmp_agent_get_config(snmp_agent_config_t *out);

// Validates everything first (nothing changes on error; msg says why), then saves to NVS and
// applies at once. A changed engine ID (or enterprise OID with an automatic engine ID) flags
// every v3 user `needs_password`.
esp_err_t snmp_agent_set_config(const snmp_agent_config_t *cfg, char *msg, size_t msg_len);

// sysDescr (read-only, built from board, firmware and ESP-IDF versions) and sysObjectID text.
void snmp_agent_get_sys_descr(char *out, size_t len);
void snmp_agent_get_sys_object_id(char *out, size_t len);

// ifAlias of ifIndex 1 or 2 (0..64 characters), saved to NVS.
esp_err_t snmp_agent_set_if_alias(int if_index, const char *alias);
esp_err_t snmp_agent_get_if_alias(int if_index, char *out, size_t len);

// entPhysicalAlias / entPhysicalAssetID of entPhysicalIndex 1..18 (0..32 characters each).
// NULL keeps the current value. Saved to NVS.
esp_err_t snmp_agent_set_entity_alias(int ent_index, const char *alias, const char *asset_id);
esp_err_t snmp_agent_get_entity_alias(int ent_index, char *alias, size_t alias_len,
                                      char *asset_id, size_t asset_len);
// Name (entPhysicalName) of a row, or NULL for an index out of range or a row this board does
// not have.
const char *snmp_agent_entity_name(int ent_index);

// ---------------------------------------------------------------- v3 users

typedef enum { SNMP_AGENT_AUTH_NONE = 0, SNMP_AGENT_AUTH_MD5 = 1, SNMP_AGENT_AUTH_SHA = 2 } snmp_agent_auth_t;
typedef enum { SNMP_AGENT_PRIV_NONE = 0, SNMP_AGENT_PRIV_DES = 1, SNMP_AGENT_PRIV_AES = 2 } snmp_agent_priv_t;

typedef struct {
    char name[SNMP_AGENT_NAME_MAX + 1];
    snmp_agent_auth_t auth;
    snmp_agent_priv_t priv;                        // needs auth (lwIP has no priv without auth)
    bool rw;                                       // only matters for writable datasets
    char view[SNMP_AGENT_NAME_MAX + 1];            // "device" (real MIBs) or a dataset name
    bool needs_password;                           // output only: keys belong to another engine ID
    bool name_too_long;                            // output only: engine ID + name > SNMP_AGENT_USM_INDEX_MAX
                                                   // bytes; the user is disabled until renamed
} snmp_agent_user_t;

size_t snmp_agent_list_users(snmp_agent_user_t *out, size_t max);
esp_err_t snmp_agent_get_user(const char *name, snmp_agent_user_t *out);

// Adds a user. auth_pass is required with auth, priv_pass with priv (8..64 characters).
// ESP_ERR_INVALID_STATE if the name exists, ESP_ERR_NO_MEM if 8 users exist.
esp_err_t snmp_agent_add_user(const snmp_agent_user_t *u, const char *auth_pass,
                              const char *priv_pass, char *msg, size_t msg_len);

// Updates protocol, access and view of an existing user (u->name selects it; renaming is not
// supported). A password that is NULL or "" keeps the stored key, which is only allowed when
// the protocol does not change and the user is not flagged needs_password.
esp_err_t snmp_agent_update_user(const snmp_agent_user_t *u, const char *auth_pass,
                                 const char *priv_pass, char *msg, size_t msg_len);

esp_err_t snmp_agent_remove_user(const char *name);

const char *snmp_agent_auth_name(snmp_agent_auth_t a);   // "none" "md5" "sha"
const char *snmp_agent_priv_name(snmp_agent_priv_t p);   // "none" "des" "aes"
bool snmp_agent_auth_from_name(const char *s, snmp_agent_auth_t *out);
bool snmp_agent_priv_from_name(const char *s, snmp_agent_priv_t *out);  // also "aes128"

// ---------------------------------------------------------------- engine and counters

typedef struct {
    uint8_t id[SNMP_AGENT_ENGINE_ID_MAX];
    uint8_t id_len;
    char id_hex[2 * SNMP_AGENT_ENGINE_ID_MAX + 1];
    bool configured;      // false = automatic (from the MAC)
    uint32_t boots;       // snmpEngineBoots
    uint32_t time_s;      // snmpEngineTime
    uint16_t max_msg;     // snmpEngineMaxMessageSize
} snmp_agent_engine_t;

void snmp_agent_get_engine(snmp_agent_engine_t *out);

typedef struct {
    // lwIP SNMP group (snmpInPkts ...) and USM statistics
    uint32_t in_pkts, out_pkts, in_bad_versions, in_bad_community_names, in_asn_parse_errs;
    uint32_t in_get_requests, in_get_nexts, in_set_requests, out_get_responses, out_traps;
    uint32_t out_no_such_names, out_gen_errs, in_total_req_vars;
    uint32_t usm_unsupported_sec_levels, usm_not_in_time_windows, usm_unknown_user_names;
    uint32_t usm_unknown_engine_ids, usm_wrong_digests, usm_decryption_errors;
    // agent
    uint32_t requests_device;     // packets handed to lwIP for the real MIBs
    uint32_t requests_dataset;    // packets handed to lwIP for a simulated dataset
    uint32_t dropped;             // packets dropped (dataset not ready, unknown view, too big)
    // traps
    uint32_t traps_sent, informs_acked, traps_failed, traps_paced;
} snmp_agent_counters_t;

void snmp_agent_get_counters(snmp_agent_counters_t *out);

// ---------------------------------------------------------------- traps and informs

// A value in lwIP's raw layout: INTEGER s32, Counter32/Gauge32/TimeTicks u32, Counter64 u64,
// IpAddress 4 bytes network order, OID u32 array (len = 4 * n), strings as bytes.
#define SNMP_AGENT_VALUE_MAX 1024
typedef struct snmp_agent_value {
    uint8_t type;          // BER tag: 0x02 0x04 0x05 0x06 0x40 0x41 0x42 0x43 0x44 0x46
    uint16_t len;
    union {
        int32_t i32;
        uint32_t u32;
        uint64_t u64;
        uint32_t oid[SNMP_AGENT_VALUE_MAX / 4];
        uint8_t bytes[SNMP_AGENT_VALUE_MAX];
    } v;
} snmp_agent_value_t;


typedef struct {
    // Varbind OID: numeric ("1.3.6.1.2.1.1.5.0", leading dot allowed) or a known name with an
    // optional instance ("sysName.0", "ifOperStatus.1", "entPhySensorValue.12").
    char ref[SNMP_AGENT_OID_STR_MAX];
    // Dataset to read `ref` from instead of the real agent ("" = the call's dataset, if any).
    char dataset[SNMP_AGENT_NAME_MAX + 1];
    // "" = live value of ref. Otherwise a literal: i/integer, u/unsigned/gauge32, c/counter32,
    // C/counter64, t/timeticks, s/string, x/hex, o/oid, a/ipaddress, n/null.
    char type[12];
    char value[256];
} snmp_agent_trap_vb_t;

typedef struct {
    char host[64];                       // IPv4, DNS or mDNS (.local) name
    uint16_t port;                       // 0 = 162
    bool v3;                             // false = v2c
    bool inform;
    char community[SNMP_AGENT_NAME_MAX + 1];   // v2c, "" = "public"
    // v3: an agent user (trap: its stored keys are used, no password needed) or inline
    // credentials (auth/priv names and passwords). Informs need the passwords inline, because
    // the receiver is the authoritative engine and keys must be localized to its engine ID.
    char user[SNMP_AGENT_NAME_MAX + 1];
    char level[16];                      // "" = the user's level, or noAuthNoPriv|authNoPriv|authPriv
    char auth[8], priv[8];               // inline: "md5"|"sha", "des"|"aes"
    char auth_pass[SNMP_AGENT_PASS_MAX + 1];
    char priv_pass[SNMP_AGENT_PASS_MAX + 1];
} snmp_agent_trap_receiver_t;

typedef struct {
    // Notification OID, or coldStart|warmStart|linkDown|linkUp|authenticationFailure.
    char trap_oid[SNMP_AGENT_OID_STR_MAX];
    char dataset[SNMP_AGENT_NAME_MAX + 1];     // default dataset for varbind refs ("" = real agent)
    const snmp_agent_trap_vb_t *vbs;
    size_t nvb;                                // at most 30
    const snmp_agent_trap_receiver_t *receivers;
    size_t nreceivers;                         // 1..50
    int timeout_ms;                            // inform wait per attempt, 0 = 1000
    int retries;                               // inform retries, -1 = 3
} snmp_agent_trap_t;

typedef struct {
    char status[8];        // "sent" | "acked" | "timeout" | "error"
    char error[96];
    int attempts;
    int rtt_ms;            // inform round trip
    char engine_id[2 * SNMP_AGENT_ENGINE_ID_MAX + 1];   // v3: engine ID used
    char level[16];        // v3: security level used
} snmp_agent_trap_result_t;

#define SNMP_AGENT_TRAP_MAX_RECEIVERS 50
#define SNMP_AGENT_TRAP_MAX_VBS       30
#define SNMP_AGENT_TRAP_RATE_PER_S    10
// Wall-clock cap of one call (DNS, engine discovery, inform retries of every receiver).
// Receivers not done by then report status "error" or "timeout" with "call time limit".
#define SNMP_AGENT_TRAP_CALL_MAX_MS   60000

// Validates the request (ESP_ERR_INVALID_ARG + err, nothing sent), then sends one
// notification per receiver, paced to 10/s overall. results has nreceivers entries. Blocks
// while informs wait (retries x timeout per receiver, at most SNMP_AGENT_TRAP_CALL_MAX_MS).
// Calls may overlap: no lock is held while waiting for acknowledgements. REST and MCP do not
// call it directly: they queue a trap job (snmp_agent_json_trap_submit), which runs it in the
// agent's "snmp_trap" worker task.
esp_err_t snmp_agent_send_trap(const snmp_agent_trap_t *req, snmp_agent_trap_result_t *results,
                               uint32_t *uptime_out, char *err, size_t err_len);

// Called by the trap worker task when a trap job ends without a request error (sent counts
// "sent" and "acked" receivers). For a short notification such as an alert beep; must not
// block or write flash/NVS (the worker's stack is in PSRAM).
typedef void (*snmp_agent_trap_done_fn)(uint32_t job, int sent, int acked, int failed, void *ctx);
void snmp_agent_set_trap_done_hook(snmp_agent_trap_done_fn fn, void *ctx);

// ---------------------------------------------------------------- simulated datasets (phase 11)

// Dataset dispatch, plugged in by snmp_sim. A v2c request whose community is not the read
// community, or a v3 request from a user whose view is not "device", is served from the
// dataset of that name when exists() says so; otherwise it is dropped (v2c: counted in
// snmpInBadCommunityNames by lwIP). The agent owns the lwIP side: a MIB with one leaf at .1
// that forwards every GET/GETNEXT/GETBULK/SET below 1.x to these callbacks, so snmp_sim
// needs no lwIP code. Callbacks run in the SNMP task, one packet at a time; OIDs are full
// OIDs (starting with 1).
typedef enum {
    SNMP_AGENT_DS_OK = 0,
    SNMP_AGENT_DS_NO_SUCH,          // get: noSuchInstance; next: end of the dataset
    SNMP_AGENT_DS_NOT_WRITABLE,
    SNMP_AGENT_DS_WRONG_TYPE,
    SNMP_AGENT_DS_WRONG_VALUE,
    SNMP_AGENT_DS_NO_CREATION,
    SNMP_AGENT_DS_ERROR,            // genErr
} snmp_agent_ds_result_t;

typedef struct {
    // Dataset present, enabled and not flagged. Called for every candidate packet.
    bool (*exists)(const char *name, void *ctx);
    // First-index wait (<= 2 s); false = drop the packet (no response).
    bool (*prepare)(const char *name, void *ctx);
    snmp_agent_ds_result_t (*get)(const char *name, const uint32_t *oid, size_t oid_len,
                                  snmp_agent_value_t *out, void *ctx);
    // First OID strictly after oid; *next_len holds the capacity of next on entry.
    snmp_agent_ds_result_t (*next)(const char *name, const uint32_t *oid, size_t oid_len,
                                   uint32_t *next, size_t *next_len, snmp_agent_value_t *out, void *ctx);
    // SET (only called when the request may write: v2c, or a v3 user with access rw).
    snmp_agent_ds_result_t (*set_test)(const char *name, const uint32_t *oid, size_t oid_len,
                                       const snmp_agent_value_t *val, void *ctx);
    snmp_agent_ds_result_t (*set)(const char *name, const uint32_t *oid, size_t oid_len,
                                  const snmp_agent_value_t *val, void *ctx);
    void *ctx;
} snmp_agent_dataset_ops_t;

// Registers (ops != NULL) or removes the dataset dispatcher. ops must stay valid.
void snmp_agent_set_dataset_resolver(const snmp_agent_dataset_ops_t *ops);

// Reads a real-agent object (numeric OID) the way a GET would. For REST/MCP and traps.
bool snmp_agent_read_oid(const uint32_t *oid, size_t oid_len, snmp_agent_value_t *out);

// ---------------------------------------------------------------- application state hooks

// Optional providers for private-MIB objects owned by other components (they keep their
// defaults until set): the current screen image path, and the audio state
// (0 = unknown, 1 = idle, 2 = recording, 3 = playing, 4 = paused, 5 = not available on this
// board). The hooks are called from the agent's poll without the agent lock held: once from
// snmp_agent_start() (caller's task), then every second in the SNMP task (PSRAM stack); they
// must not block for long. hooks must stay valid.
typedef struct {
    bool (*image_path)(char *out, size_t len, void *ctx);
    int (*audio_state)(void *ctx);
    void *ctx;
} snmp_agent_app_hooks_t;

void snmp_agent_set_app_hooks(const snmp_agent_app_hooks_t *hooks);

#ifdef __cplusplus
}
#endif
