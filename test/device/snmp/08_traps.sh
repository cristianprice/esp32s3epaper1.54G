#!/bin/bash
# Traps and informs from the device to net-snmp's snmptrapd on this host (UDP 16162).
# snmptrapd without root: it is unpacked in $TOOLS/sa/x (~/epd_tools/snmp/sa/x). To recreate:
#   mkdir -p ~/epd_tools/snmp/sa && cd ~/epd_tools/snmp/sa && apt download snmptrapd libnetsnmptrapd40t64 &&
#   for f in *.deb; do dpkg -x "$f" x; done
# Needs user shades (01_users.sh). The host firewall must let UDP 16162 in (ufw: check
# `sudo ufw status`; nothing to do when it is inactive).
. "$(dirname "$0")/env.sh"
X=${SAX:-$TOOLS/sa/x}
TRAPD=${SNMPTRAPD:-$X/usr/sbin/snmptrapd}
export LD_LIBRARY_PATH=$X/usr/lib/x86_64-linux-gnu${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
PORT=${PORT:-16162}
[ -x "$TRAPD" ] || { fail "snmptrapd not found at $TRAPD (see the header)"; summary; exit 1; }

EID=$(api GET /api/snmp/engine | jget 'j["engine_id"]')
info "agent engine ID $EID"
DIR=$(mktemp -d /tmp/snmp_trapd.XXXX)
cat > "$DIR/snmptrapd.conf" <<EOF
disableAuthorization yes
createUser -e 0x$EID shades SHA shapass123 DES despass123
createUser infuser SHA infpass123 AES infpriv123
EOF
SNMP_PERSISTENT_DIR=$DIR/persist MIBS= MIBDIRS=$DIR "$TRAPD" -f -C -c "$DIR/snmptrapd.conf" -On \
    -Lf "$DIR/trapd.log" "udp:0.0.0.0:$PORT" &
TPID=$!
trap 'kill $TPID 2>/dev/null; wait $TPID 2>/dev/null' EXIT
sleep 1
info "snmptrapd pid $TPID, log $DIR/trapd.log"

R() { printf '{"host":"%s","port":%s,%s}' "$H" "$PORT" "$1"; }
send() {
    local d=$1 args=$2 want=$3 out
    out=$(MCP_TIMEOUT=300 mcp snmp_send_trap "$args")
    if printf '%s' "$out" | grep -q "\"status\": \"$want\"\|\"status\":\"$want\""; then pass "$d: $want"; else fail "$d: $out"; fi
    printf '%s\n' "$out" > "$DIR/last.json"
}
VB='["sysName.0","ifOperStatus.1","entPhySensorValue.12",{"ref":"1.3.6.1.4.1.99999.9.1","type":"s","value":"hello"}]'
send "v2c trap" "{\"oid\":\"coldStart\",\"varbinds\":$VB,\"receivers\":[$(R '"version":"v2c","community":"public"')]}" sent
send "v2c inform" "{\"oid\":\"warmStart\",\"receivers\":[$(R '"version":"v2c","inform":true')]}" acked
send "v3 trap with agent user shades" "{\"oid\":\"linkUp\",\"varbinds\":[\"ifOperStatus.1\"],\"receivers\":[$(R '"version":"v3","user":"shades"')]}" sent
send "v3 inform authPriv SHA/AES" "{\"oid\":\"linkDown\",\"receivers\":[$(R '"version":"v3","inform":true,"user":"infuser","auth":"sha","auth_pass":"infpass123","priv":"aes","priv_pass":"infpriv123"')]}" acked
info "v3 inform result: $(cat "$DIR/last.json")"
send "inform to a closed port times out" "{\"oid\":\"coldStart\",\"timeout_ms\":500,\"receivers\":[{\"host\":\"$H\",\"port\":16999,\"version\":\"v2c\",\"inform\":true}]}" timeout
contains "4 attempts (3 retries)" "$(cat "$DIR/last.json")" '"attempts": *4'

# 25 receivers in one call: paced to 10/s (about 2.5 s); traps_paced grows
rc=""
for i in $(seq 1 25); do rc="$rc${rc:+,}$(R '"version":"v2c"')"; done
p1=$(api GET /api/snmp | jget 'j["counters"]["traps_paced"]')
t0=$(date +%s.%N)
send "25 receivers" "{\"oid\":\"coldStart\",\"receivers\":[$rc]}" sent
t1=$(date +%s.%N)
p2=$(api GET /api/snmp | jget 'j["counters"]["traps_paced"]')
info "25 receivers took $(echo "$t1 - $t0" | bc) s; traps_paced $p1 -> $p2"
[ "$p2" -gt "$p1" ] && pass "traps_paced grew" || fail "traps_paced did not grow"

# REST runs the send in an async worker: the web app answers meanwhile
(api POST /api/snmp/trap "{\"oid\":\"coldStart\",\"timeout_ms\":2000,\"retries\":2,\"receivers\":[{\"host\":\"$H\",\"port\":16999,\"version\":\"v2c\",\"inform\":true}]}" > "$DIR/rest.json") &
sleep 1
s=$(date +%s.%N); api GET /api/snmp >/dev/null; e=$(date +%s.%N)
wait
info "GET /api/snmp during a 6 s inform took $(echo "$e - $s" | bc) s; trap reply: $(cat "$DIR/rest.json")"
contains "REST trap reply" "$(cat "$DIR/rest.json")" '"timeout"'

sleep 1
log=$(cat "$DIR/trapd.log")
info "snmptrapd log: $(printf '%s' "$log" | tail -40)"
contains "trapd saw coldStart" "$log" '1.3.6.1.6.3.1.1.5.1'
contains "trapd saw linkUp (v3 trap)" "$log" '1.3.6.1.6.3.1.1.5.4'
contains "trapd saw linkDown (v3 inform)" "$log" '1.3.6.1.6.3.1.1.5.3'
contains "varbind literal decoded" "$log" 'hello'
contains "sysName varbind" "$log" '1.3.6.1.2.1.1.5.0'
out=$(snmpget $V2 -Oqv "$D" SNMPv2-MIB::snmpOutTraps.0 2>&1)
info "snmpOutTraps = $out"
summary
