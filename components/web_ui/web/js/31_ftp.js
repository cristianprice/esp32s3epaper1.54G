// FTP "Services" card on the SD card tab: enable, read-only, sessions, URL.
"use strict";
App.sdCards.push(() => {
  const body = el("div");
  const enable = el("input", { type: "checkbox" });
  const ro = el("input", { type: "checkbox" });
  const box = el("section", { class: "card" }, el("h2", {}, "Services", el("small", {}, "FTP, port 21")),
    el("div", { class: "row" },
      el("label", { class: "check" }, enable, "FTP server"),
      el("label", { class: "check" }, ro, "Read-only")),
    body);

  async function save(patch) {
    try { show(await App.api("/api/ftp", { method: "POST", body: patch })); }
    catch (e) { App.toast(e.message); load(); }
  }
  enable.addEventListener("change", () => save({ enabled: enable.checked }));
  ro.addEventListener("change", () => save({ read_only: ro.checked }));

  function show(f) {
    enable.checked = f.enabled;
    ro.checked = f.read_only;
    const sessions = f.sessions.length
      ? el("ul", { class: "plain" }, f.sessions.map(s =>
          el("li", {}, `${s.client} (${s.user}) in ${s.cwd}` + (s.transfer ? ` · ${s.transfer}` : ` · idle ${s.idle_s} s`))))
      : "none";
    body.replaceChildren(kv([
      ["URL", f.url ? el("a", { href: f.url }, f.url) : "no network"],
      ["State", f.running ? el("span", { class: "ok" }, "listening") : el("span", { class: "muted" }, "off")],
      ["Sessions", sessions],
      ["Passive ports", `${f.pasv_min}-${f.pasv_max}`],
      ["Transferred", `${fmtBytes(f.counters.bytes_received)} in, ${fmtBytes(f.counters.bytes_sent)} out`],
    ]), el("p", { class: "muted" }, "Plain FTP, passive mode, any user name and password. Up to 2 sessions."));
  }
  async function load() {
    try { show(await App.api("/api/ftp")); } catch (e) { body.replaceChildren(el("p", { class: "err" }, e.message)); }
  }
  load();
  App.timers.push(setInterval(load, 5000));
  return box;
});
