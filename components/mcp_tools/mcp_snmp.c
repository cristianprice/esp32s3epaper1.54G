// SNMP MCP tools: the real agent (configuration, v3 users, engine, traps) and the SNMP
// simulation (datasets on /sdcard/snmp). Thin wrappers over snmp_agent_json.h and device_api's
// snmp_api.h, the same functions the REST routes use.
//
// The handlers run in the MCP request task (the 8080 server task for small bodies), so nothing
// here may block for long: trap sends and dataset saves are handed to their own worker tasks
// and only waited for a bounded time. User add/update derive keys (about 1 s) in this task,
// which has an internal stack because it saves to NVS. The tools are the same on every board.
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "mcp_snmp.h"
#include "mcp_tools.h"
#include "snmp_agent.h"
#include "snmp_agent_json.h"
#include "snmp_api.h"

static const char *TAG = "mcp_snmp";

#define MSG_LEN 192

// Result from a new cJSON tree (taken over), or an "out of memory" tool error for NULL.
static esp_err_t json_or_oom(mcp_result_t *res, cJSON *o)
{
    if (o == NULL) {
        return mcp_result_error(res, "out of memory");
    }
    mcp_result_json(res, o);
    return ESP_OK;
}

// Tool error with the API's message, or the esp_err_t name when there is none.
static esp_err_t fail(mcp_result_t *res, esp_err_t err, const char *msg)
{
    return mcp_result_error(res, "%s", msg && msg[0] ? msg : esp_err_to_name(err));
}

// ---- agent ----

static esp_err_t t_get_config(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, snmp_agent_json_config());
}

static esp_err_t t_set_config(const cJSON *args, mcp_result_t *res)
{
    char msg[MSG_LEN] = "";
    esp_err_t err = api_snmp_set_config(args, msg, sizeof msg);
    if (err != ESP_OK) {
        return fail(res, err, msg);
    }
    return json_or_oom(res, snmp_agent_json_config());
}

static esp_err_t t_list_users(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, snmp_agent_json_users());
}

// Zeroes the passwords in the parsed arguments once the keys are derived, like the REST path
// (snmp_api.c wipe()), so they do not linger in the PSRAM heap after the call. The argument
// tree belongs to the MCP server and is freed right after the handler returns.
static void wipe_passwords(const cJSON *args)
{
    static const char *const KEYS[] = { "auth_pass", "priv_pass" };
    for (size_t i = 0; i < sizeof KEYS / sizeof KEYS[0]; i++) {
        const cJSON *p = cJSON_GetObjectItemCaseSensitive(args, KEYS[i]);
        if (cJSON_IsString(p) && p->valuestring) {
            memset(p->valuestring, 0, strlen(p->valuestring));
        }
    }
}

static esp_err_t t_add_user(const cJSON *args, mcp_result_t *res)
{
    char msg[MSG_LEN] = "";
    esp_err_t err = snmp_agent_json_add_user(args, msg, sizeof msg);
    wipe_passwords(args);
    if (err != ESP_OK) {
        return fail(res, err, msg);
    }
    return json_or_oom(res, snmp_agent_json_users());
}

static esp_err_t t_update_user(const cJSON *args, mcp_result_t *res)
{
    char msg[MSG_LEN] = "";
    esp_err_t err = snmp_agent_json_update_user(args, msg, sizeof msg);
    wipe_passwords(args);
    if (err != ESP_OK) {
        return fail(res, err, msg);
    }
    return json_or_oom(res, snmp_agent_json_users());
}

static esp_err_t t_remove_user(const cJSON *args, mcp_result_t *res)
{
    const char *name = mcp_arg_str(args, "name", NULL);
    if (name == NULL) {
        return mcp_result_error(res, "name required");
    }
    esp_err_t err = snmp_agent_remove_user(name);
    if (err == ESP_ERR_NOT_FOUND) {
        return mcp_result_error(res, "no v3 user named '%s'", name);
    }
    if (err != ESP_OK) {
        return fail(res, err, NULL);
    }
    return json_or_oom(res, snmp_agent_json_users());
}

