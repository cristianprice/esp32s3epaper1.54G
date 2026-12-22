// SD card tab: card info, file browser (breadcrumbs, upload with progress, download, rename,
// delete, new folder). Services (FTP) cards are added by later files through App.sdCards.
"use strict";
App.sdCards = App.sdCards || [];   // functions (view) => card element, e.g. the FTP card

function sdJoin(dir, name) { return (dir === "/" ? "" : dir) + "/" + name; }
function sdFileUrl(path, extra) { return "/api/sd/file?path=" + encodeURIComponent(path) + (extra || ""); }

App.tab({
  id: "sd", title: "SD card", order: 30,
  render(view) {
    let path = App.sdPath || "/";
    const infoBody = el("div");
    const crumbs = el("div", { class: "crumbs" });
    const list = el("div", { class: "files" });
    const progress = el("div", { class: "uploads" });
    const fileInput = el("input", { type: "file", multiple: true, hidden: true });
    const upBtn = el("button", { type: "button", class: "primary" }, "Upload files");
    const mkBtn = el("button", { type: "button" }, "New folder");
    const reBtn = el("button", { type: "button" }, "Refresh");
    upBtn.addEventListener("click", () => fileInput.click());
    fileInput.addEventListener("change", () => { upload([...fileInput.files]); fileInput.value = ""; });
    mkBtn.addEventListener("click", async () => {
      const name = prompt("New folder name in " + path);
      if (!name) return;
      try { await App.api("/api/sd/mkdir", { method: "POST", body: { path: sdJoin(path, name) } }); load(); }
      catch (e) { App.toast(e.message); }
    });
    reBtn.addEventListener("click", () => { info(); load(); });

    const browser = el("section", { class: "card wide" },
      el("h2", {}, "Files", el("small", {}, "/sdcard")), crumbs,
      el("div", { class: "row" }, upBtn, mkBtn, reBtn, fileInput), progress, list);
    browser.addEventListener("dragover", e => { e.preventDefault(); browser.classList.add("drop"); });
    browser.addEventListener("dragleave", () => browser.classList.remove("drop"));
    browser.addEventListener("drop", e => {
      e.preventDefault(); browser.classList.remove("drop");
      if (e.dataTransfer.files.length) upload([...e.dataTransfer.files]);
    });
    const mountBtn = el("button", { type: "button" }, "Mount");
    mountBtn.addEventListener("click", async () => {
      const mounting = mountBtn.textContent === "Mount";
      if (!mounting && !confirm("Unmount the SD card? Services using it stop until it is mounted again.")) return;
      try { await App.api("/api/sd/mount", { method: "POST", body: { mount: mounting } }); }
      catch (e) { App.toast(e.message); }
      info(); load();
    });
    view.append(el("section", { class: "card" }, el("h2", {}, "Card"), infoBody, el("div", { class: "row" }, mountBtn)));
    for (const make of App.sdCards) view.append(make(view));
    view.append(browser);

    async function info() {
      let s;
      try { s = await App.api("/api/sd"); } catch (e) { infoBody.replaceChildren(el("p", { class: "err" }, e.message)); return; }
      mountBtn.textContent = s.mounted ? "Unmount" : "Mount";
      if (!s.mounted) {
        infoBody.replaceChildren(kv([["State", el("span", { class: "warn" }, "not mounted")], ["Reason", s.error]]));
        return;
      }
      const used = s.free_bytes === null ? null : s.total_bytes - s.free_bytes;
      const pct = used === null ? 0 : Math.round(used * 100 / s.total_bytes);
      infoBody.replaceChildren(
        kv([["Card", `${s.type} ${s.card.name} (${s.fs})`],
            ["Free", s.free_bytes === null ? "counting…" : `${fmtBytes(s.free_bytes)} of ${fmtBytes(s.total_bytes)}`],
            ["Serial", `${s.card.serial}, made ${s.card.manufactured}`],
            ["Bus", `${s.card.bus_width}-bit, ${(s.card.clock_khz / 1000).toFixed(0)} MHz`]]),
        el("div", { class: "meter" }, el("i", { style: `width:${pct}%` })));
    }

    function renderCrumbs() {
      const parts = path.split("/").filter(Boolean);
      const items = [el("a", { href: "#sd", onclick: e => { e.preventDefault(); go("/"); } }, "sdcard")];
      let acc = "";
      for (const p of parts) {
        acc += "/" + p;
        const target = acc;
        items.push(" / ", el("a", { href: "#sd", onclick: e => { e.preventDefault(); go(target); } }, p));
      }
      crumbs.replaceChildren(...items);
    }

    function go(p) { path = App.sdPath = p; load(); }

    async function load() {
      renderCrumbs();
      let d;
      try { d = await App.api("/api/sd/list?path=" + encodeURIComponent(path)); }
      catch (e) {
        list.replaceChildren(el("p", { class: "err" }, e.message));
        if (path !== "/" && /not found|no such/i.test(e.message)) go("/");
        return;
      }
      const entries = d.entries.sort((a, b) => (b.dir - a.dir) || a.name.localeCompare(b.name));
      let acts = 2;                     // widest action cell, for the column width
      const rows = entries.map(f => {
        const full = sdJoin(path, f.name);
        const name = f.dir
          ? el("a", { href: "#sd", class: "dir", onclick: e => { e.preventDefault(); go(full); } }, f.name + "/")
          : el("a", { href: sdFileUrl(full), target: "_blank" }, f.name);
        const actsEl = el("span", { class: "acts" });
        if (!f.dir) actsEl.append(el("a", { class: "ico", href: sdFileUrl(full, "&download=1"), title: "Download" }, "⤓"));
        if (!f.dir && /\.(jpe?g|png|bmp)$/i.test(f.name)) {
          actsEl.append(el("button", { type: "button", class: "ico", title: "Show on the e-paper", onclick: () => showOnScreen(full) }, "▣"));
        }
        actsEl.append(
          el("button", { type: "button", class: "ico", title: "Rename or move", onclick: () => rename(full, f.name) }, "✎"),
          el("button", { type: "button", class: "ico danger", title: "Delete", onclick: () => del(full, f.dir) }, "✕"));
        acts = Math.max(acts, actsEl.childElementCount);
        return el("tr", {}, el("td", { class: "name", title: f.name }, name),
          el("td", { class: "num" }, f.dir ? "" : fmtBytes(f.size)),
          el("td", { class: "date" }, f.modified ? f.modified.slice(0, 16).replace("T", " ") : ""),
          el("td", {}, actsEl));
      });
      list.replaceChildren(rows.length
        ? el("table", { class: "ftable" },
            el("colgroup", {}, el("col"), el("col", { class: "c-size" }), el("col", { class: "c-date" }), el("col", { style: `width:${acts * 32 + 8}px` })),
            el("thead", {}, el("tr", {}, el("th", {}, "Name"), el("th", { class: "num" }, "Size"),
            el("th", { class: "date" }, "Modified"), el("th", {}, ""))), el("tbody", {}, rows))
        : el("p", { class: "muted" }, "Empty folder."));
    }

    async function showOnScreen(full) {
      try {
        await App.api("/api/display/image", { method: "POST", body: { path: full } });
        App.toast(`Showing ${full}; the panel refresh takes ~20 s (options: Screen tab)`, 5000);
      } catch (e) { App.toast(e.message, 6000); }
    }

    async function rename(full, name) {
      const to = prompt("New name, or a path starting with / to move it", name);
      if (!to || to === name) return;
      const dest = to.startsWith("/") ? to : sdJoin(path, to);
      try { await App.api("/api/sd/move", { method: "POST", body: { from: full, to: dest } }); load(); }
      catch (e) { App.toast(e.message); }
    }

    async function del(full, dir) {
      if (!confirm(`Delete ${dir ? "folder" : "file"} ${full}?`)) return;
      try { await App.api(sdFileUrl(full), { method: "DELETE" }); load(); info(); }
      catch (e) { App.toast(e.message); }
    }

    // One upload at a time (the device runs at most two transfers; the web app keeps one free).
    async function upload(files) {
      for (const file of files) {
        const dest = sdJoin(path, file.name);
        const bar = el("i"), label = el("span", {}, file.name);
        const row = el("div", { class: "up" }, label, el("div", { class: "meter" }, bar));
        progress.append(row);
        try { await putFile(dest, file, (done, total, rate) => {
            bar.style.width = (total ? done * 100 / total : 100) + "%";
            label.textContent = `${file.name}: ${fmtBytes(done)} / ${fmtBytes(total)}` + (rate ? ` · ${fmtBytes(rate)}/s` : "");
          });
          row.remove();
        } catch (e) {
          label.textContent = `${file.name}: ${e.message}`;
          label.className = "err";
          setTimeout(() => row.remove(), 8000);
        }
        load();
      }
      info();
    }

    function putFile(dest, file, onProgress) {
      return new Promise((resolve, reject) => {
        const xhr = new XMLHttpRequest();
        const t0 = performance.now();
        xhr.open("PUT", sdFileUrl(dest));
        xhr.upload.onprogress = e => onProgress(e.loaded, e.total, e.loaded / Math.max(0.001, (performance.now() - t0) / 1000));
        xhr.onload = () => {
          if (xhr.status >= 200 && xhr.status < 300) { resolve(); return; }
          let msg = xhr.status + " " + xhr.statusText;
          try { msg = JSON.parse(xhr.responseText).error || msg; } catch (e) { /* not JSON */ }
          reject(new Error(msg));
        };
        xhr.onerror = () => reject(new Error("connection failed"));
        xhr.send(file);
      });
    }

    info();
    load();
  },
});
