// Simulation tab: a frame for the simulator sections. Each simulator adds its own section
// with App.simSection({id, order, title, render(container)}): HTTP(S) in 61_sim_http.js,
// SNMP datasets later (a placeholder is registered in 90_later.js until Phase 11).
"use strict";
App.simSections = App.simSections || [];
App.simSection = function (def) {
  const i = App.simSections.findIndex(s => s.id === def.id);
  if (i >= 0) App.simSections[i] = def; else App.simSections.push(def);
  App.simSections.sort((a, b) => (a.order || 0) - (b.order || 0));
};

App.tab({
  id: "sim", title: "Simulation", order: 60,
  render(view) {
    for (const s of App.simSections) {
      view.append(el("h3", { class: "sect wide" }, s.title));
      s.render(view);
    }
  },
});
