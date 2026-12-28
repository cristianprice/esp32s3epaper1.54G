#!/bin/bash
# Real agent over v3 at every security level (users from 01_users.sh), USM failure reports,
# engine boots. Pass REBOOT=1 to also reboot and check snmpEngineBoots + 1 (about 40 s).
. "$(dirname "$0")/env.sh"
O="-t 3 -r 1"

w() { snmpwalk $O "$@" 2>&1; }
out=$(w -v3 -l noAuthNoPriv -u noauth "$D" system)
contains "noAuthNoPriv walk" "$out" 'sysName.0'
out=$(w -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 "$D" system)
contains "authNoPriv MD5 walk" "$out" 'sysName.0'
out=$(w -v3 -l authNoPriv -u shauser -a SHA -A shapass123 "$D" system)
contains "authNoPriv SHA walk" "$out" 'sysName.0'
out=$(snmptable $O -v3 -l authPriv -u shades -a SHA -A shapass123 -x DES -X despass123 -Ci "$D" IF-MIB::ifTable 2>&1)
contains "authPriv SHA/DES ifTable" "$out" 'Wi-Fi station'
out=$(snmptable $O -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 -Ci "$D" ENTITY-MIB::entPhysicalTable 2>&1)
contains "authPriv MD5/AES entPhysicalTable" "$out" 'Waveshare'
out=$(snmptable $O -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 -Ci "$D" ENTITY-SENSOR-MIB::entPhySensorTable 2>&1)
if [ "$BOARD" = geek ]; then
    contains "authPriv MD5/AES entPhySensorTable" "$out" 'dBm'
else
    contains "authPriv MD5/AES entPhySensorTable" "$out" 'celsius'
fi
n=$(snmpbulkwalk $O -v3 -l authPriv -u shades -a SHA -A shapass123 -x DES -X despass123 -On "$D" .1.3.6.1.2.1 2>&1 | wc -l)
if [ "$n" -gt 100 ]; then pass "authPriv GETBULK walk of MIB-II: $n lines"; else fail "authPriv GETBULK walk: $n lines"; fi

out=$(w -v3 -l authNoPriv -u md5user -a MD5 -A wrongpass1 "$D" system)
contains "wrong password: authentication failure" "$out" 'uthentication failure\|wrong digest\|Timeout'
out=$(w -v3 -l authNoPriv -u shades -a SHA -A shapass123 "$D" system)
contains "too low level for an authPriv user: unsupportedSecLevel" "$out" 'nsupported security level\|unsupportedSecLevel'
out=$(w -v3 -l noAuthNoPriv -u nobody "$D" system)
contains "unknown user" "$out" 'nknown user name\|unknownUserName'
c=$(api GET /api/snmp | jget 'j["counters"]')
info "counters: $c"

eng=$(api GET /api/snmp/engine)
info "engine: $eng"
b1=$(snmpget $O -Oqv -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 "$D" SNMP-FRAMEWORK-MIB::snmpEngineBoots.0 2>&1)
eid=$(snmpget $O -Oqv -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 "$D" SNMP-FRAMEWORK-MIB::snmpEngineID.0 2>&1)
info "snmpEngineBoots=$b1 snmpEngineID=$eid (automatic: 80 01 86 9F 03 <STA MAC>)"
out=$(w -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 "$D" .1.3.6.1.6.3.15.1.2.2)  # usmUserTable (no SNMP-USM-MIB file)
contains "usmUserTable lists md5aes" "$out" 'md5aes\|"md5aes"\|6d 64 35 61 65 73'

if [ "${REBOOT:-0}" = 1 ]; then
    api POST /api/reboot >/dev/null
    sleep 10
    for i in $(seq 1 30); do curl -s -m 2 "http://$D:8080/api/snmp/engine" >/dev/null && break; sleep 2; done
    sleep 2
    b2=$(snmpget $O -Oqv -v3 -l authNoPriv -u md5user -a MD5 -A md5pass123 "$D" SNMP-FRAMEWORK-MIB::snmpEngineBoots.0 2>&1)
    if [ "$b2" = $((b1 + 1)) ]; then pass "snmpEngineBoots $b1 -> $b2 after reboot"; else fail "snmpEngineBoots $b1 -> $b2"; fi
    out=$(w -v3 -l authPriv -u md5aes -a MD5 -A md5pass123 -x AES -X aespass123 "$D" sysName)
    contains "users survive the reboot" "$out" 'sysName.0'
fi
summary
