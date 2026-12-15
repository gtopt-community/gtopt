#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the RTS-GMLC 73-bus network as a multi-block AC-check case.

Downloads RTS-GMLC v0.2.3 (github.com/GridMod/RTS-GMLC, RTS_Data) into a
cache directory and converts it; the data is not redistributed here.

- 73 buses (base kV, shunts, the reference bus), 120 branches (R, X, B
  p.u. on 100 MVA -> ohm on the from-bus kV, taps, `Cont Rating` as MW
  limit and MVA rating);
- thermal / nuclear / hydro / sync-condenser units with their Q range
  and V set-point (PV buses), linear cost fuel price x average heat
  rate + VOM, no commitment (pmin 0); PV / RTPV / wind / hydro at their
  day-ahead hourly profile (`type` solar / wind / hydro); RTPV as PQ
  injections; storage and CSP left out;
- per-bus demand: the bus share of its area's `MW Load` x the area's
  day-ahead regional load, Q at the bus MVAR / MW ratio;
- one stage per day, 24 one-hour blocks (`--days`, `--start-day`).

usage: python make_case.py [--days 7] [--start-day 1] [--cache DIR]
       -> ac_check_rts_gmlc.json
"""

import argparse
import csv
import json
import urllib.request
from pathlib import Path

BASE = "https://raw.githubusercontent.com/GridMod/RTS-GMLC/v0.2.3/RTS_Data/"
FILES = {
    "bus.csv": "SourceData/bus.csv",
    "branch.csv": "SourceData/branch.csv",
    "gen.csv": "SourceData/gen.csv",
    "load.csv": "timeseries_data_files/Load/DAY_AHEAD_regional_Load.csv",
    "pv.csv": "timeseries_data_files/PV/DAY_AHEAD_pv.csv",
    "rtpv.csv": "timeseries_data_files/RTPV/DAY_AHEAD_rtpv.csv",
    "wind.csv": "timeseries_data_files/WIND/DAY_AHEAD_wind.csv",
    "hydro.csv": "timeseries_data_files/Hydro/DAY_AHEAD_hydro.csv",
}
PROFILED = {"PV": "solar", "RTPV": "solar", "WIND": "wind", "HYDRO": "hydro"}
SKIP = {"STORAGE", "CSP"}


def fetch(cache: Path) -> dict[str, list[dict[str, str]]]:
    """Every source table, downloaded once into `cache`."""
    cache.mkdir(parents=True, exist_ok=True)
    out = {}
    for key, rel in FILES.items():
        path = cache / key
        if not path.exists():
            with urllib.request.urlopen(BASE + rel, timeout=60) as resp:
                path.write_bytes(resp.read())
        with path.open(newline="", encoding="utf-8") as f:
            out[key] = list(csv.DictReader(f))
    return out


def hours(rows: list[dict[str, str]], first: int, count: int) -> list[dict]:
    """The `count` x 24 hourly rows from day-of-year `first` (1-based)."""
    return rows[(first - 1) * 24 : (first - 1 + count) * 24]


def num(text: str, default: float = 0.0) -> float:
    try:
        return float(text)
    except ValueError:
        return default


def build(days: int, start_day: int, cache: Path) -> dict:
    t = fetch(cache)
    kv = {int(b["Bus ID"]): num(b["BaseKV"]) for b in t["bus.csv"]}
    buses = []
    for b in t["bus.csv"]:
        uid = int(b["Bus ID"])
        bus = {"uid": uid, "name": f"b{uid}", "voltage": kv[uid]}
        if b["Bus Type"] == "Ref":
            bus["reference_theta"] = 0
        if num(b["MVAR Shunt B"]) != 0.0:
            bus["shunt_q"] = num(b["MVAR Shunt B"])
        if b.get("lat") and b.get("lng"):
            # map metadata (bus.csv lat / lng, WGS84); not read by the LP
            bus["lat"] = num(b["lat"])
            bus["lon"] = num(b["lng"])
        buses.append(bus)

    lines = []
    for k, br in enumerate(t["branch.csv"], start=1):
        a, b = int(br["From Bus"]), int(br["To Bus"])
        zb = kv[a] * kv[a] / 100.0
        rating = num(br["Cont Rating"])
        line = {
            "uid": k,
            "name": br["UID"],
            "bus_a": a,
            "bus_b": b,
            "voltage": kv[a],
            "resistance": round(num(br["R"]) * zb, 6),
            "reactance": round(num(br["X"]) * zb, 6),
            "tmax_ab": rating,
            "tmax_ba": rating,
            "smax": rating,
        }
        if num(br["B"]) > 0.0:
            line["shunt_q"] = round(num(br["B"]) * 100.0, 4)
        if num(br["Tr Ratio"]) > 0.0:
            line["tap_ratio"] = num(br["Tr Ratio"])
        lines.append(line)

    hrs = {
        key: hours(t[key], start_day, days)
        for key in ("load.csv", "pv.csv", "rtpv.csv", "wind.csv", "hydro.csv")
    }

    def profile(uid: str, kind: str) -> list[list[float]]:
        src = {"PV": "pv.csv", "RTPV": "rtpv.csv", "WIND": "wind.csv"}.get(
            kind, "hydro.csv"
        )
        vals = [num(r.get(uid, "0")) for r in hrs[src]]
        return [vals[d * 24 : (d + 1) * 24] for d in range(days)]

    gens = []
    for k, g in enumerate(t["gen.csv"], start=1):
        kind = g["Unit Type"]
        if kind in SKIP:
            continue
        pmax = num(g["PMax MW"])
        cost = num(g["Fuel Price $/MMBTU"]) * num(g["HR_avg_0"]) / 1000.0
        cost += num(g["VOM"])
        gen = {
            "uid": k,
            "name": g["GEN UID"],
            "bus": int(g["Bus ID"]),
            "gcost": round(cost, 4),
            "pmin": 0,
            "pmax": pmax,
        }
        if kind in PROFILED:
            gen["type"] = PROFILED[kind]
            gen["gcost"] = 0.0
            gen["pmax"] = profile(g["GEN UID"], kind)
        if kind not in {"PV", "RTPV", "WIND"}:
            gen["vset"] = num(g["V Setpoint p.u."], 1.0)
            gen["qmin"] = num(g["QMin MVAR"])
            gen["qmax"] = num(g["QMax MVAR"])
        gens.append(gen)

    # demand: the bus share of its area's MW Load
    area_mw: dict[str, float] = {}
    for b in t["bus.csv"]:
        area_mw[b["Area"]] = area_mw.get(b["Area"], 0.0) + num(b["MW Load"])
    demands = []
    for b in t["bus.csv"]:
        mw = num(b["MW Load"])
        if mw <= 0.0:
            continue
        share = mw / area_mw[b["Area"]]
        qr = num(b["MVAR Load"]) / mw
        series = [share * num(r[b["Area"]]) for r in hrs["load.csv"]]
        lmax = [
            [round(v, 4) for v in series[d * 24 : (d + 1) * 24]] for d in range(days)
        ]
        demands.append(
            {
                "uid": int(b["Bus ID"]),
                "name": f"d{b['Bus ID']}",
                "bus": int(b["Bus ID"]),
                "lmax": lmax,
                "qload": [[round(v * qr, 4) for v in day] for day in lmax],
            }
        )

    blocks = [{"uid": i + 1, "duration": 1} for i in range(days * 24)]
    stages = [
        {"uid": d + 1, "first_block": d * 24, "count_block": 24} for d in range(days)
    ]
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "scale_objective": 1000,
                "demand_fail_cost": 10000,
                "ac_check": "report",
                "ac_check_blocks": "all",
            },
        },
        "simulation": {
            "block_array": blocks,
            "stage_array": stages,
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "ac_check_rts_gmlc",
            "bus_array": buses,
            "generator_array": gens,
            "demand_array": demands,
            "line_array": lines,
        },
    }


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--days", type=int, default=7)
    ap.add_argument("--start-day", type=int, default=1)
    ap.add_argument(
        "--cache", type=Path, default=Path.home() / ".cache/gtopt/rts_gmlc_ac"
    )
    ap.add_argument(
        "--out", type=Path, default=Path(__file__).with_name("ac_check_rts_gmlc.json")
    )
    args = ap.parse_args()
    case = build(args.days, args.start_day, args.cache)
    args.out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")
    print(
        f"{args.out}: {len(case['system']['bus_array'])} buses, "
        f"{len(case['system']['line_array'])} lines, "
        f"{len(case['system']['generator_array'])} units, "
        f"{len(case['simulation']['block_array'])} blocks"
    )


if __name__ == "__main__":
    main()
