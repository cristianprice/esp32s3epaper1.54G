cmake_minimum_required(VERSION 3.16)
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
# lwIP SNMP MIB-II needs per-netif counters; this changes struct netif, so it must be build-wide.
idf_build_set_property(COMPILE_DEFINITIONS "MIB2_STATS=1" APPEND)
# CONFIG_LWIP_STATS turns on every lwIP statistics group, but the SNMP MIBs read only the mib2
# group (and the per-netif counters). The others cost increments in PSRAM .bss on every packet
# (README Memory has the upload measurements); keep them off. Also build-wide: they change
# struct stats_.
idf_build_set_property(COMPILE_DEFINITIONS "LINK_STATS=0;ETHARP_STATS=0;IP_STATS=0;IPFRAG_STATS=0;ICMP_STATS=0;IGMP_STATS=0;UDP_STATS=0;TCP_STATS=0;SYS_STATS=0;IP6_STATS=0;ICMP6_STATS=0;IP6_FRAG_STATS=0;MLD6_STATS=0;ND6_STATS=0;IP_NAPT_STATS=0" APPEND)
project(esp32s3epaper1_54G)
