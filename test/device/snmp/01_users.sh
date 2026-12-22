#!/bin/bash
# Creates the v3 test users through REST (POST /api/snmp/users), replacing earlier ones.
# Users: noauth, md5user (authNoPriv MD5), shauser (authNoPriv SHA), shades (authPriv SHA/DES),
# md5aes (authPriv MD5/AES, rw). Each add takes about 1 s (key localization).
# Also checks that passwords never come back and that bad input is refused.
. "$(dirname "$0")/env.sh"

for u in noauth md5user shauser shades md5aes; do
    api DELETE "/api/snmp/users?name=$u" >/dev/null
done
add() {
    local out
    out=$(api POST /api/snmp/users "$1")
    if printf '%s' "$out" | grep -q "\"name\":\"$2\""; then pass "add $2"; else fail "add $2: $out"; fi
}
add '{"name":"noauth"}' noauth
add '{"name":"md5user","auth":"md5","auth_pass":"md5pass123"}' md5user
add '{"name":"shauser","auth":"sha","auth_pass":"shapass123"}' shauser
add '{"name":"shades","auth":"sha","priv":"des","auth_pass":"shapass123","priv_pass":"despass123"}' shades
add '{"name":"md5aes","auth":"md5","priv":"aes","auth_pass":"md5pass123","priv_pass":"aespass123","access":"rw"}' md5aes

users=$(api GET /api/snmp/users)
info "users: $users"
# needs_password is a flag, not a secret: look for *_pass keys and the passwords themselves
if printf '%s' "$users" | grep -qE '"(auth_|priv_)?pass(word|phrase)?"[[:space:]]*:|[a-z0-9]+pass123'; then fail "GET /api/snmp/users leaks a password field"; else pass "no password in GET /api/snmp/users"; fi
contains "shades is authPriv" "$users" '"name":"shades","auth":"sha","priv":"des","level":"authPriv"'

out=$(api POST /api/snmp/users '{"name":"short","auth":"sha","auth_pass":"1234"}')
contains "password under 8 characters refused" "$out" '"error"'
out=$(api POST /api/snmp/users '{"name":"privonly","priv":"aes","priv_pass":"aespass123"}')
contains "priv without auth refused" "$out" '"error"'
out=$(api POST /api/snmp/users '{"name":"shades","auth":"sha","auth_pass":"shapass123"}')
contains "duplicate name refused" "$out" '"error"'

# MCP view of the same list
out=$(mcp snmp_list_users)
contains "MCP snmp_list_users lists md5aes" "$out" 'md5aes'
summary
