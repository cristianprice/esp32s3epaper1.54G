#!/bin/bash
# ENTITY-MIB SD card row (entPhysicalIndex 7) and the simulator on card removal.
# Default: unmount/mount through REST (POST /api/sd/mount). Run it before the dataset tests
# (or right after a reboot): the simulator keeps dataset files open with stdio, which
# sd_service does not count, so an unmount on request closes them under the simulator
# (see the handoff, "Risks"). MANUAL=1: take the card out and put it back by hand instead.
. "$(dirname "$0")/env.sh"

rows() { snmptable $V2 -Ci -Cf '|' "$D" ENTITY-MIB::entPhysicalTable 2>/dev/null | grep -cE '^ *[0-9]+\|'; }
lct() { snmpget $V2 -Oqv "$D" ENTITY-MIB::entLastChangeTime.0 2>/dev/null; }
row7() { snmpget $V2 -Oqv "$D" ENTITY-MIB::entPhysicalModelName.7 ENTITY-MIB::entPhysicalSerialNum.7 2>&1 | tr '\n' '|'; }

r1=$(rows); t1=$(lct)
info "with card: $r1 rows, entLastChangeTime=$t1, row 7: $(row7)"
[ "$r1" = 18 ] && pass "18 rows with the card" || fail "$r1 rows with the card"
if [ "${MANUAL:-0}" = 1 ]; then
    read -r -p "Take the SD card out, then press Enter " _
else
    out=$(api POST /api/sd/mount '{"mount":false}')
    info "unmount: $out"
fi
sleep 4
r2=$(rows); t2=$(lct)
info "without card: $r2 rows, entLastChangeTime=$t2"
[ "$r2" = 17 ] && pass "17 rows without the card" || fail "$r2 rows without the card"
[ "$t2" != "$t1" ] && pass "entLastChangeTime moved" || fail "entLastChangeTime did not move"
out=$(snmpwalk $V2 "$D" ENTITY-MIB::entPhysicalContainsTable 2>&1)
if printf '%s' "$out" | grep -q 'entPhysicalChildIndex.6.7'; then fail "contains row 6.7 still there"; else pass "contains row 6.7 gone"; fi
out=$(snmpwalk $V2 "$D" .1.3.6.1.4.1.99999 2>&1 | grep -i 'sdpresent')
info "ssSdPresent: $out"
contains "ssSdPresent false(2)" "$out" 'false\|2$'
out=$(api GET /api/sim/snmp)
info "datasets without card: $out"

if [ "${MANUAL:-0}" = 1 ]; then
    read -r -p "Put the SD card back, then press Enter " _
else
    out=$(api POST /api/sd/mount '{"mount":true}')
    info "mount: $out"
fi
sleep 5
r3=$(rows); t3=$(lct)
info "card back: $r3 rows, entLastChangeTime=$t3, row 7: $(row7)"
[ "$r3" = 18 ] && pass "row 7 back" || fail "$r3 rows after the card came back"
[ "$t3" != "$t2" ] && pass "entLastChangeTime moved again" || fail "entLastChangeTime did not move"
out=$(api GET /api/sim/snmp)
info "datasets with card: $out"
summary