static esp_err_t t_get_engine(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    cJSON *o = snmp_agent_json_engine();
    cJSON *c = snmp_agent_json_counters();
    if (o == NULL || c == NULL) {
        cJSON_Delete(o);
        cJSON_Delete(c);
        return mcp_result_error(res, "out of memory");
    }
    cJSON_AddItemToObject(o, "counters", c);
    mcp_result_json(res, o);
    return ESP_OK;
}

// Queues a trap job in the SNMP agent's worker and waits at most wait_ms (default 3 s, at most
// 5 s): small MCP calls run in the 8080 server task, which must not wait for informs (audit H3).
// The trap_sent alert comes from the job's completion hook (snmp_api.c).
#define TRAP_WAIT_DEFAULT_MS 3000

static esp_err_t t_send_trap(const cJSON *args, mcp_result_t *res)
{
    char err[MSG_LEN] = "";
    cJSON *o = NULL;
    esp_err_t e = snmp_agent_json_trap_submit(args, mcp_arg_int(args, "wait_ms", TRAP_WAIT_DEFAULT_MS), &o, err,
                                              sizeof err);
    if (e != ESP_OK) {
        return mcp_result_error(res, "%s", err[0] ? err : esp_err_to_name(e));
    }
    return json_or_oom(res, o);   // never an empty result (mcp_result_json ignores NULL)
}

static esp_err_t t_trap_status(const cJSON *args, mcp_result_t *res)
{
    const int job = mcp_arg_int(args, "job", 0);
    cJSON *o = NULL;
    esp_err_t e = job > 0 ? snmp_agent_json_trap_status((uint32_t)job, &o) : ESP_ERR_INVALID_ARG;
    if (e == ESP_ERR_NOT_FOUND) {
        return mcp_result_error(res, "no trap job %d (the last %d finished jobs are kept)", job,
                                SNMP_AGENT_TRAP_JOBS_KEPT);
    }
    if (e != ESP_OK) {
        return mcp_result_error(res, "%s", e == ESP_ERR_INVALID_ARG ? "job (from snmp_send_trap) required" : "out of memory");
    }
    return json_or_oom(res, o);
}

// ---- simulation ----

// After a dataset edit: the error message, or the dataset's current info ("done" if that
// cannot be built).
static esp_err_t sim_done(mcp_result_t *res, int err, const char *name, const char *msg)
{
    if (err != 0) {
        return mcp_result_error(res, "%s", msg);
    }
    char m2[MSG_LEN];
    cJSON *o = NULL;
    if (api_sim_snmp_info_json(name, &o, m2, sizeof m2) != 0 || o == NULL) {
        mcp_result_text(res, "done");
        return ESP_OK;
    }
    mcp_result_json(res, o);
    return ESP_OK;
}

// The "name" argument; when missing, the tool error is already set and NULL is returned.
static const char *need_name(const cJSON *args, mcp_result_t *res)
{
    const char *name = mcp_arg_str(args, "name", NULL);
    if (name == NULL) {
        mcp_result_error(res, "name required (a dataset: file name without extension, see snmp_sim_list)");
    }
    return name;
}

static esp_err_t t_sim_list(const cJSON *args, mcp_result_t *res)
{
    (void)args;
    return json_or_oom(res, api_sim_snmp_list_json());
}

static esp_err_t t_sim_info(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    cJSON *o = NULL;
    if (api_sim_snmp_info_json(name, &o, msg, sizeof msg) != 0) {
        return mcp_result_error(res, "%s", msg);
    }
    return json_or_oom(res, o);
}

static esp_err_t t_sim_walk(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    cJSON *o = NULL;
    int err = api_sim_snmp_walk_json(name, mcp_arg_str(args, "oid", ""), mcp_arg_str(args, "prefix", ""),
                                     mcp_arg_int(args, "max", 100), mcp_arg_bool(args, "raw", false), &o, msg,
                                     sizeof msg);
    if (err != 0) {
        return mcp_result_error(res, "%s", msg);
    }
    return json_or_oom(res, o);
}

