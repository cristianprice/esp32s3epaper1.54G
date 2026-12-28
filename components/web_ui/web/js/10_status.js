// Status tab: device, memory, power, sensors with 24 h chart and calibration, display, reboot.
// On boards without the sensor or power off (board.features) those cards show naCard().
"use strict";

// SVG chart from /api/sensors/history: points are [age_min, temp_c, rh_pct]; temperature on
// the left axis, humidity on the right, ages from -span to now.
function sensorChart(hist) {
  const W = 640, H = 220, L = 40, R = 40, T = 12, B = 26;
  const pts = hist.points || [];
  const svgNS = "http://www.w3.org/2000/svg";
  const svg = document.createElementNS(svgNS, "svg");
  svg.setAttribute("viewBox", `0 0 ${W} ${H}`);
  svg.setAttribute("role", "img");
  const add = (tag, attrs, text) => {
    const e = document.createElementNS(svgNS, tag);
    for (const [k, v] of Object.entries(attrs)) e.setAttribute(k, v);
    if (text !== undefined) e.textContent = text;
    svg.append(e);
    return e;
  };
  if (pts.length < 2) {
    add("text", { x: W / 2, y: H / 2, "text-anchor": "middle" },
        "Collecting data: one point per minute (" + pts.length + " so far)");
    return svg;
  }
  const span = hist.minutes;
  const ts = pts.map(p => p[1]), hs = pts.map(p => p[2]);
  const range = (arr, pad, minSpan) => {
    let lo = Math.min(...arr), hi = Math.max(...arr);
    if (hi - lo < minSpan) { const m = (hi + lo) / 2; lo = m - minSpan / 2; hi = m + minSpan / 2; }
    return [Math.floor(lo - pad), Math.ceil(hi + pad)];
  };
  const [t0, t1] = range(ts, 0.5, 2), [h0, h1] = range(hs, 1, 5);
  const x = age => L + (W - L - R) * (1 - age / span);
  const yt = v => T + (H - T - B) * (1 - (v - t0) / (t1 - t0));
  const yh = v => T + (H - T - B) * (1 - (v - h0) / (h1 - h0));
  const g = add("g", { class: "grid" });
  for (let i = 0; i <= 4; i++) {
    const y = T + (H - T - B) * i / 4;
    const l = document.createElementNS(svgNS, "line");
    l.setAttribute("x1", L); l.setAttribute("x2", W - R); l.setAttribute("y1", y); l.setAttribute("y2", y);
    g.append(l);
    add("text", { x: L - 4, y: y + 4, "text-anchor": "end" }, (t1 - (t1 - t0) * i / 4).toFixed(1));
    add("text", { x: W - R + 4, y: y + 4 }, Math.round(h1 - (h1 - h0) * i / 4));
  }
  const ticks = span <= 60 ? 15 : span <= 360 ? 60 : 240;
  for (let a = 0; a <= span; a += ticks) {
    const label = a === 0 ? "now" : a < 60 ? `-${a}m` : `-${(a / 60).toFixed(a % 60 ? 1 : 0)}h`;
    add("text", { x: x(a), y: H - 8, "text-anchor": "middle" }, label);
  }
  add("text", { x: 2, y: 10 }, "°C");
  add("text", { x: W - 2, y: 10, "text-anchor": "end" }, "%RH");
  add("polyline", { class: "h", points: pts.map(p => `${x(p[0]).toFixed(1)},${yh(p[2]).toFixed(1)}`).join(" ") });
  add("polyline", { class: "t", points: pts.map(p => `${x(p[0]).toFixed(1)},${yt(p[1]).toFixed(1)}`).join(" ") });
  return svg;
}

