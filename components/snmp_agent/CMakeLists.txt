# Real SNMP agent (PLAN 12). Also compiles lwIP's SNMP app, which ESP-IDF does not build.
# Build-wide requirements (see INTEGRATION.md): MIB2_STATS=1 in the root CMakeLists.txt,
# CONFIG_LWIP_STATS=y and CONFIG_MBEDTLS_DES_C=y.
set(LWIP_SNMP_DIR "${IDF_PATH}/components/lwip/lwip/src/apps/snmp")
set(lwip_snmp_sources
    ${LWIP_SNMP_DIR}/snmp_asn1.c
    # patched copy: no endless GETNEXT loop past the end of a MIB based at .1 (the dataset MIB)
    ${CMAKE_CURRENT_LIST_DIR}/lwip_patched/snmp_core.c
    ${LWIP_SNMP_DIR}/snmp_mib2.c
    ${LWIP_SNMP_DIR}/snmp_mib2_icmp.c
    ${LWIP_SNMP_DIR}/snmp_mib2_ip.c
    ${LWIP_SNMP_DIR}/snmp_mib2_snmp.c
    ${LWIP_SNMP_DIR}/snmp_mib2_system.c
    ${LWIP_SNMP_DIR}/snmp_mib2_tcp.c
    ${LWIP_SNMP_DIR}/snmp_mib2_udp.c
    # security-patched copy of lwIP snmp_msg.c (lwip_patched/snmp_msg.c header lists the changes)
    ${CMAKE_CURRENT_LIST_DIR}/lwip_patched/snmp_msg.c
    ${LWIP_SNMP_DIR}/snmp_pbuf_stream.c
    ${LWIP_SNMP_DIR}/snmp_scalar.c
    ${LWIP_SNMP_DIR}/snmp_snmpv2_framework.c
    ${LWIP_SNMP_DIR}/snmp_snmpv2_usm.c
    ${LWIP_SNMP_DIR}/snmp_table.c
    ${LWIP_SNMP_DIR}/snmp_threadsync.c
    ${LWIP_SNMP_DIR}/snmp_traps.c
    ${LWIP_SNMP_DIR}/snmpv3.c
    ${LWIP_SNMP_DIR}/snmpv3_mbedtls.c)
# lwIP's snmp_mib2_interfaces.c is not built: our IF-MIB replaces it (sa_mib_if.c, sa_lwip.c).

idf_component_register(SRCS "sa_ber.c" "sa_config.c" "sa_json.c" "sa_lwip.c" "sa_mib.c" "sa_mib_entity.c"
                            "sa_mib_if.c" "sa_mib_private.c" "sa_names.c" "sa_peek.c" "sa_poll.c" "sa_trap.c" "sa_usm.c"
                            "port_idf.c" ${lwip_snmp_sources}
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "." "${LWIP_SNMP_DIR}"
                       REQUIRES json
                       PRIV_REQUIRES lwip mbedtls esp_netif esp_wifi esp_timer nvs_flash esp_app_format esp_psram
                                     spi_flash esp_hw_support wifi_manager sensors sys_info sd_service ftp_server
                                     display_svc net_services)

# lwIP SNMP app options; only this component includes the SNMP app headers.
target_compile_definitions(${COMPONENT_LIB} PRIVATE
    LWIP_SNMP=1
    SNMP_USE_NETCONN=1
    SNMP_USE_RAW=0
    LWIP_SNMP_V3=1
    LWIP_SNMP_CONFIGURE_VERSIONS=1
    SNMP_MAX_OCTET_STRING_LEN=1024
    SNMP_MAX_OBJ_ID_LEN=64
    SNMP_MAX_COMMUNITY_STR_LEN=32
    SNMP_TRAP_DESTINATIONS=1
    # audit L12: GETBULK max-repetitions above this is clamped (each repetition can be dataset
    # lookups under the request lock); responses are bounded by the 1472-byte message anyway
    SNMP_LWIP_GETBULK_MAX_REPETITIONS=50
    # lwip_patched/snmp_msg.c: lwIP checks its own parse against the receive task's pre-parse (sa_lwip.c)
    SNMP_MSG_REQUEST_CHECK=sa_lwip_request_check
    # PSRAM stack; +2 KB over the default 8 KB for the snmp_sim lookup path (snmp_sim INTEGRATION.md 6)
    SNMP_AGENT_TASK_STACK=10240)
# lwIP sources trip a few warnings under ESP-IDF's -Werror set
set_source_files_properties(${lwip_snmp_sources} PROPERTIES COMPILE_OPTIONS
    "-Wno-error;-Wno-unused-function;-Wno-format;-Wno-unused-variable;-Wno-unused-but-set-variable")
# ip group index columns report our ifIndex (sa_lwip.c __wrap_netif_to_num)
target_link_libraries(${COMPONENT_LIB} INTERFACE "-Wl,--wrap=netif_to_num")
