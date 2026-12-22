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
# state of a trap job answer ("" when the answer is an error)
jstate() { printf '%s' "$1" | jget 'j.get("state", "")' 2>/dev/null; }
# Traps run as jobs in the agent's snmp_trap task: snmp_send_trap waits up to 3 s (wait_ms),
# then answers {"job", "state": "running", ...}; the job is polled with snmp_trap_status.
send() {
    local d=$1 args=$2 want=$3 out st job i
    out=$(mcp snmp_send_trap "$args")
    for i in $(seq 1 90); do
        st=$(jstate "$out")
        [ "$st" = queued ] || [ "$st" = running ] || break
        job=$(printf '%s' "$out" | jget 'j["job"]')
        sleep 1
        out=$(mcp snmp_trap_status "{\"job\":$job}")
    done
    if [ "$(jstate "$out")" = done ] &&
       printf '%s' "$out" | grep -q "\"status\": \"$want\"\|\"status\":\"$want\""; then
        pass "$d: $want"
    else
        fail "$d: $out"
    fi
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

# MCP: a job still running after wait_ms answers at once with the job, results "pending"
out=$(mcp snmp_send_trap "{\"oid\":\"coldStart\",\"wait_ms\":0,\"timeout_ms\":1000,\"retries\":1,\"receivers\":[{\"host\":\"$H\",\"port\":16999,\"inform\":true}]}")
contains "MCP wait_ms 0 answers with a pending job" "$out" '"status": "pending"'
job=$(printf '%s' "$out" | jget 'j["job"]')
sleep 3
contains "snmp_trap_status: done, timeout" "$(mcp snmp_trap_status "{\"job\":$job}")" '"status": "timeout"'

# REST: POST waits at most 5 s in an async worker, then answers 202 with the running job;
# GET /api/snmp/trap?job=<id> polls it. The web app answers meanwhile.
t0=$(date +%s.%N)
(curl -sS -m 30 -o "$DIR/rest.json" -w '%{http_code}' -X POST -H 'Content-Type: application/json' \
    --data "{\"oid\":\"coldStart\",\"timeout_ms\":2000,\"retries\":3,\"receivers\":[{\"host\":\"$H\",\"port\":16999,\"version\":\"v2c\",\"inform\":true}]}" \
    "http://$D:8080/api/snmp/trap" > "$DIR/rest.code") &
post=$!   # a bare wait would also wait for snmptrapd (a background child of this script)
sleep 1
s=$(date +%s.%N); api GET /api/snmp >/dev/null; e=$(date +%s.%N)
wait $post
t1=$(date +%s.%N)
info "POST /api/snmp/trap (an 8 s inform) answered after $(echo "$t1 - $t0" | bc) s with HTTP $(cat "$DIR/rest.code"); GET /api/snmp meanwhile took $(echo "$e - $s" | bc) s"
[ "$(echo "$t1 - $t0 < 7" | bc)" = 1 ] && pass "POST returned within the 5 s wait" || fail "POST took $(echo "$t1 - $t0" | bc) s"
[ "$(cat "$DIR/rest.code")" = 202 ] && pass "POST answered 202 Accepted" || fail "POST answered HTTP $(cat "$DIR/rest.code")"
contains "REST reply is a running job" "$(cat "$DIR/rest.json")" '"state": *"running"'
job=$(jget 'j["job"]' < "$DIR/rest.json")
for i in $(seq 1 20); do
    out=$(api GET "/api/snmp/trap?job=$job")
    [ "$(jstate "$out")" = done ] && break
    sleep 1
done
contains "GET /api/snmp/trap?job= reports done, timeout" "$out" '"status": *"timeout"'
contains "unknown job: 404" "$(curl -sS -w ' %{http_code}' "http://$D:8080/api/snmp/trap?job=999999")" ' 404$'

# at most 4 jobs queued or running: the 5th is refused with 503
SLOW="{\"oid\":\"coldStart\",\"wait_ms\":0,\"timeout_ms\":1500,\"retries\":0,\"receivers\":[{\"host\":\"$H\",\"port\":16999,\"inform\":true}]}"
codes=""
for i in 1 2 3 4 5; do
    codes="$codes $(curl -sS -o /dev/null -w '%{http_code}' -X POST -H 'Content-Type: application/json' --data "$SLOW" "http://$D:8080/api/snmp/trap")"
done
info "5 queued informs: HTTP$codes"
contains "5th job refused while 4 are queued or running" "$codes" '503$'
sleep 7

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
