#!/bin/bash
# The real agent is read-only: every SET answers notWritable, for v2c and for every v3 user
# (an rw user only matters for writable datasets). The same objects are then changed through
# MCP snmp_set_config and REST, read back over SNMP. Pass REBOOT=1 to check they survive one.
. "$(dirname "$0")/env.sh"
O="-t 3 -r 1"

ro() {
    local d=$1
    shift
    local out
    out=$(snmpset $O "$@" 2>&1)
    if printf '%s' "$out" | grep -q 'notWritable\|noAccess\|not writable'; then pass "$d: notWritable"; else fail "$d: $out"; fi
}
ro "v2c sysLocation" -v2c -c public "$D" sysLocation.0 s x
ro "v2c ifAlias.1" -v2c -c public "$D" IF-MIB::ifAlias.1 s x
ro "v2c entPhysicalAlias.1" -v2c -c public "$D" ENTITY-MIB::entPhysicalAlias.1 s x
ro "v2c snmpEnableAuthenTraps" -v2c -c public "$D" SNMPv2-MIB::snmpEnableAuthenTraps.0 i 1
ro "v3 rw user sysName" -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 "$D" sysName.0 s x
ro "v3 ro user sysContact" -v3 -l authPriv -u shades -a SHA -A shapass123 -x DES -X despass123 "$D" sysContact.0 s x

stamp=$(date +%H%M%S)
out=$(mcp snmp_set_config "{\"sys_location\":\"rack $stamp\",\"interfaces\":[{\"if_index\":1,\"alias\":\"uplink-$stamp\"}],\"entities\":[{\"index\":1,\"alias\":\"bench-$stamp\",\"asset_id\":\"A-$stamp\"}]}")
contains "MCP snmp_set_config" "$out" "rack $stamp"
v=$(snmpget $O $V2 -Oqv "$D" sysLocation.0 IF-MIB::ifAlias.1 ENTITY-MIB::entPhysicalAlias.1 ENTITY-MIB::entPhysicalAssetID.1 2>&1 | tr '\n' '|')
contains "sysLocation over SNMP" "$v" "rack $stamp"
contains "ifAlias.1 over SNMP" "$v" "uplink-$stamp"
contains "entPhysicalAlias.1 over SNMP" "$v" "bench-$stamp"
contains "entPhysicalAssetID.1 over SNMP" "$v" "A-$stamp"
out=$(api POST /api/snmp "{\"sys_contact\":\"ops $stamp\"}")
contains "REST POST /api/snmp sys_contact" "$out" "ops $stamp"
v=$(snmpget $O $V2 -Oqv "$D" sysContact.0 2>&1)
contains "sysContact over SNMP" "$v" "ops $stamp"
out=$(api POST /api/snmp '{"versions":{"v1":true}}')
contains "v1 cannot be enabled" "$out" '"error"'

if [ "${REBOOT:-0}" = 1 ]; then
    api POST /api/reboot >/dev/null
    sleep 10
    for i in $(seq 1 30); do curl -s -m 2 "http://$D:8080/api/snmp" >/dev/null && break; sleep 2; done
    sleep 2
    v=$(snmpget $O $V2 -Oqv "$D" sysLocation.0 IF-MIB::ifAlias.1 ENTITY-MIB::entPhysicalAlias.1 2>&1 | tr '\n' '|')
    contains "aliases survive a reboot" "$v" "uplink-$stamp"
fi
summary
