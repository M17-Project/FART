// SPDX-License-Identifier: GPL-3.0-or-later
// fart-web: the theme (dark or light, dark at the start) and the text size, kept in
// localStorage. It runs in <head>, before the page is drawn.
"use strict";
(function () {
  let theme = "dark", size = "normal";
  try {
    theme = localStorage.getItem("fart-theme") === "light" ? "light" : "dark";
    size = localStorage.getItem("fart-size") || "normal";
  } catch (e) { /* storage blocked: the defaults */ }
  function apply() {
    document.documentElement.dataset.theme = theme;
    document.documentElement.dataset.size = size;
  }
  function store(k, v) {
    try { localStorage.setItem(k, v); } catch (e) { /* not kept */ }
  }
  apply();
  window.fartTheme = {
    theme: () => theme,
    size: () => size,
    setTheme(v) { theme = v; store("fart-theme", v); apply(); },
    setSize(v) { size = v; store("fart-size", v); apply(); },
  };
})();
