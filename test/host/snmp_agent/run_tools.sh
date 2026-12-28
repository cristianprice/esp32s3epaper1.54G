#!/bin/bash
# End-to-end trap/inform checks against net-snmp's snmptrapd (wire compatibility of the BER
# encoder, USM signing/encryption and the inform/discovery paths).
#
#   SNMPTRAPD=/path/to/snmptrapd [LD_LIBRARY_PATH=...] OUT=/tmp/snmp_agent_host ./run_tools.sh
#
# snmptrapd is in the Debian/Ubuntu package "snmptrapd". Without root it can be unpacked:
#   apt download snmptrapd libnetsnmptrapd40t64 && for f in *.deb; do dpkg -x $f x; done
#   SNMPTRAPD=$PWD/x/usr/sbin/snmptrapd LD_LIBRARY_PATH=$PWD/x/usr/lib/x86_64-linux-gnu ./run_tools.sh
# On the dev host it is unpacked in ~/epd_tools/snmp/sa/x.
# Exit status: 0 all cases passed, 1 a case failed, 2 trap_cli not built, 77 skipped (no snmptrapd).
set -u
OUT=${OUT:-/tmp/snmp_agent_host}
CLI=$OUT/trap_cli
TRAPD=${SNMPTRAPD:-$(command -v snmptrapd || true)}
if [ -z "$TRAPD" ] || [ ! -x "$TRAPD" ]; then
    echo "SKIPPED: snmptrapd not found (set SNMPTRAPD=...); trap wire tests NOT run" >&2
    exit 77
fi
[ -x "$CLI" ] || { echo "build $CLI first (make all)" >&2; exit 2; }

PORT=${PORT:-16162}
DIR=$(mktemp -d /tmp/sa_trapd.XXXX)
EID=$($CLI --engine)
cat > "$DIR/snmptrapd.conf" <<EOF
disableAuthorization yes
# traps: keys localized to the agent's engine ID
createUser -e 0x$EID noauth
createUser -e 0x$EID md5user MD5 md5pass123
createUser -e 0x$EID shades SHA shapass123 DES despass123
createUser -e 0x$EID shaaes SHA shapass123 AES aespass123
# informs: snmptrapd is the authoritative engine
createUser infuser SHA infpass123 AES infpriv123
createUser infmd5 MD5 infpass123 DES infpriv123
EOF
export SNMP_PERSISTENT_DIR=$DIR/persist MIBS= MIBDIRS=$DIR
mkdir -p "$SNMP_PERSISTENT_DIR"
"$TRAPD" -f -C -c "$DIR/snmptrapd.conf" -On -Lf "$DIR/trapd.log" udp:127.0.0.1:$PORT &
TPID=$!
trap 'kill $TPID 2>/dev/null; wait $TPID 2>/dev/null' EXIT
sleep 1

USERS=(--user '{"name":"noauth"}'
       --user '{"name":"md5user","auth":"md5","auth_pass":"md5pass123"}'
       --user '{"name":"shades","auth":"sha","priv":"des","auth_pass":"shapass123","priv_pass":"despass123"}'
       --user '{"name":"shaaes","auth":"sha","priv":"aes","auth_pass":"shapass123","priv_pass":"aespass123"}')
FAIL=0
N=0

# send CASE_NAME RECEIVER_JSON EXPECTED_STATUS
send() {
    local name=$1 rcv=$2 want=$3
    N=$((N + 1))
    local req="{\"oid\":\"1.3.6.1.4.1.99999.0.1\",\"varbinds\":[\"sysName.0\",\"ifOperStatus.1\",
      {\"ref\":\"entPhySensorValue.12\"},{\"ref\":\"1.3.6.1.4.1.99999.9.1\",\"type\":\"s\",\"value\":\"$name\"},
      {\"ref\":\"1.3.6.1.4.1.99999.9.2\",\"type\":\"C\",\"value\":\"12345678901234\"}],
      \"receivers\":[$rcv],\"timeout_ms\":800,\"retries\":1}"
    local res
    res=$($CLI "${USERS[@]}" "$req")
    if ! echo "$res" | grep -q "\"status\":\"$want\""; then
        echo "FAIL $name: expected $want, got $res"
        FAIL=$((FAIL + 1))
        return
    fi
    if [ "$want" = sent ] || [ "$want" = acked ]; then
        sleep 0.3
        if ! grep -q "\"$name\"" "$DIR/trapd.log"; then
            echo "FAIL $name: not in the snmptrapd log"
            FAIL=$((FAIL + 1))
            return
        fi
    fi
    echo "ok   $name ($want)"
}

H="\"host\":\"127.0.0.1\",\"port\":$PORT"
send v2c-trap        "{$H,\"version\":\"v2c\",\"community\":\"public\"}" sent
send v2c-inform      "{$H,\"version\":\"v2c\",\"community\":\"public\",\"inform\":true}" acked
send v3-noauth       "{$H,\"version\":\"v3\",\"user\":\"noauth\"}" sent
send v3-md5-auth     "{$H,\"version\":\"v3\",\"user\":\"md5user\"}" sent
send v3-sha-des      "{$H,\"version\":\"v3\",\"user\":\"shades\"}" sent
send v3-sha-aes      "{$H,\"version\":\"v3\",\"user\":\"shaaes\"}" sent
send v3-sha-authonly "{$H,\"version\":\"v3\",\"user\":\"shaaes\",\"security_level\":\"authNoPriv\"}" sent
send v3-inline-trap  "{$H,\"version\":\"v3\",\"user\":\"shaaes\",\"auth\":\"sha\",\"auth_pass\":\"shapass123\",\"priv\":\"aes\",\"priv_pass\":\"aespass123\"}" sent
send v3-inform-aes   "{$H,\"version\":\"v3\",\"inform\":true,\"user\":\"infuser\",\"auth\":\"sha\",\"auth_pass\":\"infpass123\",\"priv\":\"aes\",\"priv_pass\":\"infpriv123\"}" acked
send v3-inform-des   "{$H,\"version\":\"v3\",\"inform\":true,\"user\":\"infmd5\",\"auth\":\"md5\",\"auth_pass\":\"infpass123\",\"priv\":\"des\",\"priv_pass\":\"infpriv123\"}" acked
send v3-inform-bad   "{$H,\"version\":\"v3\",\"inform\":true,\"user\":\"infuser\",\"auth\":\"sha\",\"auth_pass\":\"wrongpass1\",\"priv\":\"aes\",\"priv_pass\":\"infpriv123\"}" error
send inform-dead     "{\"host\":\"127.0.0.1\",\"port\":9,\"version\":\"v2c\",\"inform\":true}" timeout

# the varbinds as snmptrapd decoded them (first v3 authPriv trap)
if grep -q "1.3.6.1.4.1.99999.9.2 = Counter64: 12345678901234" "$DIR/trapd.log" &&
   grep -q "1.3.6.1.2.1.1.5.0 = STRING: \"simstation-154g\"" "$DIR/trapd.log" &&
   grep -q "1.3.6.1.2.1.99.1.1.1.4.12 = INTEGER: 235" "$DIR/trapd.log" &&
   grep -q "1.3.6.1.6.3.1.1.4.1.0 = OID: .1.3.6.1.4.1.99999.0.1" "$DIR/trapd.log"; then
    echo "ok   varbinds decoded by snmptrapd"
else
    echo "FAIL varbinds not decoded as expected"; FAIL=$((FAIL + 1))
fi

echo "$N trap cases, $FAIL failed (log: $DIR/trapd.log)"
[ $FAIL -eq 0 ]
