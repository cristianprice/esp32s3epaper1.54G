// Audio tab (PLAN section 9): recorder with timer and level meter, now-playing bar (pause,
// resume, stop, volume), live listen (WebSocket /api/audio/live, 16 kHz s16 mono, played
// through WebAudio with ~200 ms of jitter buffer), recordings in /recordings (play on the
// device or in the browser, download, rename, delete) and the alert beep settings.
// State comes from GET /api/audio every 200 ms while the tab is open.
// Boards without audio (App.has("audio") false, e.g. the GEEK) get a naCard() instead.
"use strict";

const AU_LIVE_RATE = 16000;
const AU_TARGET_MS = 200;      // jitter buffer we aim for
const AU_MAX_MS = 600;         // above this, old audio is dropped to get back to the target
const AU_ALERTS = [
  ["mcp_command", "MCP command received"], ["battery_20", "Battery at 20 %"], ["battery_10", "Battery at 10 %"],
  ["sd_inserted", "SD card inserted"], ["sd_removed", "SD card removed"], ["wifi_connected", "Wi-Fi connected"],
  ["wifi_lost", "Wi-Fi lost"], ["trap_sent", "Simulated trap sent"],
];

// POST/GET returning JSON; errors carry .status so a 409 "busy" can offer force.
async function auApi(path, body) {
  const init = body === undefined ? {} : { method: "POST", headers: { "Content-Type": "application/json" }, body: JSON.stringify(body) };
  const r = await fetch(path, init);
  let d = null;
  try { d = await r.json(); } catch (e) { /* empty */ }
  if (!r.ok) {
    const err = new Error((d && d.error) || (r.status + " " + r.statusText));
    err.status = r.status;
    throw err;
  }
  return d;
}

// Runs fn(force); on 409 asks whether to stop what is running and retries with force.
async function auForce(what, fn) {
  try { return await fn(false); } catch (e) {
    if (e.status === 409 && confirm(`${e.message}\n\nStop it and ${what}?`)) {
      try { return await fn(true); } catch (e2) { App.toast(e2.message, 6000); }
    } else App.toast(e.message, 6000);
  }
  return null;
}

function auTime(ms) {
  const s = Math.max(0, Math.floor(ms / 1000));
  return Math.floor(s / 60) + ":" + String(s % 60).padStart(2, "0");
}

// dBFS of int16 samples -> 0..100 (-60..0 dB), like the device meter.
function auLevel(pcm) {
  let sum = 0;
  for (let i = 0; i < pcm.length; i++) sum += pcm[i] * pcm[i];
  const rms = Math.sqrt(sum / Math.max(1, pcm.length)) / 32768;
  const db = rms > 0 ? 20 * Math.log10(rms) : -96;
  return Math.max(0, Math.min(100, Math.round((db + 60) * 100 / 60)));
}

function auMeter() {
  const bar = el("i");
  return { node: el("div", { class: "meter au-meter" }, bar), set(v) { bar.style.width = Math.max(0, Math.min(100, v)) + "%"; } };
}

// Jitter buffer + player. Uses an AudioWorklet where the page is a secure context (https,
// localhost) and a ScriptProcessor otherwise (plain http://<device>:8080, the usual case).
// The context runs at 16 kHz when the browser allows it; otherwise samples are resampled
// linearly to the context rate here.
const AU_WORKLET = `
class AuSink extends AudioWorkletProcessor {
  constructor(o) {
    super();
    const p = o.processorOptions;
    this.buf = new Float32Array(p.size); this.r = 0; this.w = 0; this.n = 0;
    this.target = p.target; this.max = p.max; this.primed = false; this.under = 0;
    this.port.onmessage = e => this.push(e.data);
  }
  push(d) {
    for (let i = 0; i < d.length; i++) {
      if (this.n === this.buf.length) { this.r = (this.r + 1) % this.buf.length; this.n--; }
      this.buf[this.w] = d[i]; this.w = (this.w + 1) % this.buf.length; this.n++;
    }
    if (this.n > this.max) { const k = this.n - this.target; this.r = (this.r + k) % this.buf.length; this.n -= k; }
  }
  process(inputs, outputs) {
    const out = outputs[0][0];
    if (!this.primed && this.n >= this.target) this.primed = true;
    for (let i = 0; i < out.length; i++) {
      if (this.primed && this.n > 0) { out[i] = this.buf[this.r]; this.r = (this.r + 1) % this.buf.length; this.n--; }
      else { out[i] = 0; if (this.primed) { this.primed = false; this.under++; } }
    }
    this.port.postMessage(this.n);
    return true;
  }
}
registerProcessor("au-sink", AuSink);`;

