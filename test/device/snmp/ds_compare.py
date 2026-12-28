#!/usr/bin/env python3
"""Compares an SNMP walk of a simulated dataset with the dataset's source file.

  ds_compare.py SOURCE WALK [--keep-uptime]

SOURCE: the .snmprec or snmpwalk -On (.walk/.snmpwalk) file that was put on the card.
WALK:   the agent's answer, recorded with
          snmpbulkwalk -v2c -c <name> -On -Oe -Ot -Ox -Cr25 <device> .1 > WALK
        (-Ox prints every string as hex, so values compare as bytes).
Both sides are turned into {oid: (type, value)}; sysUpTime.0 is skipped (live uptime) unless
--keep-uptime. Exit 0 when every OID matches."""
import re
import sys

UPTIME = "1.3.6.1.2.1.1.3.0"
OID_MAX = 64   # lwIP SNMP_MAX_OBJ_ID_LEN: longer OIDs cannot be served, the agent skips them
# Normalised value types that hold an integer (see same()).
INTS = {"int", "c32", "g32", "tt", "c64"}


def norm_oid(o):
    """Strip blanks and the leading dot, so '.1.3.6' and '1.3.6' compare equal."""
    return o.strip().lstrip(".")


def hexbytes(s):
    """Hex digits in s (any separators ignored) as bytes; an odd trailing digit is dropped."""
    s = re.sub(r"[^0-9A-Fa-f]", "", s)
    return bytes.fromhex(s if len(s) % 2 == 0 else s[:-1])


def parse_snmprec(path):
    """Parse a snmpsim .snmprec file (OID|TAG|VALUE) into ({oid: (type, value)}, lines skipped).

    TAG is the BER type number (2 INTEGER, 4 OCTET STRING, 5 NULL, 6 OID, 64 IpAddress,
    65 Counter32, 66 Gauge32, 67 TimeTicks, 68 Opaque, 70 Counter64); a trailing 'x' means the value
    is hex. Tags with a ':' (variation modules) and unknown tags are skipped.
    """
    out, skipped = {}, 0
    for line in open(path, encoding="latin-1"):
        line = line.rstrip("\r\n")
        if not line or line.startswith("#"):
            continue
        parts = line.split("|", 2)
        if len(parts) != 3:
            continue
        oid, tag, val = norm_oid(parts[0]), parts[1], parts[2]
        if ":" in tag:              # variation module: served as a static value, not comparable
            skipped += 1
            continue
        hx = tag.endswith("x")
        t = tag[:-1] if hx else tag
        try:
            if t == "2":
                v = ("int", int(val))
            elif t == "4":
                v = ("bytes", hexbytes(val) if hx else val.encode("latin-1"))
            elif t == "5":
                v = ("null", b"")
            elif t == "6":
                v = ("oid", norm_oid(val))
            elif t == "64":
                if hx:
                    v = ("ip", hexbytes(val))
                elif re.match(r"^\d+\.\d+\.\d+\.\d+$", val):
                    v = ("ip", bytes(int(x) for x in val.split(".")))
                else:                  # 4 raw characters
                    v = ("ip", val.encode("latin-1"))
            elif t == "65":
                v = ("c32", int(val))
            elif t == "66":
                v = ("g32", int(val))
            elif t == "67":
                v = ("tt", int(val))
            elif t == "68":
                v = ("opaque", hexbytes(val) if hx else val.encode("latin-1"))
            elif t == "70":
                v = ("c64", int(val))
            else:
                skipped += 1
                continue
        except ValueError:
            skipped += 1
            continue
        out[oid] = v
    return out, skipped


# net-snmp value text: 'TYPE: value'.
TYPED = re.compile(r"^([A-Za-z0-9 -]+): ?(.*)$", re.S)


def walk_records(path):
    """Yields (oid, raw value text) of a net-snmp -On walk, joining continuation lines."""
    cur = None
    for line in open(path, encoding="latin-1"):
        line = line.rstrip("\r\n")
        m = re.match(r"^(\.?[0-9][0-9.]*) = (.*)$", line)
        if m:
            if cur:
                yield cur
            cur = [norm_oid(m.group(1)), m.group(2)]
        elif cur is not None and line and not line.startswith("No more variables") and "No Such" not in line:
            cur[1] += "\n" + line
    if cur:
        yield cur


