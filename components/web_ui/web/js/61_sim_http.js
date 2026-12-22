// Simulation tab, HTTP(S) section: active profile and listeners, route table editor with
// save/discard (and conflict handling), "test a route", TLS details. REST: /api/sim/http/...
"use strict";

const SIM_METHODS = ["GET", "HEAD", "POST", "PUT", "PATCH", "DELETE", "OPTIONS", "*"];
const SIM_ROUTE_KEYS = ["name", "method", "path", "status", "headers", "body", "body_file", "content_type", "delay_ms"];

// The route as routes.json holds it (drops index and hits).
function simRouteOnly(r) {
  const o = {};
  for (const k of SIM_ROUTE_KEYS) if (r[k] !== undefined) o[k] = r[k];
  return o;
}

// Text with a line-break opportunity after every "/" (paths wrap at separators, not mid-word).
function simWbr(text) {
  return String(text).split("/").flatMap((part, i, a) => i < a.length - 1 ? [part + "/", el("wbr")] : [part]);
}

function simShort(s, n) { s = String(s); return s.length > n ? s.slice(0, n - 1) + "…" : s; }

App.simSection({
  id: "http", order: 20, title: "HTTP(S) device · ports 80 / 443",
  render(view) {
    const statusBody = el("div");
    const profSel = el("select");
    const profBtn = el("button", { type: "button" }, "Activate");
    const httpOn = el("input", { type: "checkbox" }), httpsOn = el("input", { type: "checkbox" });
    const httpPort = el("input", { type: "number", min: 1, max: 65535 });
    const httpsPort = el("input", { type: "number", min: 1, max: 65535 });
    const cfgBtn = el("button", { type: "button" }, "Apply");
    const statusCard = el("section", { class: "card" }, el("h2", {}, "Simulated site", el("small", {}, "/sdcard/http/<profile>")),
      el("div", { class: "stack" }, el("span", { class: "muted" }, "Active profile"),
        el("div", { class: "row" }, profSel, profBtn)),
      statusBody,
      el("div", { class: "form-grid keep" }, el("label", { class: "check" }, httpOn, "HTTP port"), httpPort,
        el("label", { class: "check" }, httpsOn, "HTTPS port"), httpsPort),
      el("div", { class: "actions" }, cfgBtn));

    const tlsBody = el("div");
    const regenBtn = el("button", { type: "button" }, "New device certificate");
    const tlsCard = el("section", { class: "card" }, el("h2", {}, "HTTPS identity"), tlsBody, el("div", { class: "row" }, regenBtn));

    const routesState = el("span", { class: "muted" });
    const addBtn = el("button", { type: "button", class: "primary" }, "Add route");
    const saveBtn = el("button", { type: "button" }, "Save to card");
    const discardBtn = el("button", { type: "button" }, "Discard edits");
    const overwriteBtn = el("button", { type: "button", class: "danger", hidden: true }, "Overwrite the card's file");
    const routesTable = el("div", { class: "table-scroll" });
    const editor = el("div");
    const routesCard = el("section", { class: "card wide" }, el("h2", {}, "Routes", routesState),
      el("p", { class: "muted" }, "First match wins. GET/HEAD that no route matches are served from www/. Edits apply at once and stay in RAM until saved."),
      el("div", { class: "row" }, addBtn, saveBtn, discardBtn, overwriteBtn), editor, routesTable);

    const tMethod = el("select", {}, SIM_METHODS.filter(m => m !== "*").map(m => el("option", {}, m)));
    const tUri = el("input", { type: "text", value: "/", placeholder: "/path?query" });
    const tGzip = el("input", { type: "checkbox" });
    const tBtn = el("button", { type: "button", class: "primary" }, "Send");
    const tOut = el("div");
    const testCard = el("section", { class: "card wide" }, el("h2", {}, "Test a request", el("small", {}, "runs on the device, no network")),
      el("div", { class: "row" }, el("label", {}, "Method", tMethod), el("label", { style: "flex:3 1 200px" }, "URI", tUri),
        el("label", { class: "check" }, tGzip, "Accept gzip"), tBtn), tOut);

    view.append(statusCard, tlsCard, routesCard, testCard);

    let routes = [];

    async function act(path, body, method = "POST") {
      try { return await App.api(path, { method, body }); }
      catch (e) { App.toast(e.message, 6000); return null; }
    }

    // ---- status, profiles, listeners ----
    function listenerText(l, scheme) {
      if (!l) return null;
      const host = location.hostname;
      const url = `${scheme}://${host}${(scheme === "http" ? l.port === 80 : l.port === 443) ? "" : ":" + l.port}/`;
      const parts = [];
      if (l.running) parts.push(el("span", { class: "ok" }, "listening"), el("a", { href: url, target: "_blank", class: "url" }, url));
      else if (l.starting) parts.push(el("span", { class: "warn" }, "starting"));
      else parts.push(el("span", { class: "muted" }, "off"));
      if (l.in_flight) parts.push(el("span", { class: "muted" }, ` · ${l.in_flight} in flight`));
      if (l.error) parts.push(el("div", { class: "err" }, l.error));
      return el("span", {}, parts);
    }
    function showStatus(s) {
      const cur = profSel.value;
      profSel.replaceChildren(...(s.profiles || []).map(p =>
        el("option", { value: p.name, selected: p.active }, p.name + (p.routes_json ? "" : " (no routes.json)") + (p.tls ? " · tls" : ""))));
      if (!s.profiles || !s.profiles.length) profSel.append(el("option", { value: "" }, "no profile folders"));
      if (cur && document.activeElement === profSel) profSel.value = cur;
      const stateCls = { ready: "ok", dirty: "warn", conflict: "err", error: "err" }[s.state] || "muted";
      const c = s.counters;
      statusBody.replaceChildren(kv([
        ["State", el("span", { class: stateCls }, s.state)],
        ["Error", s.error ? el("span", { class: "err" }, s.error) : undefined],
        ["Warnings", s.warnings.length ? el("ul", { class: "warns" }, s.warnings.map(w => el("li", {}, simWbr(w)))) : undefined],
        ["Routes", s.routes],
        ["HTTP", listenerText(s.http, "http")],
        ["HTTPS", listenerText(s.https, "https")],
        ["Requests", `${c.requests} (2xx ${c["2xx"]}, 3xx ${c["3xx"]}, 4xx ${c["4xx"]}, 5xx ${c["5xx"]})`],
        ["Sent", fmtBytes(c.bytes_sent)],
        ["TLS", `${c.tls_handshakes} handshakes, ${c.tls_errors} errors`],
      ]));
      if (![httpOn, httpsOn, httpPort, httpsPort].includes(document.activeElement)) {
        httpOn.checked = s.config.http_enabled; httpsOn.checked = s.config.https_enabled;
        httpPort.value = s.config.http_port; httpsPort.value = s.config.https_port;
      }
      showRouteState(s);
    }
    async function loadStatus() {
      try { showStatus(await App.api("/api/sim/http")); }
      catch (e) { statusBody.replaceChildren(el("p", { class: "err" }, e.message)); }
    }
    profBtn.addEventListener("click", async () => {
      if (!profSel.value) return;
      let r = null;
      try { r = await App.api("/api/sim/http/profile", { method: "POST", body: { name: profSel.value } }); }
      catch (e) {
        if (/unsaved/.test(e.message) && confirm(e.message + ". Switch anyway and drop the edits?")) {
          r = await act("/api/sim/http/profile", { name: profSel.value, force: true });
        } else App.toast(e.message, 6000);
      }
      if (r) { showStatus(r); loadRoutes(); loadTls(); }
    });
    cfgBtn.addEventListener("click", async () => {
      const r = await act("/api/sim/http/config", { http_enabled: httpOn.checked, https_enabled: httpsOn.checked,
        http_port: Number(httpPort.value), https_port: Number(httpsPort.value) });
      if (r) { showStatus(r); App.toast("Listeners updated"); }
    });

    // ---- TLS ----
    async function loadTls() {
      let t;
      try { t = await App.api("/api/sim/http/tls"); } catch (e) { tlsBody.replaceChildren(el("p", { class: "err" }, e.message)); return; }
      tlsBody.replaceChildren(kv([
        ["Source", { profile: "profile tls/cert.pem + key.pem", device: "device certificate (self-signed, in NVS)", none: "none yet" }[t.source] || t.source],
        ["SHA-256", t.sha256_fingerprint ? el("code", {}, t.sha256_fingerprint) : undefined],
        ["Subject", t.subject],
        ["SANs", t.sans],
        ["Valid", t.not_before ? `${t.not_before} → ${t.not_after}` : undefined],
        ["Error", t.error ? el("span", { class: "err" }, t.error) : undefined],
      ]));
    }
    regenBtn.addEventListener("click", async () => {
      if (!confirm("Create a new device certificate? The fingerprint changes and clients must trust it again.")) return;
      if (await act("/api/sim/http/tls/regenerate", {})) { App.toast("HTTPS restarts with a new certificate"); setTimeout(loadTls, 3000); }
    });

    // ---- routes ----
    function showRouteState(s) {
      routesState.replaceChildren(s.conflict ? el("span", { class: "err" }, "routes.json changed on the card while edited")
        : s.dirty ? el("span", { class: "warn" }, "unsaved edits") : (s.profile ? "saved" : ""));
      saveBtn.disabled = !s.dirty || s.conflict;
      discardBtn.disabled = !s.dirty && !s.conflict;
      discardBtn.textContent = s.conflict ? "Reload from card" : "Discard edits";
      overwriteBtn.hidden = !s.conflict;
    }
    function routeContent(r) {
      if (r.body_file) return el("span", {}, "file ", el("code", {}, r.body_file));
      if (r.body !== undefined) return el("span", { title: r.body }, simShort(JSON.stringify(r.body), 40));
      return el("span", { class: "muted" }, "—");
    }
    function showRoutes(d) {
      routes = d.routes;
      showRouteState(d);
      if (!d.profile) { routesTable.replaceChildren(el("p", { class: "muted" }, "No active profile: create a folder under /http on the SD card.")); return; }
      if (!routes.length) { routesTable.replaceChildren(el("p", { class: "muted" }, "No routes: everything is served from www/.")); return; }
      const rows = routes.map((r, i) => el("tr", {},
        el("td", { class: "num" }, i),
        el("td", { class: "name" }, el("span", {}, r.method)),
        el("td", { class: "name", title: r.path + (r.name ? " (" + r.name + ")" : "") }, el("code", {}, r.path), r.name ? el("div", { class: "muted" }, r.name) : null),
        el("td", { class: "num" }, r.status || 200),
        el("td", { class: "name", title: r.body_file || r.body || "" }, routeContent(r),
          r.content_type ? el("div", { class: "muted" }, r.content_type) : null,
          r.headers && Object.keys(r.headers).length ? el("div", { class: "muted" }, Object.keys(r.headers).length + " header(s)") : null),
        el("td", { class: "num" }, r.delay_ms ? r.delay_ms + " ms" : ""),
        el("td", { class: "num" }, r.hits ?? ""),
        el("td", {}, el("div", { class: "acts" },
          el("button", { type: "button", class: "ico", title: "Edit", onclick: () => edit(i) }, "✎"),
          el("button", { type: "button", class: "ico", title: "Move up", disabled: i === 0, onclick: () => move(i, i - 1) }, "↑"),
          el("button", { type: "button", class: "ico", title: "Move down", disabled: i === routes.length - 1, onclick: () => move(i, i + 1) }, "↓"),
          el("button", { type: "button", class: "ico", title: "Test", onclick: () => { tUri.value = r.path.replace(/\/\*$/, "/"); if (r.method !== "*") tMethod.value = r.method; test(); } }, "▶"),
          el("button", { type: "button", class: "ico danger", title: "Delete", onclick: () => remove(i) }, "✕")))));
      routesTable.replaceChildren(el("table", { class: "ftable routes" },
        el("colgroup", {}, ["c-idx", "c-method", "", "c-status", "", "c-delay", "c-hits", "c-acts5"].map(c => el("col", { class: c || undefined }))),
        el("thead", {}, el("tr", {}, ["#", "Method", "Path", "Status", "Response", "Delay", "Hits", ""].map(h => el("th", {}, h)))),
        el("tbody", {}, rows)));
    }
    async function loadRoutes() {
      try { showRoutes(await App.api("/api/sim/http/routes")); }
      catch (e) { routesTable.replaceChildren(el("p", { class: "err" }, e.message)); }
    }
    async function remove(i) {
      if (!confirm(`Delete route ${i} (${routes[i].method} ${routes[i].path})?`)) return;
      const r = await act("/api/sim/http/routes?index=" + i, undefined, "DELETE");
      if (r) showRoutes(r);
    }
    async function move(from, to) {
      const route = simRouteOnly(routes[from]);
      let r = await act("/api/sim/http/routes?index=" + from, undefined, "DELETE");
      if (!r) return;
      r = await act("/api/sim/http/routes", { route, index: to, insert: true });
      showRoutes(r || await App.api("/api/sim/http/routes"));
    }
    saveBtn.addEventListener("click", async () => { const r = await act("/api/sim/http/save", {}); if (r) { showRoutes(r); App.toast("routes.json saved"); } });
    overwriteBtn.addEventListener("click", async () => {
      if (!confirm("Replace the routes.json on the card (changed by someone else) with the edited routes?")) return;
      const r = await act("/api/sim/http/save", { force: true }); if (r) showRoutes(r);
    });
    discardBtn.addEventListener("click", async () => { const r = await act("/api/sim/http/discard", {}); if (r) showRoutes(r); });
    addBtn.addEventListener("click", () => edit(-1));

    // Route editor (index -1 = new route, appended).
    function edit(i) {
      const r = i >= 0 ? routes[i] : { method: "GET", path: "/", status: 200 };
      const f = {
        name: el("input", { type: "text", value: r.name || "" }),
        method: el("select", {}, SIM_METHODS.map(m => el("option", { selected: m === r.method }, m))),
        path: el("input", { type: "text", value: r.path }),
        status: el("input", { type: "number", min: 200, max: 599, value: r.status || 200 }),
        kind: el("select", {}, ["none", "inline body", "file"].map(k => el("option", {}, k))),
        body: el("textarea", { rows: 4 }),
        body_file: el("input", { type: "text", value: r.body_file || "", placeholder: "data/fw.bin (relative to the profile)" }),
        content_type: el("input", { type: "text", value: r.content_type || "", placeholder: "default: from the file extension / text/plain" }),
        headers: el("textarea", { rows: 3, placeholder: "Cache-Control: no-store" }),
        delay_ms: el("input", { type: "number", min: 0, max: 60000, value: r.delay_ms || 0 }),
      };
      f.body.value = r.body || "";
      f.headers.value = Object.entries(r.headers || {}).map(([k, v]) => `${k}: ${v}`).join("\n");
      f.kind.value = r.body_file ? "file" : r.body !== undefined ? "inline body" : "none";
      const bodyRow = el("label", {}, "Body", f.body), fileRow = el("label", {}, "Body file", f.body_file);
      const syncKind = () => { bodyRow.hidden = f.kind.value !== "inline body"; fileRow.hidden = f.kind.value !== "file"; };
      f.kind.addEventListener("change", syncKind); syncKind();
      const ok = el("button", { type: "submit", class: "primary" }, i >= 0 ? "Apply" : "Add");
      const cancel = el("button", { type: "button", onclick: () => editor.replaceChildren() }, "Cancel");
      const form = el("form", { class: "stack card" },
        el("h2", {}, i >= 0 ? `Edit route ${i}` : "New route"),
        el("div", { class: "row" }, el("label", {}, "Method", f.method), el("label", { style: "flex:3 1 200px" }, "Path (exact, or prefix ending in /*)", f.path),
          el("label", {}, "Status", f.status), el("label", {}, "Delay (ms)", f.delay_ms)),
        el("div", { class: "row" }, el("label", {}, "Response", f.kind), el("label", { style: "flex:3 1 200px" }, "Content type", f.content_type)),
        bodyRow, fileRow, el("label", {}, "Headers (one Name: value per line)", f.headers),
        el("label", {}, "Label (optional)", f.name), el("div", { class: "row" }, ok, cancel));
      form.addEventListener("submit", async e => {
        e.preventDefault();
        const route = { method: f.method.value, path: f.path.value.trim(), status: Number(f.status.value) };
        if (f.name.value.trim()) route.name = f.name.value.trim();
        if (f.kind.value === "inline body") route.body = f.body.value;
        if (f.kind.value === "file") route.body_file = f.body_file.value.trim();
        if (f.content_type.value.trim()) route.content_type = f.content_type.value.trim();
        if (Number(f.delay_ms.value)) route.delay_ms = Number(f.delay_ms.value);
        const hdr = {};
        for (const line of f.headers.value.split("\n")) {
          const m = line.match(/^\s*([^:\s]+)\s*:\s*(.*?)\s*$/);
          if (m) hdr[m[1]] = m[2];
          else if (line.trim()) { App.toast("Header line without a colon: " + line); return; }
        }
        if (Object.keys(hdr).length) route.headers = hdr;
        const body = i >= 0 ? { route, index: i } : { route, index: routes.length, insert: true };
        const res = await act("/api/sim/http/routes", body);
        if (res) { editor.replaceChildren(); showRoutes(res); }
      });
      editor.replaceChildren(form);
      f.path.focus();
    }

    // ---- test a request ----
    async function test() {
      const body = { method: tMethod.value, uri: tUri.value.trim() || "/", max_body: 2048 };
      if (tGzip.checked) body.accept_encoding = "gzip";
      let t;
      try { t = await App.api("/api/sim/http/test", { method: "POST", body }); }
      catch (e) { tOut.replaceChildren(el("p", { class: "err" }, e.message)); return; }
      if (t.error) { tOut.replaceChildren(el("p", { class: "err" }, t.error)); return; }
      const head = [`HTTP/1.1 ${t.status} ${t.reason}`, ...Object.entries(t.headers || {}).map(([k, v]) => `${k}: ${v}`)].join("\n");
      let bodyText = t.body !== undefined ? t.body : t.body_base64 !== undefined ? "(binary, base64) " + t.body_base64 : "";
      if (t.body_truncated) bodyText += `\n… (${fmtBytes(t.body_length)} in all)`;
      tOut.replaceChildren(
        kv([["Matched", t.route_index !== undefined ? `route ${t.route_index}` : t.file ? el("code", {}, t.file) : "—"],
            ["Delay", t.delay_ms ? t.delay_ms + " ms (not waited here)" : undefined],
            ["Body", fmtBytes(t.body_length)]]),
        el("pre", { class: "resp" }, head + "\n\n" + bodyText));
    }
    tBtn.addEventListener("click", test);
    tUri.addEventListener("keydown", e => { if (e.key === "Enter") test(); });

    loadStatus(); loadRoutes(); loadTls();
    App.timers.push(setInterval(loadStatus, 4000));
    App.timers.push(setInterval(() => { if (!editor.firstChild) loadRoutes(); }, 8000));
  },
});
