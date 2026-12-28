#!/usr/bin/env python3
"""Security regression (review C1, H1, H6): sends crash and bypass frames to UDP 161 as raw
datagrams and checks that the agent neither reboots nor grants access.

    python3 13_malformed.py [device-ip]      (default $D or 192.168.1.222; needs the v2c read
                                             community "public" and REST on :8080)

After every group of frames it checks that the device still answers, that snmpEngineBoots
(REST /api/snmp engine.boots) did not change and that sysUpTime kept increasing, so a crash
that reboots within seconds is caught too. Prints PASS/FAIL/INFO; exit 1 on a FAIL."""
import json
import os
import random
import socket
import struct
import sys
import urllib.error
import urllib.request

D = sys.argv[1] if len(sys.argv) > 1 else os.environ.get("D", "192.168.1.222")
PORT = 161
COMM = os.environ.get("COMMUNITY", "public")
passn = failn = 0


def ok(cond, what):
    """Count and print one PASS/FAIL result."""
    global passn, failn
    if cond:
        passn += 1
        print("PASS", what)
    else:
        failn += 1
        print("FAIL", what)


def info(what):
    """Print an INFO line."""
    print("INFO", what)


# ------------------------------------------------------------------ BER helpers

def length(n, form=0):
    """form 0 minimal, 2 = 0x82 hh ll, 4 = 0x84 00 00 hh ll (lwIP accepts all three)"""
    if form == 4:
        return b"\x84\x00\x00" + struct.pack(">H", n)
    if n < 0x80 and form != 2:
        return bytes([n])
    return b"\x82" + struct.pack(">H", n)


def tlv(tag, val, form=0):
    """BER tag-length-value (X.690) with the given length form."""
    return bytes([tag]) + length(len(val), form) + val


def integer(v):
    """BER INTEGER of a single-octet value (0..127)."""
    return tlv(0x02, bytes([v]))


def octets(s):
    """BER OCTET STRING from bytes or str."""
    return tlv(0x04, s if isinstance(s, bytes) else s.encode())


# BER-encoded OID contents (first octet 0x2B = 1.3): sysDescr.0, sysUpTime.0, sysName.0,
# usmUserTable entry.
SYSDESCR = bytes([0x2B, 6, 1, 2, 1, 1, 1, 0])
SYSUPTIME = bytes([0x2B, 6, 1, 2, 1, 1, 3, 0])
SYSNAME = bytes([0x2B, 6, 1, 2, 1, 1, 5, 0])
USMUSERTABLE = bytes([0x2B, 6, 1, 6, 3, 15, 1, 2, 2])


def pdu(tag, oid, value=None, reqid=0x1234, form=0):
    """SNMP PDU (tag 0xA0 GetRequest, 0xA3 SetRequest, ...) with one varbind (value NULL by default)."""
    vb = tlv(0x30, tlv(0x06, oid, form) + (value if value is not None else b"\x05\x00"), form)
    body = tlv(0x02, struct.pack(">I", reqid)[1:]) + integer(0) + integer(0) + tlv(0x30, vb, form)
    return tlv(tag, body, form)


def v2c(community, oid=SYSDESCR, tag=0xA0, value=None, form=0, outer_form=None, version=1):
    """Community-based message (version 1 = v2c, 0 = v1) around one PDU."""
    msg = integer(version) + octets(community) + pdu(tag, oid, value, form=form)
    return tlv(0x30, msg, form if outer_form is None else outer_form)


def v3(eid=b"", user=b"", auth=b"", priv=b"", flags=0x04, gd_extra=0, ctx_name=b"", oid=SYSDESCR, form=0):
    """SNMPv3 message (RFC 3412 msgGlobalData, RFC 3414 USM security parameters) with a GetRequest.

    flags 0x04 = reportable, noAuthNoPriv; auth/priv are put in as given (no real HMAC).
    """
    gd = integer(42) + tlv(0x02, b"\x05\xdc") + tlv(0x04, bytes([flags])) + integer(3)
    gdt = tlv(0x30, gd, form)
    if gd_extra:   # declared length longer than the four fields (decoy-USM-block trick)
        gdt = bytes([0x30, len(gd) + gd_extra]) + gd
    usm = tlv(0x30, octets(eid) + integer(1) + integer(1) + octets(user) + octets(auth) + octets(priv), form)
    scoped = tlv(0x30, octets(eid) + octets(ctx_name) + pdu(0xA0, oid, form=form), form)
    return tlv(0x30, integer(3) + gdt + tlv(0x04, usm, form) + scoped, form)


def read_tl(b, i):
    """Read a BER tag and length at offset i; returns (tag, length, offset of the value)."""
    tag = b[i]
    n = b[i + 1]
    i += 2
    if n & 0x80:
        k = n & 0x7F
        n = int.from_bytes(b[i:i + k], "big")
        i += k
    return tag, n, i


