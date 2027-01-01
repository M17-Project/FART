#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Host tests of platform/linht/field-test/field-test.py without fartd: schedule,
time estimate, skip rule, level limits, the PA interlock in the fartd ini,
verdicts, the ini rewriter. The two-unit flow with the real fartd is
platform/linht/tests/field_test_sim.py (needs root, run in the sim container)."""
import importlib.util
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.join(HERE, "..", "..", "..")
spec = importlib.util.spec_from_file_location(
    "ft", os.path.join(HERE, "..", "field-test", "field-test.py"))
ft = importlib.util.module_from_spec(spec)
spec.loader.exec_module(ft)
fails = 0


def check(c, what):
    global fails
    if not c:
        fails += 1
        print("FAIL:", what)


conf = ft.read_conf(os.path.join(HERE, "..", "configs", "field-test.conf"))
check(conf["pa_allow"] == "no", "the installed config does not allow the PA")
levels = {n: ft.parse_level(conf["level_" + n]) for n in ft.LEVEL_NAMES}
ft.check_levels(levels, 0.5, -18.5)
# The top level (3 W at -18.5 dB) is in the table, but the default limit
# of -20.5 dB leaves it out of the run.
check(levels["pa_3w"]["drive"] == -18.5, "top level: drive -18.5 dB")
check(conf["pa_max_drive"] == "-20.5" and conf["dropped_levels"] == "pa_3w",
      "default limit drops the top levels (%s)" % conf["dropped_levels"])
try:
    ft.check_levels(levels, 0.5)
    check(False, "check_levels accepts -19.5 dB with the default limit")
except ValueError:
    pass
c2 = dict(conf, pa_max_drive="-18.5",
          levels_order="bench, bench9, pa_50mw, pa_100mw, pa_500mw, pa_1w, pa_2w, pa_3w")
ft.drive_limit(c2)
check(c2["dropped_levels"] == "" and c2["levels_order"].endswith("pa_2w, pa_3w"),
      "limit -18.5 dB keeps the top levels")
try:
    ft.drive_limit(dict(conf, pa_max_drive="-17.5"))
    check(False, "pa_max_drive -17.5 accepted")
except ValueError:
    pass
check(levels["pa_1w"]["drive"] == -23.5 and levels["pa_2w"]["drive"] == -20.5,
      "PA drives -23.5 and -20.5 dB")
check(levels["pa_50mw"]["drive"] == -36.5 and levels["pa_100mw"]["drive"] == -32.5 and
      levels["pa_500mw"]["drive"] == -26.5 and
      all(levels[n]["pa"] == 1 for n in ("pa_50mw", "pa_100mw", "pa_500mw")),
      "intermediate levels: PA on, drive -42.5 and -32.5 dB")
check(ft.ini_names(conf) == ["bench", "bench9", "pa_50mw", "pa_100mw", "pa_500mw", "pa_1w",
                            "pa_2w"],
      "level table order")
for n in ("bench3", "bench6", "bench9"):
    check(levels[n]["pa"] == 0 and levels[n]["mixer"] == -7.5, "%s: PA off, mixer max" % n)
check(abs(ft.level_dbm(levels["bench9"], 0.5, 53) - ft.level_dbm(levels["bench"], 0.5, 53)
          - 9.0) < 1e-9, "bench9 is 9 dB above bench")

# Level limits
for bad, why in (({"pa_2w": "33:1:-9.5:-9"}, "drive above -20.5"),
                 ({"pa_2w": "33:0:-11.5:-9"}, "PA level without the PA"),
                 ({"bench": "est:0:-7.5:-6"}, "other bench level"),
                 ({"bench": "est:1:-7.5:-9"}, "bench with the PA")):
    lv = dict(levels)
    for k, v in bad.items():
        lv[k] = ft.parse_level(v)
    try:
        ft.check_levels(lv, 0.5)
        check(False, "check_levels accepts " + why)
    except ValueError:
        pass
try:
    ft.check_levels(levels, 1.0)
    check(False, "check_levels accepts tx_level 1.0")
except ValueError:
    pass

# Schedule
q = ft.build_steps(conf, "quick")
f = ft.build_steps(conf, "full")
check(len(q) == 35 and len(f) == 63, "35 quick and 63 full steps")
check(q[0]["profile"] == 1 and q[0]["level"] == "bench", "P1 bench first")
check([s["level"] for s in f[:9]] == ["bench"] * 9, "level-major order")
check(ft.steps_hash(q) != ft.steps_hash(f), "hash differs per schedule")
for sched, lo, hi in (("quick", 3, 9), ("full", 12, 30)):
    e = ft.estimate(ft.build_steps(conf, sched), sched, True, 3)
    check(lo <= e["time_s"] / 60 <= hi, "%s with PA: %.1f min" % (sched, e["time_s"] / 60))
    check(e["iq_bytes"] < float(conf["iq_budget_mb"]) * 1e6, "%s I/Q within budget" % sched)
e = ft.estimate(q, "quick", False)
check(e["steps"] == 10 and e["skipped_pa"] == 25, "quick without PA: 10 steps")
for p in ft.PROFILES:
    tl, total = ft.timeline(p, "quick")
    names = [t["name"] for t in tl]
    check(names[0] == "noise" and "per256 AB" in names and "gp1500 BA" in names,
          "timeline of profile %d" % p)
    check(all(tl[i]["off"] + tl[i]["slot"] <= tl[i + 1]["off"] for i in range(len(tl) - 1)),
          "tests of profile %d do not overlap" % p)
    for t in tl:
        if t["kind"] == "per":
            check(t["n"] / t["pps"] + 1.8 <= t["slot"], "PER fits its slot, profile %d" % p)

# Skip rule
fs = {s["name"]: s for s in f}
sk = {f[k]["name"] for k in ft.skip_after_fail(f, fs["P2 bench"])}
check(sk == {"P3 bench", "P4 bench"}, "25 kHz family skip: %s" % sk)
sk = {f[k]["name"] for k in ft.skip_after_fail(f, fs["P8 1W"])}
check(sk == {"P9 1W", "P10 1W", "P11 1W"}, "110 kHz family skip: %s" % sk)
sk = ft.skip_after_fail(f, fs["P1 bench"])
check(len(sk) == 8 and all(f[k]["level"] == "bench" for k in sk), "P1 skips the level")

# The fartd ini and the interlock
base = open(os.path.join(HERE, "..", "configs", "fartd.ini")).read().replace(
    "# tx_dc = 0:0, 0:0, 0:0", "tx_dc = 0.04:0.09")
ini = ft.make_ini(base, conf, levels, 3, "bench", False, 2000,
                  {"ipv4": "10.73.0.2", "addr": "0x0002"})
secs = ft.ini_sections(ini)
g = lambda s, k: ft.ini_get(secs, s, k)
check(g("txpower", "pa_allow") == "no", "bench ini: pa_allow no")
check(":yes" not in g("txpower", "levels"), "bench ini: no calibrated PA level")
check("--pa-allow" not in g("radio", "ctl_cmd"), "bench ini: helper without --pa-allow")
check(g("phy", "profile") == "3" and g("txpower", "index") == "0", "profile and index")
# The base has index = last (the level chosen last, level_file): a step
# ini has a number, so fartd neither takes nor stores the level there.
check(ft.ini_get(ft.ini_sections(base), "txpower", "index") == "last" and
      g("txpower", "index").isdigit(), "a numeric index in the step ini")
check(g("safety", "tx_enable") == "yes", "tx_enable yes")
check(g("radio", "active") == "always", "test session: the radio in use (charger quiet)")
lst = ft.ini_sections(ft.make_ini(base, conf, levels, 1, "bench", False, 2000, tx_on=False))
check(ft.ini_get(lst, "safety", "tx_enable") == "no" and
      ft.ini_get(lst, "radio", "active") == "always",
      "silent listener: transmitter off, the radio in use")
check(ft.ini_get(ft.ini_sections(ft.make_ini(base, conf, levels, 1, "bench", False, 2000,
                                             seed=77)), "station", "seed") == "77", "seed")
check(g("net", "peer") == "10.73.0.2 0x0002", "static peer")
check("127.0.0.1:17018" in g("monitor", "monitor_udp"), "monitor for the runner")
check(g("radio", "tx_dc") == ", ".join(["0.04:0.09"] * 7), "one tx_dc per level")
check(g("radio", "att1_db") == "0.0" and g("radio", "att2_db") == "0.0" and
      "--lna 48 --pga 24 --att1 0.0 --att2 0.0" in g("radio", "ctl_cmd"), "full RX gain")
check(ft.ini_get(secs, "profile 3", "phy_rx_latency_us") == "5120", "profile sections kept")
check(g("radio", "radio_rate") == "125000" and "--rate 125" in g("radio", "ctl_cmd"), "25 kHz rate")
secs = ft.ini_sections(ft.make_ini(base, conf, levels, 11, "bench", False, 2000))
check(g("radio", "radio_rate") == "250000" and g("radio", "block_len") == "256" and
      g("radio", "period_frames") is None and "--rate 250 " in g("radio", "ctl_cmd"),
      "110 kHz profile: 250 kS/s")
try:
    ft.make_ini(base, conf, levels, 1, "pa_2w", False, 2000)
    check(False, "a PA level without the interlock")
except ValueError:
    pass
ini = ft.make_ini(base, conf, levels, 1, "pa_2w", True, 2000)
secs = ft.ini_sections(ini)
check(g("txpower", "pa_allow") == "yes" and g("txpower", "index") == "6", "PA ini")
check("--pa-allow" in g("radio", "ctl_cmd"), "PA ini: helper --pa-allow")
check(g("txpower", "levels").startswith(
    "est:0:-7.5:-9:no, est:0:-7.5:0:no, 17.0:1:-27.5:-9:yes, 20.0:1:-23.5:-9:yes, "
    "27.0:1:-17.5:-9:yes, 30.0:1:-17.5:-6:yes"), "PA levels: %s" % g("txpower", "levels"))
# The search ini: the highest level decides about the PA, the start level
# is another one; the RX setting goes to the ini and the helper.
rx = ft.rx_setting(70)
secs = ft.ini_sections(ft.make_ini(base, conf, levels, 1, "pa_2w", True, 5000,
                                   start="pa_50mw", rx=rx))
check(g("txpower", "index") == "2" and g("txpower", "pa_allow") == "yes", "search ini start")
check(g("radio", "att1_db") == "29.0" and "--lna 36 " in g("radio", "ctl_cmd") and
      "--att1 29.0 --att2 29.0" in g("radio", "ctl_cmd"), "search ini RX setting")
try:
    ft.make_ini(base, conf, levels, 1, "bench", False, 2000, start="pa_50mw")
    check(False, "a PA start level in a bench ini")
except ValueError:
    pass
ini2 = ft.make_ini(ini, conf, levels, 1, "bench", False, 2000)
check("--pa-allow" not in ini2 and "pa_allow = yes" not in ini2,
      "a bench ini made from a PA ini has no PA")

# Band and frequency: the helper gets the whole band with "%b"; an old
# base ini with a narrow range is widened; no include line in a step ini.
secs = ft.ini_sections(ft.make_ini(base.replace(
    "--tx-min-hz 430000000 --tx-max-hz 440000000 --tx-bw-hz %b",
    "--tx-min-hz 438040000 --tx-max-hz 438160000"), conf, levels, 1, "bench", False, 2000))
cmd = g("radio", "ctl_cmd")
check("--tx-min-hz 430000000" in cmd and "--tx-max-hz 440000000" in cmd and
      "--tx-bw-hz %b" in cmd and "438160000" not in cmd, "band range: %s" % cmd)
check(g("txpower", "pa_max_drive_db") == "-20.5", "pa_max_drive_db in the step ini")
check("include" not in ft.make_ini(base, conf, levels, 1, "bench", False, 2000),
      "no include line in a step ini")
import tempfile
with tempfile.TemporaryDirectory() as td:
    with open(os.path.join(td, "radio.ini"), "w") as f:
        f.write("[radio]\ncenter_hz = 432500000\nfreq_corr_hz = -420\nbackend = linht-m33\n"
                "[phy]\nprofile = 7\n[txpower]\nindex = 3\n")
    with open(os.path.join(td, "fartd.ini"), "w") as f:
        f.write(base.replace("include = -/etc/fart/radio.ini", "include = -radio.ini"))
    text, info = ft.base_radio(open(os.path.join(td, "fartd.ini")).read(),
                               os.path.join(td, "fartd.ini"))
    b2 = ft.ini_sections(text)
    check(info["center_hz"] == 432500000 and info["freq_corr_hz"] == -420 and
          info["file"].endswith("radio.ini"), "frequency from the include: %s" % info)
    check(ft.ini_get(b2, "radio", "center_hz") == "432500000" and
          ft.ini_get(b2, "phy", "profile") == "1" and
          ft.ini_get(b2, "txpower", "index") == "last", "only the frequency is taken")
    check("include" not in text, "include line removed")
    check(info["backend"] == "linht-m33" and ft.ini_get(b2, "radio", "backend") == "linht-m33",
          "backend from the include: %s" % info)
    os.unlink(os.path.join(td, "radio.ini"))
    text, info = ft.base_radio(open(os.path.join(td, "fartd.ini")).read(),
                               os.path.join(td, "fartd.ini"))
    check(info["center_hz"] == 438100000 and info["file"] == "", "no radio.ini: fartd.ini")
    check(info["backend"] == (ft.ini_get(ft.ini_sections(base), "radio", "backend") or "virtual"),
          "no radio.ini: the backend of fartd.ini (%s)" % info["backend"])
    # linht-m33 on either unit: the 110 kHz profiles cannot run (125 kS/s only)
    check(ft.backend_skip(6, {"A": "linht-m33", "B": "linht-hwd"}) == "", "P6 runs on linht-m33")
    check(ft.backend_skip(7, {"A": "linht-hwd", "B": "linht-m33"}) ==
          "linht-m33 on B: 125 kS/s only", "P7 skipped with linht-m33 on B")
    check(ft.backend_skip(13, {"A": "linht-hwd", "B": None}) == "", "P13 runs on linht-hwd")
    try:
        ft.base_radio("[radio]\ninclude = nothere.ini\n", os.path.join(td, "x.ini"))
        check(False, "a missing include without '-' accepted")
    except ValueError:
        pass
for f_hz, profs, ok in ((438100000, [1, 11], True), (430011000, [1], True),
                        (430011000, [1, 7], False), (439940000, [11], True),
                        (439950000, [11], False), (440100000, [1], False)):
    try:
        ft.check_band(conf, f_hz, profs)
        good = True
    except ValueError:
        good = False
    check(good == ok, "band check %.3f MHz %s" % (f_hz / 1e6, profs))

# Verdicts
s1 = {"profile": 1}
ok_a = {"link": True, "snr": 30, "t": {"ping56 AB": {"ok": True, "rtt": 170},
                                       "gp1500 AB": {"ok": True, "kbps": 12.0},
                                       "per256 BA": {"ok": True, "per": 0.0}}}
ok_b = {"link": True, "snr": 31, "t": {"ping56 BA": {"ok": True}, "per256 AB": {"ok": True,
                                                                               "per": 0.0},
                                       "gp1500 BA": {"ok": True, "kbps": 11.0}}}
check(ft.merge_verdict(s1, ok_a, ok_b)[0] == "ok", "both ways: ok")
check(ft.merge_verdict(s1, {"link": False, "t": {}}, ok_b) == ("fail", "no link"), "no link")
check(ft.merge_verdict(s1, ok_a, ok_b) == ("ok", "SNR 30 11.0 kb/s"),
      "quick: one goodput: %s" % (ft.merge_verdict(s1, ok_a, ok_b),))
agg_a = dict(ok_a, snr=14, t=dict(ok_a["t"], **{"gp1500 AB": {"ok": True, "kbps": 121.3},
                                                "gp1500a AB": {"ok": True, "kbps": 163.4},
                                                "per256 BA": {"ok": True, "per": 1.0}}))
agg_b = dict(ok_b, t=dict(ok_b["t"], **{"gp1500 BA": {"ok": True, "kbps": 118.2},
                                        "gp1500a BA": {"ok": True, "kbps": 170.0}}))
check(ft.merge_verdict(s1, agg_a, agg_b) == ("ok", "SNR 14 118/163k PER 1%"),
      "full: goodput without/with aggregation: %s" % (ft.merge_verdict(s1, agg_a, agg_b),))
slow = dict(agg_b, t=dict(agg_b["t"], **{"gp1500 BA": {"ok": True, "kbps": 4.26},
                                         "gp1500a BA": {"ok": True, "kbps": 9.42}}))
check(ft.merge_verdict(s1, agg_a, slow)[1] == "SNR 14 4.3/9.4k PER 1%",
      "slow pair: %s" % (ft.merge_verdict(s1, agg_a, slow),))
v = ft.merge_verdict(s1, {"link": True, "snr": 3, "t": {}}, {"link": True, "t": {}})
check(v[0] == "fail" and "link lost" in v[1] and "low SNR" in v[1], "lost, low SNR: %s" % (v,))
one = {"link": True, "t": {"ping56 BA": {"ok": True}}}
check(ft.merge_verdict(s1, {"link": True, "t": {}}, one)[1] == "one way B>A only", "one way")
bad = dict(ok_b, t=dict(ok_b["t"], **{"per256 AB": {"ok": True, "per": 80.0}}))
check(ft.merge_verdict(s1, ok_a, bad)[1].startswith("PER 80"), "high PER")
check(ft.merge_verdict(s1, ok_a, None)[0] == "ok", "B summary missing: from A")
check(ft.merge_verdict(s1, ok_a, {"link": False, "t": {}, "err": "fartd did not start"}) ==
      ("fail", "fartd did not start"), "fartd error")

check(ft.merge_verdict(s1, {"link": False, "t": {}, "ovl": "energy -2 dBFS, no frames"},
                       {"link": False, "t": {}}) == ("fail", "RX overload A"),
      "overload instead of no link")
check(ft.merge_verdict(s1, ok_a, dict(ok_b, ovl="RSSI -1 dBFS"))[0] == "ok",
      "overload signs on a good step: ok")

# A summary of B is taken only for the run of the step that A made (same
# start time); an interim "no link" and its skips go when the step is ok.
class FakeRunner:
    pass


r = FakeRunner()
for name in ("take_sum", "decide", "set_verdict", "abort_pa", "log", "set_status"):
    setattr(r, name, getattr(ft.Runner, name).__get__(r))
r.log = lambda *a, **k: None
r.set_status = lambda *a, **k: None
r.conf = conf
r.levels = levels
r.steps = ft.build_steps(conf, "quick")
r.verdicts, r.sums, r.a_st, r.pa_abort = {}, {}, {0: 1000.0}, None
r.results = [["..", s_["name"], "", ""] for s_ in r.steps]
r.sums[0] = {"A": ok_a}
r.take_sum(r.steps, {"sk": 0, "sum": {"0": {"link": False, "t": {}, "st": 900.0}}})
check(0 not in r.verdicts, "a summary of another run of the step is ignored")
r.take_sum(r.steps, {"sk": 0, "sum": {"0": {"link": False, "t": {}, "st": 1000.0}}})
check(r.verdicts[0][1] == "no link" and r.verdicts[4][0] == "skip", "no link skips the level")
r.take_sum(r.steps, {"sk": 0, "sum": {"0": dict(ok_b, st=1000.0, rx=35.0)}})
check(r.verdicts[0][0] == "ok" and 4 not in r.verdicts and r.results[4][0] == "..",
      "the skips go when the step is ok after all: %s" % (r.results[:2],))
check(r.verdicts[0][2] == "-/35", "rx text of A/B: %s" % (r.verdicts[0],))

# a burst log per fartd of a run, within the 107 characters of [test] burst_log
d = "/var/lib/fart-ftest/20261205-140000-N0CALL-01-cf5c"
check(ft.burst_log_path(d, 3, "control") == d + "/burst-003-control.blog",
      "burst log of the third fartd: %s" % ft.burst_log_path(d, 3, "control"))
check(ft.burst_log_path(d, 4, "x" * 80) == d + "/burst-004.blog", "a long tag is left out")
check(ft.burst_log_path("/" + "d" * 100, 1, "c") is None, "no burst log for a long folder")

b = ft.bat_stats([{"vbat": 8.1, "ibat": -0.2, "pbat": -1.6}, {"vbat": 7.9, "ibat": -0.5,
                  "pbat": -4.0}], 8.1)
check(b["p_max"] == -4.0 and b["i_max"] == -0.5 and abs(b["sag_max"] - 0.2) < 1e-9,
      "battery peaks: the largest discharge %s" % b)

# battery cost of the TX windows of a step
bs = [{"t": 10.0, "pbat": -1.3}, {"t": 11.0, "pbat": -3.1}, {"t": 12.0, "pbat": -2.9},
      {"t": 13.0, "pbat": -1.5}, {"t": 14.0, "pbat": -1.4, "usb": False}]
bw = ft.bat_windows(bs, [(10.5, 12.5, "tx"), (12.6, 14.5, "rx")], -1.2)
check(bw["p_tx"] == -3.0 and bw["n_tx"] == 2 and bw["p_rx"] == -1.45 and
      bw["p_tx_extra"] == -1.8, "battery in the TX windows: %s" % bw)

# ---------------------------------------------------- time budget (hard rule)
for sched, bud in (("quick", 300.0), ("full", 900.0)):
    for lv in (["bench", "bench9", "pa_100mw", "pa_1w", "pa_2w"], ["pa_1w", "pa_2w"],
               ["bench"], []):
        st_ = ft.build_steps(conf, sched)
        blocks, t = ft.select_steps(st_, lv, sched, bud - 60 - ft.END_S)
        check(t <= bud - 60 - ft.END_S, "%s %s: %.0f s within the budget" % (sched, lv, t))
        ks = [k for _, x in blocks for k in x]
        check(len(ks) == len(set(ks)), "no step twice")
        if lv:
            first = [st_[k] for k in blocks[0][1]]
            check(blocks[0][0] == 1 and first[0]["level"] == lv[0] and
                  first[-1]["level"] == lv[-1], "%s %s: P1 at the weakest and the strongest "
                  "level first: %s" % (sched, lv, [x["name"] for x in first]))
            for p, x in blocks:
                lvs = [lv.index(st_[k]["level"]) for k in x]
                check(lvs == sorted(lvs) and all(st_[k]["profile"] == p for k in x),
                      "a block is one profile, levels ascending")
        else:
            check(blocks == [] and t == 0, "no levels, no steps")
    blocks, t = ft.select_steps(ft.build_steps(conf, sched), ["pa_100mw", "pa_1w", "pa_2w"],
                                sched, bud - 60 - ft.END_S)
    print("%s, 3 levels: %d steps in %d blocks, %.1f min of steps" %
          (sched, sum(len(x) for _, x in blocks), len(blocks), t / 60))
    check(sum(len(x) for _, x in blocks) >= (5 if sched == "quick" else 10),
          "%s: enough steps in the budget" % sched)
blocks, t = ft.select_steps(ft.build_steps(conf, "quick"), ["pa_1w"], "quick", 20)
check(blocks == [], "a budget below one block: nothing")

# "all": no time limit, every step of the plan
b_all = ft.budget_s(conf, "all")
check(b_all == float("inf") and ft.budget_s(conf, "quick") == 300, "budgets")
st_ = ft.build_steps(conf, "all")
blocks, t = ft.select_steps(st_, ["pa_100mw", "pa_1w", "pa_2w"], "all", b_all)
check(sum(len(x) for _, x in blocks) == 27 and len(blocks) == 9,
      "all: 9 profiles x 3 levels: %s" % blocks)

# sounds: sox command of a tune at the volume of the field UI (ui.conf)
import tempfile as _tfs
args = ft.Sound.sox_args("done", "plughw:0,0", 50)
check(args[:10] == ["sox", "-q", "-n", "-r", "48000", "-c", "1", "-t", "alsa", "plughw:0,0"]
      and args.count(":") == 3 and args.count("synth") == 4, "sox tune: %s" % args)
check(all(args[i + 1] == "0.3000" for i, a in enumerate(args) if a == "vol"),
      "volume 50 %%: peak 0.3 of full scale in every tone: %s" % args)
check(ft.Sound.sox_args("step", "x", 100)[-1] == "0.6000", "volume 100 %: peak 0.6")
check(not any(k in ft.CONF_DEFAULTS for k in ("sound", "sound_level", "sound_driver")),
      "no sound switch or level in field-test.conf")
# The same speaker path and peak as the tones of the UI (radio.h).
with open(os.path.join(HERE, "..", "field-ui", "src", "radio.h")) as f_:
    radio_h = f_.read()
for name, val in (("FU_SPEAKER_DRIVER", ft.SPEAKER_DRIVER),
                  ("FU_SPEAKER_ANALOG", ft.SPEAKER_ANALOG), ("FU_SOUND_PEAK", ft.SOUND_PEAK)):
    m = re.search(r"#define %s\s+([0-9.]+)" % name, radio_h)
    check(m and float(m.group(1)) == val, "%s of radio.h is %s here" % (name, val))
m = re.search(r"#define FU_VOLUME_DEFAULT\s+(\d+)", radio_h)
check(m and int(m.group(1)) == ft.UI_VOLUME_DEFAULT, "default volume of the UI")
_sd = _tfs.mkdtemp(prefix="ft-sound-")
uic = os.path.join(_sd, "ui.conf")
check(ft.ui_volume(uic) == 60, "no ui.conf: the default volume of the UI")
for text, want in (("volume = 30\ntone = snr\n", 30), ("volume=0\n", 0),
                   ("volume = 130\n", 100), ("volume = -4\n", 0), ("volume = x\n", 0),
                   ("volume = 20\nvolume = 40  # again\n", 40), ("tone = rssi\n", 60)):
    with open(uic, "w") as f_:
        f_.write(text)
    check(ft.ui_volume(uic) == want, "ui.conf %r: volume %d" % (text, ft.ui_volume(uic)))


class _FakeSox:
    """Records the commands of the sound worker instead of running them."""

    def __init__(self):
        self.cmds = []

    def __call__(self, cmd, **kw):
        self.cmds.append(cmd)
        if cmd[:2] == ["alsactl", "store"]:
            open(cmd[3], "w").close()

        class R:
            returncode = 0
        return R()


_real_run, _real_which = ft.subprocess.run, ft.shutil.which
fake = _FakeSox()
ft.subprocess.run, ft.shutil.which = fake, (lambda name: "/usr/bin/" + name)
try:
    with open(uic, "w") as f_:
        f_.write("volume = 0\n")
    snd = ft.Sound(conf, _sd, uic)
    for k in ("start", "step", "done", "fail", "problem"):
        snd.play(k)
    snd.flush(2.0)
    check(snd.on and snd.q == [] and snd.played == [] and fake.cmds == [],
          "volume 0: no mixer, no sox: %s" % fake.cmds)
    with open(uic, "w") as f_:
        f_.write("volume = 25\n")
    snd.play("step")
    snd.flush(2.0)
    sox = [c for c in fake.cmds if c[0] == "sox"]
    check(len(sox) == 1 and sox[0][-1] == "%.4f" % (0.6 * 0.25) and
          [c[0] for c in fake.cmds] == ["alsactl", "amixer", "sox", "alsactl"] and
          snd.played[-1][1:] == ("step", 0, 25),
          "volume 25 %%, changed in SET during the run: %s" % fake.cmds)
finally:
    ft.subprocess.run, ft.shutil.which = _real_run, _real_which
    import shutil as _shs
    _shs.rmtree(_sd, ignore_errors=True)
# Only the queue: Sound() starts its worker when sox is there, and the
# worker would take tunes out of the queue while it is checked (the test
# failed now and then on computers with sox, never in CI without it).
ft.shutil.which = lambda name: None
try:
    snd = ft.Sound(conf, "/tmp", "/nonexistent/ui.conf")
finally:
    ft.shutil.which = _real_which
snd.on = True                       # no worker: only the queue
for k in ("step", "step", "step", "start", "step", "done"):
    snd.play(k)
check([k for k, _ in snd.q] == ["start", "step", "done"] and
      all(v == 60 for _, v in snd.q),
      "a full queue drops beeps, never a melody: %s" % snd.q)
check({"start", "done", "fail", "step", "problem"} == set(ft.Sound.TUNES) and
      ft.Sound.TUNES["done"][-1][0] > ft.Sound.TUNES["done"][0][0] and
      ft.Sound.TUNES["fail"][-1][0] < ft.Sound.TUNES["fail"][0][0],
      "rising at a complete run, falling at another end")
# Rev B had the left DAC not routed to the speaker, so only a short sound
# came out. The whole path is set for every sound.
cmds = ft.Sound.path_cmds()
check(all(c in cmds for c in ("'DAC Left Input' 'Left Data'", "'DAC' 127",
                                "'Output Left From Left DAC' on", "'Speaker' on",
                                "'Speaker Driver' 1 on", "'Speaker Analog' 127")),
      "sound path: %s" % cmds)

# ------------------------------------------- control messages: one MPDU
# A plan of "full" in IP fragments (4 kB) never arrived over the radio.
import json as _json
base_kw = {"ft": 1, "src": "linht-b", "call": "N5CALL-B", "lt": 1795086000.123456,
           "addr": "0x0002", "txl": "pa_100mw", "rr": 33.5, "hear": "pa_100mw",
           "x": -85.6, "nf": -65.6, "run": "20261119T130113Z",
           "mt": 123456.789, "hs": {n: -12.3 for n in ft.LEVEL_NAMES}}
long_why = "too weak to link at this level 12345678901234567890"
verdicts = {k: ("skip", long_why, "100/100") for k in range(63)}
page = ft.vd_page(verdicts, {})
check(len(page) == ft.VD_PAGE, "a page of %d verdicts" % len(page))
nxt = dict(base_kw, type="next", k=8, steps=list(range(54, 63)), want=7,
           t_start=1795086003.5, vd=page, sum_ok=list(range(20)),
           plan={"range": "50mW-2W", "x": [-85.6, -85.0], "nf": [-65.6, -74.4], "n": 63,
                 "t_est_s": 2669.9})
ack = dict(base_kw, type="ack", k=8, t_start=1795086003.5, pa_abort=None, plan_ok=True,
           vd_ok={k: ft.vd_hash(v) for k, v in page.items()}, sum_left=list(range(20)))
summ = {"link": True, "snr": 22.1, "rx": 33.5, "st": 1795086003.5, "bat": -2.345,
        "bat_tx": -3.21, "ovl": "per256 AB: energy -5 dBFS, 3 of 20 frames",
        "t": {t["name"]: {"ok": True, "per": 12.5, "kbps": 123.45, "loss": 33.3,
                          "rtt": 1234.5, "nf": -79.5} for t in ft.timeline(11, "all")[0]}}
sm = dict(base_kw, type="sum", sk=62, sum={"62": summ})
check("hs" in _json.loads(ft.msg_data(dict(base_kw, type="tq", t1=1.0))) and
      "hs" not in _json.loads(ft.msg_data(nxt)), "the SNR report only where it fits")
for name, m in (("next", nxt), ("ack", ack), ("sum", sm)):
    n = len(ft.msg_data(m))
    check(n <= ft.MSG_MAX, "%s message of %d bytes (limit %d)" % (name, n, ft.MSG_MAX))
b_has = {}
for k, v in page.items():
    if ft.vd_hash(v) == ack["vd_ok"][k]:
        b_has[int(k)] = list(verdicts[int(k)])
check(len(ft.vd_page(verdicts, b_has, 999)) == 63 - ft.VD_PAGE, "B has the first page")
verdicts[0] = ("ok", "SNR 20", "30/30")
check("0" in ft.vd_page(verdicts, b_has), "a changed verdict goes again")

# screen words (13 characters)
for name in ("checkpoint", "fallback", "plan", "restart", "link check", "level",
             "noise", "per256 AB", "gp1500a BA", "ping56 AB"):
    w = ft.display_test(name)
    check(len(w) <= 13 and w != "checkpoint", "%s -> %s" % (name, w))
check(ft.display_test("per256 AB") == "loss A>B", "loss A>B")
check(ft.Sound.TUNES["problem"][1][0] == 0 and "vol" in ft.Sound.sox_args("problem", "x", 60),
      "problem: two low beeps with a pause")

# ---------------------------------------------------------------- RX gain
for r in [x / 2.0 for x in range(0, 271)]:
    st = ft.rx_setting(r)
    got = ft.rx_reduction(st["att1"], st["att2"], st["lna"], st["pga"])
    if not (abs(got - r) <= 0.5 and abs(st["r"] - got) < 1e-9 and 0 <= st["att1"] <= 31.5
            and 0 <= st["att2"] <= 31.5 and st["lna"] in ft.LNA_STEPS and
            0 <= st["pga"] <= 24 and abs(st["att1"] - st["att2"]) <= 0.5):
        check(False, "rx_setting(%g) = %s" % (r, st))
        break
check(ft.rx_setting(35) == {"r": 35.0, "att1": 17.5, "att2": 17.5, "lna": 48, "pga": 24},
      "35 dB: attenuators only")
check(ft.rx_setting(63)["lna"] == 48 and ft.rx_setting(64)["lna"] == 42, "LNA after 63 dB")
check(ft.rx_setting(300)["r"] == 135 and ft.rx_setting(300, limit=100)["r"] == 100 and
      ft.rx_setting(-5)["r"] == 0, "limits")
check(ft.rx_setting(30, lna_base=24, pga_base=24)["lna"] == 24, "LNA base of the helper")

# A failure seen indoors: bench at -46 dBFS (full gain) through walls.
loss = 53.0
dbm = {n: ft.level_dbm(lv, 0.5, loss) for n, lv in levels.items()}
check(abs(dbm["bench"] + 63.0) < 0.1, "bench level -63 dBm: %.1f" % dbm["bench"])
d = {n: dbm[n] - dbm["bench"] for n in dbm}
check(abs(d["pa_1w"] - 93.0) < 0.1 and abs(d["pa_50mw"] - 80.0) < 0.1, "deltas %s" % d)
x = ft.path_x(-46.0, 0.0, 0.0)
r = ft.want_reduction(x, d["pa_1w"])
check(abs(r - 72.0) < 0.1, "pa_1w at the flat distance: R %.1f" % r)
check(abs(x + d["pa_1w"] - ft.rx_setting(r)["r"] + 25) < 0.6, "the burst lands at -25 dBFS")
# a sample at another level and gain gives the same x
check(abs(ft.path_x(-25.0, 72.0, d["pa_1w"]) - x) < 0.1, "x from a PA sample")

# --------------------------------------------------------------- the plan
# the levels of a run with the default drive limit (no 3 W)
order = [n for n in ft.LEVEL_NAMES if n != "pa_3w"]
for name, xa, want in (
        ("30 cm", -20.0, {"bench": True, "pa_50mw": True, "pa_100mw": True, "pa_1w": True,
                          "pa_2w": True}),
        ("contact", 15.0, {"bench": True, "pa_2w": False}),
        ("flat 10 m", -48.0, {"bench": True, "pa_2w": True}),
        ("street 150 m", -75.0, {"bench": False, "pa_50mw": True, "pa_2w": True}),
        ("field 5 km", -140.0, {"bench": False, "bench9": False, "pa_100mw": True,
                                "pa_2w": True}),
        ("far field", -150.0, {"pa_50mw": False, "pa_2w": True}),
        ("too far", -170.0, {"pa_2w": False})):
    pl = ft.plan_levels(order, d, xa, xa + 2, -60.0, -58.0, conf)
    for lv, run in want.items():
        check(pl[lv]["run"] == run, "plan %s: %s %s (%s)" % (name, lv, run, pl[lv]))
    for lv in order:
        if pl[lv]["run"]:
            for u in ("a", "b"):
                e, rr = pl[lv]["e_" + u], pl[lv]["r_" + u]
                check(e - rr <= -10 + 1e-6, "plan %s %s: %.1f dBFS at R %.1f" % (name, lv, e, rr))
        else:
            check(pl[lv]["why"] in ("too strong for RX at this distance", "too weak to link"),
                  "reason %s" % pl[lv]["why"])
pl = ft.plan_levels(order, d, -75.0, None, None, None, conf)
check(pl["pa_1w"]["r_b"] == pl["pa_1w"]["r_a"], "one direction missing: reciprocal")
check(all(pl[lv]["run"] for lv in order), "no noise floor: nothing too weak")
c3 = dict(conf, plan_max_levels="3")
pl = ft.plan_levels(order, d, -30.0, -30.0, -60.0, -60.0, c3)
run3 = [lv for lv in order if pl[lv]["run"]]
check(len(run3) == 3 and run3[0] == "bench" and run3[-1] == "pa_2w",
      "3 levels: lowest, middle, highest: %s" % run3)
check(ft.plan_range(pl, order) == "bench-2W", "range text")
check(ft.step_weak(11, {"e_a": -52.0, "e_b": -45.0}, -60.0, -60.0, conf) and
      not ft.step_weak(1, {"e_a": -52.0, "e_b": -45.0}, -60.0, -60.0, conf),
      "profile 11 too weak at 8 dB SNR, profile 1 not")
check(ft.rx_text(35.0, None) == "35/-", "rx text")

# overload signs
check(ft.overload({"rssi_max": -1.0}, conf) is not None, "frames at full scale")
check(ft.overload({"pmax_dbfs": -5.0, "rx": 0, "planned": 20}, conf) is not None,
      "energy without frames")
check(ft.overload({"pmax_dbfs": -25.0, "rx": 20, "planned": 20, "rssi_max": -22.0,
                   "rssi_mean": -25.0, "crc_fail": 0}, conf) is None, "normal level")
check(ft.overload({"crc_fail": 9, "rx": 2, "rssi_mean": -8.0}, conf) is not None,
      "CRC errors at a high RSSI")


# ------------------------------------- the TX level of a message (its label)
# Simulation at 30 cm: a message said pa_2w, its copies at 2 W
# overloaded the receiver, the MAC retry went out at b+9 after the next level
# step. Taken at its word, x was -107 dBFS instead of -20 dBFS.
fr = lambda **k: dict({"type": "DATA", "rssi_dbfs": -25.0, "t": 1.0}, **k)
check(ft.msg_frame([fr(rssi_dbfs=-30.0), fr()]) == (fr(), True), "the last frame")
check(ft.msg_frame([fr(), fr(retry=True)]) == (None, False),
      "a retried frame: no path sample, no level heard")
check(ft.msg_frame([fr(), {"type": "HELLO", "rssi_dbfs": -20.0}]) == (fr(), True),
      "HELLO frames are not messages")
check(ft.msg_frame([fr(rssi_dbfs=None)]) == (None, True), "no RSSI: no sample")
sc = ft.ScanState(order, d, (0.0, 35.0), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0)
check(sc.txl == order[0] and not sc.due(1.0) and sc.due(3.0), "a level step is due")
check(sc.tick(3.0, busy=True)[0] == order[0], "busy: no level step")
check(sc.tick(3.1)[0] == order[1] and not sc.due(3.2), "the step after the message")
sc.on_msg(4.0, txl="pa_1w", hear="pa_2w", x=-75.0)
check(sc.due(4.0) and sc.tick(4.0, busy=True)[0] == order[1],
      "busy: the level the peer hears waits too")
check(sc.tick(4.5)[0] == "pa_2w" and not sc.due(4.6), "then the level the peer hears")


# ---------------------------------------------------- the search (rendezvous)
def rendezvous(x, pa1, pa2, seed, t_max=400.0):
    """Two units at path x (dBFS, bench, full gain), noise floor -60 dBFS,
    decode from 7 dB SNR up to -6 dBFS (above: energy, no frame; the
    receiver starts at full sensitivity and raises the reduction only for
    that, or for frames above the target). HELLO every 5 s
    (random phase), a message every 2 s after a decoded HELLO (the
    receiver takes the data frame also when the ACK does not come back;
    the MAC repeats it). Returns the time when both have
    a message of the other and their TX fixed, or None."""
    import random
    rnd = random.Random(seed)
    lv = {True: order, False: ["bench"]}
    u = [ft.ScanState(lv[pa], d, (0.0, 35.0), 5.0, 25.0, 30.0, -25.0, 100.0, 0.0)
         for pa in (pa1, pa2)]
    hello = [rnd.uniform(0, 5), rnd.uniform(0, 5)]
    msg_t = [None, None]
    got = [False, False]
    t_found = None
    t = 0.0
    while t < t_max:
        for i in (0, 1):
            u[i].tick(t, busy=False)

        def dec(src, dst):
            rssi = x + d[u[src].txl] - u[dst].r
            if rssi > -6.0:
                u[dst].on_energy(t, rssi, u[dst].r)
            return -53.0 <= rssi <= -6.0, rssi
        for i, j in ((0, 1), (1, 0)):
            if t >= hello[i]:
                hello[i] = t + 5.0 + rnd.uniform(-0.2, 0.2)
                ok, rssi = dec(i, j)
                if ok:
                    u[j].on_frame(t, rssi, u[j].r)
                    if msg_t[j] is None:
                        msg_t[j] = t + 0.5
            if msg_t[i] is not None and t >= msg_t[i]:
                msg_t[i] = t + 2.0
                ok, rssi = dec(i, j)
                if ok:
                    u[j].on_frame(t, rssi, u[j].r)
                    xx = ft.path_x(rssi, u[j].r, d[u[i].txl])
                    u[j].on_msg(t, u[i].txl, u[i].heard(t), xx)
                    got[j] = True
                    if msg_t[j] is None:
                        msg_t[j] = t + 0.5
        if all(got) and u[0].tx_fixed and u[1].tx_fixed and t_found is None:
            t_found = t
        if t_found is not None and t >= t_found + 15.0:
            # settled: each receiver near the target for the level it
            # gets, or at full sensitivity
            for i, j in ((0, 1), (1, 0)):
                rssi = x + d[u[i].txl] - u[j].r
                check(abs(rssi + 25) <= 8.5 or (u[j].r == 0 and rssi < -25),
                      "rendezvous x %.0f: level at the receiver %.1f dBFS" % (x, rssi))
            return t_found
        t += 0.25
    return None


for x, name in ((-20.0, "30 cm"), (-48.0, "flat"), (-75.0, "street"), (-115.0, "field"),
                (-140.0, "far field")):
    for pa1, pa2 in ((True, True), (True, False), (False, False)):
        bench_ok = -53.0 <= x <= -6.0
        want = pa1 and pa2 or bench_ok
        if x == -140.0 and pa1 and pa2:
            want = True               # pa_2w: -140 + 96.4 = -43.6 dBFS
        ts = [rendezvous(x, pa1, pa2, seed) for seed in range(8)]
        if want:
            check(all(t is not None for t in ts), "rendezvous %s PA %s/%s: %s" %
                  (name, pa1, pa2, ts))
            if all(t is not None for t in ts):
                check(max(ts) < 240, "rendezvous %s PA %s/%s within 4 min: %s" %
                      (name, pa1, pa2, ts))
                print("rendezvous %-9s PA %d/%d: %3.0f s worst, %3.0f s mean" %
                      (name, pa1, pa2, max(ts), sum(ts) / len(ts)))
        else:
            check(all(t is None for t in ts), "no rendezvous %s PA %s/%s" % (name, pa1, pa2))


# ------------------------------------------- the search and the control level
# A field run at 433 m, in which the search had to leave the bench level.
sc = ft.ScanState(order, d, (0.0, 35.0), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0)
check(sc.tick(0.0) == ("bench", 0.0), "the search starts at full sensitivity")
check(sc.tick(3.5, busy=True)[0] == "bench", "no level change within 1 s of a message")
check(sc.tick(3.6)[0] == "bench3" if "bench3" in order else sc.txl != "bench",
      "the next level after the message")
sc.on_energy(4.0, -1.0, 0.0)
check(sc.r == 30.0, "energy at full scale (-1 dBFS, clipped): to the target and 6 dB "
      "more: %s" % sc.r)
sc.on_frame(5.0, -3.0, 30.0)
check(sc.r == 52.0, "a frame 22 dB above the target: to the target: %s" % sc.r)
sc.on_frame(6.0, -25.0, 52.0)
check(sc.r == 52.0, "at the target: kept")
sc.on_frame(10.0, -50.0, 52.0)
check(sc.r == 52.0, "a weak frame soon after a raise: kept (the peer cycles its levels)")
sc.on_frame(40.0, -50.0, 52.0)
check(sc.r == 27.0, "a weak frame later: lowered to the target: %s" % sc.r)
check(sc.tick(71.0)[1] == 0.0, "nothing heard for hold s: full sensitivity again")
sc.on_msg(72.0, "pa_1w", "pa_50mw")
check(sc.tick(72.5)[0] == "pa_50mw", "the level the peer hears")
sc.set_control("pa_2w")
check(all(sc.tick(73.0 + i)[0] == "pa_2w" for i in range(40)),
      "control: one level, no cycling, no hear")
sc.on_msg(80.0, None, None)
check(sc.heard(80.0) == "pa_1w", "a message whose label may be wrong does not change hear")


# -------------------------------------------------------------- the roles
# energy_need: the RX reduction from the level of an overloading burst
check(ft.energy_need(-10.0) == 15.0, "burst at -10 dBFS: 15 dB to the target")
check(ft.energy_need(-1.0) == 30.0, "clipped burst: to the target and 6 dB more")
check(ft.energy_need(None) == 30.0, "level not known: one step of 30 dB")
check(ft.energy_need(-40.0) == 0.0, "a weak burst needs nothing")
# CALLER: the strongest level first, `tries` HELLOs at each, then down,
# after the weakest the strongest again
cs = ft.ScanState(order, d, (0.0,), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0, down=True, tries=3)
seq, t = [], 0.0
while t < 3 * 9.0 * len(order) - 0.1:
    lv = cs.tick(t)[0]
    if not seq or seq[-1][0] != lv:
        seq.append([lv, t])
    t += 0.5
names = [x[0] for x in seq]
check(names[:len(order)] == order[::-1], "caller: strongest first, downwards: %s" % names)
check(names[len(order)] == order[-1], "caller: after the weakest the strongest again")
check(abs((seq[1][1] - seq[0][1]) - 9.0) < 0.6, "caller: 3 tries of 3 s per level")
# a message of the peer while the caller searches: the level is held
cs = ft.ScanState(order, d, (0.0,), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0, down=True, tries=3)
cs.tick(0.0)
cs.hold_level(1.0, order[-1])
check(all(cs.tick(1.0 + i)[0] == order[-1] for i in range(25)),
      "caller: an answer holds the level")
cs.on_msg(26.0, None, order[2])
check(cs.tick(26.5)[0] == order[2], "caller: then the level the peer names")
# restart: the strongest again, nothing fixed
cs.restart(100.0)
check(cs.txl == order[-1] and cs.tx_fixed is None, "restart: from the strongest")
# overload at the caller's receiver works as before (one state machine)
cs.on_energy(101.0, -1.0, 0.0)
check(cs.r == 30.0, "caller RX: overload raises the reduction")


def role_rendezvous(x, pa1, pa2, seed, t_max=600.0):
    """LISTENER u[0] (silent until it decodes a HELLO of the caller, then
    answering downwards), CALLER u[1] (downwards). Decode from 7 dB SNR
    (noise -60 dBFS) up to -6 dBFS, above it overload (energy). Returns
    (time both hold a level, first TX time of the listener, first time
    the listener decoded the caller) or None."""
    import random
    rnd = random.Random(seed)
    lv = {True: [n for n in order if n != "bench"], False: ["bench9"]}
    u = [ft.ScanState(lv[pa], d, (0.0,), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0, down=True,
                      tries=3) for pa in (pa1, pa2)]
    tx_on = [False, True]
    t_on = t_dec = None
    hello = [rnd.uniform(0, 3), rnd.uniform(0, 3)]
    msg_t = [None, None]
    got = [False, False]
    t = 0.0
    while t < t_max:
        for i in (0, 1):
            u[i].tick(t)

        def dec(src, dst):
            rssi = x + d[u[src].txl] - u[dst].r
            if rssi > -6.0:
                u[dst].on_energy(t, rssi, u[dst].r)
            return -53.0 <= rssi <= -6.0, rssi
        for i, j in ((0, 1), (1, 0)):
            if not tx_on[i]:
                continue
            if t >= hello[i]:
                hello[i] = t + 3.0 + rnd.uniform(-0.2, 0.2)
                ok, rssi = dec(i, j)
                if ok:
                    u[j].on_frame(t, rssi, u[j].r)
                    if j == 0 and not tx_on[0]:
                        tx_on[0], t_on, t_dec = True, t + 1.0, t
                        u[0].restart(t)
                        hello[0] = t + 1.0
                    if msg_t[j] is None and tx_on[j]:
                        msg_t[j] = t + 1.0
            if msg_t[i] is not None and t >= msg_t[i]:
                msg_t[i] = t + 2.0
                ok, rssi = dec(i, j)
                if ok:
                    u[j].on_frame(t, rssi, u[j].r)
                    xx = ft.path_x(rssi, u[j].r, d[u[i].txl])
                    u[j].on_msg(t, u[i].txl, u[i].heard(t), xx)
                    got[j] = True
                    if msg_t[j] is None:
                        msg_t[j] = t + 0.5
        if all(got) and u[0].tx_fixed and u[1].tx_fixed:
            return t, t_on, t_dec
        t += 0.25
    return None


for x, name in ((-20.0, "30 cm"), (-48.0, "flat"), (-75.0, "street"), (-115.0, "field"),
                (-140.0, "far field")):
    for pa1, pa2 in ((True, True), (False, False)):
        # too strong is never a reason: the receiver reduces its gain
        want = (pa1 and pa2) or x + d["bench9"] >= -53.0
        if x == -140.0 and pa1 and pa2:
            want = True
        rs = [role_rendezvous(x, pa1, pa2, seed) for seed in range(6)]
        if want:
            check(all(r is not None for r in rs), "roles %s PA %s/%s: %s" % (name, pa1, pa2, rs))
            if all(r is not None for r in rs):
                check(all(r[1] > r[2] for r in rs),
                      "roles %s: the listener sends only after it decoded the caller" % name)
                print("roles     %-9s PA %d/%d: %3.0f s worst, %3.0f s mean" %
                      (name, pa1, pa2, max(r[0] for r in rs),
                       sum(r[0] for r in rs) / len(rs)))
        else:
            check(all(r is None for r in rs), "roles: no rendezvous %s PA %s/%s" %
                  (name, pa1, pa2))


class Ctl:
    pass


c = Ctl()
for name in ("ctl_choose", "ctl_raise", "ctl_need", "ctl_update", "scan_levels"):
    setattr(c, name, getattr(ft.Runner, name).__get__(c))
c.log = lambda *a, **k: None
c.conf = dict(conf, ctl_margin_db="12", ctl_raise_s="6")
c.levels = levels
c.order = order
c.dbm = dbm
c.pa_local, c.pa_both, c.dir = True, True, "x"
c.scan = ft.ScanState(order, d, (0.0,), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0)
c.peer_hs, c.peer_hs_t, c.ctl_floor, c.t_ctl_raise, c.ctl_top_logged = {}, 0.0, 0, 0.0, False
lv_ctl = c.scan_levels()
check(lv_ctl[0] == "bench9" and lv_ctl[-1] == "pa_2w", "control levels %s" % lv_ctl)
import time as _time
c.peer_hs_t = _time.monotonic()
check(c.ctl_choose() == "pa_2w", "no report of the peer: the strongest level")
c.peer_hs = {"pa_50mw": 16.5}             # 433 m: B heard 50 mW at about 16 dB SNR
check(c.ctl_choose() == "pa_500mw", "50 mW at 16.5 dB SNR: 500 mW (19 dB needed, +6 dB "
      "for a level not heard): %s" % c.ctl_choose())
c.peer_hs = {"pa_100mw": 20.0}
check(c.ctl_choose() == "pa_100mw", "a level heard with the margin: that one")
c.peer_hs = {"bench9": 40.0}
check(c.ctl_choose() == "bench9", "bench9 heard well: bench9 (no PA needed)")
c.scan.set_control("bench9")
c.ctl_raise("test")
check(c.scan.ctl == "pa_50mw" and c.ctl_choose() == "pa_50mw",
      "no answer: one level up and not below it: %s" % c.scan.ctl)
for _ in range(8):
    c.ctl_raise("test")
check(c.scan.ctl == "pa_2w", "raised to the strongest at most")
c.pa_both = False
check(c.scan_levels() == ["bench9"], "no PA on both: bench9 only")

# The TX level of the frame of a message (simulation at 30 cm):
# A sent "plan" at bench9 and switched to the control level 2 W 10 ms later,
# while the frame still waited in the queue of fartd. It left at 2 W, B took
# x = +67 dBFS into the median of two samples, and the plan skipped every PA
# level as too strong. The receiver now takes the level of a frame from the
# level changes that the later messages of the peer report (tch).
G = ft.LABEL_GUARD_S
check(ft.peer_level_at([], 100.05, "bench9", 100.0) == "bench9", "no change: the label")
check(ft.peer_level_at([(100.01, "pa_2w")], 100.5, "bench9", 100.0) == "pa_2w",
      "a change after the message and before its frame: the new level")
check(ft.peer_level_at([(100.4, "pa_2w")], 100.5, "bench9", 100.0) is None,
      "a change near the start of the frame: no level")
check(ft.peer_level_at([(100.51 - G, "pa_2w")], 100.5, "bench9", 100.0) is None,
      "a change just inside the guard: no level")
check(ft.peer_level_at([(99.0, "bench9"), (101.0, "pa_2w")], 100.5, "bench", 100.0) == "bench9",
      "the change before the frame wins over the label (a sag set level 0 under it)")
check(ft.peer_level_at([(100.0 - ft.TCH_S - 1, "pa_1w")], 100.5, "bench9", 100.0) == "bench9",
      "a change older than the report of the message does not count")
check(ft.peer_level_at([], 99.0, "bench9", 100.0) is None,
      "a frame that started before the message: an earlier message")

check(ft.x_consistent([]) is None and ft.x_consistent([-20.0]) == -20.0, "x: none, one")
check(ft.x_consistent([-20.0, 67.0]) is None, "x: two samples that disagree give nothing")
check(ft.x_consistent([-20.0, 67.0, -21.0]) == -20.5, "x: the outlier is dropped")
check(ft.x_consistent([-20.0, -14.0, -26.0, -18.0, -22.0]) == -20.0, "x: fading within 10 dB")
check(ft.x_consistent([-20.0, -20.0, 67.0, 67.0]) is None, "x: two groups of two: nothing")

big = {"type": "v", "pad": "x" * (ft.MSG_MAX - 30), "hs": {"bench9": 12.0},
       "tch": [[1.0, "bench9"]]}
data = ft.msg_data(big)
check(len(data) <= ft.MSG_MAX and b'"tch"' not in data and b'"hs"' not in data,
      "a message too long for one MPDU loses hs and then tch")
data = ft.msg_data(dict(big, pad="x" * (ft.MSG_MAX - 50)))
check(b'"tch"' in data and b'"hs"' not in data, "hs goes first")


class Mon:
    def __init__(self):
        self.recs = []

    def frames_from(self, src, t0, t1=None):
        return [r for r in self.recs if r.get("src") == src and r["t"] >= t0 and
                (t1 is None or r["t"] <= t1)]


def label_runner():
    u = Ctl()
    for name in ("label_note", "label_resolve", "on_peer_msg", "add_sample", "x_est", "r_at",
                 "ctl_update", "ctl_choose", "scan_levels", "txl_recent"):
        setattr(u, name, getattr(ft.Runner, name).__get__(u))
    u.conf, u.levels, u.order, u.dbm, u.deltas = conf, levels, order, dbm, d
    u.pa_local, u.pa_both, u.dir = True, True, "x"
    u.mon, u.ev, u.nf0, u.ft_role, u.lt_off = Mon(), None, -70.0, "", None
    u.rx_hist, u.xs, u.hear_snr, u.n_label_bad = [(0.0, 0.0)], [], {}, 0
    u.label_wait, u.peer_tch, u.peer_cover, u.peer_off, u.label_used = [], {}, {}, {}, {}
    u.peer_x = u.peer_nf = None
    u.peer_hs, u.peer_hs_t, u.t_peer_msg = {}, -1e9, -1e9
    u.scan = ft.ScanState(order, d, (0.0,), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0)
    return u


def label_case(queue_s, tch=True):
    """Four messages of the peer 0x0001 at x = -20 dBFS, 1 s apart; the
    second ("plan") names bench9, the level goes to pa_2w 10 ms after it,
    and its frame waits queue_s in the queue. Our wall clock = peer clock
    + W, our monotonic clock = wall + 1000; transit 30 ms."""
    u = label_runner()
    W = _time.time() - 20.0 - 100.0       # the messages are 16 to 20 s old
    changes = [(99.0, "bench9"), (101.01, "pa_2w")]
    sent = [(100.0, "hello"), (101.0, "plan"), (102.0, "tr"), (103.0, "tr")]
    for i, (mt, typ) in enumerate(sent):
        lv = [c for c in changes if c[0] <= mt][-1][1]
        start = mt + (queue_s if typ == "plan" else 0.01)
        on_air = [c for c in changes if c[0] <= start][-1][1]
        dur = 0.15
        t_end = start + dur + 0.03 + W
        u.mon.recs.append({"type": "DATA", "src": 1, "t": round(t_end, 3), "seq": i,
                           "rssi_dbfs": -20.0 + d[on_air], "dur_ms": dur * 1e3})
        m = {"type": typ, "addr": "0x0001", "mt": mt, "txl": lv, "_t": t_end + 0.005,
             "_m": t_end + 0.005 + 1000.0}
        if tch:
            m["tch"] = [[t, l] for t, l in changes if mt - ft.TCH_S < t <= mt]
        u.on_peer_msg(m)
    return u


u = label_case(0.5)
xs = [v[1] for v in u.xs]
check(len(xs) == 3 and all(abs(x + 20.0) < 0.2 for x in xs),
      "the frame of plan that left at 2 W gives x = -20 dBFS: %s" % xs)
check([v[3] for v in u.xs] == ["bench9", "pa_2w", "pa_2w"],
      "levels of the samples: %s" % [v[3] for v in u.xs])
check(u.x_est() == -20.0 and len(u.label_wait) == 1, "x = -20, the last message waits")
check(u.scan.heard(_time.monotonic()) == "pa_2w", "the level heard follows the frames")
u = label_case(0.01 + 0.005)
check([v[3] for v in u.xs] == ["bench9", "pa_2w"] and u.n_label_bad == 1,
      "a frame that left 5 ms after the change: no sample of plan (%s)" % [v[3] for v in u.xs])
u = label_case(0.5, tch=False)
check(u.xs == [] and u.x_est() is None, "messages without tch give no sample")


# The control level after the association waits for the message on its
# way out, at most one dwell (tx_busy).
class Fd:
    qlen = 0

    def q(self, cmd, timeout=1.0):
        return {"status": {"queue_len": self.qlen}}


b = Ctl()
b.tx_busy = ft.Runner.tx_busy.__get__(b)
b.scan = ft.ScanState(order, d, (0.0,), 3.0, 15.0, 30.0, -25.0, 100.0, 0.0)
b.scan.set_levels(["bench9", "pa_2w"])
b.txl, b.t_due, b.fartd = "bench9", None, Fd()
b.t_sent = 0.0
b.scan.set_control("bench9")
check(not b.tx_busy(10.0), "no change wanted: not busy")
b.scan.set_control("pa_2w")
b.t_sent = _time.time()
check(b.tx_busy(10.0), "control level change 0 s after a message: wait")
b.t_sent = 0.0
b.fartd.qlen = 1
check(b.tx_busy(11.0), "a message in the queue: wait")
check(not b.tx_busy(13.1), "at most one dwell (3 s)")
b.fartd.qlen = 0
b.t_due = None
check(not b.tx_busy(20.0), "queue empty, no message in the last second: change")


# -------------------------------------------- a run after "peer lost"
# The second association of A raised a TypeError: the meta of the failed run
# was still set, set_t0 wrote meta.json into a run dir of None.
import json as _j
import shutil as _sh
import tempfile as _tf
tmp = _tf.mkdtemp(prefix="ft-test-")
try:
    cpath = os.path.join(tmp, "field-test.conf")
    with open(cpath, "w") as f_:
        f_.write("port = 0\nmon_port = 0\nmax_failed_runs = 3\n")
    upath = os.path.join(tmp, "ui.conf")
    with open(upath, "w") as f_:
        f_.write("volume = 0\n")             # silent: the test plays no sound
    ipath = os.path.join(tmp, "fartd.ini")
    with open(ipath, "w") as f_:
        f_.write(base)
    argv = ["--conf", cpath, "--run", os.path.join(tmp, "run"), "run", "--schedule",
            "quick", "--base-ini", ipath, "--state", os.path.join(tmp, "state"),
            "--fartd", "/bin/false", "--ctl", os.path.join(tmp, "ctl"), "--chargerd", "none",
            "--logger-status", os.path.join(tmp, "none"), "--gitrev",
            os.path.join(tmp, "none"), "--host", "unit-a", "--bind", "127.0.0.1",
            "--ui-conf", upath]
    ap_args = None

    def grab(a):
        global ap_args
        ap_args = a
        return 0
    real = ft.cmd_run
    ft.cmd_run = grab
    ft.main(argv)
    ft.cmd_run = real
    R = ft.Runner(ap_args)

    # Two units with the same host name: every LinHT has the host name of
    # the image, "linht". A unit is its callsign and its node address, the
    # host name is information only, so neither unit takes a message of the
    # other for its own.
    class FakeSock:
        def __init__(self):
            self.sent = []

        def sendto(self, data, to):
            self.sent.append(data)

    def twin(state, call, addr, host="linht"):
        av = list(argv)
        av[av.index("--state") + 1] = os.path.join(tmp, state)
        av[av.index("--run") + 1] = os.path.join(tmp, state + "-run")
        av[av.index("--host") + 1] = host
        ft.cmd_run = grab
        ft.main(av)
        ft.cmd_run = real
        r2 = ft.Runner(ap_args)
        r2.sock.close()
        r2.sock = FakeSock()
        r2.callsign, r2.addr = call, addr
        return r2

    def msg_of(u):
        u.send("hello", to="10.73.0.1", ipv4="10.73.0.73", waited=1.0, sv=ft.SCHED_VERSION)
        return u.sock.sent[-1]
    R.host, R.callsign, R.addr = "linht", "N5CALL-C", "0x2c41"
    for call, addr, what in (("N1CALL", "0x8a10", "another callsign"),
                             ("N5CALL-C", "0x2c42", "the same callsign, another address"),
                             ("n5call-c", "0x2c42", "the same, callsign in lower case")):
        T = twin("twin-%s-%s" % (call, addr), call, addr)
        data = msg_of(T)
        got = R.parse_msg(data, ("10.73.0.73", 17030))
        check(got is not None and got.get("type") == "hello" and got.get("hn") == "linht",
              "a message of %s, both host names linht, is taken" % what)
        check(T.parse_msg(data, ("10.73.0.73", 17030)) is None,
              "its own message is dropped (%s)" % what)
        m = _j.loads(data)
        check(m["src"] == ft.unit_id(call, addr) and m["src"] != "linht" and "id" not in m,
              "src is the identity, never the host name: %s" % m["src"])
    own = msg_of(twin("twin-own", "N5CALL-C", "0x2c41", host="other-host"))
    check(R.parse_msg(own, ("10.73.0.2", 17030)) is None,
          "a message with our callsign and address is ours, whatever its host name")
    check(ft.unit_id("N5CALL-C", "0x2c41") == "N5CALL-C-0x2c41" and
          ft.unit_id("n5call/p", 0x12) == "N5CALL_P-0x0012" and
          ft.unit_id("N5CALL-C", "0x2c41") != ft.unit_id("N5CALL-C", "0x2c42"),
          "unit identities")

    # identity(): fartd has another address than the ini gives (an
    # automatic address that moved after a conflict).
    class StatusFartd:
        def running(self):
            return True

        def q(self, what="all", timeout=3.0):
            if what == "busy":
                return {"busy": {"state": "busy", "cause": "carrier", "share_pct": 44.6,
                                 "carrier_db": 22.0, "snapshots": 1}}
            return {"status": {"callsign": "N5CALL-C", "address": "0x2c99",
                               "address_state": "ok", "address_source": "moved",
                               "ipv4": "10.73.44.153/16"}}
    fd0 = R.fartd
    R.fartd = StatusFartd()
    R.identity()
    R.fartd = fd0
    check(R.addr == "0x2c99" and R.ipv4 == "10.73.44.153" and
          R.parse_msg(own, ("10.73.0.2", 17030)) is not None,
          "identity() takes the address of fartd (%s), the old one is another unit" % R.addr)
    sess0 = [_j.loads(x) for x in open(R.session.path)]
    check(any(x["type"] == "identity" and x["unit"] == "N5CALL-C-0x2c99" for x in sess0),
          "the new identity is in the session log")
    stj = _j.load(open(os.path.join(R.run_dir, "status.json")))
    check(stj.get("busy") == "busy" and stj.get("busy_pct") == 45 and
          stj.get("busy_cause") == "carrier" and stj.get("iq_snaps") == 1,
          "the busy channel of fartd is in status.json: %s" % {
              k: stj.get(k) for k in ("busy", "busy_pct", "busy_cause", "iq_snaps")})
    check(sum(x["type"] == "channel_busy" and x.get("cause") == "carrier" for x in sess0) == 1,
          "one channel_busy event in the session log")
    check(os.path.basename(R.session.path).endswith("-%s.jsonl" % ft.file_call(
        ft.ini_get(ft.ini_sections(base), "station", "callsign", "N0CALL"))),
          "the session file has the callsign: %s" % os.path.basename(R.session.path))

    class FakeFartd:
        key = None

        def running(self):
            return True

        def q(self, what="all", timeout=3.0):
            return {"neighbours": [{"ipv4": "10.73.0.1/24"}], "phy": {}, "status": {}}

        def stop(self):
            pass
    R.fartd = FakeFartd()
    R.start_control = lambda tag="control": None
    R.since = _time.time() - 100
    R.since_mono = _time.monotonic() - 100
    sent = []
    R.send = lambda typ, to=None, **kw: sent.append(dict(kw, type=typ))

    def fake_recv(timeout=0.2):
        now = _time.monotonic()
        plans = [x for x in sent if x["type"] == "plan"]
        if not plans:
            return {"type": "hello", "ipv4": "10.73.0.1", "addr": "0x0001", "call": "B",
                    "waited": 1.0, "sv": ft.SCHED_VERSION, "pa": False, "_m": now,
                    "_t": _time.time()}
        return {"type": "accept", "run_id": plans[-1]["run_id"], "pa": False, "_m": now,
                "_t": _time.time()}
    R.recv = fake_recv
    R.wait_peer()
    d1 = R.dir
    check(R.role == "A" and d1 and R.meta["t0"]["leader_s"] == R.t0, "first association")
    check(os.path.basename(d1) == "%s-N5CALL-C-0x2c99" % R.run_id,
          "the run directory has the callsign and the address: %s" % os.path.basename(d1))
    R.finish_run("peer lost")
    sent.clear()
    _time.sleep(1.1)                 # a new run id (seconds)
    try:
        R.wait_peer()
        ok = True
    except TypeError as e:
        ok = False
        check(False, "the association after peer lost: %s" % e)
    if ok:
        meta2 = _j.load(open(os.path.join(R.dir, "meta.json")))
        check(R.dir != d1 and os.path.exists(os.path.join(d1, "summary.json")) and
              meta2["t0"]["leader_s"] == R.t0 and meta2["run_id"] == R.run_id,
              "a second run after peer lost: own dir, t0 in its meta")
        check(meta2.get("radio", {}).get("center_hz") == R.radio["center_hz"] and
              "freq_corr_hz" in meta2["radio"],
              "the carrier of the station is in the meta of the run: %s" % meta2.get("radio"))

    # Stopped inside a block (seen in a dry run): A takes its summaries
    # of a block only at the block end, and B gets the verdicts from A, so
    # the steps that had run were listed as ".. stopped by the operator" and
    # the run screen lost their marks. Each unit now judges a step that ran
    # from its own summary when no verdict came.
    if ok:
        good = {"link": True, "snr": 25.0, "st": 1.0, "rx": 0.0,
                "t": {"per256 BA": {"ok": True, "per": 0.0},
                      "gp1500 AB": {"ok": True, "kbps": 12.0}}}
        for role in ("A", "B"):
            R.steps = ft.build_steps(conf, "quick")
            R.results = [["..", x["name"], "", ""] for x in R.steps]
            R.verdicts, R.sums, R.own_sums = {}, {}, {0: dict(good), 1: dict(good)}
            R.role = role
            R.finish_run("stopped by the operator")
            check([R.results[k][0] for k in (0, 1, 2)] == ["ok", "ok", ".."],
                  "%s keeps the marks of the steps that ran: %s" % (role, R.results[:3]))
            check(R.results[2][2] == "stopped by the operator",
                  "%s: a step that did not run is still marked stopped" % role)

    # An exception in a run is logged with its traceback and counts as a
    # failed run; the session goes on.
    calls = []

    def bad_wait():
        calls.append(1)
        if len(calls) == 1:
            raise TypeError("expected str, bytes or os.PathLike object, not NoneType")
        raise ft.Stop("stopped by the operator")
    R.wait_peer = bad_wait
    R.fartd.stop = lambda: None
    # --chargerd none: no battery reading, so the PA is locked even where
    # the configuration and the antenna allow it.
    R.pa_local, R.pa_why = True, ""
    rc = R.main()
    sess = [_j.loads(x) for x in open(R.session.path)]
    exc = [x for x in sess if x["type"] == "exception"]
    check(len(calls) == 2 and exc and "Traceback" in exc[0]["traceback"] and
          "TypeError" in exc[0]["traceback"], "the traceback is in the session log")
    check(any(x["type"] == "run_retry" and x["outcome"].startswith("error: TypeError")
              for x in sess), "the exception counts as a failed run, the session goes on")
    check(sess[-1]["type"] == "end" and sess[-1]["state"] == "stopped" and rc == 0,
          "then the operator stops: %s" % sess[-1])
    start = [x for x in sess if x["type"] == "start"][-1]
    check(R.pa_local is False and R.pa_why == "no battery reading" and
          "no battery reading" in start["warn"] and start["pa_local"] is False and
          any(x["type"] == "no_battery" for x in sess),
          "no battery reading: PA locked, said in the status and the log: %s" % start)
finally:
    _sh.rmtree(tmp, ignore_errors=True)

# The battery readings come from linht-chargerd: the one of the image in
# /usr/bin or the one of the installer in /usr/local/bin, found on PATH.
bt = _tf.mkdtemp(prefix="ft-bat-")
try:
    stub = os.path.join(bt, "linht-chargerd")
    with open(stub, "w") as f_:
        f_.write('#!/bin/sh\n[ "$1 $2" = "status --json" ] || exit 2\n'
                 'echo \'{"BatteryVoltage": 7.9, "StateOfChargePercent": 81, '
                 '"UsbPresent": false, "State": "discharging"}\'\n')
    os.chmod(stub, 0o755)
    path0 = os.environ.get("PATH", "")
    os.environ["PATH"] = bt + os.pathsep + path0
    try:
        check(ft.find_command("linht-chargerd") == stub, "linht-chargerd found on PATH")
        bat = ft.Battery("linht-chargerd", conf)
    finally:
        os.environ["PATH"] = path0
    check(bat.cmd == stub, "the default --chargerd is looked up: %s" % bat.cmd)
    r = bat.read()
    check(r is not None and r["vbat"] == 7.9 and r["soc"] == 81, "a reading: %s" % r)
    check(bat.fresh() is None, "no reading yet")
    bat.last = dict(r, t=_time.time())
    check(bat.fresh() is not None, "a reading of now counts")
    bat.last["t"] -= ft.Battery.FRESH_S + 1
    check(bat.fresh() is None, "an old reading does not count")
    none = ft.Battery("none", conf)
    check(none.cmd is None and none.read() is None, "--chargerd none: no readings")
    check(ft.Battery(os.path.join(bt, "missing"), conf).read() is None,
          "a missing program gives no reading")
finally:
    _sh.rmtree(bt, ignore_errors=True)

# The LISTENER without the PA: a caller heard, the answer
# without the PA is logged and in the status, and after the answer time
# the count of callers heard without a run is in the status for the UI.
class FakeFartd:
    def __init__(self):
        self.key, self.cmds = ("scan", ("bench9",), 3000, False), []

    def cmd(self, c):
        self.cmds.append(c)


class FakeScan:
    txl, levels, tries = "bench9", ["bench9"], 0

    def restart(self, now, down=None):
        pass


for pa_local in (False, True):
    L = FakeRunner()
    for name in ("listen_on", "listen_off"):
        setattr(L, name, getattr(ft.Runner, name).__get__(L))
    logs, st = [], {}
    L.log = lambda typ, **kw: logs.append(dict(kw, type=typ))
    L.set_status = lambda force=False, **kw: st.update(kw)
    L.fartd, L.scan, L.conf, L.rx = FakeFartd(), FakeScan(), conf, {"r": 0.0}
    L.pa_local, L.pa_why, L.heard_n = pa_local, "" if pa_local else "antenna not confirmed", 0
    nb = {"addr": "0x0002", "callsign": "N5CALL-C", "ipv4": "10.73.0.2/24",
          "last_heard_s": 1.2, "rssi_dbfs": -65.9, "snr_db": 5.94}
    L.listen_on(nb)
    nopa = [x for x in logs if x["type"] == "answer_no_pa"]
    check(L.listen_tx and L.fartd.cmds == ["tx on"] and st["state"] == "answering" and
          st["heard_snr"] == 5.9 and st["heard_call"] == "N5CALL-C",
          "listener answers, the caller's SNR in the status: %s" % st)
    if pa_local:
        check(not nopa, "with the PA no answer_no_pa event")
    else:
        check(len(nopa) == 1 and nopa[0]["snr_db"] == 5.9 and
              nopa[0]["why"] == "antenna not confirmed" and nopa[0]["txl"] == "bench9",
              "answer without the PA logged: %s" % nopa)
    L.listen_off("no answer from the caller in 120 s")
    check(not L.listen_tx and st["state"] == "listening" and st["heard_n"] == 1 and
          L.fartd.cmds[-1] == "tx off", "silent again, one caller heard without a run: %s" % st)
    L.listen_on(dict(nb, snr_db=float("nan")))
    check(st["heard_snr"] is None, "an unknown SNR is null in the status")

# Resync at a checkpoint: three single exchanges with round
# trips of 0.31 to 0.39 s moved the clock of B by +67, +25 and +7 ms, and
# the first frames of the PER tests B>A came before the counter read.
ch, why = ft.resync_change(0.0, 0.134, 0.39, 0.467, 65.0)
check(why is None and abs(ch - (ft.RESYNC_STEP_S + ft.RESYNC_DRIFT * 65.0)) < 1e-9,
      "a resync of +67 ms is limited to the drift: %s %s" % (ch, why))
ch, why = ft.resync_change(0.0, -0.134, 0.39, 0.467, 65.0)
check(ch is not None and ch < 0 and abs(ch) < 0.006, "the same to the other side: %s" % ch)
ch, why = ft.resync_change(1.0, 1.004, 0.12, 0.1, 65.0)
check(why is None and abs(ch - 0.002) < 1e-9, "a small offset: half of it: %s" % ch)
check(ft.resync_change(0.0, 0.01, 0.46, None, 65.0) == (None, "round trip"),
      "a round trip of 0.46 s is not taken")
check(ft.resync_change(0.0, 0.01, -0.01, None, 65.0)[0] is None, "a negative round trip")
check(ft.resync_change(0.0, 0.01, 0.3, 0.1, 65.0) == (None, "slower than the sync"),
      "a round trip three times the one of the sync is not taken")


class Q:
    """fartd whose MAC queue empties: queue_len from a list."""
    def __init__(self, lens):
        self.lens = list(lens)

    def q(self, what, tmo=None):
        return {"status": {"queue_len": self.lens.pop(0) if len(self.lens) > 1
                           else self.lens[0]}}


R = FakeRunner()
for name in ("parse_msg", "resync_query"):
    setattr(R, name, getattr(ft.Runner, name).__get__(R))
ev, sent = [], []
R.log = lambda typ, **kw: ev.append(dict(kw, type=typ))
R.send = lambda typ, **kw: sent.append(dict(kw, type=typ))
R.own_msg = lambda m: False
R.on_peer_msg = lambda m: None
R.offset, R.in_sync, R.role, R.dir = 0.0, False, "B", None
R.sync_rtt, R.sync_mono = 0.2, _time.monotonic() - 60.0
R.lnow = lambda: _time.monotonic() + R.offset
pumped = []
R.pump_until = lambda t, h=None: (pumped.append(t), _time.sleep(0.01))
# the query waits for the queue (ack, summaries) and leaves then
R.fartd = Q([3, 2, 0])
R.resync_query(R.lnow() + 3.0, None)
check(len(sent) == 1 and sent[0]["type"] == "tq" and sent[0]["t1"] == R.resync_t1 and
      len(pumped) == 2, "the clock query after the queue: %s, %d waits" % (sent, len(pumped)))
# its answer, delivered 0.26 s after the query: round trip 0.25 s, the
# clock of A measured 0.134 s ahead
t1 = R.resync_t1
m = {"ft": 1, "type": "tr", "t1": t1, "t2": t1 + 0.125 + 0.134, "t3": t1 + 0.135 + 0.134}
_time.sleep(max(0.0, t1 + 0.26 - _time.monotonic()))
R.parse_msg(_json.dumps(m).encode(), ("10.0.0.1", 1))
rs = [e for e in ev if e["type"] == "resync"]
check(len(rs) == 1 and 0 < R.offset <= ft.RESYNC_STEP_S + ft.RESYNC_DRIFT * 61.0 + 1e-6 and
      R.resync_t1 is None, "resync limited: offset %.4f, %s" % (R.offset, rs))
off1 = R.offset
R.parse_msg(_json.dumps(m).encode(), ("10.0.0.1", 1))
check(R.offset == off1, "a repeated answer is not taken twice")
# a queue that does not empty in time: no query
sent.clear()
R.fartd = Q([2])
R.resync_query(R.lnow() + 1.2, None)
check(not sent and ev[-1]["type"] == "resync_skipped", "no query behind a full queue: %s" % ev[-1])

# The PER test: the sender starts PER_LEAD_S after the start of the slot,
# where the receiver reads its counters; the frames still fit the slot.
for sched in ("quick", "full"):
    for p in range(1, 12):
        for t in ft.timeline(p, sched)[0]:
            if t["kind"] == "per":
                last = ft.PER_LEAD_S + t["n"] / t["pps"]
                check(last <= t["slot"] - 0.8 - 0.25,
                      "P%d %s %s: the frames end %.2f s into a slot of %.1f s" %
                      (p, sched, t["name"], last, t["slot"]))


class PerFartd:
    def __init__(self, log):
        self.log = log

    def q(self, what, tmo=None):
        self.log.append(("q", what))
        return {"test": {"tx": 0, "rx": 0}, "mac": {"airtime_tx_s": 0.0},
                "phy": {"crc_fail": 0, "detected": 0, "header_errors": 0}}

    def cmd(self, c):
        self.log.append(("cmd", c))


class PerMon:
    def take(self):
        return []


S = FakeRunner()
S.one_test = ft.Runner.one_test.__get__(S)
order = []
S.role, S.fartd, S.mon = "B", PerFartd(order), PerMon()
S.wait_leader = lambda lt, h=None: order.append(("wait", round(lt, 3)))
t = [x for x in ft.timeline(9, "full")[0] if x["name"] == "per256 BA"][0]
end_l = 100.0 + t["slot"]
S.one_test({"profile": 9}, t, end_l, 0x1234, "60-p9-pa_2w")
i_traffic = [i for i, x in enumerate(order) if x[0] == "cmd" and x[1].startswith("traffic 0xffff")]
check(i_traffic and order[i_traffic[0] - 1] == ("wait", round(100.0 + ft.PER_LEAD_S, 3)) and
      order[0] == ("q", "all"), "the PER sender waits %.1f s: %s" % (ft.PER_LEAD_S, order[:4]))

print("field-test: %d failures" % fails)
sys.exit(1 if fails else 0)
