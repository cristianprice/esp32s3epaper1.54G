# SNMP simulation core (PLAN 13.1). port_posix.c is for host tests only (test/host/snmp_sim).
idf_component_register(SRCS "snmp_sim.c" "sim_value.c" "sim_reader.c" "sim_cache.c"
                            "sim_index.c" "sim_overlay.c" "port_idf.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_timer)
