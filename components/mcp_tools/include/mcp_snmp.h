// SNMP MCP tools (mcp_snmp.c).
#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Registers the SNMP tools with the MCP server (call once at boot;
// returns the registration error).
// Agent: snmp_get_config, snmp_set_config, snmp_list_users, snmp_add_user, snmp_update_user,
// snmp_remove_user, snmp_get_engine, snmp_send_trap, snmp_trap_status.
// Simulation: snmp_sim_list, snmp_sim_info, snmp_sim_walk, snmp_sim_set, snmp_sim_delete,
// snmp_sim_save, snmp_sim_discard, snmp_sim_configure.
esp_err_t mcp_tools_register_snmp(void);

#ifdef __cplusplus
}
#endif