static esp_err_t t_sim_set(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN], num[32];
    const char *value = mcp_arg_str(args, "value", NULL);
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(args, "value");
    if (value == NULL && cJSON_IsNumber(v)) {
        snprintf(num, sizeof num, "%.0f", v->valuedouble);
        value = num;
    }
    int err = api_sim_snmp_set(name, mcp_arg_str(args, "oid", NULL), mcp_arg_str(args, "type", NULL), value, msg,
                               sizeof msg);
    return sim_done(res, err, name, msg);
}

static esp_err_t t_sim_delete(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    return sim_done(res, api_sim_snmp_delete(name, mcp_arg_str(args, "oid", NULL), msg, sizeof msg), name, msg);
}

// The save rewrites the file, syncs and re-indexes it (seconds for a big dataset): it runs in
// the simulator's worker, never in this task (the 8080 server task for small MCP bodies, audit
// M11, as REST's async worker). This call waits at most SIM_SAVE_WAIT_MS, below MCP's 2 s
// inline lock wait, then answers with the info ("saving": true); snmp_sim_info shows
// saving/last_save.
#define SIM_SAVE_WAIT_MS 1500

static esp_err_t t_sim_save(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    bool pending = false;
    int err = api_sim_snmp_save_async(name, SIM_SAVE_WAIT_MS, &pending, msg, sizeof msg);
    if (err != 0 || !pending) {
        return sim_done(res, err, name, msg);
    }
    cJSON *o = NULL;
    if (api_sim_snmp_info_json(name, &o, msg, sizeof msg) != 0 || o == NULL) {
        mcp_result_text(res, "saving in the background; poll snmp_sim_info until saving is false");
        return ESP_OK;
    }
    // "saving": true is in the info already ("state" is the dataset's own state)
    cJSON_AddStringToObject(o, "note", "the save goes on in the background: poll snmp_sim_info until saving is "
                                       "false, then last_save is ok or the error");
    mcp_result_json(res, o);
    return ESP_OK;
}

static esp_err_t t_sim_discard(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    return sim_done(res, api_sim_snmp_discard(name, msg, sizeof msg), name, msg);
}

static esp_err_t t_sim_configure(const cJSON *args, mcp_result_t *res)
{
    const char *name = need_name(args, res);
    if (name == NULL) {
        return ESP_OK;
    }
    char msg[MSG_LEN];
    return sim_done(res, api_sim_snmp_configure(name, args, msg, sizeof msg), name, msg);
}

// ---- registry ----
// Input schemas are JSON text built from the string macros below (shared by several tools).

#define CONFIG_PROPS                                                                                              \
    "\"versions\":{\"type\":\"object\",\"properties\":{\"v2c\":{\"type\":\"boolean\"},\"v3\":{\"type\":\"boolean\"}},"   \
    "\"description\":\"v1 is always off\"},"                                                                    \
    "\"community\":{\"type\":\"string\",\"description\":\"v2c read community (1..32 chars)\"},"                   \
    "\"enterprise_oid\":{\"type\":\"string\"},"                                                                   \
    "\"engine_id\":{\"type\":\"string\",\"description\":\"hex, \\\"\\\" = automatic (80 00 <ent> 03 <MAC>). "      \
    "Changing it flags every v3 user needs_password\"},"                                                          \
    "\"sys_name\":{\"type\":\"string\"},\"sys_contact\":{\"type\":\"string\"},\"sys_location\":{\"type\":\"string\"}," \
    "\"interfaces\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"                          \
    "\"if_index\":{\"type\":\"integer\",\"enum\":[1,2]},\"alias\":{\"type\":\"string\",\"maxLength\":64}}}},"     \
    "\"entities\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{"                           \
    "\"index\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":18},"                                             \
    "\"alias\":{\"type\":\"string\",\"maxLength\":32},\"asset_id\":{\"type\":\"string\",\"maxLength\":32}}}}"

