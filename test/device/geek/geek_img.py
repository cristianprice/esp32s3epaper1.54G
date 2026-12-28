#!/usr/bin/env python3
"""GEEK image pipeline check: generate test images, upload them to /images, show each on the
LCD (REST), save the device's preview PNG, print decode/job numbers and memory.
usage: geek_img.py HOST OUTDIR"""
import io, json, math, os, sys, time, urllib.request
from PIL import Image, ImageDraw

HOST, OUT = sys.argv[1], sys.argv[2]
os.makedirs(OUT, exist_ok=True)
BASE = f"http://{HOST}:8080"

def req(method, path, body=None, ctype="application/json", timeout=60):
    data = body if isinstance(body, (bytes, type(None))) else json.dumps(body).encode()
    r = urllib.request.Request(BASE + path, data=data, method=method)
    if data is not None:
        r.add_header("Content-Type", ctype)
    try:
        with urllib.request.urlopen(r, timeout=timeout) as resp:
            return resp.status, resp.read(), resp.headers
    except urllib.error.HTTPError as e:
        return e.code, e.read(), e.headers

def photo(w, h):
    im = Image.new("RGB", (w, h))
    px = im.load()
    for y in range(0, h):
        for x in range(0, w, 1):
            px[x, y] = (int(255 * x / w), int(255 * y / h), int(128 + 127 * math.sin(x / w * 6.28)))
    d = ImageDraw.Draw(im)
    d.ellipse([w * 0.3, h * 0.2, w * 0.7, h * 0.8], fill=(250, 250, 250), outline=(0, 0, 0), width=max(2, w // 200))
    d.rectangle([w * 0.05, h * 0.05, w * 0.25, h * 0.3], fill=(255, 0, 0))
    d.rectangle([w * 0.75, h * 0.7, w * 0.95, h * 0.95], fill=(0, 0, 255))
    d.text((w * 0.4, h * 0.45), "GEEK", fill=(0, 0, 0))
    return im

def enc(im, fmt, **kw):
    b = io.BytesIO()
    im.save(b, fmt, **kw)
    return b.getvalue()

imgs = {
    "geek-photo.jpg": enc(photo(1600, 1200), "JPEG", quality=88),
    "geek-8mp.jpg": enc(photo(3264, 2448), "JPEG", quality=85),   # 8.0 MP, the largest allowed
    "geek-12mp.jpg": enc(photo(4000, 3000), "JPEG", quality=80),  # over the 8 MP cap: refused
    "geek-big-q98.jpg": enc(photo(2400, 1800), "JPEG", quality=98),  # file over the 256 KB cap: refused
    "geek-alpha.png": enc(photo(640, 480).convert("RGBA"), "PNG"),
    "geek-small.bmp": enc(photo(320, 240), "BMP"),
}
st, _, _ = req("POST", "/api/sd/mkdir", {"path": "/images", "parents": True})
results = {}
for name, data in imgs.items():
    t0 = time.time()
    st, body, _ = req("PUT", "/api/sd/file?path=/images/" + name, data, "application/octet-stream", 120)
    up = time.time() - t0
    t0 = time.time()
    st2, body2, _ = req("POST", "/api/display/image", {"path": "/images/" + name, "fit": "fill"}, timeout=60)
    dt = time.time() - t0
    j = json.loads(body2) if body2[:1] == b"{" else {}
    src = (j.get("image") or {}).get("source")
    job = j.get("last_job")
    print(f"{name}: {len(data)} B, upload {st} {up:.1f}s; set {st2} in {dt:.2f}s; source {src}; job {job}"
          + ("" if st2 == 200 else f" ERROR {body2[:200]}"))
    st3, png, _ = req("GET", "/api/display/preview")
    open(os.path.join(OUT, name.rsplit(".", 1)[0] + "-preview.png"), "wb").write(png)
    results[name] = st2
# dry run of a data upload, and draw + clear with colours
st, png, h = req("POST", "/api/display/image?dry_run=1&name=dry.jpg&fit=fit", imgs["geek-photo.jpg"], "image/jpeg")
print("dry run (raw body):", st, h.get("Content-Type"), len(png))
open(os.path.join(OUT, "dryrun.png"), "wb").write(png)
ops = [{"op": "clear", "color": "#102040"}, {"op": "text", "x": 4, "y": 4, "text": "SimStation-GEEK", "size": 24, "color": "yellow"},
       {"op": "rect", "x": 4, "y": 40, "w": 70, "h": 40, "color": "red", "fill": True},
       {"op": "rect", "x": 84, "y": 40, "w": 70, "h": 40, "color": "green", "fill": True},
       {"op": "rect", "x": 164, "y": 40, "w": 70, "h": 40, "color": "#3080ff", "fill": True},
       {"op": "line", "x": 0, "y": 118, "x1": 239, "y1": 90, "color": "white"},
       {"op": "text", "x": 4, "y": 90, "text": "colour draw test", "size": 16, "color": "cyan"}]
st, body, _ = req("POST", "/api/display/draw", {"ops": ops})
print("draw:", st, json.loads(body).get("shown") if body[:1] == b"{" else body[:200])
st3, png, _ = req("GET", "/api/display/preview")
open(os.path.join(OUT, "draw-preview.png"), "wb").write(png)
st, body, _ = req("POST", "/api/display/clear", {"color": "bad-colour"})
print("clear bad colour:", st, body[:120])
st, body, _ = req("GET", "/api/sys/memory")
m = json.loads(body)
print("memory:", {k: m[k] for k in m if not isinstance(m[k], (list, dict))})
