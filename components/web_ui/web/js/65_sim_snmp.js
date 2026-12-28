// Simulation tab, SNMP section: datasets on /sdcard/snmp (list, upload, enable/writable,
// parse messages, re-index) and the OID browser/editor (paged walk, live edits as an
// overlay, save or discard). REST: /api/sim/snmp/..., uploads through PUT /api/sd/file.
//
// The Simulation tab frame (60_sim.js, App.simSection) belongs to the HTTP simulator; when it
// is not in this build, the same frame is defined here.
"use strict";

if (!App.simSection) {
  App.simSections = App.simSections || [];
  App.simSection = function (def) {
    const i = App.simSections.findIndex(s => s.id === def.id);
    if (i >= 0) App.simSections[i] = def; else App.simSections.push(def);
    App.simSections.sort((a, b) => (a.order || 0) - (b.order || 0));
  };
}
if (!App.tabs.some(t => t.id === "sim" && !t.later)) {
  App.tab({
    id: "sim", title: "Simulation", order: 60,
    render(view) {
      for (const s of App.simSections) {
        view.append(el("h3", { class: "sect wide" }, s.title));
        s.render(view);
      }
    },
  });
}

const SIM_SNMP_TYPES = [["s", "string"], ["x", "hex"], ["i", "integer"], ["u", "gauge32"], ["c", "counter32"],
  ["C", "counter64"], ["t", "timeticks"], ["o", "oid"], ["a", "ipaddress"], ["n", "null"], ["opaque", "opaque (hex)"]];

// State badge of a dataset; "flagged" (named like the read community) and "disabled" win.
function simSnmpState(d) {
  const cls = { ready: "badge ok", indexing: "badge", idle: "badge", error: "badge err", conflict: "badge warn" }[d.state] || "badge";
  const t = d.flagged ? "flagged" : !d.enabled ? "disabled" : d.state;
  return el("span", { class: d.flagged || !d.enabled ? "badge warn" : cls,
    title: d.flagged ? "named like the board's read community: never served" : "" }, t + (d.reindexing ? " …" : ""));
}

