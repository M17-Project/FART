#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
Link budget estimate for LinHT <-> LinHT on 70 cm (FART field test).

Python 3 standard library only. This script calculates the link budget
estimates of the chapter "Link budget" in the operator's manual
(docs/manual-operator):

    platform/linht/field-log/link_budget.py --markdown

The estimates use simulated PER curves for 256 byte MPDUs in AWGN, together
with the datasheet values and assumptions listed below. The required Es/N0
at PER 1 % is read from per_pN.csv (fart-phytest per), the profile table from
profiles.csv. "make phy-tables" makes both in build/tables/phy, which is
where this script looks (FART_PHY_DATA=DIR for another directory). The
other inputs are datasheet values or assumptions; they are listed in
ASSUMPTIONS below and in the document. field-analyse.py imports this
module to draw the prediction over the measured points.

Path loss models:
  free space        FSPL = 32.45 + 20 log10(f/MHz) + 20 log10(d/km)
  plane earth       L = 40 log10(d/m) - 20 log10(ht hr / m^2), used where
                    it is larger than free space (beyond the breakpoint
                    4 ht hr / lambda)
  ITU-R P.1411-13   section 4.3.1, site-general model for two terminals
                    near street level (below roof-top), 300 to 3000 MHz,
                    up to 3 km, with LoS/NLoS location statistics
