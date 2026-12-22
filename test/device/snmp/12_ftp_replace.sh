#!/bin/bash
# Upload protocol under load: replace a dataset by FTP (STOR, then RNFR/RNTO, then DELE) while
# a walk of it runs. Expected on FATFS: the walk finishes, or loses a few requests while the
# file is held (no response, the manager retries); no crash; the next walk sees the new file.
# Also REST PUT and MCP sd_write (chunked .part + sd_move) as writers.
. "$(dirname "$0")/env.sh"
REAL=${REAL:-$TOOLS/realdata}
OUT=${OUT:-/tmp/snmp_ds_walks}
mkdir -p "$OUT"
N=replace-test
cp "$REAL/linux-full-walk.snmprec" "$OUT/$N.snmprec"
python3 "$HERE/ftp_put.py" "$D" put "$OUT/$N.snmprec" >/dev/null
snmpget -v2c -c $N -t 3 -r 3 "$D" .1.3.6.1.2.1.1.1.0 >/dev/null 2>&1
sleep 3
uptime1=$(snmpget $V2 -Oqv -Ot "$D" sysUpTime.0)

sed 's/^1.3.6.1.2.1.1.5.0|4|.*/1.3.6.1.2.1.1.5.0|4|version-2/' "$OUT/$N.snmprec" > "$OUT/$N.v2"
(snmpwalk -v2c -c $N -t 2 -r 5 -On "$D" .1 > "$OUT/$N.during" 2>&1; echo "exit $?" >> "$OUT/$N.during") &
WP=$!
sleep 1
python3 "$HERE/ftp_put.py" "$D" put "$OUT/$N.v2" "$N.snmprec" >/dev/null && pass "FTP STOR over the dataset during a walk" || fail "FTP STOR"
wait $WP
info "walk during the replace: $(grep -c ' = ' "$OUT/$N.during") OIDs, $(tail -1 "$OUT/$N.during"), $(grep -c Timeout "$OUT/$N.during") timeouts"
sleep 3
contains "new file served after the replace" "$(snmpget -v2c -c $N -t 3 -r 3 -Oqv "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'version-2'
n=$(snmpbulkwalk -v2c -c $N -t 5 -r 2 -On -Cr25 "$D" .1 2>/dev/null | grep -c ' = ')
info "full walk after the replace: $n OIDs"
[ "$n" -gt 3000 ] && pass "complete walk after the replace" || fail "walk after the replace: $n OIDs"

# rename away and back (RNFR/RNTO): the dataset disappears, then comes back
python3 "$HERE/ftp_put.py" "$D" ren "$N.snmprec" "$N.bak" >/dev/null
sleep 1
contains "renamed away: no answer" "$(snmpget -v2c -c $N -t 2 -r 0 "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'Timeout'
python3 "$HERE/ftp_put.py" "$D" ren "$N.bak" "$N.snmprec" >/dev/null
sleep 1
contains "renamed back: served again" "$(snmpget -v2c -c $N -t 3 -r 3 -Oqv "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'version-2'

# REST PUT (writes <file>.upload, then remove + rename under one write-hook bracket)
sed 's/^1.3.6.1.2.1.1.5.0|4|.*/1.3.6.1.2.1.1.5.0|4|version-3/' "$OUT/$N.snmprec" > "$OUT/$N.v3"
code=$(curl -s -o /dev/null -w '%{http_code}' -T "$OUT/$N.v3" "http://$D:8080/api/sd/file?path=/snmp/$N.snmprec")
case "$code" in 200|201) pass "REST PUT over the dataset (HTTP $code)" ;; *) fail "REST PUT: HTTP $code" ;; esac
sleep 2
contains "REST upload served" "$(snmpget -v2c -c $N -t 3 -r 3 -Oqv "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'version-3'

# MCP sd_write in chunks to a .part name, then sd_move into place
head -c 200000 "$OUT/$N.v3" | sed 's/version-3/version-4/' > "$OUT/$N.v4"
python3 - "$D" "$OUT/$N.v4" "$HERE" <<'EOF'
import base64, json, subprocess, sys
dev, path, here = sys.argv[1:4]
data = open(path, "rb").read()
data = data[:data.rfind(b"\n") + 1]           # whole lines only
for i in range(0, len(data), 65536):
    chunk = base64.b64encode(data[i:i + 65536]).decode()
    mode = "overwrite" if i == 0 else "append"
    subprocess.run([sys.executable, here + "/mcp.py", dev, "sd_write",
                    json.dumps({"path": "/snmp/mcp-test.part", "data": chunk, "encoding": "base64", "mode": mode})],
                   check=True, stdout=subprocess.DEVNULL)
subprocess.run([sys.executable, here + "/mcp.py", dev, "sd_move",
                json.dumps({"from": "/snmp/mcp-test.part", "to": "/snmp/mcp-test.snmprec"})], check=True)
EOF
sleep 2
contains "MCP sd_write + sd_move: new dataset served" "$(snmpget -v2c -c mcp-test -t 3 -r 3 -Oqv "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'version-4'
python3 "$HERE/ftp_put.py" "$D" del mcp-test.snmprec >/dev/null
sleep 1
contains "FTP DELE: dataset gone" "$(snmpget -v2c -c mcp-test -t 2 -r 0 "$D" .1.3.6.1.2.1.1.5.0 2>&1)" 'Timeout'
python3 "$HERE/ftp_put.py" "$D" del "$N.snmprec" >/dev/null
uptime2=$(snmpget $V2 -Oqv -Ot "$D" sysUpTime.0)
[ "$uptime2" -gt "$uptime1" ] && pass "no reboot during the test (sysUpTime $uptime1 -> $uptime2)" || fail "device rebooted ($uptime1 -> $uptime2)"
summary
