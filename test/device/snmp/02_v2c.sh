#!/bin/bash
# Real agent over v2c: MIB-II, private MIB, tables, GETBULK, v1 and wrong community rejected.
. "$(dirname "$0")/env.sh"

out=$(snmpwalk $V2 "$D" system 2>&1)
info "$out"
contains "sysDescr" "$out" 'sysDescr.0 = STRING: '
contains "sysObjectID is the private product OID" "$out" 'sysObjectID.0 = OID: .*\(EPAPER154G-MIB::\|99999\)'

n=$(snmpwalk $V2 -On "$D" .1.3.6.1.2.1 2>&1 | tee /tmp/snmp_mib2.txt | wc -l)
if [ "$n" -gt 100 ] && ! grep -q 'Timeout\|Error' /tmp/snmp_mib2.txt; then pass "MIB-II walk: $n lines, ends cleanly"; else fail "MIB-II walk: $n lines ($(tail -2 /tmp/snmp_mib2.txt))"; fi

out=$(snmpwalk $V2 "$D" .1.3.6.1.4.1.99999 2>&1)
info "private: $(printf '%s' "$out" | head -30)"
contains "private branch answers" "$out" '99999\|ss[A-Z]'

out=$(snmpget -v1 -c public -t 2 -r 0 "$D" sysUpTime.0 2>&1)
contains "v1 request times out" "$out" 'Timeout'
out=$(snmpget -v2c -c wrong-community-x -t 2 -r 0 "$D" sysUpTime.0 2>&1)
contains "wrong community times out" "$out" 'Timeout'
c=$(api GET /api/snmp | jget 'j["counters"]["in_bad_versions"], j["counters"]["in_bad_community_names"]')
info "in_bad_versions, in_bad_community_names = $c"

out=$(snmptable $V2 -Ci "$D" IF-MIB::ifTable 2>&1)
info "$out"
contains "ifTable row 1 station" "$out" 'ESP32-S3 Wi-Fi station'
contains "ifTable row 2 soft-AP" "$out" 'ESP32-S3 Wi-Fi soft-AP'
contains "ifType ieee80211" "$out" 'ieee80211'
out=$(snmptable $V2 -Ci "$D" IF-MIB::ifXTable 2>&1)
info "$out"
contains "ifXTable wlan0" "$out" 'wlan0'
contains "ifXTable ap0" "$out" 'ap0'
out=$(snmptable $V2 -Ci "$D" ENTITY-MIB::entPhysicalTable 2>&1)
info "$(printf '%s' "$out" | head -25)"
rows=$(printf '%s' "$out" | grep -cE '^ *[0-9]+ ')
if [ "$BOARD" = geek ]; then
    # chassis, module, CPU, radio, LCD, TF slot, (SD card), RSSI, USB-A
    if [ "$rows" -eq 9 ] || [ "$rows" -eq 8 ]; then pass "entPhysicalTable rows: $rows (GEEK: 9 with a card)"; else fail "entPhysicalTable rows: $rows (GEEK)"; fi
elif [ "$rows" -eq 18 ] || [ "$rows" -eq 17 ]; then pass "entPhysicalTable rows: $rows (18 with a card)"; else fail "entPhysicalTable rows: $rows"; fi
out=$(snmptable $V2 -Ci "$D" ENTITY-MIB::entPhysicalContainsTable 2>&1)
contains "entPhysicalContainsTable answers" "$out" 'entPhysicalChildIndex\|index'
out=$(snmpwalk $V2 "$D" ENTITY-MIB::entAliasMappingTable 2>&1)
info "$out"
contains "entAliasMapping radio -> ifIndex.1" "$out" 'ifIndex.1'
out=$(snmptable $V2 -Ci "$D" ENTITY-SENSOR-MIB::entPhySensorTable 2>&1)
info "$out"
if [ "$BOARD" = geek ]; then
    if printf '%s' "$out" | grep -q 'celsius\|voltsDC'; then fail "GEEK sensor table lists a sensor it does not have"; else pass "GEEK sensor table: no temperature/humidity/battery rows"; fi
else
    contains "sensor table: celsius" "$out" 'celsius'
fi
contains "sensor table: dBm" "$out" 'dBm'

t=$(snmpget $V2 -Oqv "$D" ENTITY-SENSOR-MIB::entPhySensorValue.12 2>&1)
s=$(api GET /api/sensors)
info "entPhySensorValue.12 = $t; /api/sensors = $s"

n=$(snmpbulkwalk $V2 -Cr50 -On "$D" .1.3.6.1 2>&1 | tee /tmp/snmp_bulk.txt | wc -l)
if [ "$n" -ge "$(wc -l < /tmp/snmp_mib2.txt)" ] && ! grep -q 'Timeout' /tmp/snmp_bulk.txt; then pass "GETBULK walk of .1.3.6.1: $n lines"; else fail "GETBULK walk: $n lines"; fi
out=$(snmpwalk $V2 "$D" IP-MIB::ipAdEntIfIndex 2>&1)
info "$out"
contains "ipAdEntIfIndex of the station address is 1" "$out" "$D = INTEGER: 1"
summary
