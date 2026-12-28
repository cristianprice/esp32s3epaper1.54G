# Common settings for the SNMP device tests (PLAN 12, 13.1). Source it from the other scripts.
#   D=192.168.1.222 (device), H=192.168.1.247 (this host, trap receiver)
# Every check prints PASS/FAIL/INFO; summary at the end (exit 1 on a FAIL).
D=${D:-192.168.1.222}
H=${H:-192.168.1.247}
# Host test tools (snmptrapd unpacked, snmpsim recordings) live outside /tmp so they survive
# reboots: $TOOLS/sa/x, $TOOLS/snmpvenv, $TOOLS/realdata. Recreate: $TOOLS/setup.sh (not in git)
# or the commands in docs/integration/int-snmp.md.
TOOLS=${TOOLS:-$HOME/epd_tools/snmp}
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
REPO=$(cd "$HERE/../../.." && pwd)
MIBROOT=${MIBROOT:-$HOME/workspace/snmp_mibs_files/MIBS}
if [ -d "$MIBROOT" ]; then
    MIBDIRS="$(ls -d "$MIBROOT"/* | tr '\n' ':')$REPO/docs"
    export MIBDIRS
    export MIBS=+IF-MIB:ENTITY-MIB:ENTITY-SENSOR-MIB:EPAPER154G-MIB:SNMP-FRAMEWORK-MIB  # SNMP-USM-MIB is not in snmp_mibs_files: use .1.3.6.1.6.3.15.1.2.2
fi
export SNMP_PERSISTENT_DIR=${SNMP_PERSISTENT_DIR:-/tmp/snmp_dev_test_persist}
mkdir -p "$SNMP_PERSISTENT_DIR"
# Do not let ~/.snmp/snmp.conf defaults (users, versions) leak into the tests.
export SNMPCONFPATH=$SNMP_PERSISTENT_DIR

PASSN=0
FAILN=0
pass() { echo "PASS $*"; PASSN=$((PASSN + 1)); }
fail() { echo "FAIL $*"; FAILN=$((FAILN + 1)); }
info() { echo "INFO $*"; }
summary() {
    echo "---- $(basename "$0"): $PASSN passed, $FAILN failed"
    [ "$FAILN" -eq 0 ]
}
# check "<description>" <command...>: PASS when the command succeeds
check() {
    local d=$1
    shift
    if "$@" >/dev/null 2>&1; then pass "$d"; else fail "$d"; fi
}
# contains "<description>" "<text>" "<needle>"
contains() {
    if printf '%s' "$2" | grep -q -- "$3"; then pass "$1"; else fail "$1 (no '$3' in: $(printf '%s' "$2" | head -c 300))"; fi
}

# REST: api GET /api/snmp ; api POST /api/snmp '{"json"}' ; api DELETE '/api/snmp/users?name=x'
api() {
    local m=$1 p=$2 b=${3:-}
    if [ -n "$b" ]; then
        curl -sS -m 60 -X "$m" -H 'Content-Type: application/json' --data "$b" "http://$D:8080$p"
    else
        curl -sS -m 60 -X "$m" "http://$D:8080$p"
    fi
}
# MCP: mcp <tool> '<json args>' -> prints the tool result (structuredContent or text); exit 1 on isError
mcp() {
    local a=${2:-}
    [ -n "$a" ] || a='{}'
    python3 "$HERE/mcp.py" "$D" "$1" "$a"
}
# jget '<python expression on j>' <<< json   e.g. jget 'j["engine"]["boots"]'
jget() { python3 -c 'import json,sys; j=json.load(sys.stdin); print('"$1"')'; }

V2="-v2c -c public -t 3 -r 1"
# Board profile of the device (/api/status board.id): "epaper154g" (default when the firmware
# predates board profiles) or "geek" (no SHTC3/battery: fewer ENTITY-MIB rows, RSSI sensor only).
BOARD=$(curl -s -m 10 "http://$D:8080/api/status" | python3 -c 'import json,sys; print((json.load(sys.stdin).get("board") or {}).get("id", "epaper154g"))' 2>/dev/null)
BOARD=${BOARD:-epaper154g}
