#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""RTS-GMLC one day: hourly day-ahead UC + 5-min real-time replay.

Builds, from the public RTS-GMLC data (GridMod consortium, release
v0.2.3, https://github.com/GridMod/RTS-GMLC; NREL/DOE data use
disclaimer -- credit DOE/NREL/Alliance), the inputs of the
``gtopt_sced`` integration test:

* ``sced_rts_gmlc.json`` -- the 73-bus network of
  ``cases/ac_check_rts_gmlc`` for one day at hourly day-ahead profiles,
  with unit commitment of the thermal fleet (PMin, ramp MW/min, min
  up/down, cold start cost) and B-theta (node_angle) KVL;
* ``snapshots_5min.csv`` -- the REAL_TIME 5-min series of that day (area
  load spread over the buses as in the day-ahead case, PV / RTPV / wind
  availability per unit), in the snapshot-stream format.

The data is not redistributed: it is downloaded once into ``--cache``
(default ``~/data/fuentes/rts_gmlc``, with a ``SOURCES.txt``) and the
generated files are git-ignored.

usage: python make_case.py [--day 195] [--cache DIR] [--out-dir DIR]
(day of year 2020; 195 = 2020-07-13, the real-time day plotted in
Barrows et al., IEEE TPWRS 35(1) 2020, doi:10.1109/TPWRS.2019.2925557)
"""

from __future__ import annotations

import argparse
import csv
import datetime
import importlib.util
import json
import urllib.request
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
BASE = "https://raw.githubusercontent.com/GridMod/RTS-GMLC/v0.2.3/RTS_Data/"
RT_FILES = {
    "rt_load.csv": "timeseries_data_files/Load/REAL_TIME_regional_Load.csv",
    "rt_pv.csv": "timeseries_data_files/PV/REAL_TIME_pv.csv",
    "rt_rtpv.csv": "timeseries_data_files/RTPV/REAL_TIME_rtpv.csv",
    "rt_wind.csv": "timeseries_data_files/WIND/REAL_TIME_wind.csv",
}
THERMAL = {"CT", "CC", "STEAM", "NUCLEAR"}
BASELOAD = {"STEAM", "NUCLEAR"}
VARIABLE = {"PV": "rt_pv.csv", "RTPV": "rt_rtpv.csv", "WIND": "rt_wind.csv"}


def _load_base_builder() -> Any:
    path = HERE.parent / "ac_check_rts_gmlc" / "make_case.py"
    spec = importlib.util.spec_from_file_location("rts_ac_make_case", path)
    if spec is None or spec.loader is None:
        raise RuntimeError(f"cannot load {path}")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def fetch_rt(cache: Path) -> dict[str, Path]:
    """Download the real-time series once; note the sources."""
    cache.mkdir(parents=True, exist_ok=True)
    out = {}
    for key, rel in RT_FILES.items():
        path = cache / key
        if not path.exists():
            with urllib.request.urlopen(BASE + rel, timeout=120) as resp:
                path.write_bytes(resp.read())
        out[key] = path
    sources = cache / "SOURCES.txt"
    if not sources.exists():
        sources.write_text(
            "RTS-GMLC v0.2.3 (GridMod consortium), "
            "https://github.com/GridMod/RTS-GMLC/tree/v0.2.3/RTS_Data\n"
            "Licence: NREL/DOE/Alliance data use disclaimer (free use with "
            "credit).\nFiles: SourceData/{bus,branch,gen}.csv, "
            "timeseries_data_files/*/{DAY_AHEAD,REAL_TIME}_*.csv\n",
            encoding="utf-8",
        )
    return out


def _day_rows(path: Path, day: int) -> list[dict[str, str]]:
    date = datetime.date(2020, 1, 1) + datetime.timedelta(days=day - 1)
    with path.open(newline="", encoding="utf-8") as fh:
        return [
            r
            for r in csv.DictReader(fh)
            if int(r["Month"]) == date.month and int(r["Day"]) == date.day
        ]


def build_case(day: int, cache: Path) -> dict[str, Any]:
    """The hourly day-ahead UC case of ``day``."""
    base = _load_base_builder()
    case = base.build(1, day, cache)
    mo = case["options"]["model_options"]
    for key in [k for k in mo if k.startswith("ac_check")]:
        del mo[key]
    mo.update(
        {
            "kirchhoff_mode": "node_angle",
            "line_losses_mode": "none",
            "demand_fail_cost": 10000,
        }
    )
    case["simulation"]["stage_array"][0]["chronological"] = True
    case["system"]["name"] = "sced_rts_gmlc"
    gen_rows = {g["GEN UID"]: g for g in base.fetch(cache)["gen.csv"]}
    commitments = []
    for gen in case["system"]["generator_array"]:
        row = gen_rows[gen["name"]]
        kind = row["Unit Type"]
        if kind not in THERMAL:
            continue
        pmin = base.num(row["PMin MW"])
        ramp = base.num(row["Ramp Rate MW/Min"]) * 60.0
        start = base.num(row["Start Heat Cold MBTU"]) * base.num(
            row["Fuel Price $/MMBTU"]
        ) + base.num(row["Non Fuel Start Cost $"])
        on = kind in BASELOAD
        uc = {
            "uid": len(commitments) + 1,
            "name": f"{gen['name']}_uc",
            "generator": gen["name"],
            "pmin": pmin,
            "ramp_up": ramp,
            "ramp_down": ramp,
            "min_up_time": base.num(row["Min Up Time Hr"]),
            "min_down_time": base.num(row["Min Down Time Hr"]),
            "startup_cost": round(start, 2),
            "relax": False,
            "initial_status": 1 if on else 0,
            "initial_hours": 48,
        }
        if on:
            uc["initial_power"] = pmin
        commitments.append(uc)
    case["system"]["commitment_array"] = commitments
    return case


def replay_rows(case: dict[str, Any], day: int, rt: dict[str, Path]) -> list[dict]:
    """5-min demand per bus and variable availability per unit."""
    base = _load_base_builder()
    cache_rows = {
        "bus": list(
            csv.DictReader(
                (rt["rt_load.csv"].parent / "bus.csv").open(encoding="utf-8")
            )
        )
    }
    area_mw: dict[str, float] = {}
    for b in cache_rows["bus"]:
        area_mw[b["Area"]] = area_mw.get(b["Area"], 0.0) + base.num(b["MW Load"])
    shares = {
        f"d{b['Bus ID']}": (b["Area"], base.num(b["MW Load"]) / area_mw[b["Area"]])
        for b in cache_rows["bus"]
        if base.num(b["MW Load"]) > 0.0
    }
    rows: list[dict] = []
    for r in _day_rows(rt["rt_load.csv"], day):
        minute = 5 * (int(r["Period"]) - 1)
        for name, (area, share) in shares.items():
            rows.append(
                {
                    "minute": minute,
                    "kind": "demand",
                    "name": name,
                    "value": round(share * base.num(r[area]), 4),
                }
            )
    kinds = {
        g["GEN UID"]: g["Unit Type"]
        for g in base.fetch(rt["rt_load.csv"].parent)["gen.csv"]
    }
    in_case = {g["name"] for g in case["system"]["generator_array"]}
    for kind, key in VARIABLE.items():
        for r in _day_rows(rt[key], day):
            minute = 5 * (int(r["Period"]) - 1)
            for uid, text in r.items():
                if kinds.get(uid) == kind and uid in in_case:
                    rows.append(
                        {
                            "minute": minute,
                            "kind": "gen_avail",
                            "name": uid,
                            "value": round(base.num(text), 4),
                        }
                    )
    rows.sort(key=lambda x: (x["minute"], x["kind"], x["name"]))
    return rows


def main() -> None:
    """CLI."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--day", type=int, default=195)
    ap.add_argument("--cache", type=Path, default=Path.home() / "data/fuentes/rts_gmlc")
    ap.add_argument("--out-dir", type=Path, default=HERE)
    args = ap.parse_args()
    rt = fetch_rt(args.cache)
    case = build_case(args.day, args.cache)
    args.out_dir.mkdir(parents=True, exist_ok=True)
    (args.out_dir / "sced_rts_gmlc.json").write_text(
        json.dumps(case, indent=1) + "\n", encoding="utf-8"
    )
    with (args.out_dir / "snapshots_5min.csv").open(
        "w", encoding="utf-8", newline=""
    ) as fh:
        w = csv.DictWriter(fh, fieldnames=["minute", "kind", "name", "value"])
        w.writeheader()
        w.writerows(replay_rows(case, args.day, rt))
    print(
        f"{args.out_dir}: {len(case['system']['bus_array'])} buses, "
        f"{len(case['system']['commitment_array'])} commitments"
    )


if __name__ == "__main__":
    main()
