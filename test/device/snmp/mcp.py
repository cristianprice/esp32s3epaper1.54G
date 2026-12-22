#!/usr/bin/env python3
"""Calls one MCP tool on the device: mcp.py <device-ip> <tool> '<json args>'.
Prints structuredContent as JSON (or the text items); exit 1 when the tool reports isError.
Arguments may contain {WIFI_SSID} / {WIFI_PASS}: they are filled from ~/epd_tools/wifi.txt and
the password is never printed."""
import json
import os
import sys
import urllib.request

dev, tool, args = sys.argv[1], sys.argv[2], sys.argv[3] if len(sys.argv) > 3 else "{}"
secret = None
if "{WIFI_" in args:
    ssid, pw = open(os.path.expanduser("~/epd_tools/wifi.txt")).read().splitlines()[:2]
    secret = pw
    args = args.replace("{WIFI_SSID}", ssid).replace("{WIFI_PASS}", pw)
msg = {"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": tool, "arguments": json.loads(args)}}
req = urllib.request.Request("http://%s:8080/mcp" % dev, json.dumps(msg).encode(),
                             {"Content-Type": "application/json", "Accept": "application/json"})
timeout = float(os.environ.get("MCP_TIMEOUT", "120"))
with urllib.request.urlopen(req, timeout=timeout) as r:
    body = json.loads(r.read().decode())
if "error" in body:
    print(json.dumps(body["error"]))
    sys.exit(1)
res = body["result"]
if "structuredContent" in res:
    out = json.dumps(res["structuredContent"])
else:
    out = "\n".join(c.get("text", "") for c in res.get("content", []))
if secret:
    out = out.replace(secret, "***")
print(out)
sys.exit(1 if res.get("isError") else 0)