def response(b):
    """(pdu tag, error-status) of a v1/v2c response, or (pdu tag, None) for v3"""
    try:
        _, _, i = read_tl(b, 0)
        _, n, i = read_tl(b, i)           # version
        ver = b[i]
        i += n
        if ver == 3:
            return ("v3", None)
        _, n, i = read_tl(b, i)           # community
        i += n
        tag, _, i = read_tl(b, i)
        _, n, i = read_tl(b, i)           # request id
        i += n
        _, n, i = read_tl(b, i)           # error status
        return (tag, int.from_bytes(b[i:i + n], "big"))
    except IndexError:
        return ("short", None)


def first_vb(b):
    """(oid bytes, value tag, value bytes) of the first varbind of a v1/v2c response, or None"""
    try:
        _, _, i = read_tl(b, 0)
        for _ in range(2):                # version, community
            _, n, i = read_tl(b, i)
            i += n
        _, _, i = read_tl(b, i)           # PDU
        for _ in range(3):                # request id, error status, error index
            _, n, i = read_tl(b, i)
            i += n
        _, _, i = read_tl(b, i)           # varbind list
        _, _, i = read_tl(b, i)           # varbind
        _, n, i = read_tl(b, i)           # name
        oid = b[i:i + n]
        i += n
        tag, n, i = read_tl(b, i)
        return oid, tag, b[i:i + n]
    except IndexError:
        return None


# ------------------------------------------------------------------ transport and health

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)


def send(frame, wait=1.0):
    """sends one datagram; returns the reply bytes or None"""
    sock.settimeout(wait)
    sock.sendto(frame, (D, PORT))
    try:
        data, _ = sock.recvfrom(65535)
        return data
    except socket.timeout:
        return None


def drain():
    """Discard late replies still queued on the socket."""
    sock.settimeout(0.2)
    try:
        while True:
            sock.recvfrom(65535)
    except socket.timeout:
        pass


def rest():
    """GET /api/snmp from the device's REST API."""
    with urllib.request.urlopen("http://%s:8080/api/snmp" % D, timeout=10) as r:
        return json.loads(r.read().decode())


def uptime():
    """sysUpTime.0 in TimeTicks over v2c (3 tries), or None."""
    for _ in range(3):
        r = send(v2c(COMM, SYSUPTIME), 2.0)
        vb = first_vb(r) if r else None
        if vb and vb[1] == 0x43:   # TimeTicks
            return int.from_bytes(vb[2], "big")
    return None


# Baseline engine boots, engine ID, sysUpTime and agent counters, updated by healthy().
state = {}


def baseline():
    """Record the starting engine state; False if the agent does not answer v2c."""
    j = rest()
    state["boots"] = j["engine"]["boots"]
    state["eid"] = bytes.fromhex(j["engine"]["engine_id"])
    state["up"] = uptime()
    state["cnt"] = j["counters"]
    info("engine %s boots %d sysUpTime %s" % (j["engine"]["engine_id"], state["boots"], state["up"]))
    return state["up"] is not None


def healthy(what):
    """PASS when the agent still answers and has not rebooted (same engine boots, sysUpTime grew)."""
    drain()
    up = uptime()
    try:
        boots = rest()["engine"]["boots"]
    except Exception as e:   # noqa: BLE001
        boots = "REST failed: %s" % e
    alive = up is not None and boots == state["boots"] and up >= state["up"]
    ok(alive, "%s: still answering, no reboot (boots %s, sysUpTime %s -> %s)" % (what, boots, state["up"], up))
    if up is not None:
        state["up"] = up


def no_reply(frame, what):
    """Send a frame that must be dropped silently; PASS when nothing comes back within 1.5 s."""
    r = send(frame, 1.5)
    ok(r is None, "%s: no reply%s" % (what, "" if r is None else " (got %r)" % (response(r),)))


# ------------------------------------------------------------------ tests

if not baseline():
    print("FAIL device %s does not answer v2c '%s' on UDP 161" % (D, COMM))
    sys.exit(1)
EID = state["eid"]
c0 = state["cnt"]

# C1: unauthenticated v3 frames with an oversize msgAuthenticationParameters (stack overflow
# in unpatched lwIP). Unknown engine ID, our engine ID, unknown and empty user, repeated.
for n in (13, 100, 1000):
    no_reply(v3(EID, b"simuser", b"A" * n), "C1 auth params %d bytes, our engine ID" % n)
no_reply(v3(b"", b"nobody", b"A" * 1000), "C1 auth params 1000 bytes, empty engine ID")
for _ in range(50):
    send(v3(EID, b"", b"\x41" * 1200), 0.05)
healthy("C1 x50 oversize msgAuthenticationParameters")

# other fixed-size v3 fields over their limit, and a datagram over 1500 bytes
no_reply(v3(EID, b"u", priv=b"P" * 9), "msgPrivacyParameters 9 bytes")
no_reply(v3(EID + b"X" * 30, b"u"), "msgAuthoritativeEngineID 41 bytes")
no_reply(v3(EID, b"U" * 32), "msgUserName 32 bytes")
# contextName is read after the user check: with an unknown user lwIP answers the report first
r = send(v3(EID, b"u", ctx_name=b"C" * 33), 1.5)
ok(r is None or (response(r)[0] == "v3" and b"\xa8" in r), "contextName 33 bytes: no reply or a USM report only")
no_reply(v3(EID, b"", b"A" * 1600), "datagram over 1500 bytes")
healthy("oversize v3 fields")