App.tab({
  id: "status", title: "Status", order: 10,
  render(view) {
    const sensBody = el("div", { class: "stack" });
    const chartBox = el("div", { class: "chart" });
    let span = 1440;
    const seg = el("span", { class: "seg" });
    for (const [m, label] of [[60, "1 h"], [360, "6 h"], [1440, "24 h"]]) {
      const b = el("button", { type: "button", class: m === span ? "on" : "" }, label);
      b.addEventListener("click", () => {
        span = m;
        seg.querySelectorAll("button").forEach(x => x.classList.toggle("on", x === b));
        loadHistory();
      });
      seg.append(b);
    }
    const calT = el("input", { type: "number", step: "0.1", min: "-20", max: "20", name: "t" });
    const calH = el("input", { type: "number", step: "0.1", min: "-30", max: "30", name: "h" });
    const calForm = el("form", { class: "row" },
      el("label", {}, "Temperature offset (°C)", calT),
      el("label", {}, "Humidity offset (%RH)", calH),
      el("button", { type: "submit" }, "Save offsets"));
    calForm.addEventListener("submit", async ev => {
      ev.preventDefault();
      try {
        await App.api("/api/sensors/calibration", { method: "POST",
          body: { temp_offset_c: parseFloat(calT.value || "0"), rh_offset_pct: parseFloat(calH.value || "0") } });
        App.toast("Calibration saved");
        refresh(); loadHistory();
      } catch (e) { App.toast(e.message); }
    });

    const hasSensors = App.has("sensors");
    const sens = !hasSensors ? naCard("Temperature and humidity", "no temperature/humidity sensor") :
      el("section", { class: "card wide" },
      el("h2", {}, "Temperature and humidity", el("small", {}, "SHTC3")),
      sensBody,
      el("div", { class: "row" }, el("span", { class: "muted" }, "History"), seg),
      chartBox,
      el("div", { class: "legend" },
        el("span", {}, el("i", { style: "background:var(--temp)" }), "temperature"),
        el("span", {}, el("i", { style: "background:var(--rh)" }), "humidity")),
      el("p", { class: "muted" }, "The sensor sits next to the ESP32-S3 and reads high; set the offsets once against a reference thermometer."),
      calForm);

    const devBody = el("div"), memBody = el("div"), pwrBody = el("div"), netBody = el("div"), dispBody = el("div");
    const thumb = el("img", { class: App.screenClass(false), alt: "what the screen shows", title: "Screen tab" });
    let thumbKey = "";
    const dispBtn = el("button", { type: "button" }, "Toggle status screen");
    dispBtn.addEventListener("click", async () => {
      try { await App.api("/api/display/status", { method: "POST", body: {} }); App.toast("Display: refresh queued" + App.refreshNote()); refresh(); }
      catch (e) { App.toast(e.message); }
    });
    const rebootBtn = el("button", { type: "button", class: "danger" }, "Reboot");
    rebootBtn.addEventListener("click", async () => {
      if (!confirm("Reboot the device?")) return;
      try { await App.api("/api/reboot", { method: "POST", body: {} }); App.toast("Rebooting…"); }
      catch (e) { App.toast(e.message); }
    });

    const offBtn = el("button", { type: "button", class: "danger" }, "Power off");
    offBtn.addEventListener("click", async () => {
      if (!confirm("Power the device off? It shows a 'Powered off' page, then turns off (on USB it sleeps). Press PWR to turn it on again.")) return;
      try { await App.api("/api/power/off", { method: "POST", body: {} }); App.toast("Powering off (~25 s)…", 8000); }
      catch (e) { App.toast(e.message); }
    });

    view.append(sens,
      card("Device", devBody),
      card("Network", netBody),
      el("section", { class: "card" }, el("h2", {}, "Power"), pwrBody,
        App.has("power_off") ? el("div", { class: "row" }, offBtn) : null),
      card("Memory", memBody),
      el("section", { class: "card" }, el("h2", {}, "Display"), el("a", { href: "#screen" }, thumb), dispBody,
        el("div", { class: "row" }, dispBtn, rebootBtn)));

    let calFilled = false;
    async function refresh() {
      let s;
      try { s = await App.api("/api/status"); } catch (e) { return; }
      const se = s.sensors;
      if (hasSensors && se.available !== false) {
      const age = se.age_s === null ? "" : `${se.age_s} s ago`;
      sensBody.replaceChildren(
        el("div", { class: "big" },
          el("div", {}, se.temperature_c === null ? "—" : se.temperature_c.toFixed(2) + " °C", el("small", {}, "temperature")),
          el("div", {}, se.humidity_pct === null ? "—" : se.humidity_pct.toFixed(1) + " %", el("small", {}, "relative humidity"))),
        el("div", { class: "muted" }, `Status ${se.status}, ${age}; offsets ${se.calibration.temp_offset_c} °C / ${se.calibration.rh_offset_pct} %RH`));
      if (!calFilled) {
        calT.value = se.calibration.temp_offset_c; calH.value = se.calibration.rh_offset_pct; calFilled = true;
      }
      }
      const d = s.device, c = s.chip, t = s.time;
      devBody.replaceChildren(kv([
        ["Board", d.board], ["Chip", `${c.model} ${c.revision}, ${c.cores} cores, ${c.cpu_mhz} MHz`],
        ["Flash / PSRAM", `${c.flash_mb} MB / ${c.psram_mb} MB`], ["MAC", c.mac],
        ["Firmware", d.firmware], ["ESP-IDF", d.idf], ["Built", d.built],
        ["Uptime", fmtDuration(s.uptime_s)],
        ["Local time", t.local ? `${t.local.slice(0, 19).replace("T", " ")} ${t.tz_abbrev} (UTC${t.local.slice(19)})` : "not set"],
        ["UTC", t.utc ? t.utc.replace("T", " ").replace("Z", "") : null],
        ["Time source", t.source + (t.last_sync_local ? `, last NTP sync ${t.last_sync_local.slice(11, 19)}` +
          (t.rtc_drift_s !== undefined ? `, RTC drift ${t.rtc_drift_s} s` : "") : "")],
        ["Time zone", t.tz],
      ]));
      const w = s.wifi;
      netBody.replaceChildren(kv([
        ["Mode", w.mode],
        ["Network", w.station.connected ? w.station.ssid : (w.ap.active ? w.ap.ssid + " (open soft-AP)" : "not connected")],
        ["IP", w.station.connected ? w.station.ip : (w.ap.active ? w.ap.ip : null)],
        ["Signal", w.station.connected ? w.station.rssi + " dBm, channel " + w.station.channel : undefined],
        ["Hostname", w.mdns],
        ["Web", w.urls ? w.urls.web : null], ["MCP", w.urls ? w.urls.mcp : null],
      ]));
      const b = s.battery;
      pwrBody.replaceChildren(kv([
        ["Source", b.usb ? "USB" : "battery"],
        ["Battery", b.present === false ? "none on this board (USB powered)" :
          b.valid ? `${b.percent} % (${(b.mv / 1000).toFixed(3)} V)` : null],
        ["Last reset", s.power ? `${s.power.reset_reason}${s.power.wake_cause !== "none" ? " (wake: " + s.power.wake_cause + ")" : ""}` : undefined],
      ]));
      const m = s.memory;
      memBody.replaceChildren(kv([
        ["Internal free", fmtBytes(m.internal_free)], ["Internal minimum", fmtBytes(m.internal_min)],
        ["Largest internal block", fmtBytes(m.internal_largest)],
        ["PSRAM free", `${fmtBytes(m.psram_free)} of ${fmtBytes(m.psram_total)}`],
      ]));
      const ds = s.display;
      dispBody.replaceChildren(kv([
        ["Screen", ds.screen + (ds.refreshing ? " (refreshing…)" : "")],
        ["Toolbar", ds.toolbar.network === "none" ? "no wifi" : (ds.toolbar.network === "ap" ? "AP " : "") + ds.toolbar.ip],
        ["Image", screenImageText(ds.image)],
        ["Refreshes", ds.refresh_count + (ds.last_refresh_s_ago !== undefined ? `, last ${fmtDuration(ds.last_refresh_s_ago)} ago` : "")],
      ]));
      const im = ds.image || {};
      const key = [ds.screen, ds.refresh_count, ds.refreshing, im.kind, im.path, im.set_at, im.color, im.loading].join("|");
      if (key !== thumbKey) { thumbKey = key; thumb.src = "/api/display/preview?t=" + Date.now(); }
    }
    async function loadHistory() {
      try {
        const h = await App.api(`/api/sensors/history?minutes=${span}&points=240`);
        chartBox.replaceChildren(sensorChart(h));
      } catch (e) { chartBox.replaceChildren(el("p", { class: "err" }, e.message)); }
    }
    App.every(5000, refresh);
    if (hasSensors) App.every(60000, loadHistory);
  },
});
