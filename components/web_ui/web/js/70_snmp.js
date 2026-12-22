// SNMP tab: the board's own agent (UDP 161). Versions, read community, enterprise OID, engine,
// system strings, ifAlias, entity aliases and asset IDs (all set here; the agent is read-only
// over SNMP), v3 users (passwords are write-only and never shown), a send-trap form and the
// agent counters. REST: /api/snmp, /api/snmp/users, /api/snmp/engine, /api/snmp/trap.
"use strict";

const SNMP_STD_TRAPS = ["coldStart", "warmStart", "linkDown", "linkUp", "authenticationFailure"];
const SNMP_VB_TYPES = [["", "live value"], ["s", "string"], ["i", "integer"], ["u", "gauge32"], ["c", "counter32"],
  ["C", "counter64"], ["t", "timeticks"], ["x", "hex"], ["o", "oid"], ["a", "ipaddress"], ["n", "null"]];

App.tab({
  id: "snmp", title: "SNMP", order: 70,
  render(view) {
    const S = { cfg: null, users: [], datasets: [] };

    // ---- agent ----
    const v2c = el("input", { type: "checkbox" }), v3 = el("input", { type: "checkbox" });
    const v1 = el("input", { type: "checkbox", disabled: true });
    const community = snmpInput("", { maxlength: 32, autocomplete: "off" });
    const entOid = snmpInput("", { maxlength: 63 });
    const sysObj = el("span", { class: "muted mono wrap" });
    const agentSave = snmpBtn("Save", () => snmpDo(agentSave, async () => {
      await post({ versions: { v2c: v2c.checked, v3: v3.checked }, community: community.value.trim(),
                   enterprise_oid: entOid.value.trim() });
      App.toast("Agent settings saved");
    }), "primary");
    const agentCard = el("section", { class: "card snmp" }, el("h2", {}, "Agent", el("small", {}, "UDP 161, read-only")),
      el("div", { class: "stack" },
        el("div", { class: "stack" },
          snmpRow("Versions", el("div", { class: "row" },
            el("label", { class: "check", title: "v1 is always off" }, v1, "v1"),
            el("label", { class: "check" }, v2c, "v2c"), el("label", { class: "check" }, v3, "v3"))),
          snmpRow("Read community", community),
          snmpRow("Enterprise OID", entOid),
          snmpRow("sysObjectID", sysObj)),
        el("p", { class: "muted" }, "Other communities select a simulated dataset of that name (Simulation tab)."),
        snmpActions(agentSave)));

    // ---- system ----
    const sysDescr = el("span", { class: "muted" });
    const sysName = snmpInput("", { maxlength: 255 }), sysContact = snmpInput("", { maxlength: 255 });
    const sysLocation = snmpInput("", { maxlength: 255 });
    const sysSave = snmpBtn("Save", () => snmpDo(sysSave, async () => {
      await post({ sys_name: sysName.value, sys_contact: sysContact.value, sys_location: sysLocation.value });
      App.toast("System strings saved");
    }), "primary");
    const sysCard = el("section", { class: "card snmp" }, el("h2", {}, "System", el("small", {}, "MIB-II system group")),
      el("div", { class: "stack" },
        el("div", { class: "stack" },
          snmpRow("sysDescr", sysDescr), snmpRow("sysName", sysName),
          snmpRow("sysContact", sysContact), snmpRow("sysLocation", sysLocation)),
        snmpActions(sysSave)));

    // ---- engine ----
    const engInfo = el("div");
    const engId = snmpInput("", { maxlength: 64, placeholder: "automatic (80 00 <enterprise> 03 <MAC>)", class: "mono" });
    const engSave = snmpBtn("Save", () => {
      const v = engId.value.trim().replace(/[\s:]/g, "");
      if (!confirm("Changing the engine ID invalidates the keys of every v3 user with authentication: they get " +
                   "\"needs password\" and stop working until new passwords are set. Continue?")) return;
      snmpDo(engSave, async () => { await post({ engine_id: v }); App.toast("Engine ID saved"); });
    }, "primary");
    const engCard = el("section", { class: "card snmp" }, el("h2", {}, "SNMPv3 engine", el("small", {}, "USM")),
      el("div", { class: "stack" }, engInfo,
        snmpRow("Configured ID (hex, empty = automatic)", el("div", { class: "row" }, engId, engSave))));

    // ---- interfaces ----
    const ifAlias = [snmpInput("", { maxlength: 64 }), snmpInput("", { maxlength: 64 })];
    const ifSave = snmpBtn("Save", () => snmpDo(ifSave, async () => {
      await post({ interfaces: [{ if_index: 1, alias: ifAlias[0].value }, { if_index: 2, alias: ifAlias[1].value }] });
      App.toast("ifAlias saved");
    }), "primary");
    const ifCard = el("section", { class: "card snmp" }, el("h2", {}, "Interfaces", el("small", {}, "IF-MIB ifAlias")),
      el("div", { class: "stack" },
        el("div", { class: "stack" },
          snmpRow("wlan0 (ifIndex 1)", ifAlias[0]), snmpRow("ap0 (ifIndex 2)", ifAlias[1])),
        snmpActions(ifSave)));

    // ---- entities ----
    const entList = el("div", { class: "list snmp-ents" });
    let entInputs = [];
    const entSave = snmpBtn("Save changes", () => snmpDo(entSave, async () => {
      const changed = entInputs.filter(x => x.alias.value !== x.e.alias || x.asset.value !== x.e.asset_id)
        .map(x => ({ index: x.e.index, alias: x.alias.value, asset_id: x.asset.value }));
      if (!changed.length) { App.toast("Nothing changed"); return; }
      await post({ entities: changed });
      App.toast(`${changed.length} entit${changed.length === 1 ? "y" : "ies"} saved`);
    }), "primary");
    const entCard = el("section", { class: "card wide snmp" },
      el("h2", {}, "Entities", el("small", {}, "ENTITY-MIB entPhysicalAlias / entPhysicalAssetID")),
      el("div", { class: "stack" }, entList, snmpActions(entSave)));

    // ---- users ----
    const userList = el("div", { class: "list snmp-users" });
    const userForm = el("div", { class: "sub", hidden: true });
    const dsList = el("datalist", { id: "snmp-views" });
    const addUserBtn = snmpBtn("Add user", () => openUserForm("add"));
    const usersCard = el("section", { class: "card wide snmp" },
      el("h2", {}, "SNMPv3 users", el("small", {}, "up to 8; passwords are never shown")),
      el("div", { class: "stack" }, userList, userForm, snmpActions(addUserBtn)), dsList);

    function openUserForm(mode, u) {
      u = u || { name: "", auth: "sha", priv: "aes", access: "ro", view: "device" };
      const name = snmpInput(u.name, { maxlength: 32, autocomplete: "off", readonly: mode !== "add" });
      const auth = el("select", {}, snmpOpts([["none", "none"], ["md5", "MD5"], ["sha", "SHA"]], u.auth));
      const priv = el("select", {}, snmpOpts([["none", "none"], ["des", "DES"], ["aes", "AES-128"]], u.priv));
      const pwAttrs = { type: "password", minlength: 8, maxlength: 64, autocomplete: "new-password" };
      const keep = mode === "add" ? "8 to 64 characters" : "empty = keep the current key";
      const authPass = el("input", Object.assign({ placeholder: keep }, pwAttrs));
      const privPass = el("input", Object.assign({ placeholder: keep }, pwAttrs));
      const access = el("select", {}, snmpOpts([["ro", "read-only"], ["rw", "read-write (writable datasets)"]], u.access));
      const viewIn = snmpInput(u.view, { list: "snmp-views", maxlength: 32 });
      const rows = [snmpRow("Name", name)];
      if (mode !== "reset") rows.push(snmpRow("Authentication", auth));
      rows.push(snmpRow("Auth password", authPass));
      if (mode !== "reset") rows.push(snmpRow("Privacy", priv));
      rows.push(snmpRow("Priv password", privPass));
      if (mode !== "reset") rows.push(snmpRow("Access", access), snmpRow("View", viewIn));
      const sync = () => {
        const a = mode === "reset" ? u.auth : auth.value, p = mode === "reset" ? u.priv : priv.value;
        authPass.disabled = a === "none";
        privPass.disabled = p === "none" || a === "none";
        if (a === "none" && mode !== "reset") priv.value = "none";
      };
      auth.addEventListener("change", sync);
      priv.addEventListener("change", sync);
      sync();
      const title = mode === "add" ? "New user" : mode === "reset" ? `Reset passwords of ${u.name}` : `Edit ${u.name}`;
      const save = snmpBtn(mode === "add" ? "Add" : "Save", () => snmpDo(save, async () => {
        const body = { name: name.value.trim() };
        if (mode !== "reset") Object.assign(body, { auth: auth.value, priv: priv.value, access: access.value,
                                                    view: viewIn.value.trim() || "device" });
        if (!authPass.disabled && authPass.value) body.auth_pass = authPass.value;
        if (!privPass.disabled && privPass.value) body.priv_pass = privPass.value;
        if (mode !== "add") body.update = true;
        App.toast("Localizing keys…");
        S.users = await App.api("/api/snmp/users", { method: "POST", body });
        authPass.value = privPass.value = "";
        userForm.hidden = true;
        showUsers();
        App.toast(mode === "add" ? "User added" : "User saved");
      }), "primary");
      userForm.replaceChildren(el("div", { class: "stack" }, el("strong", {}, title),
        el("div", { class: "stack" }, ...rows),
        mode === "reset" ? el("p", { class: "muted" }, "Enter the passwords for the user's current protocols.") : "",
        snmpActions(snmpBtn("Cancel", () => { userForm.hidden = true; }), save)));
      userForm.hidden = false;
      (mode === "add" ? name : authPass).focus();
    }

    function level(u) {
      return u.level || (u.auth === "none" ? "noAuthNoPriv" : u.priv === "none" ? "authNoPriv" : "authPriv");
    }
    function showUsers() {
      const head = el("div", { class: "list-row head" }, el("span", {}, "Name"), el("span", {}, "Security"),
        el("span", { class: "opt" }, "Access"), el("span", { class: "opt" }, "View"), el("span", {}, ""));
      const rows = S.users.map(u => el("div", { class: "list-row" },
        el("span", { class: "ell", title: u.name }, u.name),
        u.name_too_long ? el("span", {}, el("span", { class: "badge warn", title: "engine ID + name longer than 30 bytes: disabled; remove it and add a shorter name" }, "name too long"))
        : u.needs_password ? el("span", {}, el("span", { class: "badge warn", title: "keys belong to another engine ID: set new passwords" }, "needs password"))
          : el("span", { class: "ell" }, `${level(u)}`, el("span", { class: "muted" },
            u.auth !== "none" ? ` ${u.auth.toUpperCase()}${u.priv !== "none" ? "/" + u.priv.toUpperCase() : ""}` : "")),
        el("span", { class: "opt" }, u.access),
        el("span", { class: "opt ell", title: u.view }, u.view),
        el("span", { class: "acts" },
          snmpBtn("Edit", () => openUserForm("edit", u)),
          u.auth !== "none" ? snmpBtn("Password", () => openUserForm("reset", u))
            : el("button", { type: "button", class: "ph", tabindex: "-1", "aria-hidden": "true" }, "Password"),
          snmpBtn("Delete", e => {
            if (!confirm(`Delete v3 user ${u.name}?`)) return;
            snmpDo(e.target, async () => {
              S.users = await App.api("/api/snmp/users?name=" + encodeURIComponent(u.name), { method: "DELETE" });
              showUsers();
            });
          }, "danger"))));
      userList.replaceChildren(head, ...(rows.length ? rows : [el("p", { class: "muted" }, "No v3 users yet.")]));
      addUserBtn.disabled = S.users.length >= 8;
    }

    // ---- send trap ----
    const trapSel = el("select", {}, snmpOpts([...SNMP_STD_TRAPS, ["custom", "custom OID…"]], "coldStart"));
    const trapOid = snmpInput("", { placeholder: "1.3.6.1.4.1.99999.0.1", class: "mono", hidden: true });
    trapSel.addEventListener("change", () => { trapOid.hidden = trapSel.value !== "custom"; });
    const trapDs = snmpInput("", { list: "snmp-views", placeholder: "none: the board's own values", maxlength: 32 });
    const vbList = el("div", { class: "stack" });
    const rcvList = el("div", { class: "stack" });
    const trapTimeout = snmpInput("1000", { type: "number", min: 100, max: 10000 });
    const trapRetries = snmpInput("3", { type: "number", min: 0, max: 5 });
    const trapResult = el("div", { class: "list snmp-res" });

    function addVb(ref = "", type = "", value = "") {
      const r = snmpInput(ref, { placeholder: "sysName.0 or 1.3.6.1…", class: "mono" });
      const t = el("select", {}, snmpOpts(SNMP_VB_TYPES, type));
      const v = snmpInput(value, { placeholder: "literal value" });
      const sync = () => { v.disabled = t.value === "" || t.value === "n"; };
      t.addEventListener("change", sync);
      sync();
      const row = el("div", { class: "row-editor vb" }, r, t, v,
        snmpBtn("Remove", () => row.remove()));
      row._get = () => {
        if (!r.value.trim()) return null;
        const o = { ref: r.value.trim() };
        if (t.value) { o.type = t.value; o.value = v.value; }
        return o;
      };
      vbList.append(row);
    }
    function addRcv() {
      const host = snmpInput("", { placeholder: "192.168.1.247 or host.local" });
      const port = snmpInput("162", { type: "number", min: 1, max: 65535 });
      const ver = el("select", {}, snmpOpts([["v2c", "v2c"], ["v3", "v3"]], "v2c"));
      const inform = el("input", { type: "checkbox" });
      const comm = snmpInput("public", { maxlength: 32 });
      const user = snmpInput("", { maxlength: 32, placeholder: "agent user (trap) or receiver user" });
      const lvl = el("select", {}, snmpOpts([["", "user's level"], "noAuthNoPriv", "authNoPriv", "authPriv"], ""));
      const auth = el("select", {}, snmpOpts([["", "agent user's keys"], ["md5", "MD5"], ["sha", "SHA"]], ""));
      const pwA = { type: "password", autocomplete: "new-password", maxlength: 64 };
      const authPass = el("input", Object.assign({ placeholder: "inform: required" }, pwA));
      const priv = el("select", {}, snmpOpts([["", "none / agent user's"], ["des", "DES"], ["aes", "AES-128"]], ""));
      const privPass = el("input", Object.assign({}, pwA));
      const v3rows = [snmpRow("User", user), snmpRow("Level", lvl), snmpRow("Auth", auth), snmpRow("Auth password", authPass),
        snmpRow("Privacy", priv), snmpRow("Priv password", privPass)].flat();
      const v2rows = [snmpRow("Community", comm)];
      const box = el("div", { class: "sub" });
      const sync = () => {
        const is3 = ver.value === "v3";
        v3rows.forEach(n => { n.hidden = !is3; });
        v2rows.forEach(n => { n.hidden = is3; });
      };
      ver.addEventListener("change", sync);
      box.append(el("div", { class: "stack" },
        el("div", { class: "stack" }, el("div", { class: "row-editor rcv" }, snmpRow("Host", host), snmpRow("Port", port),
            snmpRow("Version", el("div", { class: "row" }, ver, el("label", { class: "check" }, inform, "inform (wait for ack)")))),
          v2rows, v3rows),
        snmpActions(snmpBtn("Remove receiver", () => box.remove()))));
      sync();
      box._get = () => {
        if (!host.value.trim()) return null;
        const o = { host: host.value.trim(), port: Number(port.value) || 162, version: ver.value, inform: inform.checked };
        if (ver.value === "v2c") { o.community = comm.value; return o; }
        if (user.value.trim()) o.user = user.value.trim();
        if (lvl.value) o.security_level = lvl.value;
        if (auth.value) { o.auth = auth.value; o.auth_pass = authPass.value; }
        if (priv.value) { o.priv = priv.value; o.priv_pass = privPass.value; }
        return o;
      };
      rcvList.append(box);
    }
    addVb("sysName.0");
    addRcv();
    const trapSend = snmpBtn("Send", () => {
      const oid = trapSel.value === "custom" ? trapOid.value.trim() : trapSel.value;
      const varbinds = [...vbList.children].map(r => r._get && r._get()).filter(Boolean);
      const receivers = [...rcvList.children].map(r => r._get && r._get()).filter(Boolean);
      if (!oid) { App.toast("Enter the notification OID"); return; }
      if (!receivers.length) { App.toast("Add a receiver with a host"); return; }
      const body = { oid, varbinds, receivers, timeout_ms: Number(trapTimeout.value) || 1000,
                     retries: Number(trapRetries.value) };
      if (trapDs.value.trim()) body.dataset = trapDs.value.trim();
      trapResult.replaceChildren(el("p", { class: "muted" }, "Sending…"));
      snmpDo(trapSend, async () => {
        try {
          let r = await App.api("/api/snmp/trap", { method: "POST", body });
          showTrapResult(r);
          // still running (informs waiting for acknowledgements): poll the job until it is done
          while (r && r.job && (r.state === "queued" || r.state === "running")) {
            await new Promise(ok => setTimeout(ok, 1000));
            r = await App.api(`/api/snmp/trap?job=${r.job}`);
            showTrapResult(r);
          }
        } catch (e) { trapResult.replaceChildren(el("p", { class: "err" }, e.message)); throw e; }
      });
    }, "primary");
    function showTrapResult(r) {
      const cls = s => s === "acked" || s === "sent" ? "badge ok" : s === "timeout" || s === "pending" ? "badge warn" : "badge err";
      const busy = r.state === "queued" || r.state === "running" ? ` · ${r.state}, ${r.pending} pending` : "";
      trapResult.replaceChildren(
        el("p", { class: "muted" }, `${r.trap_oid} · sent ${r.sent}, acknowledged ${r.acked}, failed ${r.failed}${busy}`),
        el("div", { class: "list-row head" }, el("span", {}, "Receiver"), el("span", {}, "Result"),
          el("span", { class: "opt" }, "Attempts"), el("span", { class: "opt" }, "Details")),
        ...r.results.map(x => el("div", { class: "list-row" },
          el("span", { class: "ell", title: x.host }, `${x.host}:${x.port} ${x.version}${x.inform ? " inform" : ""}`),
          el("span", {}, el("span", { class: cls(x.status) }, x.status)),
          el("span", { class: "opt" }, x.attempts !== undefined ? String(x.attempts) : ""),
          el("span", { class: "opt wrap muted" }, [x.error, x.rtt_ms !== undefined ? `${x.rtt_ms} ms` : "",
            x.security_level, x.engine_id ? "engine " + x.engine_id : ""].filter(Boolean).join(" · ")))));
    }
    const trapCard = el("section", { class: "card wide snmp" },
      el("h2", {}, "Send a trap or inform", el("small", {}, "never sent automatically")),
      el("div", { class: "stack" },
        el("div", { class: "stack" },
          snmpRow("Notification", el("div", { class: "row" }, trapSel, trapOid)),
          snmpRow("Dataset", trapDs),
          el("div", { class: "row" }, snmpRow("Inform timeout (ms)", trapTimeout), snmpRow("Retries", trapRetries))),
        el("strong", {}, "Varbinds"), el("span", { class: "muted" },
          "sysUpTime.0 and snmpTrapOID.0 come first automatically. Names like ifOperStatus.1 or entPhySensorValue.12 work."),
        vbList, snmpActions(snmpBtn("Add varbind", () => addVb())),
        el("strong", {}, "Receivers"), el("span", { class: "muted" },
          "A v3 trap can use an agent user's keys (user only). A v3 inform needs the receiver user's passwords inline."),
        rcvList, snmpActions(snmpBtn("Add receiver", () => addRcv()), trapSend),
        trapResult));

    // ---- counters ----
    const cntBody = el("div");
    const cntCard = el("section", { class: "card wide snmp" }, el("h2", {}, "Counters", el("small", {}, "since boot")), cntBody);
    function showCounters(c, e) {
      const rows = [
        ["Packets in / out", `${c.in_pkts} / ${c.out_pkts}`],
        ["Requests: device / datasets", `${c.requests_device} / ${c.requests_dataset}`],
        ["Dropped", c.dropped],
        ["Get / GetNext / Set", `${c.in_get_requests} / ${c.in_get_nexts} / ${c.in_set_requests}`],
        ["Bad versions", c.in_bad_versions], ["Bad community names", c.in_bad_community_names],
        ["ASN.1 parse errors", c.in_asn_parse_errs],
        ["usm unknown users / engines", `${c.usm_unknown_user_names} / ${c.usm_unknown_engine_ids}`],
        ["usm wrong digests / decrypt errors", `${c.usm_wrong_digests} / ${c.usm_decryption_errors}`],
        ["usm not in time window / sec level", `${c.usm_not_in_time_windows} / ${c.usm_unsupported_sec_levels}`],
        ["Traps sent / acked / failed / paced", `${c.traps_sent} / ${c.informs_acked} / ${c.traps_failed} / ${c.traps_paced}`],
      ];
      cntBody.replaceChildren(kv(rows));
      if (e) engInfo.replaceChildren(kv([["Engine ID", el("span", { class: "mono wrap" }, e.engine_id)],
        ["Source", e.configured ? "configured" : "automatic"], ["Boots", e.boots], ["Engine time", fmtDuration(e.time)],
        ["Max message size", e.max_message_size + " B"]]));
    }

    // ---- data ----
    async function post(patch) {
      const r = await App.api("/api/snmp", { method: "POST", body: patch });
      show(r);
      S.users = await App.api("/api/snmp/users");
      showUsers();
    }
    function show(r) {
      const c = r.config;
      S.cfg = c;
      v2c.checked = c.versions.v2c; v3.checked = c.versions.v3; v1.checked = false;
      community.value = c.community; entOid.value = c.enterprise_oid; sysObj.textContent = c.sys_object_id;
      sysDescr.textContent = c.sys_descr;
      sysName.value = c.sys_name; sysContact.value = c.sys_contact; sysLocation.value = c.sys_location;
      engId.value = c.engine_id;
      for (const i of c.interfaces) if (ifAlias[i.if_index - 1]) ifAlias[i.if_index - 1].value = i.alias;
      entInputs = c.entities.map(e => ({ e, alias: snmpInput(e.alias, { maxlength: 32, placeholder: e.name }),
                                         asset: snmpInput(e.asset_id, { maxlength: 32, placeholder: "asset ID" }) }));
      entList.replaceChildren(
        el("div", { class: "list-row head" }, el("span", {}, "#"), el("span", { class: "opt" }, "Name"),
          el("span", {}, "Alias"), el("span", {}, "Asset ID")),
        ...entInputs.map(x => el("div", { class: "list-row" }, el("span", { class: "muted" }, x.e.index),
          el("span", { class: "opt ell", title: x.e.name }, x.e.name), x.alias, x.asset)));
      showCounters(r.counters, r.engine);
    }
    async function load() {
      try {
        show(await App.api("/api/snmp"));
        S.users = await App.api("/api/snmp/users");
        showUsers();
      } catch (e) { App.toast(e.message); }
      try {
        const d = await App.api("/api/sim/snmp");
        dsList.replaceChildren(el("option", { value: "device" }),
          ...d.datasets.map(x => el("option", { value: x.name })));
      } catch (e) { /* simulator off: no suggestions */ }
    }
    async function refreshCounters() {
      try {
        const r = await App.api("/api/snmp");
        showCounters(r.counters, r.engine);
      } catch (e) { /* keep the last values */ }
    }

    // the cards flow straight in main's CSS columns (app.css); a wrapper would be one block in one column
    view.append(agentCard, sysCard, engCard, ifCard, usersCard, entCard, trapCard, cntCard);
    load();
    App.timers.push(setInterval(refreshCounters, 5000));
  },
});
