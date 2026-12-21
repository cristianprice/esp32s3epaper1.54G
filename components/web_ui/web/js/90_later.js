// Placeholders for the tabs that later firmware phases add. A phase that implements one of
// them adds its own web/js/NN_<name>.js calling App.tab() with the same id, and removes the
// line here.
"use strict";
laterTab("audio", "Audio", 50, ["Record with timer and level meter", "Recordings: play on the device or in the browser, download, delete",
  "Volume, live listen, alert beeps"]);
// Simulation tab, SNMP part (Phase 11 replaces this section with id "snmp").
App.simSection({
  id: "snmp", order: 10, title: "SNMP datasets",
  render(view) {
    view.append(el("section", { class: "card wide" }, el("h2", {}, "SNMP datasets", el("small", {}, "/sdcard/snmp")),
      el("div", { class: "later-box" }, "Not available in this firmware yet. Planned:",
        el("ul", {}, ["Datasets (.snmprec, snmpwalk -On) selected by community or v3 user",
          "OID browser and editor (overlay), save or discard"].map(l => el("li", {}, l))))));
  },
});
laterTab("snmp", "SNMP", 70, ["v2c/v3 settings, read community, v3 users", "System strings, aliases, asset IDs",
  "Send a trap or inform, agent counters"]);