#define USER_PROPS                                                                                                \
    "\"name\":{\"type\":\"string\",\"maxLength\":32,\"description\":\"engine ID + name <= 30 bytes "              \
    "(19 characters with the automatic engine ID)\"},"                                                            \
    "\"auth\":{\"type\":\"string\",\"enum\":[\"none\",\"md5\",\"sha\"]},"                                         \
    "\"priv\":{\"type\":\"string\",\"enum\":[\"none\",\"des\",\"aes\"],\"description\":\"needs auth\"},"          \
    "\"auth_pass\":{\"type\":\"string\",\"minLength\":8,\"maxLength\":64},"                                       \
    "\"priv_pass\":{\"type\":\"string\",\"minLength\":8,\"maxLength\":64},"                                       \
    "\"access\":{\"type\":\"string\",\"enum\":[\"ro\",\"rw\"],\"description\":\"rw only matters for writable "    \
    "simulated datasets; the real agent is read-only\"},"                                                         \
    "\"view\":{\"type\":\"string\",\"description\":\"device (the board's MIBs, default) or a simulated dataset "   \
    "name\"}"

#define TRAP_SCHEMA                                                                                               \
    "{\"type\":\"object\",\"required\":[\"oid\",\"receivers\"],\"properties\":{"                                 \
    "\"oid\":{\"type\":\"string\",\"description\":\"notification OID, or coldStart|warmStart|linkDown|linkUp|"   \
    "authenticationFailure\"},"                                                                                   \
    "\"dataset\":{\"type\":\"string\",\"description\":\"read varbind refs from this simulated dataset\"},"       \
    "\"varbinds\":{\"type\":\"array\",\"maxItems\":30,\"items\":{\"oneOf\":[{\"type\":\"string\"},"              \
    "{\"type\":\"object\",\"properties\":{"                                                                       \
    "\"ref\":{\"type\":\"string\",\"description\":\"OID or name like sysName.0, ifOperStatus.1, "                \
    "entPhySensorValue.12\"},"                                                                                    \
    "\"dataset\":{\"type\":\"string\"},"                                                                          \
    "\"type\":{\"type\":\"string\",\"description\":\"literal: i u c C t s x o a n (omit for the live value)\"},"  \
    "\"value\":{\"type\":[\"string\",\"number\"]}}}]}},"                                                         \
    "\"receivers\":{\"type\":\"array\",\"minItems\":1,\"maxItems\":50,\"items\":{\"type\":\"object\","           \
    "\"required\":[\"host\"],\"properties\":{"                                                                    \
    "\"host\":{\"type\":\"string\"},\"port\":{\"type\":\"integer\",\"default\":162},"                            \
    "\"version\":{\"type\":\"string\",\"enum\":[\"v2c\",\"v3\"]},\"inform\":{\"type\":\"boolean\"},"             \
    "\"community\":{\"type\":\"string\"},\"user\":{\"type\":\"string\"},"                                        \
    "\"security_level\":{\"type\":\"string\",\"enum\":[\"noAuthNoPriv\",\"authNoPriv\",\"authPriv\"]},"          \
    "\"auth\":{\"type\":\"string\",\"enum\":[\"md5\",\"sha\"]},\"auth_pass\":{\"type\":\"string\"},"             \
    "\"priv\":{\"type\":\"string\",\"enum\":[\"des\",\"aes\"]},\"priv_pass\":{\"type\":\"string\"}}}},"          \
    "\"timeout_ms\":{\"type\":\"integer\",\"minimum\":100,\"maximum\":10000,\"default\":1000},"                  \
    "\"retries\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":5,\"default\":3},"                                \
    "\"wait_ms\":{\"type\":\"integer\",\"minimum\":0,\"maximum\":5000,\"default\":3000,"                          \
    "\"description\":\"how long this call waits for the job; then poll snmp_trap_status\"}}}"

#define NAME_PROP "\"name\":{\"type\":\"string\",\"description\":\"dataset name (file name without .snmprec/.walk)\"}"
#define OID_PROP  "\"oid\":{\"type\":\"string\",\"description\":\"numeric OID, e.g. 1.3.6.1.2.1.1.5.0\"}"

