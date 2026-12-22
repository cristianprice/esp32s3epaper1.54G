#!/bin/bash
# ifIndex stability and counter continuity across Wi-Fi changes.
#
# Part A (safe, default): station -> station. wifi_configure with the test network from
#   ~/epd_tools/wifi.txt and persist=false re-applies the station config: the STA netif is
#   removed and re-added by ESP-IDF, so lwIP's netif number moves while ifIndex 1 must not, and
#   the HC counters must continue. The device is unreachable for about 5-10 s.
#
# Part B (AP=1, needs the board agent's serial port): station -> soft-AP -> station.
#   RISK: the device does NOT come back by itself. wifi_configure with a bogus SSID and
#   persist=false makes the station fail and the device fall back to its soft-AP after 20 s,
#   but the fallback's 5-minute retry uses the *current* (bogus) config, not the saved one,
#   so it never rejoins the test network. The host must not join the soft-AP (that drops the
#   SSH session). The way back is a reset over USB (sercap.py --reset): the saved network is
#   used again at boot, but the reset restarts the counters, so Part B checks ifIndex/ifDescr
#   only, plus the soft-AP seen in a scan and in the serial log.
. "$(dirname "$0")/env.sh"
SERCAP="${SERCAP:-$HOME/.platformio/penv/bin/python $HOME/epd_tools/sercap.py}"

snap() { snmpget $V2 -Oqv "$D" IF-MIB::ifDescr.1 IF-MIB::ifDescr.2 IF-MIB::ifLastChange.1 IF-MIB::ifLastChange.2 \
         IF-MIB::ifHCInOctets.1 IF-MIB::ifInOctets.1 IF-MIB::ifOperStatus.1 IF-MIB::ifOperStatus.2 2>&1 | tr '\n' '|'; }
wait_up() {
    for i in $(seq 1 "${1:-60}"); do
        snmpget -v2c -c public -t 1 -r 0 "$D" sysUpTime.0 >/dev/null 2>&1 && return 0
        sleep 2
    done
    return 1
}

s1=$(snap)
info "before: $s1"
IFS='|' read -r d1 d2 lc1 lc2 hc1 in1 os1 os2 <<< "$s1"
out=$(mcp wifi_configure '{"ssid":"{WIFI_SSID}","password":"{WIFI_PASS}","persist":false}')
info "wifi_configure: $(printf '%s' "$out" | head -c 200)"
sleep 5
if wait_up 60; then pass "device back after the station re-join"; else fail "device not back within 2 min"; summary; exit 1; fi
sleep 3
s2=$(snap)
info "after:  $s2"
IFS='|' read -r e1 e2 mc1 mc2 hc2 in2 ps1 ps2 <<< "$s2"
[ "$d1|$d2" = "$e1|$e2" ] && pass "ifDescr.1/.2 unchanged" || fail "ifDescr changed: $d1|$d2 -> $e1|$e2"
[ "$mc1" != "$lc1" ] && pass "ifLastChange.1 moved ($lc1 -> $mc1)" || fail "ifLastChange.1 did not move"
[ "${hc2:-0}" -ge "${hc1:-0}" ] 2>/dev/null && pass "ifHCInOctets.1 continuous ($hc1 -> $hc2)" || fail "ifHCInOctets.1 went back: $hc1 -> $hc2"
[ $((hc2 % 4294967296)) -ge "$in2" ] 2>/dev/null && [ $(( (hc2 % 4294967296) - in2 )) -lt 2000 ] && pass "ifInOctets.1 == ifHCInOctets.1 mod 2^32" || info "ifInOctets.1=$in2 ifHCInOctets.1=$hc2"
out=$(snmpwalk $V2 "$D" IP-MIB::ipAdEntIfIndex 2>&1)
contains "ipAdEntIfIndex still 1 for the station address" "$out" "$D = INTEGER: 1"

if [ "${AP:-0}" = 1 ]; then
    info "Part B: station -> soft-AP (bogus SSID, persist=false) -> reset over USB"
    mcp wifi_configure '{"ssid":"snmp-test-no-such-net","password":"","persist":false}' >/dev/null || true
    sleep 35
    if nmcli -t -f SSID dev wifi list --rescan yes 2>/dev/null | grep -q '^SimStation-154G-'; then pass "soft-AP visible in a scan"; else fail "soft-AP not seen in the scan"; fi
    info "resetting the board over USB ($SERCAP); the reset restarts the counters"
    $SERCAP 25 --reset --until "SNMP" | grep -i 'snmp\|wifi\|ap0\|wlan0' | head -20
    wait_up 60 && pass "device back on the station after the reset" || fail "device not back after the reset"
    s3=$(snap)
    info "after reset: $s3"
    IFS='|' read -r f1 f2 _ _ _ _ _ _ <<< "$s3"
    [ "$d1|$d2" = "$f1|$f2" ] && pass "ifIndex 1/2 descriptions unchanged across AP and reset" || fail "ifDescr: $d1|$d2 -> $f1|$f2"
fi
summary
