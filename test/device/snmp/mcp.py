#!/usr/bin/env python3
"""Calls one MCP tool on the device: mcp.py <device-ip> <tool> '<json args>'.
Prints structuredContent as JSON (or the text items); exit 1 when the tool reports isError.
Arguments may contain {WIFI_SSID} / {WIFI_PASS}: they are filled from ~/epd_tools/wifi.txt and
the password is never printed."""
import json
import os
import sys
import time
import urllib.error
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
# 503 = device busy (another MCP request holds the run lock > 2 s, or all workers busy):
# retry after Retry-After, up to 3 times. Other failures print a JSON error on stdout, so the
# callers' FAIL lines show the cause instead of an empty string.
for attempt in range(4):
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            status, raw = r.status, r.read().decode(errors="replace")
        try:
            body = json.loads(raw)
        except ValueError as e:
            # e.g. a 202 with no body: show what came back instead of a traceback
            print(json.dumps({"bad_json": str(e), "http_status": status, "body": raw[:300]}))
            sys.exit(1)
        break
    except urllib.error.HTTPError as e:
        detail = e.read().decode(errors="replace")[:300]
        if e.code == 503 and attempt < 3:
            time.sleep(float(e.headers.get("Retry-After") or 2))
            continue
        print(json.dumps({"http_error": e.code, "body": detail}))
        sys.exit(1)
    except (urllib.error.URLError, OSError) as e:
        print(json.dumps({"transport_error": repr(e)}))
        sys.exit(1)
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
