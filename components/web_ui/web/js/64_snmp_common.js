// Small form helpers shared by the SNMP tab (70_snmp.js) and the SNMP part of the
// Simulation tab (65_sim_snmp.js). Layout classes are in web/css/70_snmp.css.
"use strict";

// <option>s from values or [value, text] pairs; cur is selected.
function snmpOpts(list, cur) {
  return list.map(o => {
    const [v, t] = Array.isArray(o) ? o : [o, o];
    return el("option", { value: v, selected: v === cur }, t);
  });
}
function snmpInput(value, attrs = {}) {
  const i = el("input", Object.assign({ type: "text" }, attrs));
  i.value = value === undefined || value === null ? "" : value;
  return i;
}
// A form field: the label text above its control. A single input or select is wrapped in its
// <label>; a composite control (a .row of controls or of checkboxes) goes in a div.field.
function snmpRow(label, control) {
  const single = control instanceof HTMLInputElement || control instanceof HTMLSelectElement;
  return single ? el("label", {}, label, control)
                : el("div", { class: "field" }, el("span", { class: "lbl" }, label), control);
}
function snmpActions(...buttons) {
  return el("div", { class: "actions" }, ...buttons);
}
function snmpBtn(text, onclick, cls) {
  return el("button", { type: "button", class: cls, onclick }, text);
}
// Runs fn with btn disabled; errors become a toast and return null.
async function snmpDo(btn, fn) {
  if (btn) btn.disabled = true;
  try { return await fn(); }
  catch (e) { App.toast(e.message, 6000); return null; }
  finally { if (btn) btn.disabled = false; }
}
