// Core: tab registry, hash routing, API helper, small DOM helpers.
// A tab is added with App.tab({id, title, order, render(view), leave()}); each later
// firmware phase adds one file in web/js/ that registers its tab.
"use strict";
const App = {
  tabs: [],
  current: null,
  timers: [],
  // Board profile from /api/status (board): name, model, display, features. Loaded before the
  // first tab renders; tabs of hardware the board lacks show naCard() instead of controls.
  board: { name: "SimStation", features: {}, display: { type: "epaper", width: 200, height: 200,
           image_width: 200, image_height: 190, instant: false } },

  // A feature missing from board.features counts as present.
  has(feature) { return this.board.features[feature] !== false; },
  // Display wording: the e-paper refresh takes ~20 s, the LCD updates at once.
  refreshNote() { return this.board.display.instant ? "" : ` (~${this.board.display.refresh_s || 20} s)`; },
  screenClass(big) { return "epd" + (this.board.display.type === "lcd" ? " lcd" : "") + (big ? " big" : ""); },

  tab(def) {
    const i = this.tabs.findIndex(t => t.id === def.id);
    if (i >= 0) this.tabs[i] = def; else this.tabs.push(def);
    this.tabs.sort((a, b) => (a.order || 0) - (b.order || 0));
  },

  // fetch + JSON; opts.body is sent as JSON. Throws Error(server "error" field or HTTP status).
  async api(path, opts = {}) {
    const init = { method: opts.method || "GET", headers: {} };
    if (opts.body !== undefined) {
      init.headers["Content-Type"] = "application/json";
      init.body = JSON.stringify(opts.body);
    }
    const r = await fetch(path, init);
    let data = null;
    try { data = await r.json(); } catch (e) { /* empty body */ }
    if (!r.ok) throw new Error((data && data.error) || (r.status + " " + r.statusText));
    return data;
  },

  // Repeats fn every ms while the current tab is shown.
  every(ms, fn) {
    fn();
    this.timers.push(setInterval(fn, ms));
  },

  toast(msg, ms = 3500) {
    const t = document.getElementById("toast");
    t.textContent = msg;
    t.hidden = false;
    clearTimeout(this._toast);
    this._toast = setTimeout(() => { t.hidden = true; }, ms);
  },

  // Renders the tab named by location.hash (default status): stops the old tab's timers and
  // calls its leave(), then render(view) on an emptied view.
  show() {
    const id = (location.hash || "#status").slice(1);
    const tab = this.tabs.find(t => t.id === id) || this.tabs[0];
    this.timers.forEach(clearInterval);
    this.timers = [];
    if (this.current && this.current.leave) this.current.leave();
    this.current = tab;
    document.querySelectorAll("nav.tabs a").forEach(a =>
      a.classList.toggle("active", a.dataset.id === tab.id));
    const view = document.getElementById("view");
    view.innerHTML = "";
    view.dataset.tab = tab.id;          // per-tab layout (columns) in app.css
    tab.render(view);
  },

  async loadBoard() {
    try {
      // At most 5 s: a slow or unreachable device must not keep the tabs from rendering.
      const s = await Promise.race([this.api("/api/status"),
        new Promise((_, reject) => setTimeout(() => reject(new Error("timeout")), 5000))]);
      if (s.board) this.board = s.board;
    } catch (e) { /* keep the defaults; the heartbeat shows the connection state */ }
    document.title = this.board.name;
    document.getElementById("brand-name").textContent = this.board.name;
  },

  async start() {
    await this.loadBoard();
    const nav = document.getElementById("tabs");
    nav.innerHTML = "";
    for (const t of this.tabs) {
      const a = el("a", { href: "#" + t.id, "data-id": t.id, class: t.later ? "later" : "" }, t.title);
      nav.append(a);
    }
    window.addEventListener("hashchange", () => this.show());
    this.show();
    this.heartbeat();
    setInterval(() => this.heartbeat(), 15000);
  },

  // Every 15 s: connection dot and the header host (mDNS name and IP) from /api/wifi.
  async heartbeat() {
    const dot = document.getElementById("conn-dot");
    try {
      const w = await this.api("/api/wifi");
      dot.className = "dot on";
      const ip = w.station.connected ? w.station.ip : (w.ap.active ? w.ap.ip : "");
      document.getElementById("hdr-host").textContent = w.mdns + (ip ? " · " + ip : "");
    } catch (e) {
      dot.className = "dot off";
    }
  },
};

// el("div", {class: "card"}, child, "text", ...)
function el(tag, attrs, ...kids) {
  const e = document.createElement(tag);
  for (const [k, v] of Object.entries(attrs || {})) {
    if (v === undefined || v === null || v === false) continue;
    if (k.startsWith("on")) e.addEventListener(k.slice(2), v);
    else if (k === "html") e.innerHTML = v;
    else e.setAttribute(k, v === true ? "" : v);
  }
  for (const k of kids.flat()) {
    if (k === undefined || k === null || k === false) continue;
    e.append(k instanceof Node ? k : document.createTextNode(String(k)));
  }
  return e;
}

function card(title, ...kids) {
  return el("section", { class: "card" }, el("h2", {}, title), ...kids);
}

// Definition list from [[label, value], ...]; value may be a node.
function kv(rows) {
  const dl = el("dl", { class: "kv" });
  for (const [k, v] of rows) {
    if (v === undefined) continue;
    dl.append(el("dt", {}, k), el("dd", {}, v === null ? "—" : v));
  }
  return dl;
}

function fmtBytes(n) {
  if (n >= 1048576) return (n / 1048576).toFixed(2) + " MB";
  if (n >= 1024) return (n / 1024).toFixed(1) + " KB";
  return n + " B";
}

function fmtDuration(s) {
  s = Math.floor(s);
  const d = Math.floor(s / 86400), h = Math.floor(s % 86400 / 3600), m = Math.floor(s % 3600 / 60);
  if (d) return d + "d " + h + "h " + m + "m";
  if (h) return h + "h " + m + "m";
  if (m) return m + "m " + (s % 60) + "s";
  return s + "s";
}

// Card shown instead of a feature's controls on a board without that hardware.
function naCard(title, what) {
  return el("section", { class: "card wide" }, el("h2", {}, title),
    el("div", { class: "later-box" }, `Not available on this board (${App.board.model || App.board.name}): ${what}.`));
}

// Placeholder tab for a feature that a later firmware phase adds.
function laterTab(id, title, order, lines) {
  App.tab({
    id, title, order, later: true,
    render(view) {
      view.append(el("section", { class: "card wide" }, el("h2", {}, title),
        el("div", { class: "later-box" }, "Not available in this firmware yet. Planned:",
          el("ul", {}, lines.map(l => el("li", {}, l))))));
    },
  });
}

document.addEventListener("DOMContentLoaded", () => App.start());