class AuPlayer {
  async start() {
    try { this.ctx = new AudioContext({ sampleRate: AU_LIVE_RATE, latencyHint: "interactive" }); }
    catch (e) { this.ctx = new AudioContext({ latencyHint: "interactive" }); }
    this.rate = this.ctx.sampleRate;
    this.step = AU_LIVE_RATE / this.rate;   // input samples per output sample
    this.pos = 0; this.last = 0;
    this.target = Math.round(this.rate * AU_TARGET_MS / 1000);
    this.max = Math.round(this.rate * AU_MAX_MS / 1000);
    this.buffered = 0; this.underruns = 0;
    if (this.ctx.audioWorklet && window.isSecureContext) {
      try {
        const url = URL.createObjectURL(new Blob([AU_WORKLET], { type: "application/javascript" }));
        await this.ctx.audioWorklet.addModule(url);
        URL.revokeObjectURL(url);
        this.node = new AudioWorkletNode(this.ctx, "au-sink", { numberOfInputs: 0, outputChannelCount: [1],
          processorOptions: { size: this.rate * 2, target: this.target, max: this.max } });
        this.node.port.onmessage = e => { this.buffered = e.data; };
        this.kind = "AudioWorklet";
      } catch (e) { this.node = null; }
    }
    if (!this.node) {
      this.buf = new Float32Array(this.rate * 2); this.r = 0; this.w = 0; this.n = 0; this.primed = false;
      this.node = this.ctx.createScriptProcessor(1024, 1, 1);
      this.node.onaudioprocess = e => this.pull(e.outputBuffer.getChannelData(0));
      this.kind = "ScriptProcessor";
    }
    this.node.connect(this.ctx.destination);
    if (this.ctx.state === "suspended") this.ctx.resume().catch(() => {});   // resolves only after a user gesture
  }
  // int16 PCM at 16 kHz -> float at the context rate.
  push(pcm) {
    let out;
    if (this.step === 1) {
      out = new Float32Array(pcm.length);
      for (let i = 0; i < pcm.length; i++) out[i] = pcm[i] / 32768;
    } else {
      const n = Math.ceil((pcm.length - this.pos) / this.step);   // every x < pcm.length
      out = new Float32Array(Math.max(0, n));
      for (let i = 0; i < out.length; i++) {
        const x = this.pos + i * this.step, k = Math.floor(x), f = x - k;
        const a = k === 0 ? this.last : pcm[k - 1], b = pcm[k];   // pcm[-1] = last sample of the previous block
        out[i] = (a + (b - a) * f) / 32768;
      }
      this.pos = this.pos + out.length * this.step - pcm.length;
      this.last = pcm[pcm.length - 1];
    }
    if (this.kind === "AudioWorklet") { this.node.port.postMessage(out, [out.buffer]); return; }
    const size = this.buf.length;
    for (let i = 0; i < out.length; i++) {
      if (this.n === size) { this.r = (this.r + 1) % size; this.n--; }
      this.buf[this.w] = out[i]; this.w = (this.w + 1) % size; this.n++;
    }
    if (this.n > this.max) { const k = this.n - this.target; this.r = (this.r + k) % size; this.n -= k; }
    this.buffered = this.n;
  }
  // ScriptProcessor callback: same buffer logic as AuSink.process (prime to target, count underruns).
  pull(out) {
    if (!this.primed && this.n >= this.target) this.primed = true;
    for (let i = 0; i < out.length; i++) {
      if (this.primed && this.n > 0) { out[i] = this.buf[this.r]; this.r = (this.r + 1) % this.buf.length; this.n--; }
      else { out[i] = 0; if (this.primed) { this.primed = false; this.underruns++; } }
    }
    this.buffered = this.n;
  }
  bufferedMs() { return Math.round(this.buffered * 1000 / this.rate); }
  stop() {
    try { this.node && this.node.disconnect(); } catch (e) { /* gone */ }
    try { this.ctx && this.ctx.close(); } catch (e) { /* gone */ }
    this.node = null; this.ctx = null;
  }
}

