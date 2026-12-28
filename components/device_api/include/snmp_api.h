// SNMP agent and SNMP simulation: boot glue, service functions shared by REST and MCP, and
// the REST routes (snmp_api.c, sim_snmp_api.c).
//
// REST (device_api_register_snmp_rest):
//   GET    /api/snmp                    {"config", "counters", "engine"}
//   POST   /api/snmp                    partial config (snmp_agent_json_set_config)
//   GET    /api/snmp/users              v3 users (passwords never returned)
//   POST   /api/snmp/users              add {name,auth,priv,auth_pass,priv_pass,access,view};
//                                       with "update": true, update an existing user
//   DELETE /api/snmp/users?name=
//   GET    /api/snmp/engine             engine ID, boots, time
//   POST   /api/snmp/trap               send a trap or inform (runs in an async worker)
//   GET    /api/snmp/trap?job=          poll a trap job (state in the body; 404 unknown job)
//   GET    /api/sim/snmp                datasets
//   GET    /api/sim/snmp/{name}         info and parse messages
//   GET    /api/sim/snmp/{name}/walk?oid=&max=&prefix=&raw=
//   POST   /api/sim/snmp/{name}/{set,delete,save,discard,reindex,configure}
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Boot glue, after snmp_agent_init() and sd_service_start() and before snmp_agent_start():
// starts the SNMP simulator on /sdcard/snmp, plugs it into the agent as the dataset resolver,
// follows SD insert/remove, registers the sd_service write hook for /snmp (uploads through
// FTP, REST and MCP) and the agent's application hooks (screen image path, audio state).
esp_err_t api_snmp_start(void);

// Registers the /api/snmp and /api/sim/snmp routes. Call before http_server_start();
// returns the first registration error.
esp_err_t device_api_register_snmp_rest(void);

// ---- agent (snmp_api.c) ----
// {"config", "counters", "engine"}
cJSON *api_snmp_json(void);
// snmp_agent_json_set_config() plus the simulator's real-community sync.
esp_err_t api_snmp_set_config(const cJSON *in, char *msg, size_t msg_len);

// ---- simulation (sim_snmp_api.c) ----
// HTTP status line for a snmp_sim_err_t value.
const char *api_sim_snmp_http_status(int sim_err);
cJSON *api_sim_snmp_list_json(void);
// On error *out is NULL and the return value is a snmp_sim_err_t (msg filled).
int api_sim_snmp_info_json(const char *name, cJSON **out, char *msg, size_t msg_len);
// Up to max (1..1000) OIDs after `oid` ("" = from the start). prefix: stop at the end of this
// subtree; when prefix equals oid, the prefix OID itself is included if it exists. raw adds the
// record text from the file.
int api_sim_snmp_walk_json(const char *name, const char *oid, const char *prefix, int max, bool raw,
                           cJSON **out, char *msg, size_t msg_len);
int api_sim_snmp_set(const char *name, const char *oid, const char *type, const char *value, char *msg,
                     size_t msg_len);
int api_sim_snmp_delete(const char *name, const char *oid, char *msg, size_t msg_len);
int api_sim_snmp_save(const char *name, char *msg, size_t msg_len);
// The same save in the simulator's worker task (MCP: never in the caller's task, audit M11).
// Waits at most wait_ms; *pending = true when it is still running then (0 is returned): poll
// api_sim_snmp_info_json() ("saving", then "last_save"). Busy (503) while one is running.
int api_sim_snmp_save_async(const char *name, uint32_t wait_ms, bool *pending, char *msg, size_t msg_len);
int api_sim_snmp_discard(const char *name, char *msg, size_t msg_len);
int api_sim_snmp_reindex(const char *name, char *msg, size_t msg_len);
// {enabled?, writable?, live_uptime?, description?}
int api_sim_snmp_configure(const char *name, const cJSON *args, char *msg, size_t msg_len);

#ifdef __cplusplus
}
#endif
