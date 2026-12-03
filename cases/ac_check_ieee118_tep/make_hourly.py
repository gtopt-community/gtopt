#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hourly variant of ac_check_ieee118_tep.json with PV, for the AC check.

One stage per day of 24 one-hour blocks (`--days`): every demand at its
stage-1 peak (the 100 % block) x the normalized hourly RTS-GMLC area-1
day-ahead load, Q in proportion; `--pv` MW of PV (`type` solar) at each
of the ten largest load buses, at the normalized RTS-GMLC `101_PV_1`
day-ahead profile.  The RTS-GMLC series come from
`../ac_check_rts_gmlc/make_case.py` (downloaded on demand, not
redistributed).  The network, ratings and expansion modules are those
of the base case.

usage: python make_hourly.py [--days 7] [--start-day 1] [--pv 150]
       -> ac_check_ieee118_hourly.json
"""

import argparse
import importlib.util
import json
from pathlib import Path

HERE = Path(__file__).parent


def rts_module():
    spec = importlib.util.spec_from_file_location(
        "rts_case", HERE.parent / "ac_check_rts_gmlc" / "make_case.py"
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--days", type=int, default=7)
    ap.add_argument("--start-day", type=int, default=1)
    ap.add_argument("--pv", type=float, default=150.0)
    ap.add_argument(
        "--cache", type=Path, default=Path.home() / ".cache/gtopt/rts_gmlc_ac"
    )
    ap.add_argument("--out", type=Path, default=HERE / "ac_check_ieee118_hourly.json")
    args = ap.parse_args()
    rts = rts_module()
    tables = rts.fetch(args.cache)
    load = [rts.num(r["1"]) for r in tables["load.csv"]]
    pv = [rts.num(r["101_PV_1"]) for r in tables["pv.csv"]]
    lpk = max(load)
    ppk = max(pv)
    first = (args.start_day - 1) * 24
    n = args.days * 24
    lf = [v / lpk for v in load[first : first + n]]
    pf = [v / ppk for v in pv[first : first + n]]

    def by_day(series: list[float]) -> list[list[float]]:
        return [series[d * 24 : (d + 1) * 24] for d in range(args.days)]

    case = json.loads((HERE / "ac_check_ieee118_tep.json").read_text())
    sysm = case["system"]
    peaks = []
    for d in sysm["demand_array"]:
        p0 = d["lmax"][0][0]
        q0 = d.get("qload", [[0.0]])[0][0]
        d["lmax"] = by_day([round(p0 * f, 4) for f in lf])
        if "qload" in d:
            d["qload"] = by_day([round(q0 * f, 4) for f in lf])
        peaks.append((p0, d["bus"]))
    top = [bus for _, bus in sorted(peaks, key=lambda t: (-t[0], str(t[1])))[:10]]
    uid = max(g["uid"] for g in sysm["generator_array"])
    for k, bus in enumerate(top, start=1):
        sysm["generator_array"].append(
            {
                "uid": uid + k,
                "name": f"pv{k}",
                "bus": bus,
                "type": "solar",
                "gcost": 0.0,
                "pmin": 0,
                "pmax": by_day([round(args.pv * f, 4) for f in pf]),
            }
        )
    case["simulation"]["block_array"] = [
        {"uid": i + 1, "duration": 1} for i in range(n)
    ]
    case["simulation"]["stage_array"] = [
        {"uid": d + 1, "first_block": d * 24, "count_block": 24}
        for d in range(args.days)
    ]
    sysm["name"] = "ac_check_ieee118_hourly"
    args.out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")
    print(f"{args.out}: {n} blocks, {len(top)} PV units of {args.pv} MW")


if __name__ == "__main__":
    main()
