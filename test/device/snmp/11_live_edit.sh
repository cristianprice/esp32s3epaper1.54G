#!/bin/bash
# Live edits (overlay), save to the file, discard, SNMP SET on a writable dataset, conflict.
# Uses a small private copy of eaton-9PX-partial-walk so the recordings stay untouched.
# Creates its own v3 users (dsrw-e, dsro-e; 8 users at most, 10 removes its own); REST and MCP paths are both used.
. "$(dirname "$0")/env.sh"
REAL=${REAL:-$TOOLS/realdata}
OUT=${OUT:-/tmp/snmp_ds_walks}
mkdir -p "$OUT"
N=edit-test
# the eaton recording's system group has only sysObjectID.0: add sysDescr, sysContact, sysName and
# sysLocation to the private copy (snmprec needs OID order)
python3 - "$REAL/eaton-9PX-partial-walk.snmprec" "$OUT/$N.snmprec" <<'EOF'
import sys
lines = [l.rstrip() for l in open(sys.argv[1]) if l.strip()]
have = {l.split("|", 1)[0] for l in lines}
for oid, val in (("1.3.6.1.2.1.1.1.0", "Eaton 9PX test copy"), ("1.3.6.1.2.1.1.4.0", "ops"),
                 ("1.3.6.1.2.1.1.5.0", "ups-1"), ("1.3.6.1.2.1.1.6.0", "rack 1")):
    if oid not in have:
        lines.append(f"{oid}|4|{val}")
lines.sort(key=lambda l: tuple(int(x) for x in l.split("|", 1)[0].split(".")))
open(sys.argv[2], "w").write("".join(l + chr(10) for l in lines))
EOF
python3 "$HERE/ftp_put.py" "$D" put "$OUT/$N.snmprec" >/dev/null
snmpget -v2c -c $N -t 3 -r 3 "$D" .1.3.6.1.2.1.1.1.0 >/dev/null 2>&1
sleep 2
G="-v2c -c $N -t 3 -r 1 -Oqv"

# REST set, visible over SNMP at once
out=$(api POST "/api/sim/snmp/$N/set" '{"oid":"1.3.6.1.2.1.1.5.0","type":"s","value":"edited-by-rest"}')
contains "REST set" "$out" '"overlay_count":1'
contains "SNMP sees the edit" "$(snmpget $G "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'edited-by-rest'
# MCP add a new OID and delete one
out=$(mcp snmp_sim_set "{\"name\":\"$N\",\"oid\":\"1.3.6.1.4.1.99999.77.1.0\",\"type\":\"i\",\"value\":42}")
contains "MCP snmp_sim_set adds an OID" "$out" '"overlay_count": *2'
contains "new OID over SNMP" "$(snmpget $G "$D" .1.3.6.1.4.1.99999.77.1.0 2>&1)" '42'
out=$(mcp snmp_sim_delete "{\"name\":\"$N\",\"oid\":\"1.3.6.1.2.1.1.6.0\"}")
contains "MCP snmp_sim_delete" "$out" '"overlay_count": *3'
contains "deleted OID gone over SNMP" "$(snmpget -v2c -c $N -t 3 -r 1 "$D" .1.3.6.1.2.1.1.6.0 2>&1)" 'No Such'
out=$(mcp snmp_sim_walk "{\"name\":\"$N\",\"prefix\":\"1.3.6.1.2.1.1\",\"max\":20}")
contains "MCP walk shows the edited flag" "$out" '"edited": *true'