def parse_walk_value(raw):
    """Turn one net-snmp value text into (type, value); None for 'No Such ...' / end-of-MIB markers."""
    raw = raw.strip()
    if raw.startswith("No Such") or raw.startswith("No more"):
        return None
    if raw == '""':
        return ("bytes", b"")
    raw = re.sub(r"^Wrong Type \(should be [^)]*\): ", "", raw)   # net-snmp's note on a bad agent value
    m = TYPED.match(raw)
    if not m:                                      # -Ot timeticks: a bare number
        return ("tt", int(raw)) if raw.isdigit() else None
    t, v = m.group(1).strip(), m.group(2)
    if t == "STRING":
        if len(v) >= 2 and v[0] == '"' and v[-1] == '"':
            v = re.sub(r'\\(["\\])', r'\1', v[1:-1])   # net-snmp escapes " and \ in quoted strings
        return ("bytes", v.encode("latin-1"))
    if t == "BITS":        # "A0 0 2": the octets, then the numbers of the bits that are set
        octs = []
        for tok in v.split():
            if not re.match(r"^[0-9A-Fa-f]{2}$", tok):
                break
            octs.append(tok)
        return ("bytes", bytes.fromhex("".join(octs)))
    if t == "Hex-STRING":
        return ("bytes", hexbytes(v))
    if t == "INTEGER":
        e = re.search(r"\((-?\d+)\)$", v)
        return ("int", int(e.group(1) if e else v.split()[0]))
    if t == "Counter32":
        return ("c32", int(v.split()[0]))
    if t in ("Gauge32", "Unsigned32"):
        return ("g32", int(v.split()[0]))
    if t == "Counter64":
        return ("c64", int(v.split()[0]))
    if t == "Timeticks":
        e = re.search(r"\((\d+)\)", v)
        return ("tt", int(e.group(1) if e else v.split()[0]))
    if t == "OID":
        return ("oid", norm_oid(v))
    if t in ("IpAddress", "Network Address"):
        if ":" in v:
            return ("ip", hexbytes(v))
        return ("ip", bytes(int(x) for x in v.split(".")))
    if t == "NULL":
        return ("null", b"")
    if t == "Opaque":
        return ("opaque", v)
    return ("other", v)


def parse_walk(path):
    """Parse a net-snmp -On walk file into ({oid: (type, value)}, records skipped)."""
    out, skipped = {}, 0
    for oid, raw in walk_records(path):
        try:
            v = parse_walk_value(raw)
        except ValueError:
            v = None
        if v is None:
            skipped += 1
            continue
        out[oid] = v
    return out, skipped


# A MAC-style DISPLAY-HINT rendering such as 0:12:79:a:b:c.
MAC = re.compile(rb"^[0-9a-fA-F]{1,2}(:[0-9a-fA-F]{1,2})+$")


def tolerated(a, b):
    """Known rendering differences of walk sources, not serving errors: strings net-snmp printed
    through a DISPLAY-HINT (MAC addresses as 0:12:79:...), and leading/trailing blanks."""
    if a[0] == "bytes" and b[0] == "bytes":
        if MAC.match(a[1]) and bytes(int(x, 16) for x in a[1].split(b":")) == b[1]:
            return "display-hint"
        if a[1].strip() == b[1].strip():
            return "blanks"
    return None


def same(a, b):
    """True when two (type, value) pairs match.

    INTEGER and Gauge32 with the same number are accepted as equal (the two renderings can
    differ for the same value); Opaque values are only checked for presence.
    """
    if a[0] == "opaque" or b[0] == "opaque":     # float rendering differs: compare presence only
        return True
    if a[0] in INTS and b[0] in INTS:
        return a[1] == b[1] and (a[0] == b[0] or {a[0], b[0]} <= {"int", "g32"})
    return a == b


def main():
    """Compare SOURCE with WALK, print a summary and the first 10 of each kind of mismatch.

    Source OIDs longer than OID_MAX sub-ids are reported apart, not as missing. Exit 1 on any
    missing, extra or different OID.
    """
    src, walk = sys.argv[1], sys.argv[2]
    keep = "--keep-uptime" in sys.argv
    s, s_skip = parse_snmprec(src) if src.endswith(".snmprec") else parse_walk(src)
    w, w_skip = parse_walk(walk)
    if not keep:
        s.pop(UPTIME, None)
        w.pop(UPTIME, None)
    missing = sorted(set(s) - set(w), key=lambda o: [int(x) for x in o.split(".")])
    too_long = [o for o in missing if len(o.split(".")) > OID_MAX]
    missing = [o for o in missing if len(o.split(".")) <= OID_MAX]
    extra = sorted(set(w) - set(s), key=lambda o: [int(x) for x in o.split(".")])
    diff = [o for o in s if o in w and not same(s[o], w[o])]
    tol = {}
    for o in list(diff):
        t = tolerated(s[o], w[o])
        if t:
            tol[t] = tol.get(t, 0) + 1
            diff.remove(o)
    print("source %s: %d OIDs (%d lines skipped); walk: %d OIDs (%d skipped)" % (src, len(s), s_skip, len(w), w_skip))
    print("missing %d, extra %d, different %d%s%s" % (len(missing), len(extra), len(diff),
          "".join(", tolerated %s %d" % kv for kv in sorted(tol.items())),
          ", not servable (over %d sub-ids) %d" % (OID_MAX, len(too_long)) if too_long else ""))
    for o in missing[:10]:
        print("  missing", o, s[o])
    for o in extra[:10]:
        print("  extra  ", o, w[o])
    for o in diff[:10]:
        print("  differs", o, "source", s[o], "agent", w[o])
    sys.exit(0 if not (missing or extra or diff) else 1)


if __name__ == "__main__":
    main()
