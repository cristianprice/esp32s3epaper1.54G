#!/bin/bash
# v3 users whose view is a dataset: authPriv walk of linux-full-walk equals the v2c walk;
# ro users get notWritable on SET, rw users may SET once the dataset is writable (11_live_edit.sh
# covers writes). Needs 09_datasets.sh first.
. "$(dirname "$0")/env.sh"
DS=${DS:-linux-full-walk}
OUT=${OUT:-/tmp/snmp_ds_walks}
mkdir -p "$OUT"

api DELETE "/api/snmp/users?name=dsro" >/dev/null
api DELETE "/api/snmp/users?name=dsrw" >/dev/null
out=$(api POST /api/snmp/users "{\"name\":\"dsro\",\"auth\":\"sha\",\"priv\":\"aes\",\"auth_pass\":\"dspass1234\",\"priv_pass\":\"dspriv1234\",\"view\":\"$DS\"}")
contains "add dsro (view $DS)" "$out" '"name":"dsro"'
out=$(api POST /api/snmp/users "{\"name\":\"dsrw\",\"auth\":\"md5\",\"priv\":\"des\",\"auth_pass\":\"dspass1234\",\"priv_pass\":\"dspriv1234\",\"access\":\"rw\",\"view\":\"$DS\"}")
contains "add dsrw (rw, view $DS)" "$out" '"name":"dsrw"'

V3RO="-v3 -l authPriv -u dsro -a SHA -A dspass1234 -x AES -X dspriv1234 -t 5 -r 2"
snmpbulkwalk -m "" $V3RO -On -Oe -Ot -Ox -Cr25 "$D" .1 > "$OUT/$DS.v3.walk" 2>&1
snmpbulkwalk -m "" -v2c -c "$DS" -t 5 -r 2 -On -Oe -Ot -Ox -Cr25 "$D" .1 > "$OUT/$DS.v2.walk" 2>&1
grep -v '^\.1\.3\.6\.1\.2\.1\.1\.3\.0 ' "$OUT/$DS.v3.walk" > "$OUT/a"
grep -v '^\.1\.3\.6\.1\.2\.1\.1\.3\.0 ' "$OUT/$DS.v2.walk" > "$OUT/b"
n=$(grep -c ' = ' "$OUT/a")
if [ "$n" -gt 100 ] && cmp -s "$OUT/a" "$OUT/b"; then pass "v3 authPriv walk of $DS ($n OIDs) equals the v2c walk"; else fail "v3 walk differs from v2c ($n lines; diff $OUT/a $OUT/b)"; fi
if [ -f "${REAL:-$TOOLS/realdata}/$DS.snmprec" ]; then
    python3 "$HERE/ds_compare.py" "${REAL:-$TOOLS/realdata}/$DS.snmprec" "$OUT/$DS.v3.walk" > "$OUT/$DS.v3.cmp" \
        && pass "v3 walk equals the source" || fail "v3 walk vs source: $(head -5 "$OUT/$DS.v3.cmp" | tr '\n' ' ')"
fi
out=$(snmptable -v3 -l authPriv -u dsrw -a MD5 -A dspass1234 -x DES -X dspriv1234 -Ci "$D" IF-MIB::ifTable 2>&1)
contains "snmptable via an rw v3 user (MD5/DES)" "$out" 'ifDescr\|lo\|eth'
out=$(snmpset $V3RO "$D" .1.3.6.1.2.1.1.5.0 s ro-try 2>&1)
contains "ro v3 user: notWritable on a dataset" "$out" 'notWritable'
# the same user name sees the dataset, not the board: sysDescr is the recording's
out=$(snmpget $V3RO -Oqv "$D" .1.3.6.1.2.1.1.1.0 2>&1)
info "sysDescr via dsro: $out"
if printf '%s' "$out" | grep -q 'Waveshare'; then fail "dsro reached the real agent"; else pass "dsro is served from $DS"; fi
# remove the dataset users again: at most 8 v3 users, and 01 (5) + 11 (2) need the slots
api DELETE "/api/snmp/users?name=dsro" >/dev/null
api DELETE "/api/snmp/users?name=dsrw" >/dev/null
summary
