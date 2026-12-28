#!/bin/bash
# SNMP simulation with real recordings: copy them to /sdcard/snmp by FTP, walk each one with
# community = file name, and compare the answer with the source file (ds_compare.py).
# Recordings: $REAL (default ~/epd_tools/snmp/realdata). To recreate them:
#   T=~/epd_tools/snmp; python3 -m venv $T/snmpvenv && $T/snmpvenv/bin/pip install snmpsim-lextudio
#   S=$(echo $T/snmpvenv/lib/python3*/site-packages/snmpsim/data); mkdir -p $T/realdata
#   cp $S/recorded/{linux-full-walk,winxp-full-walk,eaton-9PX-partial-walk}.snmprec $T/realdata/
#   cp $S/foreignformats/linux.snmpwalk $T/realdata/linux-netsnmp.walk
#   cp $S/foreignformats/winxp1.snmpwalk $T/realdata/winxp-netsnmp.walk
. "$(dirname "$0")/env.sh"
REAL=${REAL:-$TOOLS/realdata}
OUT=${OUT:-/tmp/snmp_ds_walks}
mkdir -p "$OUT"
FILES=${FILES:-"linux-full-walk.snmprec winxp-full-walk.snmprec eaton-9PX-partial-walk.snmprec linux-netsnmp.walk winxp-netsnmp.walk"}

for f in $FILES; do
    [ -f "$REAL/$f" ] || { fail "missing $REAL/$f (see the header)"; continue; }
    python3 "$HERE/ftp_put.py" "$D" put "$REAL/$f" >/dev/null && pass "FTP STOR /snmp/$f" || fail "FTP STOR $f"
done
sleep 2
list=$(api GET /api/sim/snmp)
info "datasets: $(printf '%s' "$list" | python3 -c 'import json,sys; print([(d["name"], d["format"], d["state"]) for d in json.load(sys.stdin)["datasets"]])')"

state() { api GET "/api/sim/snmp/$1" | jget 'j["state"], j["oid_count"], j["index_mode"], j["index_ms"], j["warnings"], j["errors"]'; }
for f in $FILES; do
    n=${f%.*}
    # The first request starts the index (it waits up to 2 s, then the manager retries).
    snmpget -v2c -c "$n" -t 3 -r 3 "$D" .1.3.6.1.2.1.1.1.0 >/dev/null 2>&1
    for i in $(seq 1 30); do
        s=$(state "$n")
        case "$s" in "ready "*) break ;; esac
        sleep 1
    done
    info "$n: (state, OIDs, mode, build ms, warnings, errors) = $s"
    case "$s" in "ready "*) pass "$n indexed" ;; *) fail "$n not ready: $s"; continue ;; esac
    t0=$(date +%s.%N)
    # -m "": no MIBs, so no DISPLAY-HINT (MACs, DateAndTime) reformats the raw values
    snmpbulkwalk -m "" -v2c -c "$n" -t 5 -r 2 -On -Oe -Ot -Ox -Cr25 "$D" .1 > "$OUT/$n.walk" 2>"$OUT/$n.err"
    t1=$(date +%s.%N)
    lines=$(grep -c ' = ' "$OUT/$n.walk")
    info "$n: $lines OIDs walked in $(echo "$t1 - $t0" | bc) s"
    if python3 "$HERE/ds_compare.py" "$REAL/$f" "$OUT/$n.walk" > "$OUT/$n.cmp"; then
        pass "$n: agent answer equals the source ($(sed -n 2p "$OUT/$n.cmp"))"
    else
        fail "$n: $(head -12 "$OUT/$n.cmp" | tr '\n' ' ')"
    fi
    up=$(snmpget -v2c -c "$n" -Oqv -Ot "$D" .1.3.6.1.2.1.1.3.0 2>&1)
    info "$n: sysUpTime.0 = $up (live board uptime)"
    rest=$(api GET "/api/sim/snmp/$n/walk?max=5&prefix=1.3.6.1.2.1.1")
    first=$(grep -oE '^\.?1\.3\.6\.1\.2\.1\.1\.[0-9.]+' "$REAL/$f" | head -1 | sed 's/^\.//')
    contains "$n: REST walk of the system group" "$rest" "\"oid\":\"${first:-1.3.6.1.2.1.1.1.0}\""
done

# v2c: snmptable through a dataset (when linux-full-walk is among FILES)
case " $FILES " in
*" linux-full-walk.snmprec "*)
    out=$(snmptable -v2c -c linux-full-walk -Ci "$D" IF-MIB::ifTable 2>&1)
    info "$out"
    contains "snmptable ifTable of linux-full-walk" "$out" 'ifDescr\|lo\|eth'
    ;;
*) info "snmptable through a dataset: skipped (linux-full-walk not in FILES)" ;;
esac

# the board's own community still reaches the real MIBs; unknown communities get no answer
out=$(snmpget $V2 "$D" sysDescr.0 2>&1)
contains "community public = real agent" "$out" 'Waveshare\|ESP32'
out=$(snmpget -v2c -c no-such-dataset -t 2 -r 0 "$D" sysDescr.0 2>&1)
contains "unknown community: no answer" "$out" 'Timeout'
# a dataset named like the real community is flagged and never served
printf '1.3.6.1.2.1.1.1.0|4|fake\n' > "$OUT/public.snmprec"
python3 "$HERE/ftp_put.py" "$D" put "$OUT/public.snmprec" >/dev/null
sleep 2
contains "public.snmprec is flagged" "$(api GET /api/sim/snmp/public)" '"flagged":true'
out=$(snmpget $V2 "$D" sysDescr.0 2>&1)
contains "community public still answers from the real agent" "$out" 'Waveshare\|ESP32'
python3 "$HERE/ftp_put.py" "$D" del public.snmprec >/dev/null
# Regression (lwIP snmp_core.c patch): a GETNEXT past a dataset's last OID must answer
# endOfMibView and the agent must keep answering (lwIP looped forever there: base OID .1).
# .1.4 follows every .1.3 OID (".2" would be BER 06 01 02 = 0.2, before everything).
for f in $FILES; do
    n=${f%.*}
    contains "$n: GETNEXT past the end is endOfMibView" "$(snmpgetnext -v2c -c "$n" -t 3 -r 0 -On "$D" .1.4 2>&1)" 'No more variables\|endOfMibView'
done
contains "agent answers after the end-of-dataset GETNEXTs" "$(snmpget $V2 -On "$D" .1.3.6.1.2.1.1.3.0 2>&1)" 'Timeticks'
c=$(api GET /api/snmp | jget 'j["counters"]["requests_dataset"], j["counters"]["dropped"]')
info "requests_dataset, dropped = $c"
summary
