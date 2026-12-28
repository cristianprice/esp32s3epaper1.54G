// Screen tab: what the e-paper or LCD shows, a new image (upload or from the SD card) with rotate /
// fit / dither options and a live preview rendered by the device (dry run), apply, clear and
// the status screen. Uploads are re-encoded in the browser first: drawn on a white canvas
// (transparency over white, like the device), scaled to at most 800 px, saved as a baseline
// JPEG with canvas.toBlob, so progressive JPEGs work and big photos travel fast.
"use strict";

const SCREEN_MAX_PX = 800;
const IMAGE_EXT = /\.(jpe?g|png|bmp)$/i;

// The image as a baseline JPEG of at most SCREEN_MAX_PX on the long side.
async function screenPrepare(file) {
  let bmp;
  try { bmp = await createImageBitmap(file); } catch (e) { return { blob: file, note: "sent as is (the browser could not decode it)" }; }
  const s = Math.min(1, SCREEN_MAX_PX / Math.max(bmp.width, bmp.height));
  const w = Math.max(1, Math.round(bmp.width * s)), h = Math.max(1, Math.round(bmp.height * s));
  const c = document.createElement("canvas");
  c.width = w; c.height = h;
  const g = c.getContext("2d");
  g.fillStyle = "#fff";
  g.fillRect(0, 0, w, h);
  g.drawImage(bmp, 0, 0, w, h);
  const blob = await new Promise(r => c.toBlob(r, "image/jpeg", 0.92));
  return { blob, note: `${bmp.width}×${bmp.height} → ${w}×${h} JPEG, ${fmtBytes(blob.size)}` };
}

// POST /api/display/image; returns a PNG blob (dry run) or the JSON state.
async function screenPost(src, opts, dry) {
  let r;
  if (src.path) {
    r = await fetch("/api/display/image", { method: "POST", headers: { "Content-Type": "application/json" },
      body: JSON.stringify(Object.assign({ path: src.path, dry_run: dry }, opts)) });
  } else {
    const q = new URLSearchParams(Object.assign({ dry_run: dry ? 1 : 0, name: src.name }, opts));
    r = await fetch("/api/display/image?" + q, { method: "POST", headers: { "Content-Type": "image/jpeg" }, body: src.blob });
  }
  if (!r.ok) {
    let msg = r.status + " " + r.statusText;
    try { msg = (await r.json()).error || msg; } catch (e) { /* not JSON */ }
    throw new Error(msg);
  }
  return dry ? { png: await r.blob(), info: r.headers.get("X-Image-Info") } : r.json();
}

// One line for the image object of GET /api/display (file, solid colour or placeholder).
function screenImageText(im) {
  if (!im) return null;
  if (im.kind === "file") {
    const dither = App.board.display.type === "lcd" ? "" : `, ${im.dither}`;   // the LCD shows full colour
    let t = `${im.path} (rotate ${im.rotate}°, ${im.fit}${dither})`;
    if (im.loading) t += " — loading";
    if (im.missing) t += " — missing: " + im.error;
    return t;
  }
  return im.kind === "color" ? "solid " + im.color : "none (placeholder)";
}

