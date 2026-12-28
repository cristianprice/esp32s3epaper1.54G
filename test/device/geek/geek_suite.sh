#!/bin/bash
# GEEK test run (phase 14): feature gating, SNMP ENTITY-MIB, core checks, TIME_WAIT, SNMP
# 02/03/04/13/09, HTTP sim, TF card, images. usage: geek_suite.sh <ip> > log 2>&1 (run 01_users.sh first for 03/04)
D=$1
export D
R=~/workspace/esp32s3epaper1.54G
T=$R/test/device
mem() { curl -s -m8 "http://$D:8080/api/sys/memory" | python3 -c 'import json,sys;d=json.load(sys.stdin);i=d["internal"];p=d["psram"];print("MEM internal free",i["free"],"min",i["min_free"],"largest",i["largest"],"| psram free",p["free"],"min",p["min_free"],"| sockets",d["sockets"]["open"])'; }
sec() { echo; echo "================ $* ($(date +%T))"; }

sec start; mem
sec "board / feature gating"
curl -s -m8 "http://$D:8080/api/status" | python3 -c 'import json,sys;d=json.load(sys.stdin);print("board",d["board"]["id"],d["board"]["features"]);print("fw",d["device"]["firmware"])'
for p in /api/audio /api/audio/recordings /api/sensors "/api/sensors/history?minutes=5&points=5"; do
  echo "GET $p -> $(curl -s -m8 -w ' %{http_code}' "http://$D:8080$p")"
done
for p in /api/audio/beep /api/audio/play /api/power/off /api/sensors/calibration; do
  echo "POST $p -> $(curl -s -m8 -X POST -H 'Content-Type: application/json' -d '{}' -w ' %{http_code}' "http://$D:8080$p")"
done
python3 - "$D" <<'EOF'
import json, sys, urllib.request
D = sys.argv[1]
def rpc(method, params):
    b = json.dumps({"jsonrpc": "2.0", "id": 1, "method": method, "params": params}).encode()
    r = urllib.request.Request(f"http://{D}:8080/mcp", b, {"Content-Type": "application/json"})
    return json.load(urllib.request.urlopen(r, timeout=30))["result"]
tools = rpc("tools/list", {})["tools"]
na = [t["name"] for t in tools if t["description"].startswith("NOT AVAILABLE")]
print(f"MCP tools/list: {len(tools)} tools, {len(na)} marked not available: {na}")
for name in ("audio_status", "audio_beep", "sensor_read", "power_off"):
    r = rpc("tools/call", {"name": name, "arguments": {"confirm": True} if name == "power_off" else {}})
    print(f"MCP {name}: isError={r.get('isError')} text={r['content'][0]['text']!r}")
r = rpc("tools/call", {"name": "device_info", "arguments": {}})
print("MCP device_info board.features:", r["structuredContent"]["board"]["features"])
r = rpc("initialize", {"protocolVersion": "2025-03-26", "capabilities": {}, "clientInfo": {"name": "t", "version": "1"}})
print("MCP serverInfo:", r.get("serverInfo"), "| instructions:", r.get("instructions", "")[:160])
EOF
python3 - "$D" <<'EOF'
import base64, os, socket, sys
D = sys.argv[1]
s = socket.create_connection((D, 8080), timeout=10)
key = base64.b64encode(os.urandom(16)).decode()
s.sendall(f"GET /api/audio/live HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n".encode())
data = b""
try:
    while True:
        d = s.recv(4096)
        if not d:
            break
        data += d
except socket.timeout:
    pass
head, _, rest = data.partition(b"\r\n\r\n")
print("WS /api/audio/live:", head.split(b"\r\n")[0].decode(), "| first frame:", rest[2:2 + rest[1]].decode(errors="replace") if len(rest) > 2 else rest,
      "| close frame:", any(rest[i] == 0x88 for i in range(len(rest))))
EOF

sec "SNMP ENTITY-MIB, sensors, private MIB"
snmpwalk -v2c -c public -On -t 3 "$D" .1.3.6.1.2.1.47.1.1.1.1.7
snmpwalk -v2c -c public -On -t 3 "$D" .1.3.6.1.2.1.47.1.1.1.1.2
snmpwalk -v2c -c public -On -t 3 "$D" .1.3.6.1.2.1.99.1.1.1
snmpget -v2c -c public -On -t 3 "$D" .1.3.6.1.2.1.1.1.0 .1.3.6.1.2.1.1.5.0
. $T/snmp/env.sh >/dev/null 2>&1
ENT=$(curl -s -m8 "http://$D:8080/api/snmp" | python3 -c 'import json,sys;print(json.load(sys.stdin)["config"]["enterprise_oid"])' 2>/dev/null)
echo "enterprise $ENT"; snmpwalk -v2c -c public -On -t 3 "$D" "${ENT}.2.5" ; mem

sec "core_checks"; timeout 600 python3 $T/hardening/core_checks.py "$D" --image /images/geek-8mp.jpg; mem
sec "conn_close"; timeout 300 python3 $T/hardening/conn_close.py "$D"; mem
sec "twreuse (TIME_WAIT fix, CONFIG_LWIP_TCP_MSL=2000)"; timeout 200 python3 $T/hardening/twreuse.py "$D" 45123 3 30; mem
sec "SNMP 02 v2c"; timeout 600 bash $T/snmp/02_v2c.sh; mem
sec "SNMP 03 v3"; timeout 600 bash $T/snmp/03_v3.sh; mem
sec "SNMP 04 read-only"; timeout 600 bash $T/snmp/04_readonly.sh; mem
sec "SNMP 13 malformed"; timeout 600 python3 $T/snmp/13_malformed.py "$D"; mem
sec "SNMP 09 datasets (eaton)"; FILES=eaton-9PX-partial-walk.snmprec timeout 900 bash $T/snmp/09_datasets.sh; mem
sec "HTTP sim 80/443"
curl -s -m8 -o /dev/null -w "http :80 / -> %{http_code} %{size_download} B\n" "http://$D/"
curl -sk -m15 -o /dev/null -w "https :443 / -> %{http_code} %{size_download} B %{time_total}s\n" "https://$D/"
curl -s -m8 "http://$D:8080/api/sim/http" | head -c 400; echo
curl -s -m8 "http://$D:8080/api/sim/http/tls" | head -c 300; echo; mem
sec "SD card (full)"; timeout 900 python3 $T/geek/geek_sd.py "$D" --size-mb 50; mem
sec "images"; timeout 300 python3 $T/geek/geek_img.py "$D" /tmp/geek_img; mem
sec done