# baseline v3 frames lwIP must keep answering: discovery (empty engine ID and user), also with
# 0x84 long-form lengths
r = send(v3(), 2.0)
ok(r is not None and response(r)[0] == "v3", "v3 discovery still answered (report)")
r = send(v3(form=4), 2.0)
ok(r is not None and response(r)[0] == "v3", "v3 discovery with 0x84 lengths still answered")

# H1 variant A: the old internal placeholder communities are ordinary unknown communities now
for c in (b"\x01", b"\x01v3", b"\x01\x00public", b"public\x00x", b""):
    no_reply(v2c(c), "v2c GET with community %r" % c)
no_reply(v2c(b"\x01", tag=0xA5), "v2c GETBULK with community 0x01")

# H1 variant B: 0x84 long-form outer length (the old pre-parse failed open on it)
r = send(v2c(COMM, outer_form=4), 2.0)
ok(r is not None and response(r)[0] == 0xA2 and response(r)[1] == 0,
   "v2c GET '%s' with 0x84 outer length: answered like any valid frame" % COMM)
no_reply(v2c(b"\x01", outer_form=4), "v2c GET community 0x01 with 0x84 outer length")
no_reply(v2c(b"\x01", tag=0xA3, oid=SYSNAME, value=octets("pwned"), outer_form=4),
         "v2c SET community 0x01 with 0x84 outer length")
r = send(v2c(COMM, tag=0xA3, oid=SYSNAME, value=octets("pwned"), form=4), 2.0)
ok(r is not None and response(r)[1] == 17,
   "v2c SET '%s' with 0x84 lengths everywhere: notWritable (error-status %s)" % (COMM, r and response(r)[1]))
j = rest()
ok(j["config"]["sys_name"] != "pwned", "sysName unchanged (%s)" % j["config"]["sys_name"])

# H1 variant C: msgGlobalData declared longer than its fields (decoy security parameters)
no_reply(v3(EID, b"simuser", gd_extra=20), "v3 msgGlobalData length inflated by 20")
no_reply(v3(EID, b"simuser", gd_extra=1), "v3 msgGlobalData length inflated by 1")
# versions the agent never serves
no_reply(v2c(COMM, version=0), "SNMPv1 GET")
no_reply(v2c(COMM, version=2), "version 2 (invalid) GET")
healthy("H1 bypass frames")

# H6: a walk of usmUserTable (overflowed lwIP's stack with long user names)
oid = USMUSERTABLE
rows = 0
for _ in range(200):
    r = send(v2c(COMM, oid, tag=0xA1), 2.0)
    vb = first_vb(r) if r else None
    if not vb or not vb[0].startswith(USMUSERTABLE) or vb[1] in (0x80, 0x81, 0x82):
        break
    oid = vb[0]
    rows += 1
info("usmUserTable walk: %d cells" % rows)
healthy("usmUserTable walk")
# one character over the limit for this engine ID (engine ID + name <= 30 bytes)
too_long = ("abcdefghijklmnopqrstuvwxyz0123456789")[:max(1, 31 - len(EID))]
req = urllib.request.Request("http://%s:8080/api/snmp/users" % D,
                             json.dumps({"name": too_long, "auth": "none"}).encode(),
                             {"Content-Type": "application/json"}, method="POST")
try:
    with urllib.request.urlopen(req, timeout=10) as r:
        body = r.read().decode()
except urllib.error.HTTPError as e:
    body = e.read().decode()
refused = "error" in body and "at most" in body
ok(refused, "REST refuses a %d-character user with the %d-byte engine ID: %s" % (len(too_long), len(EID), body[:160]))
if not refused:   # do not leave it behind
    urllib.request.urlopen(urllib.request.Request("http://%s:8080/api/snmp/users?name=%s" % (D, too_long),
                                                  method="DELETE"), timeout=10).read()

# random garbage and mutations of valid frames
random.seed(13)
seeds = [v2c(COMM), v2c(COMM, outer_form=4), v3(), v3(EID, b"simuser", b"A" * 12, b"B" * 8)]
for i in range(600):
    b = bytearray(random.choice(seeds))
    for _ in range(random.randint(1, 4)):
        b[random.randrange(len(b))] = random.randrange(256)
    send(bytes(b) if i % 3 else os.urandom(random.randint(1, 300)), 0.02)
healthy("600 mutated and random frames")

c1 = rest()["counters"]
info("counters: dropped %d -> %d, in_asn_parse_errs %d -> %d, in_bad_community_names %d -> %d" % (
    c0["dropped"], c1["dropped"], c0["in_asn_parse_errs"], c1["in_asn_parse_errs"],
    c0["in_bad_community_names"], c1["in_bad_community_names"]))
ok(c1["dropped"] > c0["dropped"], "dropped counter increased")
ok(c1["in_bad_community_names"] > c0["in_bad_community_names"], "in_bad_community_names increased")
print("---- 13_malformed.py: %d passed, %d failed" % (passn, failn))
sys.exit(1 if failn else 0)