static const mcp_tool_t TOOLS[] = {
    { "snmp_get_config",
      "SNMP agent configuration (UDP 161): versions (v1 always off), v2c read community, enterprise OID, sysObjectID, "
      "sysDescr, engine ID, sysName/sysContact/sysLocation, ifAlias of wlan0 (ifIndex 1) and ap0 (2), "
      "entPhysicalAlias/AssetID of the ENTITY-MIB rows (entPhysicalIndex 1..18; a row of hardware this board "
      "lacks has no name and does not exist over SNMP).",
      "{\"type\":\"object\",\"properties\":{}}", t_get_config },
    { "snmp_set_config",
      "Changes the SNMP agent configuration (partial: only the keys given). The agent is read-only over SNMP, so "
      "sysName/Contact/Location, ifAlias and entity alias/asset ID are set here. Everything is validated before "
      "anything is applied; saved to NVS. Returns the new configuration.",
      "{\"type\":\"object\",\"properties\":{" CONFIG_PROPS "}}", t_set_config },
    { "snmp_list_users",
      "SNMPv3 users (up to 8): name, auth, priv, security level, access, view, needs_password. Passwords are "
      "never returned (only localized keys are stored).",
      "{\"type\":\"object\",\"properties\":{}}", t_list_users },
    { "snmp_add_user",
      "Adds an SNMPv3 user (USM). auth md5|sha needs auth_pass, priv des|aes needs priv_pass (8..64 chars). "
      "view 'device' serves the board's MIBs; a dataset name serves that simulated device. Takes ~1 s "
      "(key localization).",
      "{\"type\":\"object\",\"properties\":{" USER_PROPS "},\"required\":[\"name\"]}", t_add_user },
    { "snmp_update_user",
      "Updates an SNMPv3 user (selected by name; no renaming). Omitted fields keep their value; omitted passwords "
      "keep the stored keys (not allowed when the protocol changes or the user needs_password). Use it to reset "
      "passwords.",
      "{\"type\":\"object\",\"properties\":{" USER_PROPS "},\"required\":[\"name\"]}", t_update_user },
    { "snmp_remove_user", "Removes an SNMPv3 user.",
      "{\"type\":\"object\",\"properties\":{\"name\":{\"type\":\"string\"}},\"required\":[\"name\"]}", t_remove_user },
    { "snmp_get_engine",
      "SNMPv3 engine (engine ID, snmpEngineBoots, snmpEngineTime, max message size) plus the agent counters: lwIP "
      "snmp group, usmStats, requests to the device and to datasets, traps sent/acked/failed/paced.",
      "{\"type\":\"object\",\"properties\":{}}", t_get_engine },
    { "snmp_send_trap",
      "Sends an SNMP notification now (traps are never sent automatically). v2c trap/inform, v3 trap/inform. "
      "A v3 trap may name an agent user (its stored keys are used, no password). A v3 inform needs auth_pass "
      "(and priv_pass) inline, because the receiver is the authoritative engine. Varbinds are live values "
      "(real agent OIDs/names, or a simulated dataset) or typed literals; sysUpTime.0 and snmpTrapOID.0 are "
      "added. At most 50 receivers, paced to 10 notifications/s; informs retry 3 times with 1 s timeout by "
      "default (at most 60 s per call). The send runs as a job in the background: this call waits up to wait_ms "
      "(3 s). Finished: the result per receiver with state 'done'. Otherwise {job, state: queued|running, "
      "pending, results (unfinished ones 'pending')}: poll snmp_trap_status with the job id. At most 4 jobs "
      "queued or running.",
      TRAP_SCHEMA, t_send_trap },
    { "snmp_trap_status",
      "State and results of a trap job from snmp_send_trap: state queued|running|done|error, sent/acked/failed, "
      "results per receiver (pending until done). The last 8 finished jobs are kept.",
      "{\"type\":\"object\",\"properties\":{\"job\":{\"type\":\"integer\",\"minimum\":1}},\"required\":[\"job\"]}",
      t_trap_status },

    { "snmp_sim_list",
      "Simulated SNMP agents: every /sdcard/snmp/<name>.snmprec or .walk file. Query one with community <name> "
      "(v2c) or a v3 user whose view is <name>. Per dataset: format, state (idle, indexing, ready, error, "
      "conflict), oid_count, index_mode, warnings/errors, overlay_count (unsaved edits), enabled, writable, "
      "flagged (named like the real community: not served).",
      "{\"type\":\"object\",\"properties\":{}}", t_sim_list },
    { "snmp_sim_info",
      "One simulated dataset: the list fields plus the first 50 parse warnings/errors with line numbers.",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP "},\"required\":[\"name\"]}", t_sim_info },
    { "snmp_sim_walk",
      "Reads a simulated dataset in OID order: up to max OIDs after oid (omit oid to start at the beginning). "
      "prefix limits the walk to a subtree (with oid omitted, the prefix OID itself is included if it exists). "
      "Each row: oid, type, value (display text), edit_type (the type letter for snmp_sim_set), edited (unsaved "
      "overlay value). Page with oid = the returned next while more is true.",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP "," OID_PROP ","
      "\"prefix\":{\"type\":\"string\",\"description\":\"numeric OID subtree\"},"
      "\"max\":{\"type\":\"integer\",\"minimum\":1,\"maximum\":1000,\"default\":100},"
      "\"raw\":{\"type\":\"boolean\",\"default\":false,\"description\":\"add the record text from the file\"}},"
      "\"required\":[\"name\"]}",
      t_sim_walk },
    { "snmp_sim_set",
      "Sets or adds an OID in a simulated dataset as a live edit (RAM overlay; allowed even if the dataset is not "
      "writable over SNMP). Applies at once; snmp_sim_save writes it to the file, snmp_sim_discard drops it, a "
      "reboot loses it. type: i s x n o a c u t C (snmpset letters) or integer, string, hex, null, oid, "
      "ipaddress, counter32, gauge32, timeticks, opaque, counter64.",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP "," OID_PROP ","
      "\"type\":{\"type\":\"string\"},\"value\":{\"type\":[\"string\",\"number\"]}},"
      "\"required\":[\"name\",\"oid\",\"type\",\"value\"]}",
      t_sim_set },
    { "snmp_sim_delete", "Deletes an OID from a simulated dataset (live edit in the overlay until saved).",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP "," OID_PROP "},\"required\":[\"name\",\"oid\"]}",
      t_sim_delete },
    { "snmp_sim_save",
      "Writes the live edits of a dataset into its file (.tmp, fsync, rename; keeps the file's format) and clears "
      "the overlay. Also resolves the conflict state (file changed on the card while edits existed) by merging. "
      "Runs in the background: answers within about 1.5 s with the dataset info; if it shows saving: true, "
      "poll snmp_sim_info until saving is false (last_save then says ok or the error).",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP "},\"required\":[\"name\"]}", t_sim_save },
    { "snmp_sim_discard", "Drops the unsaved live edits of a dataset (also resolves a conflict in favour of the file).",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP "},\"required\":[\"name\"]}", t_sim_discard },
    { "snmp_sim_configure",
      "Dataset settings, stored in its <name>.json sidecar: enabled (served at all), writable (SNMP SET allowed; "
      "v3 also needs an rw user), live_uptime (sysUpTime.0 = the board's uptime), description. Omitted = keep. "
      "Upload new dataset files with sd_write (chunks: write <name>.part, then sd_move to <name>.snmprec), FTP or "
      "the web; they are picked up without a reboot.",
      "{\"type\":\"object\",\"properties\":{" NAME_PROP ","
      "\"enabled\":{\"type\":\"boolean\"},\"writable\":{\"type\":\"boolean\"},\"live_uptime\":{\"type\":\"boolean\"},"
      "\"description\":{\"type\":\"string\",\"maxLength\":127}},\"required\":[\"name\"]}",
      t_sim_configure },
};

esp_err_t mcp_tools_register_snmp(void)
{
    const esp_err_t err = mcp_tools_register_array(TOOLS, sizeof TOOLS / sizeof TOOLS[0]);
    ESP_LOGI(TAG, "%u SNMP tools registered (%s)", (unsigned)(sizeof TOOLS / sizeof TOOLS[0]), esp_err_to_name(err));
    return err;
}
