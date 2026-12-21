#!/bin/bash
# 64-bit interface counters: move about 20 MB through the station (download of a file from the
# SD card over REST), then check ifHCInOctets/ifHCOutOctets.1 grew by at least that much and
# that ifInOctets.1 == ifHCInOctets.1 mod 2^32. Needs a file of >= 2 MB on the card
# (FILE=/path/on/card; default: the largest file under /snmp or /images).
. "$(dirname "$0")/env.sh"

get() { snmpget $V2 -Oqv "$D" "$@" 2>/dev/null | tr '\n' ' '; }
read -r hin1 hout1 in1 <<< "$(get IF-MIB::ifHCInOctets.1 IF-MIB::ifHCOutOctets.1 IF-MIB::ifInOctets.1)"
info "before: ifHCInOctets.1=$hin1 ifHCOutOctets.1=$hout1 ifInOctets.1=$in1"

FILE=${FILE:-$(for dir in /snmp /images; do api GET "/api/sd/list?path=$dir"; echo; done | python3 -c '
import json, sys
best = ("", 0)
for line in sys.stdin:
    line = line.strip()
    if not line: continue
    j = json.loads(line)
    for e in j.get("entries", []):
        if not e["dir"] and e["size"] > best[1]: best = (j["path"].rstrip("/") + "/" + e["name"], e["size"])
print(best[0])')}
[ -n "$FILE" ] || { fail "no file on the card to download (set FILE=)"; summary; exit 1; }
bytes=0
for i in 1 2 3 4 5 6 7 8 9 10; do
    n=$(curl -s -m 60 -o /dev/null -w '%{size_download}' "http://$D:8080/api/sd/file?path=$FILE")
    bytes=$((bytes + n))
    [ "$bytes" -ge 20000000 ] && break
done
info "downloaded $bytes B of $FILE"
sleep 2   # the agent samples the netif counters every second
read -r hin2 hout2 in2 <<< "$(get IF-MIB::ifHCInOctets.1 IF-MIB::ifHCOutOctets.1 IF-MIB::ifInOctets.1)"
info "after: ifHCInOctets.1=$hin2 ifHCOutOctets.1=$hout2 ifInOctets.1=$in2"
if [ $((hout2 - hout1)) -ge "$bytes" ]; then pass "ifHCOutOctets.1 grew by $((hout2 - hout1)) >= $bytes"; else fail "ifHCOutOctets.1 grew by $((hout2 - hout1)) < $bytes"; fi
if [ "$hin2" -gt "$hin1" ]; then pass "ifHCInOctets.1 grew"; else fail "ifHCInOctets.1 did not grow"; fi
read -r hin3 in3 <<< "$(get IF-MIB::ifHCInOctets.1 IF-MIB::ifInOctets.1)"
d=$(( (hin3 % 4294967296) - in3 ))
# both are read in one PDU; allow the few bytes of the request itself
if [ "${d#-}" -lt 2000 ]; then pass "ifInOctets.1 == ifHCInOctets.1 mod 2^32 (diff $d)"; else fail "ifInOctets.1=$in3 vs ifHCInOctets.1 mod 2^32=$((hin3 % 4294967296))"; fi
out=$(snmptable $V2 -Ci "$D" IF-MIB::ifXTable 2>&1)
info "$out"
summary