App.simSection({
  id: "snmp", order: 10, title: "SNMP datasets",
  render(view) {
    let datasets = [];
    let cur = "";            // dataset shown in the browser
    let next = null;         // paging cursor
    let dsNames = null;      // dataset names shown in the browser's select

    // ---- dataset list ----
    const list = el("div", { class: "list sim-ds" });
    const details = el("div", { class: "sub", hidden: true });
    const file = el("input", { type: "file", accept: ".snmprec,.walk,.json" });
    const upBtn = snmpBtn("Upload", () => upload(), "primary");
    const upNote = el("span", { class: "muted" });
    const dsCard = el("section", { class: "card wide snmp" },
      el("h2", {}, "Datasets", el("small", {}, "/sdcard/snmp: community = file name")),
      el("div", { class: "stack" }, list, details,
        el("p", { class: "muted" },
          "Each <name>.snmprec (snmpsim) or <name>.walk (snmpwalk -On) file is one simulated agent. Query it with ",
          el("span", { class: "mono" }, "snmpwalk -v2c -c <name>"), ", or a v3 user whose view is <name>. ",
          "Files uploaded here, by FTP or MCP are picked up without a reboot."),
        el("div", { class: "row" }, file, upBtn, upNote)));

    async function upload() {
      const f = file.files[0];
      if (!f) { App.toast("Choose a .snmprec, .walk or .json file"); return; }
      if (!/^[A-Za-z0-9._-]{1,32}\.(snmprec|walk|json)$/i.test(f.name)) {
        App.toast("File name must be <name>.snmprec, .walk or .json with name [A-Za-z0-9._-]{1,32}", 6000);
        return;
      }
      upBtn.disabled = true;
      upNote.textContent = `uploading ${fmtBytes(f.size)}…`;
      try {
        const r = await fetch("/api/sd/file?path=" + encodeURIComponent("/snmp/" + f.name), { method: "PUT", body: f });
        if (!r.ok) {
          let m = r.status + " " + r.statusText;
          try { m = (await r.json()).error || m; } catch (e) { /* not JSON */ }
          throw new Error(m);
        }
        upNote.textContent = `${f.name} uploaded; indexing`;
        file.value = "";
        setTimeout(loadList, 800);
      } catch (e) {
        upNote.textContent = "";
        App.toast(e.message, 6000);
      } finally { upBtn.disabled = false; }
    }

    async function configure(name, patch) {
      try { await App.api(`/api/sim/snmp/${encodeURIComponent(name)}/configure`, { method: "POST", body: patch }); }
      catch (e) { App.toast(e.message); }
      loadList();
    }
    async function action(name, act, btn) {
      return snmpDo(btn, () => App.api(`/api/sim/snmp/${encodeURIComponent(name)}/${act}`, { method: "POST", body: {} }));
    }

    function showList() {
      const head = el("div", { class: "list-row head" }, el("span", {}, "Name"), el("span", { class: "opt" }, "Format"),
        el("span", { class: "opt" }, "OIDs"), el("span", {}, "State"), el("span", { class: "opt" }, "Edits"),
        el("span", { class: "opt" }, "On"), el("span", { class: "opt" }, "Write"), el("span", {}, ""));
      const rows = datasets.map(d => {
        const en = el("input", { type: "checkbox", checked: d.enabled, title: "served (enabled)",
          onchange: e => configure(d.name, { enabled: e.target.checked }) });
        const wr = el("input", { type: "checkbox", checked: d.writable, title: "SNMP SET allowed (writable)",
          onchange: e => configure(d.name, { writable: e.target.checked }) });
        const warn = d.errors || d.warnings
          ? el("span", { class: d.errors ? "err" : "warn" }, ` ${d.errors ? d.errors + " err" : ""}${d.errors && d.warnings ? ", " : ""}${d.warnings ? d.warnings + " warn" : ""}`) : "";
        return el("div", { class: "list-row" },
          el("span", { class: "ell", title: d.description || d.name }, el("strong", {}, d.name), warn),
          el("span", { class: "opt" }, d.format), el("span", { class: "opt" }, String(d.oid_count)),
          el("span", {}, simSnmpState(d)),
          el("span", { class: "opt" }, d.overlay_count ? el("span", { class: "warn" }, String(d.overlay_count)) : "0"),
          el("span", { class: "opt" }, en), el("span", { class: "opt" }, wr),
          el("span", { class: "acts" }, snmpBtn("Browse", () => browse(d.name)), snmpBtn("Info", () => info(d.name))));
      });
      list.replaceChildren(head, ...(rows.length ? rows : [el("p", { class: "muted" },
        "No datasets. Upload a .snmprec or .walk file below, or copy one to /snmp by FTP.")]));
      const names = datasets.map(d => d.name).join("/");
      if (names !== dsNames) {   // rebuild the select only when the set changes (it may be open)
        dsNames = names;
        dsSel.replaceChildren(el("option", { value: "" }, "choose a dataset"),
          ...datasets.map(d => el("option", { value: d.name, selected: d.name === cur }, d.name)));
      }
      showEditState();
    }
    async function loadList() {
      try {
        datasets = (await App.api("/api/sim/snmp")).datasets;
        showList();
      } catch (e) { list.replaceChildren(el("p", { class: "err" }, e.message)); }
    }

    async function info(name) {
      try {
        const d = await App.api(`/api/sim/snmp/${encodeURIComponent(name)}`);
        const en = el("input", { type: "checkbox", checked: d.enabled, onchange: e => configure(name, { enabled: e.target.checked }) });
        const wr = el("input", { type: "checkbox", checked: d.writable, onchange: e => configure(name, { writable: e.target.checked }) });
        const lu = el("input", { type: "checkbox", checked: d.live_uptime, onchange: e => configure(name, { live_uptime: e.target.checked }) });
        const desc = snmpInput(d.description, { maxlength: 127 });
        const msgs = d.messages.length ? el("div", { class: "list sim-msgs" },
          el("div", { class: "list-row head" }, el("span", {}, "Line"), el("span", {}, "Level"), el("span", {}, "Message")),
          ...d.messages.map(m => el("div", { class: "list-row" }, el("span", { class: "muted" }, m.line || ""),
            el("span", { class: m.level === "error" ? "err" : "warn" }, m.level), el("span", {}, m.text))))
          : el("p", { class: "muted" }, "No parse messages.");
        const reidx = snmpBtn("Re-index", async () => { if (await action(name, "reindex", reidx)) { App.toast("Re-indexing"); loadList(); } });
        details.replaceChildren(el("div", { class: "stack" },
          el("strong", {}, `${d.name} · ${d.file}`),
          kv([["State", simSnmpState(d)], ["OIDs", `${d.oid_count} (${d.index_mode} index, ${fmtBytes(d.index_bytes)}, built in ${d.index_ms} ms)`],
              ["File", fmtBytes(d.file_size)], ["Duplicates / skipped", `${d.duplicates} / ${d.skipped}`],
              ["Unsaved edits", d.overlay_count], d.both_formats ? ["Note", ".snmprec and .walk both exist: .snmprec is used"] : ["", undefined]]),
          el("div", { class: "row" }, el("label", { class: "check" }, en, "enabled"),
            el("label", { class: "check" }, wr, "writable (SNMP SET)"), el("label", { class: "check" }, lu, "live sysUpTime.0")),
          snmpRow("Description", el("div", { class: "row" }, desc,
            snmpBtn("Save description", () => configure(name, { description: desc.value }), "primary"))),
          msgs,
          snmpActions(snmpBtn("Close", () => { details.hidden = true; }), reidx)));
        details.hidden = false;
      } catch (e) { App.toast(e.message); }
    }

    // ---- OID browser ----
    const dsSel = el("select", { onchange: () => browse(dsSel.value) });
    const prefix = snmpInput("", { placeholder: "subtree, e.g. 1.3.6.1.2.1.2 (empty = all)", class: "mono" });
    const max = el("select", {}, snmpOpts(["50", "100", "250", "500"], "100"));
    const goBtn = snmpBtn("Walk", () => walk(true), "primary");
    const editState = el("div", { class: "row" });
    const oids = el("div", { class: "list sim-oids" });
    const moreBtn = snmpBtn("More", () => walk(false));
    moreBtn.hidden = true;
    const eOid = snmpInput("", { placeholder: "1.3.6.1.2.1.1.5.0", class: "mono" });
    const eType = el("select", {}, snmpOpts(SIM_SNMP_TYPES, "s"));
    const eVal = snmpInput("", { placeholder: "value" });
    const eSet = snmpBtn("Set", () => setOid(), "primary");
    const editor = el("div", { class: "sub" }, el("div", { class: "stack" },
      el("div", { class: "stack" }, snmpRow("OID", eOid), el("div", { class: "row" }, snmpRow("Type", eType), snmpRow("Value", eVal))),
      el("p", { class: "muted" }, "Set, add or delete OIDs as live edits (RAM overlay): they apply at once and are kept until Save or Discard (lost on reboot)."),
      snmpActions(snmpBtn("Clear", () => { eOid.value = eVal.value = ""; }), eSet)));
    const brCard = el("section", { class: "card wide snmp" },
      el("h2", {}, "OID browser", el("small", {}, "values read from the card")),
      el("div", { class: "stack" },
        el("div", { class: "stack" }, snmpRow("Dataset", dsSel),
          snmpRow("Subtree and page size", el("div", { class: "row" }, prefix, max, goBtn))),
        editState, editor, oids, snmpActions(moreBtn)));

    function showEditState() {
      const d = datasets.find(x => x.name === cur);
      if (!d) { editState.replaceChildren(); return; }
      const save = snmpBtn("Save to file", async () => {
        if (await action(cur, "save", save)) { App.toast("Saved"); loadList(); walk(true); }
      }, "primary");
      const discard = snmpBtn("Discard", async () => {
        if (!confirm(`Drop ${d.overlay_count} unsaved edit(s) of ${cur}?`)) return;
        if (await action(cur, "discard", discard)) { App.toast("Discarded"); loadList(); walk(true); }
      }, "danger");
      save.disabled = discard.disabled = !d.overlay_count && !d.conflict;
      editState.replaceChildren(simSnmpState(d),
        el("span", { class: "muted" }, `${d.oid_count} OIDs · ${d.overlay_count} unsaved edit(s)`),
        d.conflict ? el("span", { class: "warn" }, "The file changed on the card while edits were pending: Save merges them into the new file, Discard keeps the file.") : "",
        save, discard);
    }

    function browse(name) {
      cur = name;
      dsSel.value = name;
      showEditState();
      oids.replaceChildren();
      moreBtn.hidden = true;
      if (name) walk(true);
    }

    async function walk(first) {
      if (!cur) { App.toast("Choose a dataset"); return; }
      const q = new URLSearchParams({ max: max.value });
      const p = prefix.value.trim().replace(/^\./, "");
      if (p) q.set("prefix", p);
      if (!first && next) q.set("oid", next);
      try {
        const r = await App.api(`/api/sim/snmp/${encodeURIComponent(cur)}/walk?${q}`);
        if (first) oids.replaceChildren(el("div", { class: "list-row head" }, el("span", {}, "OID"),
          el("span", { class: "opt" }, "Type"), el("span", {}, "Value"), el("span", {}, "")));
        for (const o of r.oids) {
          oids.append(el("div", { class: "list-row" + (o.edited ? " edited" : "") },
            el("span", { class: "mono ell", title: o.oid }, o.oid),
            el("span", { class: "opt ell muted" }, o.type),
            el("span", { class: "ell", title: o.value }, o.value),
            el("span", { class: "acts" },
              snmpBtn("Edit", () => {
                eOid.value = o.oid; eType.value = o.edit_type || "s"; eVal.value = o.value;
                eVal.focus();
              }),
              snmpBtn("Delete", e => delOid(o.oid, e.target), "danger"))));
        }
        if (first && !r.oids.length) oids.append(el("p", { class: "muted" }, "No OIDs here."));
        next = r.next || null;
        moreBtn.hidden = !r.more;
      } catch (e) { App.toast(e.message, 6000); }
    }

    async function setOid() {
      if (!cur) { App.toast("Choose a dataset"); return; }
      let v = eVal.value;
      if (eType.value === "x" || eType.value === "opaque") v = v.replace(/[\s:]/g, "");
      const r = await snmpDo(eSet, () => App.api(`/api/sim/snmp/${encodeURIComponent(cur)}/set`,
        { method: "POST", body: { oid: eOid.value.trim().replace(/^\./, ""), type: eType.value, value: v } }));
      if (r) { App.toast("Set (unsaved)"); loadList(); walk(true); }
    }
    async function delOid(oid, btn) {
      if (!confirm(`Delete ${oid} from ${cur}? (live edit until saved)`)) return;
      const r = await snmpDo(btn, () => App.api(`/api/sim/snmp/${encodeURIComponent(cur)}/delete`,
        { method: "POST", body: { oid } }));
      if (r) { App.toast("Deleted (unsaved)"); loadList(); walk(true); }
    }

    view.append(dsCard, brCard);
    loadList();
    App.timers.push(setInterval(loadList, 5000));
  },
});