# SNMP SET: refused until writable, then allowed (v2c and the rw v3 user)
contains "SET on a read-only dataset: notWritable" "$(snmpset -v2c -c $N -t 3 -r 1 "$D" .1.3.6.1.2.1.1.4.0 s x 2>&1)" 'notWritable'
api POST "/api/sim/snmp/$N/configure" '{"writable":true}' >/dev/null
out=$(snmpset -v2c -c $N -t 3 -r 1 "$D" .1.3.6.1.2.1.1.4.0 s set-by-snmp 2>&1)
contains "v2c SET on a writable dataset" "$out" 'set-by-snmp'
# -m "": with MIBs net-snmp refuses the wrong type itself and never sends it
contains "wrong type: wrongType" "$(snmpset -m "" -v2c -c $N -t 3 -r 1 "$D" .1.3.6.1.2.1.1.4.0 i 5 2>&1)" 'wrongType\|Wrong Type'
contains "new OID by SET: noCreation" "$(snmpset -v2c -c $N -t 3 -r 1 "$D" .1.3.6.1.4.1.99999.78.0 s x 2>&1)" 'noCreation\|notWritable'
api DELETE "/api/snmp/users?name=dsrw-e" >/dev/null
api POST /api/snmp/users "{\"name\":\"dsrw-e\",\"auth\":\"sha\",\"auth_pass\":\"dspass1234\",\"access\":\"rw\",\"view\":\"$N\"}" >/dev/null
api DELETE "/api/snmp/users?name=dsro-e" >/dev/null
api POST /api/snmp/users "{\"name\":\"dsro-e\",\"auth\":\"sha\",\"auth_pass\":\"dspass1234\",\"view\":\"$N\"}" >/dev/null
out=$(snmpset -v3 -l authNoPriv -u dsrw-e -a SHA -A dspass1234 -t 3 -r 1 "$D" .1.3.6.1.2.1.1.4.0 s set-by-v3 2>&1)
contains "v3 rw user SET" "$out" 'set-by-v3'
out=$(snmpset -v3 -l authNoPriv -u dsro-e -a SHA -A dspass1234 -t 3 -r 1 "$D" .1.3.6.1.2.1.1.4.0 s nope 2>&1)
contains "v3 ro user SET: notWritable" "$out" 'notWritable'

# save: the file on the card has the edits, the overlay is empty, values unchanged
out=$(api POST "/api/sim/snmp/$N/save" '{}')
contains "save clears the overlay" "$out" '"overlay_count":0'
python3 "$HERE/ftp_put.py" "$D" get "$N.snmprec" "$OUT/$N.saved" >/dev/null
contains "saved file has the REST edit" "$(cat "$OUT/$N.saved")" '1.3.6.1.2.1.1.5.0|4|edited-by-rest'
contains "saved file has the new OID" "$(cat "$OUT/$N.saved")" '1.3.6.1.4.1.99999.77.1.0|2|42'
if grep -q '^1.3.6.1.2.1.1.6.0|' "$OUT/$N.saved"; then fail "deleted OID still in the file"; else pass "deleted OID gone from the file"; fi
contains "value after save" "$(snmpget $G "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'edited-by-rest'

# discard
api POST "/api/sim/snmp/$N/set" '{"oid":"1.3.6.1.2.1.1.5.0","type":"s","value":"to-be-dropped"}' >/dev/null
out=$(mcp snmp_sim_discard "{\"name\":\"$N\"}")
contains "discard" "$out" '"overlay_count": *0'
contains "value back after discard" "$(snmpget $G "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'edited-by-rest'

# conflict: an edit, then the file is replaced by FTP -> state conflict; save merges
api POST "/api/sim/snmp/$N/set" '{"oid":"1.3.6.1.2.1.1.5.0","type":"s","value":"pending-edit"}' >/dev/null
sed 's/^1.3.6.1.2.1.1.1.0|4|.*/1.3.6.1.2.1.1.1.0|4|replaced by ftp/' "$OUT/$N.saved" > "$OUT/$N.snmprec"
python3 "$HERE/ftp_put.py" "$D" put "$OUT/$N.snmprec" >/dev/null
sleep 3
out=$(api GET "/api/sim/snmp/$N")
contains "file replaced with pending edits: conflict" "$out" '"conflict":true'
out=$(api POST "/api/sim/snmp/$N/save" '{}')
contains "save resolves the conflict" "$out" '"conflict":false'
contains "merged: new file value" "$(snmpget $G "$D" .1.3.6.1.2.1.1.1.0 2>&1)" 'replaced by ftp'
contains "merged: pending edit kept" "$(snmpget $G "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'pending-edit'

api DELETE "/api/snmp/users?name=dsrw-e" >/dev/null
api DELETE "/api/snmp/users?name=dsro-e" >/dev/null
python3 "$HERE/ftp_put.py" "$D" del "$N.snmprec" >/dev/null
python3 "$HERE/ftp_put.py" "$D" del "$N.json" >/dev/null
summary
