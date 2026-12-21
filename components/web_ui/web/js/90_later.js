// Placeholders for the tabs that later firmware phases add. A phase that implements one of
// them adds its own web/js/NN_<name>.js calling App.tab() with the same id, and removes the
// line here.
"use strict";
laterTab("sd", "SD card", 30, ["File browser: list, upload, download, delete, mkdir, rename",
  "Show an image on the screen", "FTP server switch, read-only mode and sessions"]);
laterTab("screen", "Screen", 40, ["Upload or pick an image from the SD card",
  "Rotation, fit and dithering options with a preview", "Clear, status screen"]);
laterTab("audio", "Audio", 50, ["Record with timer and level meter", "Recordings: play on the device or in the browser, download, delete",
  "Volume, live listen, alert beeps"]);
laterTab("sim", "Simulation", 60, ["Simulated SNMP datasets from the SD card, OID browser and editor",
  "Simulated HTTP/HTTPS profiles, route editor, TLS"]);
laterTab("snmp", "SNMP", 70, ["v2c/v3 settings, read community, v3 users", "System strings, aliases, asset IDs",
  "Send a trap or inform, agent counters"]);
