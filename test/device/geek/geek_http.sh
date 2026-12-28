#!/bin/bash
# HTTP(S) simulator basics on a board: creates /http/lab (routes.json + www/), selects it, and
# checks HTTP 80 and HTTPS 443. usage: geek_http.sh <ip>
D=$1
api() { curl -s -m 30 -X "$1" -H 'Content-Type: application/json' ${3:+--data "$3"} "http://$D:8080$2"; }
put() { curl -s -m 60 -X PUT --data-binary @- -H 'Content-Type: application/octet-stream' "http://$D:8080/api/sd/file?path=$1" > /dev/null; }
api POST /api/sd/mkdir '{"path":"/http/lab/www","parents":true}' > /dev/null
printf '%s' '{"routes":[{"name":"status","method":"GET","path":"/api/status","status":200,"body":"{\"ok\":true,\"device\":\"lab\"}","content_type":"application/json"},{"method":"POST","path":"/api/echo","status":201,"body":"created"},{"method":"*","path":"/cgi-bin/*","status":503,"body":"busy","delay_ms":250}]}' | put /http/lab/routes.json
printf '<html><body><h1>SimStation lab device</h1></body></html>\n' | put /http/lab/www/index.html
head -c 300000 /dev/urandom | put /http/lab/www/blob.bin
api POST /api/sim/http/profile '{"name":"lab","force":true}' | head -c 200; echo
sleep 2
pass=0; fail=0
chk() { if [ "$2" = "$3" ]; then echo "PASS $1 ($2)"; pass=$((pass+1)); else echo "FAIL $1: got $2 want $3"; fail=$((fail+1)); fi; }
chk "GET http://$D/ index.html" "$(curl -s -m10 -o /dev/null -w '%{http_code}' http://$D/)" 200
chk "route /api/status body" "$(curl -s -m10 http://$D/api/status)" '{"ok":true,"device":"lab"}'
chk "POST route" "$(curl -s -m10 -o /dev/null -w '%{http_code}' -X POST -d x http://$D/api/echo)" 201
chk "prefix route with delay" "$(curl -s -m10 -o /dev/null -w '%{http_code}' http://$D/cgi-bin/x)" 503
chk "unknown path" "$(curl -s -m10 -o /dev/null -w '%{http_code}' http://$D/nope)" 404
sha_l=$(curl -s -m30 "http://$D:8080/api/sd/file?path=/http/lab/www/blob.bin" | sha256sum | cut -c1-16)
chk "static 300 KB file over HTTP" "$(curl -s -m30 http://$D/blob.bin | sha256sum | cut -c1-16)" "$sha_l"
chk "HTTPS GET / (self-signed)" "$(curl -sk -m20 -o /dev/null -w '%{http_code}' https://$D/)" 200
chk "static 300 KB file over HTTPS" "$(curl -sk -m60 https://$D/blob.bin | sha256sum | cut -c1-16)" "$sha_l"
t=$(curl -sk -m20 -o /dev/null -w '%{time_connect} %{time_appconnect} %{time_total}' https://$D/api/status); echo "INFO HTTPS timing connect/TLS/total: $t"
echo "INFO $(echo | openssl s_client -connect $D:443 2>/dev/null | openssl x509 -noout -subject -ext subjectAltName 2>/dev/null | tr '\n' ' ')"
echo "---- geek_http.sh: $pass passed, $fail failed"