App.tab({
  id: "screen", title: "Screen", order: 40,
  render(view) {
    // ---- current screen ----
    const D = App.board.display, lcd = D.type === "lcd";
    const curImg = el("img", { class: App.screenClass(true), alt: "what the screen shows" });
    const curInfo = el("div");
    const statusBtn = el("button", { type: "button" }, "Show status screen");
    const clearSel = el("select", {}, (lcd ? ["white", "black", "yellow", "red", "green", "blue", "cyan", "orange", "grey"]
      : ["white", "black", "yellow", "red"]).map(c => el("option", { value: c }, c)));
    const clearBtn = el("button", { type: "button", class: "danger" }, "Clear");
    let curKey = "", screen = "image";

    statusBtn.addEventListener("click", async () => {
      try {
        await App.api("/api/display/status", { method: "POST", body: { on: screen !== "status" } });
        App.toast("Refresh queued" + App.refreshNote());
        refresh();
      } catch (e) { App.toast(e.message); }
    });
    clearBtn.addEventListener("click", async () => {
      if (!confirm(`Fill the image area with ${clearSel.value}?`)) return;
      try { await App.api("/api/display/clear", { method: "POST", body: { color: clearSel.value } }); App.toast("Cleared" + App.refreshNote()); refresh(); }
      catch (e) { App.toast(e.message); }
    });

    async function refresh() {
      let d;
      try { d = await App.api("/api/display"); } catch (e) { return; }
      screen = d.screen;
      statusBtn.textContent = screen === "status" ? "Back to the image" : "Show status screen";
      const im = d.image, src = im.source;
      curInfo.replaceChildren(kv([
        ["Screen", d.screen + (d.refreshing ? " (refreshing…)" : "")],
        ["Image", screenImageText(im)],
        ["Source", src ? `${src.format.toUpperCase()} ${src.width}×${src.height}` +
          (src.decoded_width ? `, decoded at ${src.decoded_width}×${src.decoded_height}` : "") + `, ${src.render_ms} ms` : undefined],
        ["Set", im.set_at ? im.set_at.slice(0, 19).replace("T", " ") : undefined],
        ["Last refresh", d.last_refresh ? d.last_refresh.slice(0, 19).replace("T", " ") :
          (d.last_refresh_s_ago !== undefined ? fmtDuration(d.last_refresh_s_ago) + " ago" : "none since boot")],
        ["Last image job", d.last_job ? `${d.last_job.kind} ${d.last_job.ms} ms, PSRAM peak ${fmtBytes(d.last_job.psram_peak_used)}` : undefined],
      ]));
      const key = [d.screen, d.refresh_count, d.refreshing, im.kind, im.path, im.set_at, im.color, im.loading].join("|");
      if (key !== curKey) { curKey = key; curImg.src = "/api/display/preview?t=" + Date.now(); }
    }

    // ---- new image ----
    let src = null;                       // {path} or {blob, name}
    const srcInfo = el("div", { class: "muted" }, "Choose a file to upload or an image on the SD card.");
    const fileIn = el("input", { type: "file", accept: "image/jpeg,image/png,image/bmp,image/*", hidden: true });
    const pickBtn = el("button", { type: "button", class: "primary" }, "Upload a file…");
    const sdBtn = el("button", { type: "button" }, "From the SD card…");
    const sdList = el("ul", { class: "nets", hidden: true });
    const rot = el("select", {}, [0, 90, 180, 270].map(v => el("option", { value: v }, v + "°")));
    const fit = el("select", {},
      el("option", { value: "fit" }, "fit (whole image, white bars)"),
      el("option", { value: "fill" }, "fill (crop to the area)"),
      el("option", { value: "stretch" }, "stretch"));
    const dith = el("select", {},
      el("option", { value: "floyd-steinberg" }, "Floyd–Steinberg (photos)"),
      el("option", { value: "none" }, "none, nearest colour (graphics, text)"));
    const prevImg = el("img", { class: App.screenClass(true), alt: "preview", hidden: true });
    const prevInfo = el("div", { class: "muted" });
    const applyBtn = el("button", { type: "button", class: "primary", disabled: true }, "Apply to the screen");

    const opts = () => ({ rotate: Number(rot.value), fit: fit.value, dither: dith.value });
    let seq = 0, timer = null, lastUrl = null;
    function schedulePreview() { clearTimeout(timer); timer = setTimeout(preview, 250); }
    async function preview() {
      if (!src) return;
      const my = ++seq;
      prevInfo.textContent = "Rendering on the device…";
      const t0 = performance.now();
      try {
        const r = await screenPost(src, opts(), true);
        if (my !== seq) return;
        if (lastUrl) URL.revokeObjectURL(lastUrl);
        lastUrl = URL.createObjectURL(r.png);
        prevImg.src = lastUrl;
        prevImg.hidden = false;
        prevInfo.textContent = `Preview (panel unchanged): ${r.info || ""} — ${Math.round(performance.now() - t0)} ms round trip`;
        applyBtn.disabled = false;
      } catch (e) {
        if (my !== seq) return;
        prevImg.hidden = true;
        applyBtn.disabled = true;
        prevInfo.replaceChildren(el("span", { class: "err" }, e.message));
      }
    }
    [rot, fit, dith].forEach(s => s.addEventListener("change", schedulePreview));

    async function useFile(file) {
      if (!file) return;
      srcInfo.textContent = `${file.name}: preparing…`;
      const p = await screenPrepare(file);
      const base = file.name.replace(/\.[^.]*$/, "") || "upload";
      src = { blob: p.blob, name: base + (p.blob === file ? file.name.slice(base.length) : ".jpg") };
      srcInfo.textContent = `${file.name}: ${p.note}`;
      sdList.hidden = true;
      preview();
    }
    pickBtn.addEventListener("click", () => fileIn.click());
    fileIn.addEventListener("change", () => useFile(fileIn.files[0]));

    sdBtn.addEventListener("click", async () => {
      sdList.hidden = !sdList.hidden;
      if (sdList.hidden) return;
      sdList.replaceChildren(el("li", { class: "muted" }, "Loading /images…"));
      try {
        const l = await App.api("/api/sd/list?path=/images&limit=0");
        const files = l.entries.filter(f => !f.dir && IMAGE_EXT.test(f.name)).sort((a, b) => b.mtime - a.mtime);
        sdList.replaceChildren(...(files.length ? files.map(f => el("li", {
          onclick: () => {
            src = { path: "/images/" + f.name };
            srcInfo.textContent = `${src.path} (${fmtBytes(f.size)}, on the card)`;
            sdList.hidden = true;
            preview();
          },
        }, el("span", {}, f.name), el("span", { class: "muted" }, fmtBytes(f.size)))) :
          [el("li", { class: "muted" }, "No images in /images yet.")]));
      } catch (e) { sdList.replaceChildren(el("li", { class: "err" }, e.message)); }
    });

    applyBtn.addEventListener("click", async () => {
      if (!src) return;
      applyBtn.disabled = true;
      try {
        const d = await screenPost(src, opts(), false);
        App.toast(`Showing ${d.shown}` + (lcd ? "" : "; the panel refresh takes ~20 s"), 6000);
        if (src.blob) src = { path: d.shown };   // saved on the card now: no second upload
        srcInfo.textContent = `${d.shown} (on the card)`;
        refresh();
      } catch (e) { App.toast(e.message, 6000); }
      applyBtn.disabled = false;
    });

    const newCard = el("section", { class: "card" }, el("h2", {}, "New image"),
      el("div", { class: "row" }, pickBtn, sdBtn), fileIn, sdList, srcInfo,
      el("form", { class: "form-grid", onsubmit: e => e.preventDefault() },
        el("label", {}, "Rotate (clockwise)", rot), el("label", {}, `Fit to ${D.image_width}×${D.image_height}`, fit),
        lcd ? null : el("label", {}, "Dithering", dith)),
      prevImg, prevInfo, el("div", { class: "row" }, applyBtn));
    newCard.addEventListener("dragover", e => { e.preventDefault(); newCard.classList.add("drop"); });
    newCard.addEventListener("dragleave", () => newCard.classList.remove("drop"));
    newCard.addEventListener("drop", e => { e.preventDefault(); newCard.classList.remove("drop"); useFile(e.dataTransfer.files[0]); });

    view.append(
      el("section", { class: "card" }, el("h2", {}, "On the screen",
        el("small", {}, lcd ? `${D.width}×${D.height} LCD, full colour` : `${D.width}×${D.height}, 4 colours`)),
        curImg, curInfo,
        el("div", { class: "row" }, statusBtn),
        el("div", { class: "row" }, el("span", { class: "muted" }, "Image area:"), clearSel, clearBtn)),
      newCard);
    App.every(5000, refresh);
  },
  leave() { /* timers are cleared by App.show */ },
});
