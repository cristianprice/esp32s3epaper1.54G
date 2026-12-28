/* Host test driver: boots the agent core on fake board state, adds v3 users, then sends one
 * snmp_agent_json_send_trap() request and prints the JSON result. Used by run_tools.sh to
 * check traps and informs against net-snmp's snmptrapd.
 *
 *   trap_cli [--user '<user json>']... [--engine] '<send_trap json>'
 *   --engine   print the agent engine ID (hex) and exit                                       */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "port_posix.h"
#include "sa_internal.h"
#include "snmp_agent_json.h"

int main(int argc, char **argv)
{
    /* Fake board state from port_posix: real clock (traps carry real uptimes), connected Wi-Fi
     * and valid sensor readings, then one poll so the MIB values are filled in. */
    sa_fake_reset();
    sa_fake.fake_clock = false;
    if (snmp_agent_init() != ESP_OK) {
        fprintf(stderr, "init failed\n");
        return 2;
    }
    sa_fake.wifi = (sa_wifi_t){ .mode = SA_WIFI_STA, .sta_connected = true, .rssi = -58 };
    sa_fake.sensors = (sa_sensors_t){ .status = 1, .temp_c100 = 2347, .rh_c100 = 4120, .updated_us = 1 };
    sa_poll_once();
    const char *req = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--engine")) {
            snmp_agent_engine_t e;
            snmp_agent_get_engine(&e);
            printf("%s\n", e.id_hex);
            return 0;
        }
        if (!strcmp(argv[i], "--user") && i + 1 < argc) {
            cJSON *u = cJSON_Parse(argv[++i]);
            char msg[128];
            if (!u || snmp_agent_json_add_user(u, msg, sizeof(msg)) != ESP_OK) {
                fprintf(stderr, "add user failed: %s\n", u ? msg : "bad JSON");
                cJSON_Delete(u);
                return 2;
            }
            cJSON_Delete(u);
        } else {
            req = argv[i];
        }
    }
    if (!req) {
        fprintf(stderr, "usage: trap_cli [--user JSON]... [--engine] TRAP_JSON\n");
        return 2;
    }
    /* Exit codes: 0 sent (JSON result on stdout), 1 send failed ({"error":...} on stdout),
     * 2 usage/init/user errors (stderr). */
    cJSON *args = cJSON_Parse(req);
    char err[160];
    cJSON *out = args ? snmp_agent_json_send_trap(args, err, sizeof(err)) : NULL;
    if (!out) {
        printf("{\"error\":\"%s\"}\n", args ? err : "bad JSON");
        cJSON_Delete(args);
        return 1;
    }
    char *s = cJSON_PrintUnformatted(out);
    printf("%s\n", s);
    free(s);
    cJSON_Delete(out);
    cJSON_Delete(args);
    return 0;
}
