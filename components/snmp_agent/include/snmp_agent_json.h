// JSON front end of the SNMP agent API, shared by REST (device_api) and MCP (mcp_tools) so
// both accept and return exactly the same objects. Every function returns a new cJSON tree
// (caller frees) or an esp_err_t with a message for the client.
#pragma once
#include "cJSON.h"
#include "snmp_agent.h"

#ifdef __cplusplus
extern "C" {
#endif

// {"versions":{"v1":false,"v2c":true,"v3":true},"community":"public",
//  "enterprise_oid":"1.3.6.1.4.1.99999","sys_object_id":"1.3.6.1.4.1.99999.1.1",
//  "sys_descr":"...","sys_name":"...","sys_contact":"...","sys_location":"...",
//  "engine_id":"" (configured value, "" = automatic),
//  "interfaces":[{"if_index":1,"name":"wlan0","alias":""},...],
//  "entities":[{"index":1,"name":"...","alias":"","asset_id":""},...]}
cJSON *snmp_agent_json_config(void);

// Partial update with any keys of the object above: versions.v2c/v3, community,
// enterprise_oid, engine_id, sys_name, sys_contact, sys_location,
// interfaces[{if_index, alias}], entities[{index, alias?, asset_id?}]. Everything is
// validated before anything is applied. "versions.v1": true is rejected.
esp_err_t snmp_agent_json_set_config(const cJSON *in, char *msg, size_t msg_len);

// [{"name","auth":"none|md5|sha","priv":"none|des|aes","level":"authPriv","access":"ro|rw",
//   "view":"device|<dataset>","needs_password":false}]  (passwords are never returned)
cJSON *snmp_agent_json_users(void);

// {"name","auth","priv","auth_pass","priv_pass","access","view"}
esp_err_t snmp_agent_json_add_user(const cJSON *in, char *msg, size_t msg_len);
// {"name", any of the others}; omitted fields keep their value, omitted passwords keep the keys
esp_err_t snmp_agent_json_update_user(const cJSON *in, char *msg, size_t msg_len);

// {"engine_id":"80...","configured":false,"boots":3,"time":1234,"max_message_size":1472}
cJSON *snmp_agent_json_engine(void);

// lwIP snmp group and usmStats, agent and trap counters
cJSON *snmp_agent_json_counters(void);

// Input (also the MCP tool schema):
// {"oid":"1.3.6..."|"linkUp"... (also "trap_oid"/"standard"), "dataset":"name",
//  "varbinds":["sysName.0", {"ref":"ifOperStatus.1"}, {"ref":"1.3.6.1.4.1.99999.9.1","type":"s","value":"x"},
//              {"ref":"1.3.6.1.2.1.1.5.0","dataset":"core-switch"}],
//  "receivers":[{"host":"192.168.1.247","port":162,"version":"v2c|v3","inform":false,
//                "community":"public","user":"u","security_level":"authPriv",
//                "auth":"sha","auth_pass":"...","priv":"aes","priv_pass":"..."}],
//  "timeout_ms":1000,"retries":3}
// Output: {"trap_oid":"...","uptime":123,"sent":n,"acked":n,"failed":n,
//          "results":[{"host","port","version","inform","status","error"?,"attempts"?,"rtt_ms"?,
//                      "engine_id"?,"security_level"?}]}
// NULL + err when the request is invalid (nothing sent).
cJSON *snmp_agent_json_send_trap(const cJSON *args, char *err, size_t err_len);

#ifdef __cplusplus
}
#endif
