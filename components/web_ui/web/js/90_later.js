// Placeholders for the tabs that later firmware phases add. A phase that implements one of
// them adds its own web/js/NN_<name>.js calling App.tab() with the same id, and removes the
// line here.
"use strict";
laterTab("audio", "Audio", 50, ["Record with timer and level meter", "Recordings: play on the device or in the browser, download, delete",
  "Volume, live listen, alert beeps"]);