App.tab({
  id: "audio", title: "Audio", order: 50,
  render(view) {
    if (!App.has("audio")) {
      view.append(naCard("Audio", "no audio codec, speaker or microphone (recording, playback, live listen, " +
        "beeps and alerts are off; /api/audio answers 501 and the MCP audio_* tools an error)"));
      return;
    }
    // Cards flow in CSS columns (masonry, main[data-tab=audio] in app.css, set by the core);
    // the recordings list is a wide card spanning every column below them.
    let st = null, prevMode = "", live = null, alertsShown = false, volDragging = false, volTimer = 0;

    // ---- recorder ----
    const rateSel = el("select", {}, [[8000, "8 kHz"], [16000, "16 kHz"], [22050, "22.05 kHz"], [44100, "44.1 kHz"]]
      .map(([v, t]) => el("option", { value: v, selected: v === 16000 }, t)));
    const maxIn = el("input", { type: "number", min: 0, max: 86400, placeholder: "off" });
    const gainSel = el("select", {}, [0, 6, 12, 18, 24, 30, 36, 42].map(g => el("option", { value: g }, g + " dB")));
    const recBtn = el("button", { type: "button", class: "primary" }, "● Record");
    const recTime = el("div", { class: "au-time" }, "0:00");
    const recInfo = el("div", { class: "muted au-ellipsis" }, "Idle");
    const recMeter = auMeter();
    const recErr = el("div", { class: "err au-ellipsis", hidden: true });
    gainSel.addEventListener("change", async () => {
      try { await auApi("/api/audio/mic_gain", { gain: Number(gainSel.value) }); } catch (e) { App.toast(e.message); }
    });
    recBtn.addEventListener("click", async () => {
      recBtn.disabled = true;
      if (st && st.mode === "recording") {
        try {
          const r = await auApi("/api/audio/stop", {});
          if (r.recording) App.toast(`Saved ${r.recording.path} (${auTime(r.recording.duration_ms)}, ${fmtBytes(r.recording.size)})`, 5000);
        } catch (e) { App.toast(e.message); }
      } else {
        const body = { rate: Number(rateSel.value) };
        if (maxIn.value) body.max_seconds = Number(maxIn.value);
        await auForce("record", force => auApi("/api/audio/record", Object.assign({ force }, body)));
      }
      recBtn.disabled = false;
      poll();
    });
    view.append(el("section", { class: "card au" }, el("h2", {}, "Recorder", el("small", {}, "/sdcard/recordings")),
      el("div", { class: "stack" },
        el("div", { class: "row" },
          el("label", {}, "Rate", rateSel),
          el("label", { class: "au-narrow" }, "Stop after (s)", maxIn),
          el("label", {}, "Mic gain", gainSel)),
        el("div", { class: "row au-status" }, recTime, recInfo),
        recMeter.node, recErr,
        el("div", { class: "actions" }, recBtn))));

    // ---- now playing ----
    const npPath = el("div", { class: "au-ellipsis au-path" }, "Nothing playing");
    const npTime = el("span", { class: "muted au-num" }, "");
    const npProg = auMeter();
    const pauseBtn = el("button", { type: "button", disabled: true }, "❚❚ Pause");
    const stopBtn = el("button", { type: "button", disabled: true }, "■ Stop");
    const vol = el("input", { type: "range", min: 0, max: 100, step: 1, class: "au-range" });
    const volVal = el("span", { class: "au-num" }, "");
    pauseBtn.addEventListener("click", async () => {
      try { await auApi(st && st.mode === "paused" ? "/api/audio/resume" : "/api/audio/pause", {}); } catch (e) { App.toast(e.message); }
      poll();
    });
    stopBtn.addEventListener("click", async () => {
      try { await auApi("/api/audio/stop", {}); } catch (e) { App.toast(e.message); }
      poll();
    });
    vol.addEventListener("pointerdown", () => { volDragging = true; });
    vol.addEventListener("change", () => { volDragging = false; });
    vol.addEventListener("input", () => {
      volVal.textContent = vol.value;
      clearTimeout(volTimer);
      volTimer = setTimeout(() => auApi("/api/audio/volume", { volume: Number(vol.value) }).catch(e => App.toast(e.message)), 200);
    });
    view.append(el("section", { class: "card au" }, el("h2", {}, "Now playing"),
      el("div", { class: "stack" },
        el("div", { class: "row au-status" }, npPath, npTime),
        npProg.node,
        el("label", {}, "Volume", el("div", { class: "row au-vol" }, vol, volVal)),
        el("div", { class: "actions" }, pauseBtn, stopBtn))));

    // ---- live listen ----
    const liveBtn = el("button", { type: "button", class: "primary" }, "🎧 Listen");
    const liveInfo = el("div", { class: "muted" }, "Hear the microphone in this browser (about 0.3 s behind).");
    const liveMeter = auMeter();
    liveBtn.addEventListener("click", () => (live ? stopLive() : startLive(false)));
    view.append(el("section", { class: "card au" }, el("h2", {}, "Live listen", el("small", {}, "16 kHz mono")),
      el("div", { class: "stack" }, liveInfo, liveMeter.node, el("div", { class: "actions" }, liveBtn))));

    // ---- alerts ----
    const alertBox = el("div", { class: "au-alerts" });
    const lvl = el("input", { type: "range", min: -40, max: 6, step: 1, class: "au-range" });
    const lvlVal = el("span", { class: "au-num" }, "");
    const patSel = el("select", {}, ["single", "double", "rising", "falling"].map(p => el("option", { value: p }, p)));
    const testBtn = el("button", { type: "button" }, "♪ Test beep");
    const checks = {};
    for (const [id, label] of AU_ALERTS) {
      const c = el("input", { type: "checkbox" });
      c.addEventListener("change", () => saveAlerts({ events: { [id]: c.checked } }));
      checks[id] = c;
      alertBox.append(el("label", { class: "check" }, c, label));
    }
    lvl.addEventListener("input", () => { lvlVal.textContent = lvl.value + " dB"; });
    lvl.addEventListener("change", () => saveAlerts({ beep_level_db: Number(lvl.value) }));
    testBtn.addEventListener("click", async () => {
      try { await auApi("/api/audio/beep", { pattern: patSel.value }); } catch (e) { App.toast(e.message); }
    });
    async function saveAlerts(patch) {
      try { showAlerts(await auApi("/api/audio/alerts", patch)); } catch (e) { App.toast(e.message); }
    }
    function showAlerts(a) {
      for (const [id] of AU_ALERTS) checks[id].checked = !!a.events[id];
      lvl.value = a.beep_level_db;
      lvlVal.textContent = a.beep_level_db + " dB";
    }
    view.append(el("section", { class: "card au" }, el("h2", {}, "Alert beeps"),
      el("div", { class: "stack" }, alertBox,
        el("label", {}, "Beep level (relative to the volume)", el("div", { class: "row au-vol" }, lvl, lvlVal)),
        el("label", {}, "Test pattern", el("div", { class: "row" }, patSel, testBtn)),
        el("p", { class: "muted" }, "Beeps are skipped while recording or listening."))));

    // ---- recordings ----
    const list = el("div", { class: "au-list" });
    const player = el("audio", { controls: true, preload: "none", class: "au-player", hidden: true });
    const refreshBtn = el("button", { type: "button" }, "Refresh");
    refreshBtn.addEventListener("click", () => loadList());
    view.append(el("section", { class: "card wide au" }, el("h2", {}, "Recordings", el("small", {}, "/recordings")),
      el("div", { class: "stack" }, list, player, el("div", { class: "actions" }, refreshBtn))));

    async function loadList() {
      let d;
      try { d = await auApi("/api/audio/recordings"); } catch (e) { list.replaceChildren(el("p", { class: "err" }, e.message)); return; }
      const recs = d.recordings.sort((a, b) => b.mtime - a.mtime || b.name.localeCompare(a.name));
      if (!recs.length) { list.replaceChildren(el("p", { class: "muted" }, "No recordings yet.")); return; }
      list.replaceChildren(el("div", { class: "au-rec au-head" }, el("span", {}, "Name"), el("span", { class: "au-num" }, "Length"),
        el("span", { class: "au-num au-size" }, "Size"), el("span", { class: "au-date" }, "Modified"), el("span", {})),
      ...recs.map(f => {
        const acts = el("span", { class: "acts" },
          el("button", { type: "button", class: "ico", title: "Play on the device", disabled: f.recording, onclick: () => playOnDevice(f.path) }, "▶"),
          el("button", { type: "button", class: "ico", title: "Play in this browser", onclick: () => playHere(f.path) }, "🎧"),
          el("a", { class: "ico", href: sdFileUrl(f.path, "&download=1"), title: "Download" }, "⤓"),
          el("button", { type: "button", class: "ico", title: "Rename", disabled: f.recording, onclick: () => rename(f) }, "✎"),
          el("button", { type: "button", class: "ico danger", title: "Delete", disabled: f.recording, onclick: () => del(f) }, "✕"));
        return el("div", { class: "au-rec" },
          el("span", { class: "au-ellipsis", title: f.name }, f.recording ? "● " + f.name : f.name),
          el("span", { class: "au-num" }, f.duration_ms !== undefined ? auTime(f.duration_ms) : "—"),
          el("span", { class: "au-num au-size" }, fmtBytes(f.size)),
          el("span", { class: "au-date muted" }, f.modified ? f.modified.slice(0, 16).replace("T", " ") : ""),
          acts);
      }));
      if (d.truncated) list.append(el("p", { class: "muted" }, `Showing ${recs.length} of ${d.total}.`));
    }
    async function playOnDevice(path) {
      await auForce("play it", force => auApi("/api/audio/play", { path, force }));
      poll();
    }
    function playHere(path) {
      player.hidden = false;
      player.src = sdFileUrl(path);
      player.play().catch(e => App.toast(e.message));
    }
    async function rename(f) {
      const to = prompt("New name", f.name);
      if (!to || to === f.name) return;
      const dest = to.startsWith("/") ? to : "/recordings/" + to;
      try { await auApi("/api/sd/move", { from: f.path, to: dest }); } catch (e) { App.toast(e.message); }
      loadList();
    }
    async function del(f) {
      if (!confirm(`Delete ${f.path}?`)) return;
      try {
        const r = await fetch(sdFileUrl(f.path), { method: "DELETE" });
        if (!r.ok) throw new Error(((await r.json().catch(() => null)) || {}).error || r.statusText);
      } catch (e) { App.toast(e.message); }
      loadList();
    }

    // ---- live listen ----
    async function startLive(force) {
      const p = new AuPlayer();
      try { await p.start(); } catch (e) { App.toast("WebAudio: " + e.message); return; }
      const proto = location.protocol === "https:" ? "wss:" : "ws:";
      const ws = new WebSocket(`${proto}//${location.host}/api/audio/live${force ? "?force=1" : ""}`);
      ws.binaryType = "arraybuffer";
      live = { ws, p, t0: performance.now(), samples: 0, msgs: 0, level: 0, error: null };
      liveBtn.textContent = "■ Stop listening";
      ws.onmessage = e => {
        if (!live || live.ws !== ws) return;
        if (typeof e.data === "string") {
          try { live.error = JSON.parse(e.data).error; } catch (x) { live.error = e.data; }
          return;
        }
        const pcm = new Int16Array(e.data, 0, e.data.byteLength >> 1);
        live.samples += pcm.length;
        live.msgs++;
        live.level = auLevel(pcm);
        p.push(pcm);
      };
      ws.onclose = () => {
        if (!live || live.ws !== ws) return;
        const err = live.error;
        stopLive();
        if (err === "busy" && confirm("The microphone is busy (playback or another listener). Take over?")) startLive(true);
        else if (err) App.toast("Live listen: " + err);
      };
    }
    function stopLive() {
      if (!live) return;
      const l = live;
      live = null;
      try { l.ws.close(); } catch (e) { /* closed */ }
      l.p.stop();
      liveBtn.textContent = "🎧 Listen";
      liveMeter.set(0);
      liveInfo.textContent = "Stopped.";
    }
    function showLive() {
      if (!live) return;
      const secs = (performance.now() - live.t0) / 1000;
      liveMeter.set(live.level);
      if (live.ws.readyState === WebSocket.CONNECTING) { liveInfo.textContent = "Connecting…"; return; }
      const rate = secs > 1 ? Math.round(live.samples / secs) : 0;
      liveInfo.textContent = `${live.p.kind} · buffer ${live.p.bufferedMs()} ms · ${rate} samples/s` +
        (st ? ` · dropped on device ${st.live_dropped}` : "") + (live.p.underruns ? ` · gaps ${live.p.underruns}` : "");
    }

    // ---- state ----
    function show(s) {
      st = s;
      const rec = s.mode === "recording", playing = s.mode === "playing" || s.mode === "paused";
      recBtn.textContent = rec ? "■ Stop" : "● Record";
      recBtn.className = rec ? "danger" : "primary";
      if (rec) {
        recTime.textContent = auTime(s.elapsed_ms) + (s.duration_ms ? " / " + auTime(s.duration_ms) : "");
        recInfo.textContent = `${s.path} · ${s.rate / 1000} kHz · ${fmtBytes(s.bytes)}` + (s.overruns ? ` · lost blocks ${s.overruns}` : "");
        recMeter.set(s.level);
      } else {
        recTime.textContent = s.last_recording ? auTime(s.last_recording.duration_ms) : "0:00";
        recInfo.textContent = s.mode === "monitoring" ? "Monitoring (live listen)" : s.last_recording ? "Last: " + s.last_recording.path : "Idle";
        recMeter.set(s.mode === "monitoring" ? s.level : 0);
      }
      if (document.activeElement !== gainSel) gainSel.value = String(Math.round(s.mic_gain_db / 6) * 6);
      recErr.hidden = !s.last_error;
      recErr.textContent = s.last_error ? "Last error: " + s.last_error : "";

      npPath.textContent = playing ? (s.path || `${s.format.toUpperCase()} sent over MCP`) : "Nothing playing";
      npPath.title = npPath.textContent;
      npTime.textContent = playing ? auTime(s.elapsed_ms) + (s.duration_ms ? " / " + auTime(s.duration_ms) : "") +
        ` · ${s.format} ${s.src_rate / 1000} kHz` + (s.src_channels > 1 ? " stereo" : "") + (s.underruns ? ` · gaps ${s.underruns}` : "") : "";
      npProg.set(playing && s.duration_ms ? s.elapsed_ms * 100 / s.duration_ms : 0);
      stopBtn.disabled = s.mode === "idle";
      pauseBtn.disabled = !playing;
      pauseBtn.textContent = s.mode === "paused" ? "▶ Resume" : "❚❚ Pause";
      if (!volDragging && document.activeElement !== vol) { vol.value = s.volume; volVal.textContent = s.volume; }
      if (!alertsShown && s.alerts) { showAlerts(s.alerts); alertsShown = true; }
      if (prevMode === "recording" && !rec) loadList();
      prevMode = s.mode;
      showLive();
    }
    // One request at a time: a slow device must not pile up connections (it has 7 sockets).
    let polling = false;
    async function poll() {
      polling = true;
      try { show(await auApi("/api/audio")); } catch (e) { recInfo.textContent = e.message; }
      polling = false;
    }

    this._leave = () => {
      stopLive();
      player.pause();
      player.removeAttribute("src");
      player.load();                       // drops the stream (it holds one of the device's 2 transfer workers)
      clearTimeout(volTimer);
    };
    App.every(200, () => { if (!polling) poll(); });
    loadList();
  },
  leave() { if (this._leave) this._leave(); this._leave = null; },
});
