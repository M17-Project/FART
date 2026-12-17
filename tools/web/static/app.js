// SPDX-License-Identifier: GPL-3.0-or-later
// fart-web: the page. It polls /api/state once per second, /api/spectrum
// four times per second while the waterfall is open, and the counters of
// the traffic generator while the tests are open. Everything that depends
// on the radio (PA levels, attenuators, RX gains, interfaces) comes from
// the answers of fartd and of fart-web, never from the name of a board.
"use strict";

const $ = (id) => document.getElementById(id);
const PAGES = ["status", "waterfall", "stations", "settings", "tests", "log", "help"];
const READ_CMDS = ["status", "neighbours", "keys", "auth", "busy", "radio", "txpower", "tx", "rx",
  "safety", "uplink", "assoc", "networks", "test", "rec", "scan", "profiles", "profile", "mac",
  "phy", "timing", "net", "route", "address", "hello", "agg", "wake", "monitor", "carrier",
  "txdc", "txobs", "dpd", "iqtap", "burstlog", "all"];

let page = "status";
let st = {};
let cfg = null;
let info = {};
let fields = null;
let fieldsLoading = null;
let lastRestart = 0;

// -- helpers -----------------------------------------------------------

function esc(s) {
  return String(s).replace(/[&<>"']/g, (c) => ({ "&": "&amp;", "<": "&lt;", ">": "&gt;", '"': "&quot;", "'": "&#39;" }[c]));
}

const isNum = (v) => typeof v === "number" && isFinite(v);
const known = (v) => v !== undefined && v !== null && v !== "" && v !== "-" && v !== "nan";
const show = (v, unit, d) => isNum(v) ? (d === undefined ? v : v.toFixed(d)) + (unit ? " " + unit : "") : (known(v) ? String(v) : "--");
const mhz = (hz) => isNum(hz) && hz > 0 ? (hz / 1e6).toFixed(4) + " MHz" : "--";
const signed = (v, unit) => isNum(v) ? (v > 0 ? "+" : "") + v + (unit ? " " + unit : "") : "--";

function dur(s) {
  if (!isNum(s)) return "--";
  if (s < 60) return s.toFixed(s < 10 ? 1 : 0) + " s";
  if (s < 3600) return Math.floor(s / 60) + " min " + Math.floor(s % 60) + " s";
  if (s < 86400) return Math.floor(s / 3600) + " h " + Math.floor((s % 3600) / 60) + " min";
  return Math.floor(s / 86400) + " d " + Math.floor((s % 86400) / 3600) + " h";
}

function setText(id, t, cls) {
  const e = $(id);
  if (!e) return;
  e.textContent = t;
  if (cls !== undefined) e.className = cls;
}

function setHTML(id, h) {
  const e = $(id);
  if (e && e._h !== h) {
    e.innerHTML = h;
    e._h = h;
  }
}

function span(cls, t, attrs) {
  return '<span class="' + cls + '"' + (attrs || "") + ">" + esc(t) + "</span>";
}

function options(sel, list, cur) {
  const h = list.map(([v, t, dis]) => '<option value="' + esc(v) + '"' +
    (String(v) === String(cur) ? " selected" : "") + (dis ? " disabled" : "") + ">" + esc(t) + "</option>").join("");
  if (sel._h !== h) {
    sel.innerHTML = h;
    sel._h = h;
  }
  if (cur !== undefined && document.activeElement !== sel) sel.value = String(cur);
}

function toast(text, cls) {
  const d = document.createElement("div");
  d.className = cls || "ok";
  d.textContent = text;
  $("toast").appendChild(d);
  setTimeout(() => d.remove(), cls === "bad" ? 7000 : 3500);
}

async function api(path, body) {
  const opt = body === undefined ? {} : {
    method: "POST",
    headers: { "Content-Type": "application/json", "X-FART": "1" },
    body: JSON.stringify(body),
  };
  const r = await fetch(path, opt);
  const t = r.headers.get("Content-Type") || "";
  const out = t.startsWith("application/json") ? await r.json() : await r.text();
  if (!r.ok) throw new Error((out && out.error) || out || r.statusText);
  return out;
}

async function cmd(c, quiet) {
  try {
    const r = await api("/api/cmd", { cmd: c });
    if (!quiet) toast(c + ": done", "ok");
    setTimeout(poll1, 150);
    return r;
  } catch (e) {
    toast(c + ": " + e.message, "bad");
    return null;
  }
}

// a modal question, which resolves to true for the yes button
function ask(title, html, yes, yesCls) {
  const d = $("dlg");
  $("dlg-h").textContent = title;
  $("dlg-b").innerHTML = html;
  $("dlg-yes").textContent = yes || "OK";
  $("dlg-yes").className = "b " + (yesCls || "go");
  return new Promise((res) => {
    const done = (v) => {
      $("dlg-yes").onclick = $("dlg-no").onclick = null;
      d.onclose = null;
      if (d.open) d.close();
      res(v);
    };
    $("dlg-yes").onclick = () => done(true);
    $("dlg-no").onclick = () => done(false);
    d.onclose = () => done(false);
    d.showModal();
    $("dlg-no").focus();
  });
}

// "section key=value" lines of a raw answer
function rawParse(raw) {
  const out = {};
  for (const line of raw.split("\n")) {
    const m = line.match(/^(\w+)\.(\w+)=(.*)$/);
    if (m) {
      const n = Number(m[3]);
      (out[m[1]] = out[m[1]] || {})[m[2]] = m[3] !== "" && isFinite(n) && !/^0x/.test(m[3]) ? n : m[3];
    }
  }
  return out;
}

// -- tooltips ------------------------------------------------------------

function loadFields() {
  if (!fieldsLoading)
    fieldsLoading = api("/api/fields").then((f) => { fields = f; return f; }).catch(() => { fields = {}; return fields; });
  return fieldsLoading;
}

function fieldDoc(ref) {
  if (!fields) return null;
  const i = ref.lastIndexOf(".");
  const sec = i < 0 ? ref : ref.slice(0, i), key = i < 0 ? "" : ref.slice(i + 1);
  const s = fields[sec];
  if (!s) return null;
  if (!key) return s[""] ? { u: "", d: s[""] } : null;
  const f = s[key];
  return f ? { u: f[0], d: f[1] } : null;
}

let tipEl = null;

function tipHTML(el) {
  let h = "";
  if (el.dataset.tip) h += esc(el.dataset.tip);
  const ref = el.dataset.f;
  if (ref) {
    const f = fieldDoc(ref);
    if (f) h = (h ? h + "<br><br>" : "") + "<b>" + esc(ref.replace(/^\+/, "")) + (f.u ? ' <span class="u">(' + esc(f.u) + ")</span>" : "") + "</b>" + esc(f.d);
    else if (!h) h = "<b>" + esc(ref.replace(/^\+/, "")) + "</b>" + (fields ? "No description." : "...");
  }
  return h;
}

function placeTip(el) {
  const t = $("tip");
  const h = tipHTML(el);
  if (!h) return;
  t.innerHTML = h;
  t.style.display = "block";
  const r = el.getBoundingClientRect();
  const w = t.offsetWidth, hh = t.offsetHeight;
  let x = Math.min(Math.max(8, r.left), window.innerWidth - w - 8);
  let y = r.bottom + 6;
  if (y + hh > window.innerHeight - 8) y = Math.max(8, r.top - hh - 6);
  t.style.left = Math.round(x) + "px";
  t.style.top = Math.round(y) + "px";
}

function showTip(el) {
  tipEl = el;
  placeTip(el);
  if (el.dataset.f && !fields) loadFields().then(() => { if (tipEl === el) placeTip(el); });
}

function hideTip() {
  tipEl = null;
  $("tip").style.display = "none";
}

const tipTarget = (e) => e.target.closest && e.target.closest("[data-tip],[data-f]");
document.addEventListener("pointerover", (e) => {
  if (e.pointerType === "touch") return;
  const el = tipTarget(e);
  if (el && el !== tipEl) showTip(el);
  else if (!el && tipEl) hideTip();
});
document.addEventListener("focusin", (e) => {
  const el = tipTarget(e);
  if (el) showTip(el);
  else hideTip();
});
document.addEventListener("click", (e) => {
  const el = tipTarget(e);
  // on a touch screen a tap on a label shows its text, and a tap on a
  // control does what the control does
  const ctl = e.target.closest("button,select,input,a,label.check");
  if (el && !ctl && e.pointerType !== "mouse") {
    if (tipEl === el) hideTip();
    else showTip(el);
  } else if (!el || ctl) {
    if (e.pointerType !== "mouse") hideTip();
  }
});
window.addEventListener("scroll", hideTip, { passive: true });

// -- pages -------------------------------------------------------------

function go(p, anchor) {
  if (!PAGES.includes(p)) p = "status";
  const changed = p !== page;
  page = p;
  for (const a of document.querySelectorAll("#tabs a, #mnav a"))
    a.classList.toggle("on", a.dataset.p === p);
  for (const s of document.querySelectorAll("main > section"))
    s.classList.toggle("on", s.id === "p-" + p);
  if (p === "settings" && changed) loadConfig();
  if (p === "log" && changed) loadLog();
  if (p === "help") renderFields();
  if (p === "tests") testPoll();
  if (p === "waterfall") wfStart();
  hideTip();
  if (anchor) {
    const el = $(anchor);
    if (el) setTimeout(() => el.scrollIntoView({ block: "start" }), 0);
  } else if (changed) {
    window.scrollTo(0, 0);
  }
  render();
}

function fromHash() {
  const h = location.hash.slice(1);
  if (h.startsWith("help-")) go("help", h);
  else go(PAGES.includes(h) ? h : "status");
}
window.addEventListener("hashchange", fromHash);

for (const c of document.querySelectorAll(".chip[data-go]"))
  c.addEventListener("click", () => { location.hash = c.dataset.go; });

// theme and size
function themeLabel() {
  $("b-theme").textContent = window.fartTheme.theme() === "light" ? "LIGHT" : "DARK";
  $("b-size").textContent = window.fartTheme.size() === "large" ? "AA" : "Aa";
}
$("b-theme").onclick = () => {
  window.fartTheme.setTheme(window.fartTheme.theme() === "light" ? "dark" : "light");
  themeLabel();
};
$("b-size").onclick = () => {
  window.fartTheme.setSize(window.fartTheme.size() === "large" ? "normal" : "large");
  themeLabel();
  wfAxis();
};
themeLabel();

// -- state of the station -------------------------------------------------

// ON and ON AIR share one text, so that the card keeps its height when a burst starts and ends
const TX_ON_WHY = "The transmitter is on. fartd sends HELLO frames and data whenever the channel is clear.";

function txInfo(s) {
  const x = s.status || {}, t = s.tx || {}, sf = s.safety || {}, b = s.busy || {};
  if (!s.running) return { w: "--", c: "dim", why: "fartd does not answer, so the transmitter is off." };
  const r = x.tx_inhibit_reason;
  if (x.tx_leaving) return { w: "LEAVING", c: "warn", why: "The client sends its LEAVE frames to its hotspot, for at most 3 s, and the transmitter goes off after them." };
  if (t.active || x.tx_active) return { w: "ON AIR", c: "bad", fill: true, why: TX_ON_WHY };
  if (r === "operator") return { w: "OFF", c: "dim", why: "The operator switch is off. The station receives and decodes everything, but sends nothing." };
  if (r === "temp") return { w: "INHIBITED", g: "HOT", c: "bad", why: "The CPU is at " + show(sf.cpu_temp_c || x.cpu_temp_c, "C", 0) + ", above the limit of " + show(sf.max_cpu_temp_c, "C") + ". The transmitter comes back when it cools down." };
  if (r === "idle") return { w: "INHIBITED", g: "IDLE", c: "warn", why: "No local traffic for " + show(sf.idle_tx_timeout_s, "s") + " ([safety] idle_tx_timeout_s), so fartd holds the transmitter off until there is some." };
  if (r === "scan") return { w: "INHIBITED", g: "SCAN", c: "warn", why: "The receiver looks at another frequency (scan), so the station must not send there." };
  if (known(r) && r !== "none") return { w: "INHIBITED", g: String(r).toUpperCase(), c: "warn", why: "fartd holds the transmitter off: " + r + "." };
  if (b.state === "busy") return { w: "ON", g: "ON WAIT", c: "ok", sub: "waits", why: "The transmitter is on, but the channel is busy with a foreign signal, so fartd waits until it is clear." };
  return { w: "ON", c: "ok", why: TX_ON_WHY };
}

function busyInfo(s) {
  const b = s.busy || {}, rx = s.rx || {};
  if (!s.running) return { w: "--", c: "dim", why: "" };
  if (rx.state === "asleep") return { w: "ASLEEP", c: "dim", why: "The receiver sleeps while the transmitter is off ([radio] rx_sleep), so the detector has no verdict." };
  if (b.state === "unknown" || !known(b.state)) return { w: "WAIT", c: "warn", why: "The detector needs about 3 s of samples after a start, a retune or a change of the gains." };
  if (b.state === "busy") {
    const why = [];
    if (String(b.cause).includes("share")) why.push("signals that are not FART held " + show(b.share_pct, "%", 0) + " of the last " + show(b.window_s, "s"));
    if (String(b.cause).includes("carrier")) why.push("a steady signal sits " + show(b.carrier_db, "dB", 1) + " above the noise at " + signed(isNum(b.carrier_hz) ? +(b.carrier_hz / 1000).toFixed(1) : b.carrier_hz, "kHz"));
    return { w: "BUSY", c: "bad", why: "Busy: " + (why.join(", and ") || b.cause) + ". FART does not transmit until the channel is clear." };
  }
  return { w: "CLEAR", c: "ok", why: "No foreign signal on the channel. FART frames filled " + show(b.fart_pct, "%", 0) + " of the last " + show(b.window_s, "s") + "." };
}

function profName(n) {
  const p = (info.profiles || []).find((r) => r.id === n);
  return p ? p.name : "";
}

function stateWord(id, inf) {
  const e = $(id);
  e.textContent = inf.w;
  e.className = "state-word " + (inf.fill ? "fill-" + inf.c : inf.c);
}

function meter(id, pct, cls, marks) {
  const e = $(id);
  const p = Math.max(0, Math.min(100, isNum(pct) ? pct : 0));
  setHTML(id, '<i class="' + cls + '" style="width:' + p.toFixed(0) + '%"></i>' +
    (marks || []).map((m) => '<b style="left:' + m + '%"></b>').join(""));
  return e;
}

function snrCls(v) {
  return !isNum(v) ? "dim" : v < 3 ? "bad" : v < 8 ? "warn" : "ok";
}

function bar(pct, cls) {
  const p = Math.max(0, Math.min(100, isNum(pct) ? pct : 0));
  return '<div class="bar ' + cls + '"><i style="width:' + p.toFixed(0) + '%"></i></div>';
}

// the mark of a key, as in HEAR of the LinHT
function keyMark(auth, state) {
  if (state === "denied" || auth === "denied") return ["X", "bad", "denied"];
  if (auth === "verified" || state === "verified") return ["+", "ok", "verified"];
  if (auth === "unsigned") return ["-", "dim", "does not sign"];
  if (/bad|clock|changed|not-hotspot/.test(String(auth))) return ["!", "bad", String(auth)];
  return ["?", "warn", state === "heard" ? "heard, not confirmed" : "not confirmed"];
}

const WHY = {
  "unsigned": "not signed", "unknown-key": "unknown key", "denied": "key denied",
  "bad-signature": "bad signature", "clock": "clock differs", "not-hotspot": "not a hotspot key",
};

// -- render -------------------------------------------------------------

function render() {
  const s = st;
  if (!s || s.time === undefined) return;
  renderGlance(s);
  renderBanner(s);
  if (page === "status") renderStatus(s);
  if (page === "stations") renderStations(s);
  if (page === "waterfall") renderWfSide(s);
  if (page === "tests") renderTestsTargets(s);
  if (page === "settings") renderSettingsLive(s);
}

function renderGlance(s) {
  const x = s.status || {};
  setText("h-call", x.callsign || (cfg && cfg.callsign) || "FART");
  setText("h-host", [info.host, x.backend].filter(known).join(" | ") || "--");
  document.title = (x.callsign ? x.callsign + " - " : "") + "FART";
  if (!s.running) {
    setHTML("g-fartd", span("bad", "DOWN"));
  } else {
    setHTML("g-fartd", span("ok", "RUNNING") + (s.service && s.service !== "active" && s.service !== "unknown" ? " " + span("dim", s.service) : ""));
  }
  setHTML("g-freq", s.running ? span("val", mhz(x.rf_center_hz)) + " " + span("txt", "P" + show(x.phy_profile)) : "--");
  const t = txInfo(s);
  setHTML("g-tx", s.running ? span(t.fill ? "fill-" + t.c : t.c, t.g || t.w) : "--");
  const b = busyInfo(s);
  setHTML("g-busy", s.running ? span(b.c, b.w) : "--");
  const u = s.uplink || {};
  let role = s.running ? span("val", String(x.role || "-").toUpperCase()) : "--";
  if (s.running && known(u.state) && u.state !== "off")
    role += " " + span(u.state === "up" ? "ok" : u.state === "failed" ? "bad" : "warn", (u.state === "up" ? "FWD " : "") + u.state.toUpperCase());
  setHTML("g-role", role);
  const nb = s["+neighbour"] || [];
  const best = nb.reduce((m, n) => isNum(n.snr_db) && n.snr_db > m ? n.snr_db : m, -Infinity);
  setHTML("g-heard", s.running ? span(nb.length ? "val" : "dim", String(nb.length)) + (nb.length ? " " + span(snrCls(best), "SNR " + best.toFixed(0)) : "") : "--");
}

function renderBanner(s) {
  const r = s.restart || {};
  const e = $("restart-msg");
  const age = Date.now() / 1000 - (r.time || 0);
  let h = "", cls = "";
  if (r.state === "waiting") {
    h = "fartd restarts with the new settings (" + Math.round(age) + " s). When it is not back within 30 s, the old files come back.";
    cls = "warn";
  } else if (r.state === "restored" && age < 600) {
    h = "fartd did not come back with the new settings, so the old files are back and fartd restarted with them. " + (r.error ? "Last error: " + r.error : "");
    cls = "bad";
  } else if (r.state === "manual" && age < 600) {
    h = "The new files are written, but fartd was not restarted: " + String(r.error || "").split("\n")[0].replace(/\.+$/, "") + ". Restart it by hand.";
    cls = "warn";
  }
  if (r.state === "done" && r.time && r.time !== lastRestart) {
    if (lastRestart) toast("fartd is back with the new settings after " + r.after_s + " s", "ok");
    lastRestart = r.time;
    if (page === "settings" || cfg) loadConfig();
  }
  if (r.state !== "done" && r.time) lastRestart = lastRestart || 1;
  e.className = cls;
  if (e.textContent !== h) e.textContent = h;
}

function renderStatus(s) {
  const x = s.status || {}, tp = s.txpower || {}, r = s.radio || {}, sf = s.safety || {};
  // fartd down
  $("down").hidden = !!s.running;
  if (!s.running) {
    const err = /No such file/.test(s.error || "") ? "Its control socket does not exist, so fartd is not running." :
      /refused/i.test(s.error || "") ? "Its control socket refuses the connection, so fartd has stopped." : (s.error || "No answer.").replace(/\.?$/, ".");
    setText("down-why", err + (s.service && s.service !== "unknown" ? " The systemd unit is " + s.service + "." : "") +
      " The radio sends nothing while fartd is down. Start it, or read its journal for the reason.");
  }
  // transmitter
  const t = txInfo(s);
  stateWord("tx-word", t);
  setText("tx-why", t.why);
  const tx = s.tx || {};
  setText("tx-last", isNum(tx.since_end_ms) && tx.since_end_ms >= 0 ? "last burst " + dur(tx.since_end_ms / 1000) + " ago" : "");
  $("tx-on").disabled = !s.running;
  $("tx-off").disabled = !s.running;
  const levels = s["+level"] || [];
  const opts = levels.map((l) => {
    let why = "";
    if (!l.allowed) why = l.pa && !tp.pa_allow ? "PA lock" : l.pa && !l.calibrated ? "no cal" : l.pa && isNum(l.drive_db) && isNum(tp.pa_max_drive_db) && l.drive_db > tp.pa_max_drive_db ? "drive" : "not allowed";
    return [l.index, l.name + "  " + show(l.dbm, "dBm") + (l.pa ? "  PA" : "") + (why ? "  - " + why : ""), !l.allowed];
  });
  if (!opts.length) opts.push([0, "no level table", true]);
  if (document.activeElement !== $("txp")) options($("txp"), opts, tp.index);
  $("txp").disabled = !s.running || levels.length < 2;
  setHTML("txp-dbm", isNum(tp.dbm) ? span(tp.pa ? "warn" : "val", tp.dbm + " dBm") + (String(tp.name).endsWith("*") ? span("dim", " estimate") : "") + (tp.pa ? span("warn", " PA on") : "") : span("dim", "--"));
  const hasPA = levels.some((l) => l.pa) || tp.pa_allow;
  for (const id of ["pa-lbl", "pa-lock"]) $(id).hidden = !hasPA;
  setHTML("pa-lock", tp.pa_allow ? span("bad", "OPEN") + span("dim", " read-only, changed on the station") : span("ok", "LOCKED") + span("dim", " read-only, opened on the station only"));
  const dc = x.txdc_state;
  setHTML("txdc", known(dc) ? span(dc === "track" ? "ok" : dc === "off" ? "dim" : "warn", dc) : "--");
  const temp = isNum(sf.cpu_temp_c) ? sf.cpu_temp_c : x.cpu_temp_c;
  const tmax = sf.max_cpu_temp_c;
  setHTML("cpu", isNum(temp) ? span(isNum(tmax) && temp >= tmax ? "bad" : isNum(tmax) && temp >= tmax - 10 ? "warn" : "val", temp.toFixed(0) + " C") + (isNum(tmax) ? span("dim", " limit " + tmax + " C") : "") : "--");

  // channel
  const b = s.busy || {};
  const bi = busyInfo(s);
  stateWord("busy-word", bi);
  setText("busy-why", bi.why);
  setText("busy-since", isNum(b.since_s) && s.running ? "for " + dur(b.since_s) : "");
  meter("busy-share", b.share_pct, b.state === "busy" ? "bad" : "warn", [10, 20]);
  setText("busy-share-v", show(b.share_pct, "%", 0));
  meter("busy-fart", b.fart_pct, "val");
  setText("busy-fart-v", show(b.fart_pct, "%", 0));
  setHTML("busy-car", isNum(b.carrier_db) ? span(b.carrier ? "bad" : "val", b.carrier_db.toFixed(1) + " dB") + (b.carrier ? span("bad", " carrier in the channel") : span("dim", " above the noise")) : "--");
  setText("busy-floor", show(b.floor_dbfs, "dBFS", 1), "val");
  setText("busy-peak", show(b.peak_dbfs, "dBFS", 1), "val");

  // radio
  setText("r-freq", mhz(x.rf_center_hz || r.center_hz));
  setText("r-corr", isNum(x.freq_corr_hz) && x.freq_corr_hz ? "correction " + signed(x.freq_corr_hz, "Hz") : "no correction");
  const adaptive = known((s.mac || {}).rate) && s.mac.rate !== "fixed";
  setHTML("r-prof", !s.running ? "--" : adaptive
    ? span("val", "adaptive " + rateGroup(x.phy_profile)) + span("dim", ", the profile of each neighbour on Stations")
    : span("val", "P" + show(x.phy_profile) + " " + (x.phy_name || profName(x.phy_profile))) +
      (x.profile_pending ? span("warn", " changing to P" + x.profile_pending) : ""));
  setHTML("r-bw", isNum(x.occupied_bw_hz) ? span("val", (x.occupied_bw_hz / 1000).toFixed(1) + " kHz") + span("dim", " at " + show(x.sample_rate / 1000, "kS/s")) : "--");
  const rx = s.rx || {};
  setHTML("r-rx", known(rx.state) ? span(rx.state === "awake" ? "ok" : "dim", rx.state) + (known(rx.hold) ? span("dim", " held by " + rx.hold) : "") : "--");
  setHTML("r-backend", known(x.backend) ? span("val", x.backend) + (known(x.backend_state) ? span("dim", " " + x.backend_state) : "") : "--");
  // live receive gains: where the RF path helper takes them
  const gains = (cfg && cfg.gains) || (isNum(r.rx_lna_db) && r.rx_lna_db >= 0);
  for (const e of document.querySelectorAll(".g-gain")) e.hidden = !gains || !s.running;
  if (gains && document.activeElement !== $("lna") && document.activeElement !== $("pga")) {
    const lna = isNum(r.rx_lna_db) && r.rx_lna_db >= 0 ? r.rx_lna_db : cfg ? cfg.lna : 24;
    const pga = isNum(r.rx_pga_db) && r.rx_pga_db >= 0 ? r.rx_pga_db : cfg ? cfg.pga : 24;
    options($("lna"), range(0, 48, 6).map((v) => [v, v]), lna);
    options($("pga"), range(0, 30, 2).map((v) => [v, v]), pga);
  }
  // attenuators: fartd reports -1 for a radio without them
  const att = isNum(r.att1_db) && r.att1_db >= 0;
  for (const e of document.querySelectorAll(".g-att")) e.hidden = !att || !s.running;
  if (att) {
    const tot = r.att1_db + (isNum(r.att2_db) && r.att2_db > 0 ? r.att2_db : 0);
    const list = [0, 5, 10, 15, 20, 25, 30, 35, 40, 50, 60];
    if (!list.includes(tot)) list.push(tot);
    list.sort((a, c) => a - c);
    if (document.activeElement !== $("att")) options($("att"), list.map((v) => [v, v]), tot);
    setText("att-v", "(" + r.att1_db + " + " + r.att2_db + ")");
  }

  renderNet(s);
  renderNbrList(s);

  // station
  setText("st-call", x.callsign || "--");
  setHTML("st-addr", known(x.address) ? span("val", x.address) + span("dim", " " + (x.address_mode || "") + (x.address_state && x.address_state !== "ok" ? " " : "")) + (x.address_state && x.address_state !== "ok" ? span("bad", x.address_state) : "") : "--");
  setHTML("st-ip", known(x.ipv4) && x.ipv4 !== "0.0.0.0/0" ? span("val", x.ipv4) + span("dim", " " + (x.tun || "")) : span("dim", "no address"));
  const a = s.auth || {};
  setText("st-fp", known(a.fp) ? a.fp : "none");
  setHTML("st-auth", known(a.mode) ? span("val", a.mode) + span("dim", a.sign ? " signs its frames" : " does not sign") : "--");
  setText("st-up", isNum(x.time_s) ? dur(x.time_s) : "--", "val");
  setHTML("st-svc", span(s.service === "active" ? "ok" : s.service === "unknown" ? "dim" : "warn", s.service || "--") + (s.service !== "active" && s.running ? span("dim", " (fartd runs outside systemd)") : ""));
}

function renderNet(s) {
  const x = s.status || {}, u = s.uplink || {}, as = s.assoc || {};
  const role = x.role || (cfg && cfg.role) || "--";
  setText("n-role", String(role).toUpperCase(), "state-word val");
  let sub = "", why = "";
  const kv = [];
  const addKV = (k, v, f) => kv.push("<dt" + (f ? ' data-f="' + f + '"' : "") + ">" + esc(k) + "</dt><dd>" + v + "</dd>");
  if (role === "hotspot") {
    sub = known(as.network_name) ? as.network_name : "";
    why = "Runs the network " + (sub || "of this station") + ", which is " + (as.closed ? "closed: only stations whose key is trusted here may join." : "open: any station with a callsign may join.");
    const cl = s["+client"] || [];
    addKV("Clients", span("val", String(cl.filter((c) => c.active).length)) + span("dim", " with a lease, ") + span("val", String(cl.filter((c) => c.present).length)) + span("dim", " present"), "assoc.clients");
  } else if (role === "client") {
    const ok = as.state === "associated";
    sub = known(as.state) ? as.state : "";
    why = ok ? "Associated with the hotspot " + (as.hotspot_callsign || as.hotspot) + " in the network " + as.network_name + "." :
      as.state === "scan" ? "Looks for a network: " + (as.network_want === "any" ? "any network" : "the network " + as.network_want) + "." :
        as.state === "joining" ? "Asked the hotspot " + (as.hotspot_callsign || "") + " to join and waits for its answer." :
          known(as.reject_reason) && as.reject_reason !== "none" ? "The hotspot refused the client: " + as.reject_reason + "." : "Not associated.";
    addKV("Network", span("val", known(as.network_name) ? as.network_name : "--") + span("dim", " wants " + (as.network_want || "any")), "assoc.network_name");
    if (ok) {
      addKV("Address", span("val", show(as.ipv4)) + span("dim", " gateway " + show(as.gateway)), "assoc.ipv4");
      addKV("Lease", span("val", dur(as.lease_left_s)) + span("dim", " left"), "assoc.lease_left_s");
    }
  } else if (role === "peer") {
    why = "Links with other peers and does not forward to a LAN.";
  }
  addKV("Node address", span("val", show(x.address)), "status.address");
  if (known(u.state) && u.state !== "off") {
    const c = u.state === "up" ? "ok" : u.state === "failed" ? "bad" : "warn";
    addKV("Forwarding", span(c, u.state.toUpperCase()) + " " + span("val", (u.inner || "radio0") + " <-> " + (u.interface || "?")) + " " + span("dim", u.ipv4 || ""), "uplink.state");
  } else if (role !== "peer") {
    addKV("Forwarding", span("dim", "off"), "uplink.state");
  }
  setText("n-role-sub", sub);
  setText("n-why", why);
  setHTML("n-kv", kv.join(""));
  const call = x.callsign || "this host";
  const lanIf = u.interface && u.interface !== "radio0" ? u.interface : u.inner && u.inner !== "radio0" ? u.inner : null;
  setText("n-diagram", diagram(role, call, known(u.state) && u.state !== "off" ? lanIf : null, u.ipv4, u.state, as));
}

// a small picture of the forwarding, in the pixel font
function diagram(role, call, lanIf, mode, state, as) {
  const c = String(call).slice(0, 10);
  const pad = (t, n) => (t + " ".repeat(n)).slice(0, n);
  if (role === "hotspot") {
    const l1 = " clients ~~radio0~~ [" + c + "]" + (lanIf ? " ==" + lanIf + "== LAN" : "  x  LAN");
    const l2 = " " + pad("10.73.0.x", 19) + pad(" hotspot", c.length + 2) + (lanIf ? "  " + (mode === "nat" ? "NAT" : "routed") : "    no uplink");
    return l1 + "\n" + l2;
  }
  if (role === "client") {
    const l1 = " hotspot ~~radio0~~ [" + c + "]" + (lanIf ? " ==" + lanIf + "== LAN hosts" : "  x  LAN");
    const l2 = " " + pad(as && known(as.hotspot_callsign) ? as.hotspot_callsign : "", 19) + pad(" client", c.length + 2) + (lanIf ? "  NAT" : "    no LAN NAT");
    return l1 + "\n" + l2;
  }
  if (role === "peer") return " peers ~~radio0~~ [" + c + "]   no forwarding";
  return "";
}

function renderNbrList(s) {
  const nb = (s["+neighbour"] || []).slice().sort((a, b) => (b.snr_db || -99) - (a.snr_db || -99));
  const str = (s["+stranger"] || []).filter((r) => !nb.some((n) => n.addr === r.addr));
  setText("nb-count", s.running ? nb.length + (nb.length === 1 ? " neighbour" : " neighbours") + (str.length ? ", " + str.length + " refused" : "") : "");
  $("nb-empty").hidden = !s.running || nb.length + str.length > 0;
  let h = "";
  for (const n of nb.slice(0, 10)) {
    const [m, mc, mt] = keyMark(n.auth, n.key_state);
    h += '<div class="nrow"><span class="mark ' + mc + '" data-tip="Key: ' + esc(mt) + '">' + m + "</span>" +
      '<span class="call val">' + esc(known(n.callsign) ? n.callsign : n.addr) + "</span>" +
      '<div class="m rssi"><span class="k" data-f="+neighbour.rssi_dbfs">RSSI</span> ' + span("val", show(n.rssi_dbfs, "dBFS", 0)) +
      '<div class="meter">' + bar((n.rssi_dbfs + 120), "val") + "</div></div>" +
      '<div class="m snr"><span class="k" data-f="+neighbour.snr_db">SNR</span> ' + span(snrCls(n.snr_db), show(n.snr_db, "dB", 1)) +
      '<div class="meter">' + bar(n.snr_db / 30 * 100, snrCls(n.snr_db)) + "</div></div>" +
      '<div class="m heard"><span class="k" data-f="+neighbour.last_heard_s">heard</span> ' + span(n.last_heard_s > 20 ? "warn" : "txt", dur(n.last_heard_s)) + span("dim", " ago") + "</div></div>";
  }
  for (const r of str.slice(0, 4)) {
    h += '<div class="nrow refused"><span class="mark bad">!</span><span class="call">' + esc(known(r.callsign) ? r.callsign : r.addr) + "</span>" +
      '<div class="m rssi"><span class="k">refused</span> ' + span("bad", WHY[r.why] || r.why) + "</div>" +
      '<div class="m snr"><span class="k">SNR</span> ' + span(snrCls(r.snr_db), show(r.snr_db, "dB", 1)) + "</div>" +
      '<div class="m heard"><a href="#stations">check key</a></div></div>';
  }
  setHTML("nlist", h);
}

const range = (a, b, s) => Array.from({ length: Math.floor((b - a) / s) + 1 }, (_, i) => a + i * s);

// -- stations -------------------------------------------------------------

function th(cols, table) {
  return "<thead><tr>" + cols.map((c) => "<th" + (c.f ? ' data-f="+' + table + "." + c.f + '"' : "") + (c.r ? ' class="r"' : "") + ">" + esc(c.t) + "</th>").join("") + "</tr></thead>";
}

function rows(cols, list, cls) {
  return "<tbody>" + list.map((r) => "<tr" + (cls ? ' class="' + cls(r) + '"' : "") + ">" + cols.map((c, i) =>
    "<td" + (c.r ? ' class="r' + (i ? "" : " first") + '"' : i ? "" : ' class="first"') + (i && c.t ? ' data-h="' + esc(c.t) + '"' : "") + ">" + c.v(r) + "</td>").join("") + "</tr>").join("") + "</tbody>";
}

function keyActions(callsign, fp, state, hot, changed) {
  const d = ' data-c="' + esc(callsign) + '" data-fp="' + esc(fp) + '" data-hot="' + (hot ? 1 : 0) + '" data-chg="' + (changed ? 1 : 0) + '"';
  let h = "";
  if (state !== "verified" && known(fp)) h += '<button class="b small" data-k="trust"' + d + ">Trust</button> ";
  if (state !== "denied") h += '<button class="b ghost small" data-k="deny"' + d + ">Deny</button> ";
  if (state === "verified" || state === "denied") h += '<button class="b ghost small" data-k="forget"' + d + ">Forget</button>";
  return h;
}

function renderStations(s) {
  const nb = s["+neighbour"] || [];
  const keys = s["+key"] || [];
  const keyOf = (fp) => keys.find((k) => k.fp === fp);
  setText("t-nbr-n", nb.length ? String(nb.length) : "");
  $("t-nbr-empty").hidden = nb.length > 0 || !s.running;
  const ncols = [
    { t: "Station", v: (n) => { const [m, mc, mt] = keyMark(n.auth, n.key_state); return '<span class="' + mc + '" data-tip="Key: ' + esc(mt) + '">' + m + "</span> " + span("val", known(n.callsign) ? n.callsign : n.addr); } },
    { t: "Address", f: "addr", v: (n) => esc(n.addr) },
    { t: "IPv4", f: "ipv4", v: (n) => esc(show(n.ipv4)) },
    { t: "Heard", f: "last_heard_s", r: 1, v: (n) => span(n.last_heard_s > 20 ? "warn" : "txt", dur(n.last_heard_s)) },
    { t: "RSSI", f: "rssi_dbfs", r: 1, v: (n) => span("val", show(n.rssi_dbfs, "dBFS", 1)) },
    { t: "SNR", f: "snr_db", r: 1, v: (n) => span(snrCls(n.snr_db), show(n.snr_db, "dB", 1)) + bar(n.snr_db / 30 * 100, snrCls(n.snr_db)) },
    { t: "CFO", f: "cfo_hz", r: 1, v: (n) => esc(signed(n.cfo_hz, "Hz")) },
    { t: "Prof TX/RX", f: "tx_profile", v: (n) => esc(show(n.tx_profile) + "/" + show(n.rx_profile)) },
    { t: "Frames", f: "rx_frames", r: 1, v: (n) => esc(show(n.rx_frames)) },
    { t: "Retries", f: "tx_retry", r: 1, v: (n) => span(n.tx_retry > 10 ? "warn" : "txt", show(n.tx_retry)) },
    { t: "BER", f: "ber_rx", v: (n) => esc(show(n.ber_rx)) },
    { t: "Role", f: "role", v: (n) => esc(show(n.role)) },
    { t: "Key", f: "auth", v: (n) => { const k = keyOf(n.fp); return keyActions(n.callsign, n.fp, k ? k.state : n.key_state, false, false) || span("dim", show(n.auth)); } },
  ];
  setHTML("t-nbr", nb.length ? th(ncols, "neighbour") + rows(ncols, nb) : "");

  const str = s["+stranger"] || [];
  $("c-refused").hidden = !str.length;
  setText("t-str-n", str.length ? String(str.length) : "");
  const scols = [
    { t: "Station", v: (r) => span("val", known(r.callsign) ? r.callsign : r.addr) },
    { t: "Reason", f: "why", v: (r) => span("bad", WHY[r.why] || r.why) + (r.key_changed ? span("bad", " KEY CHANGED") : "") + (r.joined ? span("warn", " wants to join") : "") },
    { t: "Fingerprint", f: "fp", v: (r) => span("val", show(r.fp)) },
    { t: "SNR", f: "snr_db", r: 1, v: (r) => span(snrCls(r.snr_db), show(r.snr_db, "dB", 1)) },
    { t: "Last frame", f: "age_s", r: 1, v: (r) => esc(dur(r.age_s)) },
    { t: "Frames", f: "frames", r: 1, v: (r) => esc(show(r.frames)) },
    { t: "", v: (r) => { const k = keyOf(r.fp); return keyActions(r.callsign, r.fp, k ? k.state : "", r.hotspot, r.key_changed); } },
  ];
  setHTML("t-str", str.length ? th(scols, "stranger") + rows(scols, str) : "");

  const nets = s["+network"] || [];
  $("c-nets").hidden = !nets.length;
  const ncols2 = [
    { t: "Network", v: (n) => (n.selected ? span("ok", "* ") : "") + span("val", show(n.name)) },
    { t: "Hotspot", f: "callsign", v: (n) => esc(show(n.callsign)) },
    { t: "Access", f: "closed", v: (n) => n.closed ? span("warn", "closed") : span("ok", "open") },
    { t: "Uplink", f: "uplink", v: (n) => n.uplink ? span("ok", "yes") : span("dim", "no") },
    { t: "Offers", f: "offer", v: (n) => esc(show(n.offer)) },
    { t: "SNR", f: "snr_db", r: 1, v: (n) => span(snrCls(n.snr_db), show(n.snr_db, "dB", 1)) },
    { t: "Key", f: "key_state", v: (n) => esc(show(n.key_state)) + (n.key_hotspot ? span("ok", " hotspot") : "") },
    { t: "", v: (n) => n.key_state !== "verified" || !n.key_hotspot ? keyActions(n.callsign, n.fp, n.key_hotspot ? n.key_state : "", true, false) : "" },
  ];
  setHTML("t-nets", nets.length ? th(ncols2, "network") + rows(ncols2, nets) : "");

  const cl = s["+client"] || [];
  $("c-clients").hidden = !(st.status && st.status.role === "hotspot");
  const ccols = [
    { t: "Client", v: (c) => span(c.present ? "val" : "dim", show(c.callsign)) },
    { t: "Address", f: "ipv4", v: (c) => esc(show(c.ipv4)) },
    { t: "Present", f: "present", v: (c) => c.present ? span("ok", "yes") : span("dim", "no") },
    { t: "Lease left", f: "lease_left_s", r: 1, v: (c) => esc(dur(c.lease_left_s)) },
    { t: "Key", f: "auth", v: (c) => esc(show(c.auth)) },
  ];
  setHTML("t-clients", cl.length ? th(ccols, "client") + rows(ccols, cl, (c) => c.active ? "" : "off") : '<tbody><tr><td class="dim">No client yet.</td></tr></tbody>');

  setText("own-fp", (s.auth || {}).fp || "--");
  const kcols = [
    { t: "Callsign", v: (k) => { const [m, mc] = keyMark("", k.state); return span(mc, m) + " " + span("val", k.callsign); } },
    { t: "Fingerprint", f: "fp", v: (k) => span("val", k.fp) },
    { t: "State", f: "state", v: (k) => span(k.state === "verified" ? "ok" : k.state === "denied" ? "bad" : "warn", k.state) + (k.hotspot ? span("dim", " hotspot") : "") },
    { t: "On air", f: "present", v: (k) => k.present ? span("ok", "now") : span("dim", "no") },
    { t: "Since", f: "since", v: (k) => esc(k.since ? new Date(k.since * 1000).toISOString().slice(0, 10) : "--") },
    { t: "", v: (k) => keyActions(k.callsign, k.fp, k.state, k.hotspot, false) },
  ];
  setHTML("t-keys", keys.length ? th(kcols, "key") + rows(kcols, keys) : '<tbody><tr><td class="dim">No keys known yet.</td></tr></tbody>');
  setText("t-keys-n", keys.length ? String(keys.length) : "");
}

document.addEventListener("click", async (e) => {
  const b = e.target.closest("button[data-k]");
  if (!b) return;
  const what = b.dataset.k, call = b.dataset.c, fp = b.dataset.fp;
  const who = known(fp) ? fp : call;
  if (what === "trust") return trustKey(call, fp, b.dataset.hot === "1", b.dataset.chg === "1");
  const q = what === "deny"
    ? "<p>Deny the key of <b>" + esc(call) + "</b> (" + esc(who) + ")? fartd then drops every frame signed with it, so a link with this station ends.</p>"
    : "<p>Forget the key of <b>" + esc(call) + "</b> (" + esc(who) + ")? It leaves the known-keys file and is heard again at its next frame, unconfirmed.</p>";
  if (await ask(what === "deny" ? "Deny key" : "Forget key", q, what === "deny" ? "Deny" : "Forget", "stop"))
    cmd(what + " " + who);
});

// A callsign has one trusted key. When it has another one already, fartd
// refuses "trust", and "replace CALLSIGN FINGERPRINT" denies the old key
// and trusts this one in one step, with the hotspot mark of the old key.
// The dialog says so before the operator agrees, and the command names the
// callsign that the dialog shows: fartd refuses a key that it heard for
// another callsign.
async function trustKey(call, fp, hot, changed) {
  const keys = st["+key"] || [];
  const other = keys.find((k) => k.callsign === call && k.state === "verified" && k.fp !== fp);
  const replace = (changed || other) && known(fp);
  const own = (st.auth || {}).fp || "--";
  const groups = String(fp).split("-").join(" ");
  let h = "";
  if (changed || other)
    h += '<div class="alert">KEY CHANGED: ' + esc(call) + " already has the trusted key " + esc(other ? other.fp : "another key") + ". This may be somebody else who uses the callsign." +
      (replace ? " If you go on, the old key is denied and this key takes its place." : "") + "</div>";
  h += "<p>Compare this fingerprint with the operator of <b>" + esc(call) + "</b> over another channel: in person, by phone or any other way that does not go through this radio link. Trust it only when every group is the same.</p>";
  h += '<div class="fp-big">' + esc(groups) + "</div>";
  h += "<p>The operator of " + esc(call) + " compares yours in the same way: <span class=\"fp\">" + esc(own) + "</span></p>";
  if (replace)
    h += "<p>The new key keeps the hotspot mark of the old key, if it had one.</p>";
  else
    h += '<label class="check"><input type="checkbox" id="trust-hot"' + (hot ? " checked" : "") + "> also as a hotspot key (it may sign the BEACON of a hotspot)</label>";
  const ok = replace
    ? await ask("Replace the key of " + call, h, "Same, replace the old key", "stop")
    : await ask("Trust the key of " + call, h, "Same, trust it", "go");
  const asHot = ok && !replace && $("trust-hot") && $("trust-hot").checked;
  if (ok) cmd(replace ? "replace " + call + " " + fp : "trust " + (known(fp) ? fp : call) + (asHot ? " hotspot" : ""));
}

// -- live controls of the status page ---------------------------------------

$("tx-on").onclick = async () => {
  const x = st.status || {}, tp = st.txpower || {};
  const h = "<p>The station then sends on <b>" + esc(mhz(x.rf_center_hz)) + "</b>, profile " + esc(show(x.phy_profile)) +
    ", at the level <b>" + esc(show(tp.name)) + "</b>, whenever it has frames to send and the channel is clear. Its HELLO frames go out even without traffic.</p>" +
    "<p>Check that the antenna or a dummy load is connected.</p>";
  if (await ask("Switch the transmitter on", h, "TX on", "go")) cmd("tx on");
};
$("tx-off").onclick = () => cmd("tx off");

$("txp").onchange = async (e) => {
  const i = Number(e.target.value);
  const l = (st["+level"] || []).find((v) => v.index === i);
  if (l && l.pa && !(await ask("Power amplifier", "<p>The level <b>" + esc(l.name) + "</b> switches the power amplifier on. Is the antenna attached to the connector?</p>", "Yes, set it", "stop"))) {
    e.target.value = (st.txpower || {}).index;
    return;
  }
  cmd("txpower " + i);
  e.target.blur();
};
$("lna").onchange = $("pga").onchange = (e) => { cmd("rxgain " + $("lna").value + " " + $("pga").value); e.target.blur(); };
$("att").onchange = (e) => {
  // split evenly in 0.5 dB steps, the first one takes the odd step (as
  // the field UI of the LinHT does)
  const t = Number(e.target.value);
  const a1 = Math.ceil(t) / 2, a2 = t - a1;
  cmd("atten " + a1.toFixed(1) + " " + Math.max(0, a2).toFixed(1));
  e.target.blur();
};

for (const b of document.querySelectorAll("button[data-svc]")) {
  b.onclick = async () => {
    const a = b.dataset.svc;
    if (a !== "start" && !(await ask(a === "stop" ? "Stop fartd" : "Restart fartd",
      a === "stop" ? "<p>The station then neither sends nor receives until fartd starts again.</p>" : "<p>The station is off the air for a few seconds, and its neighbours see it leave.</p>",
      a === "stop" ? "Stop" : "Restart", "stop"))) return;
    try {
      await api("/api/service", { action: a });
      toast("fartd: " + a, "ok");
    } catch (e) {
      toast("fartd " + a + ": " + e.message, "bad");
    }
  };
}

// -- polling ---------------------------------------------------------------

let pollTimer = null;
async function poll1() {
  try {
    st = await api("/api/state");
  } catch (e) {
    st = { time: Date.now() / 1000, running: false, error: "fart-web does not answer: " + e.message, service: "" };
  }
  render();
}

async function poll() {
  clearTimeout(pollTimer);
  if (!document.hidden) await poll1();
  pollTimer = setTimeout(poll, 1000);
}
document.addEventListener("visibilitychange", () => { if (!document.hidden) poll(); });

async function loadInfo() {
  try {
    info = await api("/api/info");
    setText("foot-ver", info.version ? "Installed version " + info.version + "." : "");
  } catch (e) { /* the next try */ }
}

// -- waterfall ---------------------------------------------------------------

// The eight colours of the LinHT waterfall (ui_draw.h, enum fu_colour),
// lowest level first: BG, BAR, SEL, VAL, OK, WARN, BAD, TXT. The canvas
// is a screen of its own, so it keeps these colours in the light theme.
const WF_COLOURS = [[0, 0, 0], [0, 30, 90], [0, 70, 170], [80, 230, 255],
  [60, 255, 60], [255, 200, 0], [255, 60, 50], [255, 255, 255]];
const WF_ROWS = 240;
const wf = $("wf");
const wfx = wf.getContext("2d");
let wfLo = -110, wfSpan = 40, wfSince = 0, wfTimer = null, wfPaused = false, wfFirst = true;
let wfHist = [];            // dB arrays, newest first
let wfMeta = { center: 0, bin: 244.14, bins: 256 };
wfx.fillStyle = "#000";
wfx.fillRect(0, 0, wf.width, wf.height);

function wfLegend() {
  const step = wfSpan / 8;
  setHTML("wf-legend", WF_COLOURS.map((c, i) => '<span><i style="background:rgb(' + c + ')"></i>' +
    (i === 0 ? "&lt; " + (wfLo + step).toFixed(0) : i === 7 ? "&gt; " + (wfLo + 7 * step).toFixed(0) + " dBFS" : (wfLo + i * step).toFixed(0)) + "</span>").join(""));
}

function wfAxis() {
  const span = wfMeta.bins * wfMeta.bin;
  if (!span) return;
  const stepK = span > 150000 ? 50 : span > 80000 ? 20 : 10;
  let h = "";
  for (let k = -Math.floor(span / 2000 / stepK) * stepK; k <= span / 2000; k += stepK) {
    const p = (k * 1000 / span + 0.5) * 100;
    if (p < 3 || p > 97) continue;
    h += '<span style="left:' + p.toFixed(2) + '%">' + (k > 0 ? "+" : "") + k + "</span>";
  }
  setHTML("wf-axis", h + '<span style="left:98.5%" class="dim">kHz</span>');
  setText("wf-span", (span / 1000).toFixed(1) + " kHz");
  const bw = (st.status || {}).occupied_bw_hz;
  const ch = $("wf-chan");
  if (isNum(bw) && bw > 0) {
    const w = Math.min(100, bw / span * 100);
    ch.style.left = (50 - w / 2) + "%";
    ch.style.width = w + "%";
    ch.hidden = false;
  } else {
    ch.hidden = true;
  }
}

function wfRow(r) {
  const hex = r[$("wf-mode").value] || r.max || "";
  const n = hex.length / 2;
  if (!n) return;
  const db = new Float32Array(n);
  for (let i = 0; i < n; i++) db[i] = -127.5 + 0.5 * parseInt(hex.substr(2 * i, 2), 16);
  wfHist.unshift(r.n ? db : null);
  if (wfHist.length > WF_ROWS) wfHist.length = WF_ROWS;
  if (wf.width !== n) {
    wf.width = n;
    wfx.fillStyle = "#000";
    wfx.fillRect(0, 0, wf.width, wf.height);
  }
  wfx.drawImage(wf, 0, 0, wf.width, wf.height - 1, 0, 1, wf.width, wf.height - 1);
  const img = wfx.createImageData(n, 1);
  if (!r.n) {
    // all samples blanked by our own bursts: a dark blue row
    for (let i = 0; i < n; i++) img.data.set([0, 30, 90, 255], 4 * i);
    wfx.putImageData(img, 0, 0);
    return;
  }
  // colour range as on the LinHT: the noise in the two darkest colours,
  // 3 to 7 dB per colour, at most 1 dB of change per row
  const sorted = Array.from(db).sort((a, b) => a - b);
  const floor = sorted[Math.floor(n / 2)], peak = sorted[n - 1];
  const lo = floor - 2;
  const span = Math.min(56, Math.max(24, peak - lo + 3));
  if (wfFirst) {
    wfLo = lo;
    wfSpan = span;
    wfFirst = false;
  }
  wfLo += Math.max(-1, Math.min(1, lo - wfLo));
  wfSpan += Math.max(-1, Math.min(1, span - wfSpan));
  for (let i = 0; i < n; i++) {
    let c = Math.floor((db[i] - wfLo) / wfSpan * 8);
    c = c < 0 ? 0 : c > 7 ? 7 : c;
    img.data.set(WF_COLOURS[c], 4 * i);
    img.data[4 * i + 3] = 255;
  }
  wfx.putImageData(img, 0, 0);
  setText("wf-c", mhz(r.center_hz));
  const pk = db.indexOf(peak);
  setText("wf-p", peak.toFixed(1) + " dBFS at " + signed(+((pk - n / 2) * wfMeta.bin / 1000).toFixed(1), "kHz"));
  setText("wf-f", floor.toFixed(1) + " dBFS");
  $("wf-clip").hidden = !r.clip;
}

async function wfPoll() {
  clearTimeout(wfTimer);
  if (page !== "waterfall" || document.hidden) return;
  if (!wfPaused) {
    try {
      const s = await api("/api/spectrum?since=" + wfSince);
      const sp = s.spectrum || {};
      if (s.error) setText("wf-state", s.error, "warn");
      else setText("wf-state", sp.scan ? "scan" : "", "warn");
      if (isNum(sp.bin_hz) && (sp.bin_hz !== wfMeta.bin || sp.bins !== wfMeta.bins)) {
        wfMeta.bin = sp.bin_hz;
        wfMeta.bins = sp.bins || 256;
        wfAxis();
      }
      if (isNum(sp.seq) && sp.seq < wfSince) wfSince = 0;     // fartd restarted
      for (const r of s.rows || []) {
        if (r.seq > wfSince) {
          wfRow(r);
          wfSince = r.seq;
        }
      }
      wfLegend();
    } catch (e) {
      setText("wf-state", "no spectrum: " + e.message, "warn");
    }
  }
  wfTimer = setTimeout(wfPoll, 250);
}

function wfStart() {
  wfAxis();
  wfLegend();
  wfPoll();
}

$("wf-pause").onclick = () => {
  wfPaused = !wfPaused;
  $("wf-pause").textContent = wfPaused ? "Run" : "Pause";
};
$("wf-mode").onchange = (e) => e.target.blur();

function wfCursor(e) {
  const fr = $("wf-frame").getBoundingClientRect();
  const fx = (e.clientX - fr.left) / fr.width, fy = (e.clientY - fr.top) / fr.height;
  if (fx < 0 || fx > 1 || fy < 0 || fy > 1) return wfCursorOff();
  const span = wfMeta.bins * wfMeta.bin;
  const off = (fx - 0.5) * span;
  const row = Math.floor(fy * WF_ROWS), bin = Math.min(wfMeta.bins - 1, Math.floor(fx * wfMeta.bins));
  const d = wfHist[row];
  const c = $("wf-cursor");
  c.style.display = "block";
  c.style.left = Math.round(fx * fr.width) - 1 + "px";
  const rd = $("wf-read");
  rd.style.display = "block";
  rd.textContent = signed(+(off / 1000).toFixed(2), "kHz") + "  " + mhz(wfMeta.center + off) +
    "  " + (d ? d[bin].toFixed(1) + " dBFS" : "--") + "  -" + (row / 4).toFixed(1) + " s";
}
function wfCursorOff() {
  $("wf-cursor").style.display = "none";
  $("wf-read").style.display = "none";
}
$("wf-frame").addEventListener("pointermove", wfCursor);
$("wf-frame").addEventListener("pointerdown", wfCursor);
$("wf-frame").addEventListener("pointerleave", wfCursorOff);

function renderWfSide(s) {
  const x = s.status || {};
  wfMeta.center = x.rf_center_hz || wfMeta.center;
  const b = s.busy || {};
  const bi = busyInfo(s);
  stateWord("wb-word", bi);
  setText("wb-why", bi.why);
  setText("wb-share", show(b.share_pct, "%", 0) + (isNum(b.window_s) ? " of " + b.window_s + " s" : ""), "val");
  setHTML("wb-car", isNum(b.carrier_db) ? span(b.carrier ? "bad" : "val", b.carrier_db.toFixed(1) + " dB") : "--");
  setText("wb-carhz", isNum(b.carrier_hz) ? signed(+(b.carrier_hz / 1000).toFixed(1), "kHz") : "--", "val");
  setText("wb-chg", show(b.changes), "val");
  const rc = s.rec || {};
  if (rc.active) setHTML("rec-state", span("fill-bad", "REC") + " " + span("val", dur(rc.seconds)) + " " + span("dim", String(rc.path).split("/").pop()));
  else setHTML("rec-state", rc.dir === "-" ? span("dim", "off: no [rec] dir") : span("dim", "not recording"));
  setText("rec-used", isNum(rc.used_mb) ? rc.used_mb.toFixed(1) + " of " + rc.budget_mb + " MB, " + show(rc.files) + " files" : "--", "val");
  setText("rec-left", isNum(rc.left_s) ? dur(rc.left_s) : "--", "val");
  $("rec-start").disabled = !s.running || !!rc.active || rc.dir === "-";
  $("rec-stop").disabled = !s.running || !rc.active;
  if (wfMeta.bw !== x.occupied_bw_hz) {
    wfMeta.bw = x.occupied_bw_hz;
    wfAxis();
  }
}

$("rec-start").onclick = () => {
  const l = $("rec-label").value.trim().replace(/[^0-9A-Za-z_-]/g, "").slice(0, 32);
  cmd("rec start" + (l ? " " + l : ""));
};
$("rec-stop").onclick = () => cmd("rec stop");

// -- settings ------------------------------------------------------------------

const ROLE_FIELDS = {
  hotspot: ["network_name", "open", "beacon_mode", "forward_if", "forward_mode"],
  client: ["network", "forward_if"],
  peer: [],
};
const BASE_FIELDS = ["callsign", "auth_mode", "center_hz", "freq_corr_hz", "profile_mode", "profile", "lna", "pga", "tx_at_start", "role"];
const LABELS = {
  callsign: "callsign", auth_mode: "signed links", center_hz: "carrier", freq_corr_hz: "correction",
  profile: "profile", profile_mode: "profile choice", lna: "LNA", pga: "PGA", tx_at_start: "TX at start", role: "role",
  network_name: "network name", open: "network", beacon_mode: "beacon", network: "join network",
  forward_if: "forwarding interface", forward_mode: "forwarding IPv4",
};

async function loadConfig() {
  try {
    cfg = await api("/api/config");
  } catch (e) {
    toast("settings: " + e.message, "bad");
    return;
  }
  fillForm();
}

function fillForm() {
  if (!cfg) return;
  $("s-callsign").value = cfg.callsign;
  $("s-auth").value = cfg.auth_mode;
  $("s-freq").value = (cfg.center_hz / 1e6).toFixed(6).replace(/0{1,2}$/, "");
  $("s-corr").value = cfg.freq_corr_hz;
  const profs = info.profiles && info.profiles.length ? info.profiles.map((p) => [p.id, "P" + p.id + "  " + p.name + "  " + (p.occupied_bw_hz / 1000).toFixed(1) + " kHz"])
    : range(1, 15, 1).map((p) => [p, "P" + p + (p <= 6 ? "  25 kHz" : p <= 13 ? "  110 kHz" : "  350 kHz")]);
  options($("s-prof"), profs, cfg.profile);
  $("s-pmode").value = cfg.profile_mode || "fixed";
  options($("s-lna"), range(0, 48, 6).map((v) => [v, v]), cfg.lna);
  options($("s-pga"), range(0, 30, 2).map((v) => [v, v]), cfg.pga);
  $("row-gains").hidden = !cfg.gains;
  $("s-txstart").checked = cfg.tx_at_start;
  for (const r of document.querySelectorAll('input[name="role"]')) r.checked = r.value === cfg.role;
  $("s-netname").value = cfg.network_name;
  $("s-open").value = String(cfg.open);
  $("s-beacon").value = cfg.beacon_mode;
  $("s-network").value = cfg.network;
  ifOptions(cfg.forward_if);
  for (const r of document.querySelectorAll('input[name="fwdmode"]')) r.checked = r.value === cfg.forward_mode;
  setHTML("s-pa", cfg.pa_allow ? span("bad", "OPEN") : span("ok", "LOCKED"));
  $("row-pa").hidden = !(cfg.pa_allow || (st["+level"] || []).some((l) => l.pa));
  $("s-freq-help").textContent = "Centre of the channel, which must be the same at both stations of a link." +
    (isNum(cfg.tx_min_hz) && isNum(cfg.tx_max_hz) ? " The RF path helper transmits only between " + (cfg.tx_min_hz / 1e6).toFixed(3) + " and " + (cfg.tx_max_hz / 1e6).toFixed(3) + " MHz, with the whole bandwidth of the profile inside." : "");
  formChanged();
}

// The rate groups of the profiles: with [mac] rate the station chooses
// the profile towards each neighbour inside the group of its start profile.
const RATE_GROUPS = [[2, 6, "25 kHz"], [7, 13, "110 kHz"]];
function rateGroup(p) {
  for (const g of RATE_GROUPS) if (p >= g[0] && p <= g[1]) return g[2] + " (P" + g[0] + " to P" + g[1] + ")";
  return "(P" + show(p) + ")";
}

function ifOptions(cur) {
  const ifs = info.interfaces || [];
  const list = [["none", "off"]].concat(ifs.map((i) => [i.name, i.name + (i.ipv4 && i.ipv4.length ? "  " + i.ipv4[0] : "") + (i.state && i.state !== "up" ? "  (" + i.state + ")" : "")]));
  const names = (cfg && cfg.interfaces) || [];
  for (const n of names) if (!list.some((l) => l[0] === n)) list.push([n, n]);
  if (cur && !list.some((l) => l[0] === cur)) list.push([cur, cur + "  (not on this host)"]);
  options($("s-fwdif"), list, cur);
}

function formValues() {
  const role = (document.querySelector('input[name="role"]:checked') || {}).value || "peer";
  const mhzv = parseFloat(String($("s-freq").value).replace(",", "."));
  return {
    callsign: $("s-callsign").value.trim().toUpperCase(),
    auth_mode: $("s-auth").value,
    center_hz: isFinite(mhzv) ? Math.round(mhzv * 1e6) : NaN,
    freq_corr_hz: Number($("s-corr").value),
    profile: Number($("s-prof").value),
    profile_mode: $("s-pmode").value,
    lna: Number($("s-lna").value),
    pga: Number($("s-pga").value),
    tx_at_start: $("s-txstart").checked,
    role,
    network_name: $("s-netname").value.trim(),
    open: $("s-open").value === "true",
    beacon_mode: $("s-beacon").value,
    network: $("s-network").value.trim() || "any",
    forward_if: role === "peer" ? "none" : $("s-fwdif").value,
    forward_mode: (document.querySelector('input[name="fwdmode"]:checked') || {}).value || "routed",
  };
}

function relevant(v) {
  return BASE_FIELDS.filter((k) => (k !== "lna" && k !== "pga") || (cfg && cfg.gains))
    .concat(ROLE_FIELDS[v.role] || []);
}

function validate(v) {
  const e = {};
  if (!/^[A-Z0-9]{1,3}[0-9][A-Z0-9]{0,4}(-[0-9]{1,2})?$/.test(v.callsign)) e.callsign = "Letters and digits with a digit inside, for example N0CALL or N0CALL-4.";
  if (!isFinite(v.center_hz) || v.center_hz < 400e6 || v.center_hz > 510e6) e.center_hz = "400 to 510 MHz.";
  else if (cfg && isNum(cfg.tx_min_hz) && (v.center_hz < cfg.tx_min_hz || v.center_hz > cfg.tx_max_hz)) e.center_hz = "Outside the transmit range of the helper: the station could only receive here.";
  if (!Number.isInteger(v.freq_corr_hz) || Math.abs(v.freq_corr_hz) > 100000) e.freq_corr_hz = "A whole number of Hz, -100000 to 100000.";
  if (v.profile_mode === "adaptive" && !RATE_GROUPS.some((g) => v.profile >= g[0] && v.profile <= g[1])) e.profile = "The adaptive choice starts on P2 to P6 or P7 to P13.";
  if (v.role === "hotspot" && !/^[0-9A-Za-z_.-]{1,32}$/.test(v.network_name)) e.network_name = "1 to 32 of A-Z a-z 0-9 _ . -";
  if (v.role === "client" && v.network !== "any" && !/^[0-9A-Za-z_.-]{1,32}$/.test(v.network)) e.network = "any, or a network name.";
  if (v.role !== "peer" && v.callsign === "N0CALL") e.callsign = "The roles client and hotspot need your callsign.";
  return e;
}

function changes(v) {
  if (!cfg) return [];
  return relevant(v).filter((k) => String(v[k]) !== String(cfg[k]));
}

function fmtVal(k, v) {
  if (k === "center_hz") return mhz(v);
  if (k === "freq_corr_hz") return v + " Hz";
  if (k === "tx_at_start") return v ? "on" : "off";
  if (k === "open") return v ? "open" : "closed";
  if (k === "forward_if") return v === "none" ? "off" : v;
  if (k === "profile") return "P" + v + " " + profName(v);
  return String(v);
}

const FWD = {
  peer: {
    intro: "A peer does not forward, so to connect radio0 with a LAN of this host, choose the role hotspot (its clients reach the LAN) or client (the hosts of the LAN reach the network of the hotspot).",
  },
  hotspot: {
    intro: "The uplink of the hotspot: the clients reach the LAN through this host. The main use of routed is a HAMNET backlink.",
    ifh: "The network of this host that the clients reach. Off forwards nothing, and the clients then reach only the hotspot and each other.",
    routed: "Routed: the clients keep their addresses from the pool (10.73.0.x with the files of the installer). The LAN must route that subnet back to this host, as a HAMNET router does with a static route for 10.73.0.0/24 to the LAN address of this host. Every client is then reachable from the whole HAMNET.",
    nat: "NAT: the clients leave with the address of this host on the LAN. It works behind any home router or with the shared connection of a laptop, but nobody in the LAN can open a connection to a client.",
  },
  client: {
    intro: "LAN NAT of the client: the hosts of the LAN reach the network of the hotspot behind the one address that this client got from its hotspot.",
    ifh: "The network of this host whose hosts reach the radio network. Its hosts get their addresses and their route through this host from the DHCP server of the LAN, not from fartd. With Off only this host uses the radio network.",
  },
};

function formChanged() {
  if (!cfg) return;
  const v = formValues();
  for (const l of document.querySelectorAll("#s-roles label")) l.classList.toggle("on", l.dataset.r === v.role);
  for (const e of document.querySelectorAll("#f-set .r-hot")) e.classList.toggle("hide", v.role !== "hotspot");
  for (const e of document.querySelectorAll("#f-set .r-cli")) e.classList.toggle("hide", v.role !== "client");
  $("row-fwd-if").classList.toggle("hide", v.role === "peer");
  const f = FWD[v.role];
  $("fwd-intro").textContent = f.intro;
  if (f.ifh) $("fwd-if-help").textContent = f.ifh;
  $("fwd-mode-help").textContent = v.forward_mode === "nat" ? f.nat || "" : f.routed || "";
  const iface = v.forward_if !== "none" ? v.forward_if : null;
  setText("fwd-diagram", diagram(v.role, v.callsign || "this host", iface, v.forward_mode, "", null));
  const ch = changes(v);
  const err = validate(v);
  for (const row of document.querySelectorAll("#f-set .row[data-k]")) {
    const k = row.dataset.k;
    const isCh = ch.includes(k) || (k === "lna" && ch.includes("pga"));
    row.classList.toggle("changed", isCh);
    let e = row.querySelector(".err");
    const msg = err[k] && relevant(v).includes(k) ? err[k] : "";
    if (msg && !e) {
      e = document.createElement("span");
      e.className = "err";
      row.querySelector(".ctl").appendChild(e);
    }
    if (e) e.textContent = msg;
  }
  const nerr = Object.keys(err).filter((k) => relevant(v).includes(k)).length;
  setText("save-msg", nerr ? nerr + " field" + (nerr > 1 ? "s need" : " needs") + " a fix." : ch.length ? ch.length + " change" + (ch.length > 1 ? "s" : "") + ": " + ch.map((k) => LABELS[k]).join(", ") + "." : "No changes.", nerr ? "msg bad" : ch.length ? "msg warn" : "msg dim");
  $("s-save").disabled = !ch.length || nerr > 0;
  $("s-undo").disabled = !ch.length;
}

function renderSettingsLive(s) {
  const nets = s["+network"] || [];
  setHTML("nets-heard", ['<option value="any">'].concat(nets.map((n) => '<option value="' + esc(n.name) + '">' + esc(n.callsign) + "</option>")).join(""));
}

$("f-set").addEventListener("input", formChanged);
$("f-set").addEventListener("change", formChanged);
$("s-undo").onclick = () => fillForm();
$("f-set").onsubmit = async (e) => {
  e.preventDefault();
  const v = formValues();
  const ch = changes(v);
  if (!ch.length) return;
  let h = "<p>These settings change:</p><ul class=\"changes\">" + ch.map((k) => "<li>" + esc(LABELS[k]) + ": " + span("dim", fmtVal(k, cfg[k])) + " -&gt; " + span("val", fmtVal(k, v[k])) + "</li>").join("") + "</ul>";
  h += "<p>fart-web writes the files and restarts fartd, so the station is off the air for a few seconds. When fartd does not come back with them within 30 s, the old files come back.</p>";
  if (ch.includes("tx_at_start") && v.tx_at_start) h += '<div class="alert">With TX at start on, the transmitter is on as soon as fartd starts.</div>';
  if (ch.includes("role")) h += "<p>A new role ends every link and association of the station.</p>";
  if (!(await ask("Save and restart fartd", h, "Save and restart", "go"))) return;
  const body = {};
  for (const k of relevant(v)) body[k] = v[k];
  body.role = v.role;
  if (v.role === "peer") body.forward_if = "none";
  try {
    const r = await api("/api/config", body);
    toast(r.note || "saved, fartd restarts", r.note ? "warn" : "ok");
    cfg = Object.assign({}, cfg, body);
    formChanged();
    setTimeout(poll1, 300);
  } catch (err) {
    toast(err.message, "bad");
  }
};

// -- tests ---------------------------------------------------------------------

function renderTestsTargets(s) {
  const nb = s["+neighbour"] || [];
  const ping = nb.filter((n) => known(n.ipv4)).map((n) => [String(n.ipv4).split("/")[0], (n.callsign || n.addr) + "  " + String(n.ipv4).split("/")[0]]);
  const as = s.assoc || {};
  if (known(as.gateway)) ping.unshift([as.gateway, "gateway " + as.gateway]);
  for (const c of s["+client"] || []) if (known(c.ipv4)) ping.push([String(c.ipv4).split("/")[0], c.callsign + "  " + String(c.ipv4).split("/")[0]]);
  if (document.activeElement !== $("ping-to")) options($("ping-to"), [["", "choose a station"]].concat(ping), $("ping-to").value);
  const tr = nb.map((n) => [n.addr, (n.callsign || "") + "  " + n.addr]);
  if (document.activeElement !== $("tr-to")) options($("tr-to"), [["", "choose a neighbour"]].concat(tr), $("tr-to").value);
}

$("ping-to").onchange = (e) => { if (e.target.value) $("ping-addr").value = e.target.value; };
$("ping-go").onclick = async () => {
  const addr = $("ping-addr").value.trim();
  if (!addr) return toast("choose a station or type an address", "warn");
  $("ping-out").textContent = "ping " + addr + " ...";
  try {
    const r = await api("/api/ping", { addr, count: Number($("ping-n").value) || 5 });
    $("ping-out").textContent = r.text;
  } catch (e) {
    $("ping-out").textContent = e.message;
  }
};

$("tr-go").onclick = async () => {
  const to = $("tr-to").value;
  if (!to) return toast("choose a neighbour", "warn");
  const n = Number($("tr-count").value) || 0;
  const c = "traffic " + to + "," + (Number($("tr-rate").value) || 1) + "," + (Number($("tr-size").value) || 200) + (n ? "," + n : "") + ($("tr-echo").checked ? (n ? "" : ",0") + ",echo" : "");
  if (await ask("Traffic generator", "<p>Send " + (n ? n : "endless") + " test packets to " + esc(to) + "? They keep the channel busy for other stations while they run.</p>", "Start", "go")) cmd(c);
};
$("tr-stop").onclick = () => cmd("traffic off");

let testTimer = null;
async function testPoll() {
  clearTimeout(testTimer);
  if (page !== "tests" || document.hidden) return;
  try {
    const t = rawParse(await api("/api/read?cmd=test")).test || {};
    const keys = ["traffic", "dst", "rate_pps", "size", "tx", "tx_refused", "rx", "rx_lost", "rx_corrupt", "latency_avg_ms", "latency_max_ms", "rtt_avg_ms", "rtt_max_ms"];
    setHTML("t-test", keys.filter((k) => t[k] !== undefined).map((k) => '<dt data-f="test.' + k + '">' + esc(k) + '</dt><dd class="val">' + esc(t[k]) + "</dd>").join(""));
  } catch (e) { /* fartd down */ }
  testTimer = setTimeout(testPoll, 2000);
}

options($("raw-cmd"), READ_CMDS.map((c) => [c, c]), "status");
$("raw-go").onclick = async () => {
  const c = $("raw-cmd").value;
  const out = $("raw-out");
  out.textContent = "...";
  try {
    const raw = await api("/api/read?cmd=" + encodeURIComponent(c));
    out.innerHTML = raw.split("\n").map((line) => {
      const m = line.match(/^(\w+\.\w+)=/) || line.match(/^(\w+) \w+=/);
      if (!m) return esc(line);
      const ref = m[1].includes(".") ? m[1] : "+" + m[1];
      return '<span data-f="' + esc(ref) + '">' + esc(line) + "</span>";
    }).join("\n");
    loadFields();
  } catch (e) {
    out.textContent = e.message;
  }
};

// -- log -------------------------------------------------------------------------

let logTimer = null;
async function loadLog() {
  clearTimeout(logTimer);
  const src = $("log-src").value;
  $("log-title").textContent = src === "journal" ? "Journal of fartd" : (info.etc || "/etc/fart") + "/" + src;
  try {
    const text = src === "journal" ? await api("/api/log?n=" + $("log-n").value) : await api("/api/file/" + src);
    const q = $("log-grep").value.trim().toLowerCase();
    const lines = String(text).split("\n").filter((l) => !q || l.toLowerCase().includes(q));
    const out = $("log-out");
    const atEnd = out.scrollHeight - out.scrollTop - out.clientHeight < 30;
    out.innerHTML = lines.map((l) => {
      const c = src === "journal" ? (/\b(error|fatal|fail(ed)?|cannot)\b/i.test(l) ? "e" : /\bwarn(ing)?\b/i.test(l) ? "w" : "") : /^\s*[#;]/.test(l) ? "d" : "";
      return c ? '<span class="' + c + '">' + esc(l) + "</span>" : esc(l);
    }).join("\n") || (src === "journal" ? "(empty)" : "(no such file)");
    if (atEnd || src !== "journal") out.scrollTop = src === "journal" ? out.scrollHeight : 0;
  } catch (e) {
    $("log-out").textContent = e.message;
  }
  try {
    const rec = await api("/api/rec");
    setText("rec-dir", rec.dir || "");
    const cols = [
      { t: "File", v: (f) => '<a href="/api/rec/' + encodeURIComponent(f.name) + '">' + esc(f.name) + "</a>" },
      { t: "Size", r: 1, v: (f) => esc((f.bytes / 1e6).toFixed(1) + " MB") },
      { t: "Time", v: (f) => esc(new Date(f.time * 1000).toISOString().slice(0, 19).replace("T", " ") + " UTC") },
    ];
    setHTML("t-rec", rec.files && rec.files.length ? th(cols, "") + rows(cols, rec.files.slice().reverse()) :
      '<tbody><tr><td class="dim">' + (rec.dir ? "No recordings in " + esc(rec.dir) + "." : "Recordings are off: fartd.ini has no [rec] dir.") + "</td></tr></tbody>");
  } catch (e) { /* the journal shows enough */ }
  if ($("log-auto").checked && page === "log") logTimer = setTimeout(loadLog, 3000);
}
$("log-go").onclick = loadLog;
$("log-src").onchange = loadLog;
$("log-n").onchange = loadLog;
$("log-auto").onchange = loadLog;
let grepTimer = null;
$("log-grep").oninput = () => { clearTimeout(grepTimer); grepTimer = setTimeout(loadLog, 300); };

// -- help: the field reference -------------------------------------------------------

async function renderFields() {
  const f = await loadFields();
  const q = $("field-q").value.trim().toLowerCase();
  const secs = Object.keys(f);
  if (!secs.length) {
    setHTML("fieldref", '<p class="dim">fart-web found no fartctl, so the descriptions are missing. fartctl help COMMAND gives them on the station.</p>');
    return;
  }
  let h = "";
  let n = 0;
  for (const s of secs) {
    const items = Object.entries(f[s]).filter(([k, v]) => k && (!q || (s + "." + k).toLowerCase().includes(q) || v[1].toLowerCase().includes(q)));
    if (!items.length) continue;
    n += items.length;
    if (n > 400) break;
    h += '<div class="sec"><h3>' + esc(s.startsWith("+") ? "table " + s.slice(1) : s) + "</h3><dl>" +
      items.map(([k, v]) => "<dt>" + esc((s.startsWith("+") ? s.slice(1) + " " : s + ".") + k) + "</dt><dd>" + esc(v[1]) + (v[0] ? ' <span class="u">(' + esc(v[0]) + ")</span>" : "") + "</dd>").join("") + "</dl></div>";
  }
  setHTML("fieldref", h || '<p class="dim">No field matches.</p>');
}
$("field-q").oninput = renderFields;

// -- start ---------------------------------------------------------------------

(async function start() {
  await Promise.all([loadInfo(), api("/api/config").then((c) => { cfg = c; }).catch(() => {})]);
  fromHash();
  poll();
  setInterval(loadInfo, 30000);
})();
