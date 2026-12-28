// Wi-Fi tab: current connection, scan, connect, forget, hostname.
"use strict";

// Signal-strength bars for an RSSI in dBm.
function bars(rssi) {
  return rssi >= -55 ? "▂▄▆█" : rssi >= -67 ? "▂▄▆" : rssi >= -78 ? "▂▄" : "▂";
}

App.tab({
  id: "wifi", title: "Wi-Fi", order: 20,
  render(view) {
    const cur = el("div");
    const ssid = el("input", { type: "text", maxlength: "32", required: true, autocomplete: "off" });
    const pass = el("input", { type: "password", maxlength: "64", autocomplete: "new-password",
                               placeholder: "empty for an open network" });
    const persist = el("input", { type: "checkbox", checked: true });
    const form = el("form", { class: "stack" },
      el("label", {}, "Network (SSID)", ssid),
      el("label", {}, "Password", pass),
      el("label", { class: "check" }, persist, "Save (otherwise only until the next reboot)"),
      el("div", { class: "row" }, el("button", { type: "submit", class: "primary" }, "Connect")));
    form.addEventListener("submit", async ev => {
      ev.preventDefault();
      try {
        const r = await App.api("/api/wifi", { method: "POST",
          body: { ssid: ssid.value, password: pass.value, persist: persist.checked } });
        pass.value = "";
        alert(r.message);
      } catch (e) { App.toast(e.message); }
    });

    const list = el("ul", { class: "nets" });
    const scanBtn = el("button", { type: "button" }, "Scan");
    scanBtn.addEventListener("click", async () => {
      scanBtn.disabled = true;
      list.replaceChildren(el("li", { class: "muted" }, "Scanning…"));
      try {
        const r = await App.api("/api/wifi/scan");
        list.replaceChildren(...r.networks.map(n => {
          const li = el("li", {}, el("span", {}, n.ssid),
            el("span", { class: "muted" }, `${bars(n.rssi)} ${n.rssi} dBm · ch ${n.channel} · ${n.auth}`));
          li.addEventListener("click", () => { ssid.value = n.ssid; pass.value = ""; pass.focus(); });
          return li;
        }));
        if (!r.networks.length) list.replaceChildren(el("li", { class: "muted" }, "No networks found"));
      } catch (e) { list.replaceChildren(el("li", { class: "err" }, e.message)); }
      scanBtn.disabled = false;
    });

    const host = el("input", { type: "text", maxlength: "32", pattern: "[a-z0-9]([a-z0-9-]*[a-z0-9])?" });
    const hostForm = el("form", { class: "row" }, host, el("button", { type: "submit" }, "Save hostname"));
    hostForm.addEventListener("submit", async ev => {
      ev.preventDefault();
      try { await App.api("/api/wifi", { method: "POST", body: { hostname: host.value } }); App.toast("Hostname saved"); refresh(); }
      catch (e) { App.toast(e.message); }
    });

    const forget = el("button", { type: "button", class: "danger" }, "Forget network");
    forget.addEventListener("click", async () => {
      if (!confirm("Forget the saved network? The device switches to its open soft-AP.")) return;
      try { const r = await App.api("/api/wifi", { method: "DELETE" }); alert(r.message); }
      catch (e) { App.toast(e.message); }
    });

    view.append(
      el("section", { class: "card" }, el("h2", {}, "Current connection"), cur, el("div", { class: "row" }, forget)),
      el("section", { class: "card" }, el("h2", {}, "Connect to a network"), form),
      el("section", { class: "card" }, el("h2", {}, "Nearby networks", scanBtn), list,
        el("p", { class: "muted" }, "Click a network to fill in its name. In soft-AP mode a scan briefly interrupts the hotspot.")),
      el("section", { class: "card" }, el("h2", {}, "Hostname"), hostForm,
        el("p", { class: "muted" }, "Used for DHCP and mDNS (<hostname>.local).")));

    let hostFilled = false;
    async function refresh() {
      let w;
      try { w = await App.api("/api/wifi"); } catch (e) { return; }
      const s = w.station, a = w.ap;
      cur.replaceChildren(kv([
        ["Mode", w.mode === "ap-fallback" ? "soft-AP (station failed, retrying every 5 min)" : w.mode === "ap" ? "soft-AP" : "station"],
        ["Saved network", s.ssid || null],
        ["Connected", s.connected ? "yes" : "no"],
        ["IP", s.connected ? `${s.ip} / ${s.netmask}, gateway ${s.gateway}` : undefined],
        ["Signal", s.connected ? `${s.rssi} dBm, channel ${s.channel}` : undefined],
        ["Station MAC", s.mac],
        ["Soft-AP", a.active ? `${a.ssid} (open) at ${a.ip}, ${a.clients} client(s)` : "off"],
        ["Hostname", w.mdns],
      ]));
      if (!hostFilled) { host.value = w.hostname; hostFilled = true; }
    }
    App.every(5000, refresh);
  },
});
