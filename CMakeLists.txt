cmake_minimum_required(VERSION 3.16)

# Board profile, selected per PlatformIO env with -DSIMSTATION_BOARD=<name> (platformio.ini,
# board_build.cmake_extra_args). Each profile is a folder boards/<name>/ with board.h (pins and
# capabilities), sdkconfig.defaults, partitions.csv and README.md; see boards/README.md.
if(NOT DEFINED SIMSTATION_BOARD)
    set(SIMSTATION_BOARD epaper154g)
endif()
set(SIMSTATION_BOARD_DIR "${CMAKE_CURRENT_LIST_DIR}/boards/${SIMSTATION_BOARD}")
if(NOT EXISTS "${SIMSTATION_BOARD_DIR}/board.h")
    message(FATAL_ERROR "No board profile '${SIMSTATION_BOARD}' (expected ${SIMSTATION_BOARD_DIR}/board.h)")
endif()
message(STATUS "SimStation board profile: ${SIMSTATION_BOARD}")

include($ENV{IDF_PATH}/tools/cmake/project.cmake)

# Every component sees the selected profile: `#include "board.h"` resolves to
# boards/<name>/board.h, and SIMSTATION_BOARD_<NAME>=1 is defined build-wide.
string(TOUPPER "${SIMSTATION_BOARD}" SIMSTATION_BOARD_UPPER)
idf_build_set_property(COMPILE_OPTIONS "-I${SIMSTATION_BOARD_DIR}" APPEND)
idf_build_set_property(COMPILE_DEFINITIONS "SIMSTATION_BOARD_${SIMSTATION_BOARD_UPPER}=1" APPEND)

# lwIP SNMP MIB-II needs per-netif counters; this changes struct netif, so it must be build-wide.
idf_build_set_property(COMPILE_DEFINITIONS "MIB2_STATS=1" APPEND)
# CONFIG_LWIP_STATS turns on every lwIP statistics group, but the SNMP MIBs read only the mib2
# group (and the per-netif counters). The others cost increments in PSRAM .bss on every packet
# (README Memory has the upload measurements); keep them off. Also build-wide: they change
# struct stats_.
idf_build_set_property(COMPILE_DEFINITIONS "LINK_STATS=0;ETHARP_STATS=0;IP_STATS=0;IPFRAG_STATS=0;ICMP_STATS=0;IGMP_STATS=0;UDP_STATS=0;TCP_STATS=0;SYS_STATS=0;IP6_STATS=0;ICMP6_STATS=0;IP6_FRAG_STATS=0;MLD6_STATS=0;ND6_STATS=0;IP_NAPT_STATS=0" APPEND)
project(esp32s3epaper1_54G)