"""
import argparse
import csv
import math
import os
import statistics
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
PHY_DATA = os.path.join(HERE, "..", "..", "..", "build", "tables", "phy")


def phy_file(name):
    """A table of build/tables/phy (or of $FART_PHY_DATA)."""
    path = os.path.join(os.environ.get("FART_PHY_DATA") or PHY_DATA, name)
    if not os.path.exists(path):
        raise FileNotFoundError("%s: missing, run \"make phy-tables\" first" % path)
    return path

K_T0_DBM_HZ = -174.0          # kT at 290 K, dBm/Hz
EARTH_K_RADIUS_KM = 4.12      # radio horizon d = 4.12 (sqrt(h1) + sqrt(h2)) km, h in m, k = 4/3

# Inputs. "ds" = datasheet, "meas" = measured elsewhere, "assume" = assumption.
ASSUMPTIONS = {
    "antenna_gain_dbi": (-3.0, "assume",
                         "stock short handheld whip, incl. hand and body; range -8 to 0 dBi"),
    "antenna_height_m": (1.5, "assume", "handheld at chest height, both ends"),
    "switch_loss_db": (0.5, "assume", "SKY13330 T/R switch and PCB before the attenuators"),
    "att_il_db": (1.3, "ds", "PE4312 insertion loss at 0 dB setting, typ. (max 1.5), each of two"),
    "sx1255_nf_db": (4.5, "ds", "SX1255 receiver NF at max LNA gain, typ. (max 7)"),
    "impl_margin_db": (3.0, "assume",
                       "real receiver vs. AWGN simulation: CFO, IQ imbalance, phase noise, "
                       "own digital noise of the handheld"),
}

# TX power at the antenna port, dBm: the [txpower] levels of the template
# platform/linht/configs/fartd.ini, lowest first. Keep them equal to it.
TX_LEVELS = [
    ("-54dBm*", -54.0, "est",
     "PA off: SX1255 leaking through the disabled GRF5604, pa_off_loss_db 53 dB"),
    ("50 mW", 17.0, "meas", "PA on, mixer -27.5 dB, DAC -9 dB, measured on one Rev C"),
    ("100 mW", 20.0, "meas", "PA on, mixer -23.5 dB, DAC -9 dB, measured on one Rev C"),
    ("500 mW", 27.0, "meas", "PA on, mixer -17.5 dB, DAC -9 dB, measured on one Rev C"),
    ("1 W", 30.0, "meas", "PA on, mixer -17.5 dB, DAC -6 dB, measured on one Rev C"),
    ("2 W", 33.0, "meas", "PA on, mixer -11.5 dB, DAC -9 dB, measured on one Rev C"),
    ("3 W", 34.8, "meas", "PA on, mixer -9.5 dB, DAC -9 dB, measured on one Rev C"),
]

PROFILE_FREQ_MHZ = {1: 438.100, 8: 438.100}


def read_profiles(path=None):
    """Profile table: id -> dict (name, symrate, bw99_hz, ...)."""
    path = path or phy_file("profiles.csv")
    with open(path, newline="") as f:
        return {int(r["id"]): r for r in csv.DictReader(f)}


def required_esn0(profile, target_per=0.01, path=None):
    """Lowest simulated Es/N0 (dB) with PER <= target_per, from per_pN.csv."""
    path = path or phy_file("per_p%d.csv" % profile)
    with open(path, newline="") as f:
        rows = csv.DictReader(line for line in f if not line.startswith("#"))
        ok = [float(r["esn0_db"]) for r in rows if float(r["per"]) <= target_per]
    if not ok:
        raise ValueError("profile %d: no point with PER <= %g" % (profile, target_per))
    return min(ok)


def system_nf_db(att_db=0.0):
    """Receiver noise figure at the antenna port. Passive losses in front of
    the LNA add to the noise figure dB for dB; so does attenuator setting."""
    a = ASSUMPTIONS
    return (a["switch_loss_db"][0] + 2 * a["att_il_db"][0] + att_db +
            a["sx1255_nf_db"][0])


def noise_dbm(symrate, nf_db):
    """Noise power in the symbol-rate bandwidth (the Es/N0 reference of the PHY)."""
    return K_T0_DBM_HZ + 10 * math.log10(symrate) + nf_db


def sensitivity_dbm(symrate, esn0_db, nf_db, margin_db):
    return noise_dbm(symrate, nf_db) + esn0_db + margin_db


def fspl_db(d_m, f_mhz):
    return 32.45 + 20 * math.log10(f_mhz) + 20 * math.log10(d_m / 1000.0)


def plane_earth_db(d_m, f_mhz, ht_m, hr_m):
    """Two-ray plane earth loss; free space below the breakpoint."""
    pe = 40 * math.log10(d_m) - 20 * math.log10(ht_m * hr_m)
    return max(fspl_db(d_m, f_mhz), pe)


def breakpoint_m(f_mhz, ht_m, hr_m):
    lam = 299.792458 / f_mhz
    return 4 * ht_m * hr_m / lam


def p1411_db(d_m, f_mhz, p=50.0, env="suburban"):
    """ITU-R P.1411-13 section 4.3.1, eqs. (58)-(64): basic transmission loss
    not exceeded at p % of locations, both terminals near street level."""
    sigma = 7.0
    l_urban = {"suburban": 0.0, "urban": 6.8, "dense": 2.3}[env]

    def los(d):
        dl = 1.5624 * sigma * (math.sqrt(-2 * math.log(1 - p / 100.0)) - 1.1774)
        return 32.45 + 20 * math.log10(f_mhz) + 20 * math.log10(d / 1000.0) + dl

    def nlos(d):
        dl = sigma * statistics.NormalDist().inv_cdf(p / 100.0)
        return 9.5 + 45 * math.log10(f_mhz) + 40 * math.log10(d / 1000.0) + l_urban + dl

    if p < 45:
        d_los = 212 * math.log10(p / 100.0) ** 2 - 64 * math.log10(p / 100.0)
    else:
        d_los = 79.2 - 70 * (p / 100.0)
    w = 20.0
    if d_m < d_los:
        return los(d_m)
    if d_m > d_los + w:
        return nlos(d_m)
    a, b = los(d_los), nlos(d_los + w)
    return a + (b - a) * (d_m - d_los) / w


def horizon_m(ht_m, hr_m):
    return EARTH_K_RADIUS_KM * (math.sqrt(ht_m) + math.sqrt(hr_m)) * 1000.0


MODELS = {
    "fs": ("free space", lambda d, f, h: fspl_db(d, f)),
    "pe": ("plane earth", lambda d, f, h: plane_earth_db(d, f, h, h)),
    "p1411_50": ("P.1411 suburban, 50 %", lambda d, f, h: p1411_db(d, f, 50.0)),
    "p1411_90": ("P.1411 suburban, 90 %", lambda d, f, h: p1411_db(d, f, 90.0)),
}


def path_loss_db(model, d_m, f_mhz, h_m=None):
    h = ASSUMPTIONS["antenna_height_m"][0] if h_m is None else h_m
    return MODELS[model][1](max(d_m, 0.1), f_mhz, h)


def predicted_rx_dbm(model, d_m, f_mhz, tx_dbm, gain_dbi=None):
    g = ASSUMPTIONS["antenna_gain_dbi"][0] if gain_dbi is None else gain_dbi
    return tx_dbm + 2 * g - path_loss_db(model, d_m, f_mhz)


def predicted_esn0_db(model, d_m, f_mhz, tx_dbm, symrate, att_db=0.0):
    """Es/N0 the receiver should measure (no implementation margin: the
    margin shows in the PER, not in the SNR estimate)."""
    return (predicted_rx_dbm(model, d_m, f_mhz, tx_dbm) -
            noise_dbm(symrate, system_nf_db(att_db)))


def max_range_m(model, f_mhz, tx_dbm, sens_dbm, d_max=1e7):
    """Largest distance on a log grid (1 m .. d_max) where the link closes."""
    best = None
    n = 4000
    for i in range(n + 1):
        d = 10 ** (math.log10(1.0) + i * (math.log10(d_max) / n))
        if predicted_rx_dbm(model, d, f_mhz, tx_dbm) >= sens_dbm:
            best = d
    return best


def height_for_horizon_m(d_m):
    """Height of two equal antennas whose radio horizon (k = 4/3) reaches
    d_m: d = 4.12 (sqrt(h) + sqrt(h)) km."""
    return (d_m / 1000.0 / (2 * EARTH_K_RADIUS_KM)) ** 2


def fmt_dist(d):
    if d >= 1000:
        return "%.0f km" % (d / 1000) if d >= 100e3 else "%.1f km" % (d / 1000)
    return "%.0f m" % d


def fmt_height(d, h):
    """The antenna height that the line of sight over d needs, at least h."""
    need = height_for_horizon_m(d)
    need = max(need, h)
    if need >= 1000:
        return fmt_dist(need)
    return "%.1f m" % need if need < 10 else "%.0f m" % need


def fmt_range(d, model, h):
    if d is None:
        return "< 1 m"
    hz = horizon_m(h, h)
    note = ""
    if model.startswith("p1411") and d > 3000:
        return "> 3 km (model limit)"
    if model == "pe" and d > hz:
        return "horizon (%.0f km)" % (hz / 1000)
    if d >= 1000:
        return "%.1f km%s" % (d / 1000, note)
    return "%.0f m%s" % (d, note)


def table(profiles=(1, 8)):
    prof = read_profiles()
    h = ASSUMPTIONS["antenna_height_m"][0]
    nf = system_nf_db()
    margin = ASSUMPTIONS["impl_margin_db"][0]
    rows = []
    for p in profiles:
        rs = float(prof[p]["symrate"])
        es = required_esn0(p)
        f = PROFILE_FREQ_MHZ.get(p, 435.0)
        sens = sensitivity_dbm(rs, es, nf, margin)
        for name, tx, _, _ in TX_LEVELS:
            r = {"profile": p, "name": prof[p]["name"], "f_mhz": f, "symrate": rs,
                 "esn0_req": es, "nf": nf, "noise": noise_dbm(rs, nf),
                 "sens": sens, "tx": tx, "level": name,
                 "allowed_loss": tx + 2 * ASSUMPTIONS["antenna_gain_dbi"][0] - sens,
                 "bench_rx": predicted_rx_dbm("fs", 1.2, f, tx)}
            for m in MODELS:
                r[m] = max_range_m(m, f, tx, sens)
            rows.append(r)
    return rows, h


def print_markdown(out=sys.stdout):
    rows, h = table()
    w = out.write
    w("Inputs (generated by platform/linht/field-log/link_budget.py --markdown):\n\n")
    w("| Input | Value | Source |\n|---|---|---|\n")
    for k, (v, src, note) in ASSUMPTIONS.items():
        w("| %s | %g | %s: %s |\n" % (k, v, src, note))
    for name, tx, src, note in TX_LEVELS:
        w("| TX %s | %+.1f dBm | %s: %s |\n" % (name, tx, src, note))
    w("\nReceiver, per profile:\n\n")
    w("| Profile | f (MHz) | R_s (Bd) | Es/N0 at PER 1 % (dB) | NF (dB) | N in R_s (dBm) "
      "| Sensitivity incl. margin (dBm) |\n|---|---|---|---|---|---|---|\n")
    seen = set()
    for r in rows:
        if r["profile"] in seen:
            continue
        seen.add(r["profile"])
        w("| %d %s | %.3f | %.0f | %.1f | %.1f | %.1f | %.1f |\n" % (
            r["profile"], r["name"], r["f_mhz"], r["symrate"], r["esn0_req"],
            r["nf"], r["noise"], r["sens"]))
    w("\nExpected range on the ground (link closes at PER 1 %%, antenna height %.1f m "
      "both ends):\n\n" % h)
    w("| Profile | TX level | TX (dBm) | Allowed loss (dB) | Plane earth "
      "| P.1411 suburban 50 % | P.1411 suburban 90 % | Rx at 1.2 m (dBm) |\n")
    w("|---|---|---|---|---|---|---|---|\n")
    for r in rows:
        w("| %d | %s | %+.1f | %.1f | %s | %s | %s | %+.1f |\n" % (
            r["profile"], r["level"], r["tx"], r["allowed_loss"],
            fmt_range(r["pe"], "pe", h),
            fmt_range(r["p1411_50"], "p1411", h), fmt_range(r["p1411_90"], "p1411", h),
            r["bench_rx"]))
    w("\nLargest range with a line of sight (free space) and the height of both antennas "
      "whose radio horizon (k = 4/3) reaches it:\n\n")
    w("| Profile | TX level | Allowed loss (dB) | Free space | Height of both antennas |\n")
    w("|---|---|---|---|---|\n")
    for r in rows:
        w("| %d | %s | %.1f | %s | %s |\n" % (
            r["profile"], r["level"], r["allowed_loss"],
            fmt_dist(r["fs"]), fmt_height(r["fs"], h)))
    w("\nPlane earth breakpoint at %.3f MHz: %.1f m. Radio horizon (k = 4/3): %.1f km.\n" % (
        438.1, breakpoint_m(438.1, h, h), horizon_m(h, h) / 1000))


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--markdown", action="store_true", help="the tables of the chapter \"Link budget\" of the operator's manual")
    ap.add_argument("--snr-at", type=float, metavar="METRES",
                    help="print predicted Es/N0 at this distance for each model and level")
    ap.add_argument("--profile", type=int, default=1)
    args = ap.parse_args()
    if args.snr_at:
        prof = read_profiles()
        rs = float(prof[args.profile]["symrate"])
        f = PROFILE_FREQ_MHZ.get(args.profile, 435.0)
        for name, tx, _, _ in TX_LEVELS:
            vals = ", ".join("%s %.1f dB" % (MODELS[m][0], predicted_esn0_db(
                m, args.snr_at, f, tx, rs)) for m in MODELS)
            print("%-8s %+6.1f dBm: %s" % (name, tx, vals))
        return 0
    print_markdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
