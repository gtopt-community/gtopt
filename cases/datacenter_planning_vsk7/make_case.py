#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the data-center cooling-planning case of IEEE DataPort vsk7-rt36.

Data: K. Wang, "Dataset for Optimal Planning of Data Center", IEEE
DataPort, doi:10.21227/vsk7-rt36, CC BY 4.0 (file
``Case_Study_Parameters_final.xlsx``).  The case approximates, with
existing gtopt elements only, the planning of a hybrid cooling plant
(adsorption chillers driven by server waste heat + vapour-compression
chillers) of K. Wang, H. Hui, C. Ye, Y. Ding, "Optimal Planning of Data
Center Coupled with On-site Electricity-Heat-Cooling Conversion", IEEE
Trans. Smart Grid, 2026, doi:10.1109/TSG.2026.3750936.  See README.md
for the mapping and the approximations.

Every user constraint is written to a PAMPL file next to its JSON
(``<case>.pampl``, ``system.user_constraint_file``).

usage:
  python make_case.py [--xlsx <path>]          # write the case JSONs + PAMPL
  python make_case.py --sweep <dir>            # deadline x rp-weight sweep
  python make_case.py --report <output_dir> [--json <case.json>]
"""

from __future__ import annotations

import argparse
import csv
import itertools
import json
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
DEFAULT_XLSX = (
    Path.home()
    / "data/fuentes/ieee_dataport/vsk7-rt36_datacenter_planning"
    / "Case_Study_Parameters_final_0.xlsx"
)
DAYS_PER_YEAR = 365.0  # one representative day, each hour weighted 365 h
FREQS_GHZ = (1.8, 2.1, 2.4, 2.7, 3.0)  # DVFS levels (process modes 1..5)
VCR_COP_DEFAULT = 4.0  # not in the dataset: assumption, see README
QOS_RHO_DEFAULT = 0.7  # not in the dataset: assumption, see README
# ADS operating points of the `map8` variant: 4 generator x 2 condenser
# temperatures [degC], snapped to the nearest map point.
MAP8_TGEN = (45.0, 47.7, 50.41, 52.21)
MAP8_TCOND = (22.0, 25.31)
# Stage-0 OperatingMap prototype (`_map_<form>8` variants): 2 generator x
# 4 condenser temperatures [degC], exact map points, inside the domain.
MAPC_TGEN = (48.6, 51.31)
MAPC_TCOND = (22.0, 24.21, 26.41, 28.62)
# Annual-mean hourly wet-bulb temperature [degC] of the representative day,
# hour 00..23 local time, Macau 2023 (Open-Meteo historical API, ERA5,
# CC BY 4.0; ~/data/fuentes/open_meteo/macau_2023/SOURCES.txt).
WET_BULB_C = (
    20.55, 20.41, 20.31, 20.2, 20.08, 19.96, 19.87, 20.0,
    20.41, 20.81, 21.02, 21.22, 21.42, 21.55, 21.6, 21.53,
    21.4, 21.25, 21.05, 20.89, 20.79, 20.79, 20.72, 20.65,
)  # fmt: skip
# Cooling tower (assumption, see README): condenser inlet = wet bulb +
# approach; approach 8 K with no fan effort, down to 2 K at full fan power
# 61 kW (the README estimate at 150 m3/s), linear in between.
TOWER_APPROACH_MAX_K = 8.0
TOWER_APPROACH_MIN_K = 2.0
TOWER_FAN_MW = 0.061
# Idle point of the prototype map: the ADS is off, the condenser
# temperature is free up to the dataset's condenser inlet maximum.
MAP_IDLE_TCOND_C = 37.0
# Native OperatingMap variants (`_map_modes8`, `_map_indexed*`, stage 1):
# the full 1000-point ADS map is read from this CSV by a PAMPL `table`
# statement; the indexed variants run the generator loop at a fixed
# temperature and the condenser at wet bulb + a fixed approach.
ADS_MAP_CSV = "datacenter_planning_vsk7_ads_map.csv"
MAP_INDEXED_TGEN_C = 51.0
# Condenser approach of the indexed variants [K]: a tower near full fan
# (T_cond 22.9-24.6 degC, inside the map).  With the no-fan 8 K approach
# (T_cond 27.9-29.6 degC) no ADS is worth building.
MAP_INDEXED_APPROACH_K = 3.0
CASE = "datacenter_planning_vsk7"

Params = dict[str, Any]


def _num(value: Any) -> float:
    """Return a float from a cell that may hold a numeric string."""
    return float(str(value).replace(",", ""))


def _kv_sheet(ws: Any) -> dict[str, float]:
    """Read a Description/Value/Unit sheet into {description: value}."""
    out: dict[str, float] = {}
    for row in ws.iter_rows(min_row=2, values_only=True):
        if row[0] is not None and row[1] is not None:
            out[str(row[0]).strip()] = _num(row[1])
    return out


def read_xlsx(path: Path) -> Params:
    """Read the dataset workbook (openpyxl, values only)."""
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.load_workbook(path, data_only=True, read_only=True)
    work = [
        r
        for r in wb["Workload_Curves"].iter_rows(min_row=2, values_only=True)
        if isinstance(r[0], (int, float))
    ]
    price = [
        r
        for r in wb["Electricity_Price_Curves"].iter_rows(min_row=2, values_only=True)
        if isinstance(r[0], (int, float))
    ]
    ads = [
        (float(r[0]), float(r[1]), float(r[2]), float(r[3]))
        for r in wb["ADS_OperatingStates"].iter_rows(min_row=2, values_only=True)
        if isinstance(r[0], (int, float)) and isinstance(r[3], (int, float))
    ]
    return {
        "interactive": [float(r[1]) for r in work],  # tasks/s
        "batch": [float(r[2]) for r in work],  # tasks/s
        "price": [float(r[1]) for r in price],  # USD/kWh
        "server": _kv_sheet(wb["Server Parameters"]),
        "planning": _kv_sheet(wb["Planning Parameters"]),
        "carbon": _kv_sheet(wb["Carbon Emission"]),
        "cooling": _kv_sheet(wb["Cooling-related Equipment"]),
        "ads_map": ads,
    }


def pick_ads_point(ads_map: list[tuple[float, ...]], how: str) -> tuple[float, ...]:
    """Pick one ADS operating point (T_gen, T_cond, COP, q_cap kW)."""
    if how == "best":
        return max(ads_map, key=lambda r: r[3])
    if how == "worst":
        return min(ads_map, key=lambda r: r[3])
    tg = sum(r[0] for r in ads_map) / len(ads_map)
    tc = sum(r[1] for r in ads_map) / len(ads_map)
    return min(ads_map, key=lambda r: (r[0] - tg) ** 2 + (r[1] - tc) ** 2)


def map8_points(ads_map: list[tuple[float, ...]]) -> list[tuple[float, ...]]:
    """The 8 map points nearest the MAP8_TGEN x MAP8_TCOND grid."""
    return [
        min(ads_map, key=lambda r, g=g, c=c: (r[0] - g) ** 2 + (r[1] - c) ** 2)
        for g in MAP8_TGEN
        for c in MAP8_TCOND
    ]


def mapc_points(ads_map: list[tuple[float, ...]]) -> list[tuple[float, ...]]:
    """The 8 exact map points of the MAPC_TGEN x MAPC_TCOND grid."""
    return [
        next(r for r in ads_map if r[0] == g and r[1] == c)
        for g in MAPC_TGEN
        for c in MAPC_TCOND
    ]


def indexed_tcond() -> list[float]:
    """Condenser temperature per block [degC]: wet bulb + approach."""
    return [round(w + MAP_INDEXED_APPROACH_K, 4) for w in WET_BULB_C]


def write_ads_map_csv(ads_map: list[tuple[float, ...]], path: Path) -> None:
    """The 1000 ADS map points with the derived heat input per unit.

    Columns: TGEN, TCOND [degC], COP [-], q_cap_kW and heat_in_kW =
    q_cap / COP [kW per running unit].
    """
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(["TGEN", "TCOND", "COP", "q_cap_kW", "heat_in_kW"])
        for tg, tc, cop, q_kw in ads_map:
            w.writerow([tg, tc, cop, q_kw, q_kw / cop])


def bilinear(ads_map: list[tuple[float, ...]], tg: float, tc: float, col: int) -> float:
    """Column ``col`` (2 = COP, 3 = q, 4 = q / COP) of the map at (tg, tc).

    Multilinear on the complete grid cell around the state (the
    reference of the native ``indexed`` map, `lambda_interp`).
    """
    pts = {(r[0], r[1]): (*r, r[3] / r[2]) for r in ads_map}
    gs = sorted({r[0] for r in ads_map})
    cs = sorted({r[1] for r in ads_map})
    g0 = max(g for g in gs if g <= tg)
    g1 = min(g for g in gs if g >= tg)
    c0 = max(c for c in cs if c <= tc)
    c1 = min(c for c in cs if c >= tc)
    u = 0.0 if g1 == g0 else (tg - g0) / (g1 - g0)
    v = 0.0 if c1 == c0 else (tc - c0) / (c1 - c0)
    total = 0.0
    for g, wg in ((g0, 1.0 - u), (g1, u)):
        for c, wc in ((c0, 1.0 - v), (c1, v)):
            if wg * wc > 0.0:
                total += wg * wc * pts[(g, c)][col]  # KeyError: incomplete cell
    return total


def native_map_pampl(form: str, ads_map: list[tuple[float, ...]]) -> list[str]:
    """PAMPL rows of the stage-1 native map variants.

    ``indexed``: the map data only (sets + table); ``pampl``: the ADS
    heat draws tied to the ADS activity by ``interp()`` coefficients;
    ``ref``: the same rows with the per-block coefficients computed here
    (independent reference, needs no OperatingMap support).
    """
    lines = [
        "set TGEN;  # ADS generator temperature grid [degC]",
        "set TCOND;  # ADS condenser temperature grid [degC]",
        f'table ads_map IN "{ADS_MAP_CSV}":',
        "  [TGEN, TCOND], heat_in ~ heat_in_kW, q_cap ~ q_cap_kW;",
        "read table ads_map;",
    ]
    if form == "indexed":
        return lines
    tcond = indexed_tcond()
    if form == "ref":
        lines = []

    def coeff(col: int, name: str) -> str:
        if form == "pampl":
            prof = ", ".join(f"{t:.9g}" for t in tcond)
            return f"0.001 * interp({name}, t_gen, [{prof}])"
        vals = [0.001 * bilinear(ads_map, MAP_INDEXED_TGEN_C, t, col) for t in tcond]
        return "[" + ", ".join(repr(x) for x in vals) + "]"

    if form == "pampl":
        lines.append(
            f"param t_gen = {MAP_INDEXED_TGEN_C:.9g};  # ADS generator temperature [degC]"
        )
    lines += [
        'constraint ads_heat_draw "liquid heat = heat_in(T) x running ADS":',
        "  carrier_process('ads_heat').activity",
        f"  - {coeff(4, 'heat_in')} * carrier_process('ads').activity = 0;",
        'constraint ads_chill_draw "air heat removed = q(T) x running ADS":',
        "  carrier_process('ads_chill').activity",
        f"  - {coeff(3, 'q_cap')} * carrier_process('ads').activity = 0;",
    ]
    return lines


def native_cap_term(form: str, ads_map: list[tuple[float, ...]]) -> str:
    """Installed ADS cooling of the redundancy row [MW_th]."""
    if form == "indexed":
        return "operating_map('ads_map').ratio_2 * carrier_process('ads').capainst"
    if form == "pampl":
        prof = ", ".join(f"{t:.9g}" for t in indexed_tcond())
        return (
            f"0.001 * interp(q_cap, t_gen, [{prof}]) * carrier_process('ads').capainst"
        )
    vals = [
        0.001 * bilinear(ads_map, MAP_INDEXED_TGEN_C, t, 3) for t in indexed_tcond()
    ]
    return (
        "[" + ", ".join(repr(x) for x in vals) + "] * carrier_process('ads').capainst"
    )


def native_ads_map(form: str, pts: list[tuple[float, ...]]) -> dict[str, Any]:
    """The OperatingMap of the ADS host (``modes`` or ``indexed``)."""
    if form == "modes":
        return {
            "uid": 1,
            "name": "ads_map",
            "host": "ads",
            "formulation": "modes",
            "axes": [
                {"name": "t_gen", "source": "choice", "unit": "degC"},
                {"name": "t_cond", "source": "choice", "unit": "degC"},
            ],
            "values": [
                {"name": "heat_in", "unit": "MW/unit"},
                {"name": "q_cap", "unit": "MW/unit"},
            ],
            "points": [
                [tg, tc, round(q_kw / 1000.0 / cop, 9), q_kw / 1000.0]
                for tg, tc, cop, q_kw in pts
            ],
            "flows": [
                {"flow": "inputs[0]", "value": "heat_in"},
                {"flow": "inputs[1]", "value": "q_cap"},
            ],
        }
    return {
        "uid": 1,
        "name": "ads_map",
        "host": "ads",
        "formulation": "indexed",
        "axes": [
            {
                "name": "t_gen",
                "unit": "degC",
                "value": MAP_INDEXED_TGEN_C,
                "grid": "set:TGEN",
            },
            {
                "name": "t_cond",
                "unit": "degC",
                "value": [indexed_tcond()],
                "grid": "set:TCOND",
            },
        ],
        "values": [
            {"name": "heat_in", "unit": "kW/unit", "param": "param:heat_in"},
            {"name": "q_cap", "unit": "kW/unit", "param": "param:q_cap"},
        ],
        "flows": [
            {"flow": "inputs[0]", "value": "heat_in", "factor": 0.001},
            {"flow": "inputs[1]", "value": "q_cap", "factor": 0.001},
        ],
    }


def map_coupling_pampl(
    pts: list[tuple[float, ...]], form: str, nbar: float
) -> tuple[list[str], list[dict[str, Any]]]:
    """Stage-0 OperatingMap prototype: the map as PAMPL rows on block DVs.

    The condenser temperature T_cond is a block DV bounded below by the
    cooling tower: T_cond + r >= T_wb + approach_max, r = approach
    reduction bought by the fan (process ``tower_fan``, MW_e per K).  The
    8 ADS modes are the map points; weights lam_k (block DVs) form the
    disaggregated point form of the design (section 4.1):

    - avail_k <= nbar * lam_k   perspective coupling (running <= avail)
    - sum_k lam_k = 1           convexity
    - T_cond = sum_k Tc_k lam_k state link (T_gen is a ``choice`` axis)

    ``form``: ``hull`` (lam continuous, LP), ``simplex`` (one binary per
    T_cond segment, lam_k <= sum of the segments touching k, MIP),
    ``select`` (lam binary, one point per block, MIP).
    """
    lines: list[str] = []
    dvs: list[dict[str, Any]] = []
    lam = [f"decision_variable('ads_lam_{m}').value" for m in range(1, len(pts) + 1)]
    for m, (tg, tc, _, _) in enumerate(pts, start=1):
        dv: dict[str, Any] = {
            "uid": 10 + m,
            "name": f"ads_lam_{m}",
            "description": f"map weight of point T_gen {tg} C, T_cond {tc} C",
            "lower_bound": 0.0,
            "upper_bound": 1.0,
        }
        if form == "select":
            dv["integer"] = True
        dvs.append(dv)
        lines += [
            f'constraint ads_map_persp_{m} "perspective: avail_k <= nbar lam_k":',
            (
                f"  decision_variable('ads_avail_{m}').value"
                f" - map_nbar * {lam[m - 1]} <= 0;"
            ),
        ]
    dvs.append(
        {
            "uid": 21,
            "name": "t_cond",
            "description": "condenser inlet temperature [degC]",
            "lower_bound": MAPC_TCOND[0],
            "upper_bound": MAP_IDLE_TCOND_C,
        }
    )
    # Idle point lam_0: no ADS unit may run (its avail_k are all off the
    # other weights) and T_cond is free up to MAP_IDLE_TCOND_C.  Without
    # it sum lam = 1 forces the state into the map domain even when the
    # host is idle (design section 6.3, sum lam = u).
    idle: dict[str, Any] = {
        "uid": 10,
        "name": "ads_lam_0",
        "description": "map weight of the idle point (ADS off)",
        "lower_bound": 0.0,
        "upper_bound": 1.0,
    }
    if form == "select":
        idle["integer"] = True
    dvs.append(idle)
    lam0 = "decision_variable('ads_lam_0').value"
    t_cond = "decision_variable('t_cond').value"
    floor = [round(w + TOWER_APPROACH_MAX_K, 4) for w in WET_BULB_C]
    lines = [
        f"param map_nbar = {nbar:.9g};  # perspective bound [ADS units]",
        *lines,
        'constraint ads_map_convexity "sum of map weights = 1":',
        "  " + " + ".join([lam0, *lam]) + " = 1;",
        'constraint ads_map_link "T_cond = sum Tc_k lam_k":',
        f"  {t_cond}",
        f"  - ({MAP_IDLE_TCOND_C:.9g} * {lam0} + "
        + " + ".join(f"{tc:.9g} * {lam[m]}" for m, (_, tc, _, _) in enumerate(pts))
        + ") = 0;",
        (
            'constraint tower_floor "T_cond + fan reduction >= T_wb + approach_max"'
            " rhs [" + ", ".join(f"{x:.9g}" for x in floor) + "]:"
        ),
        f"  {t_cond} + carrier_process('tower_fan').activity >= 0;",
    ]
    if form == "simplex":
        tcs = sorted({tc for _, tc, _, _ in pts})
        segs = list(itertools.pairwise(tcs))
        z = []
        for s_idx, (lo, hi) in enumerate(segs, start=1):
            dvs.append(
                {
                    "uid": 30 + s_idx,
                    "name": f"ads_seg_{s_idx}",
                    "description": f"T_cond segment [{lo}, {hi}] C selected",
                    "lower_bound": 0.0,
                    "upper_bound": 1.0,
                    "integer": True,
                }
            )
            z.append(f"decision_variable('ads_seg_{s_idx}').value")
        dvs.append(
            {
                "uid": 30,
                "name": "ads_seg_0",
                "description": "idle segment selected (ADS off)",
                "lower_bound": 0.0,
                "upper_bound": 1.0,
                "integer": True,
            }
        )
        z0 = "decision_variable('ads_seg_0').value"
        lines += [
            'constraint ads_map_one_segment "one T_cond segment per block":',
            "  " + " + ".join([z0, *z]) + " = 1;",
            'constraint ads_map_adj_0 "idle weight only on the idle segment":',
            f"  {lam0} - {z0} <= 0;",
        ]
        for m, (_, tc, _, _) in enumerate(pts, start=1):
            near = [z[i] for i, (lo, hi) in enumerate(segs) if tc in (lo, hi)]
            lines += [
                f'constraint ads_map_adj_{m} "lam_k only on a selected segment":',
                f"  {lam[m - 1]} - (" + " + ".join(near) + ") <= 0;",
            ]
    return lines, dvs


def crf(rate: float, years: float) -> float:
    """Capital recovery factor [1/yr]."""
    g = (1.0 + rate) ** years
    return rate * g / (g - 1.0)


def _act(mode: int) -> str:
    """AMPL attribute of the activity of a CarrierProcess mode."""
    return "activity" if mode == 1 else f"activity_{mode}"


def _cp(name: str, mode: int) -> str:
    """AMPL reference to the activity of one mode of a CarrierProcess."""
    return f"carrier_process('{name}').{_act(mode)}"


def server_process(
    p: Params,
    *,
    uid: int,
    name: str,
    task_node: str,
    idle_mode: bool,
) -> tuple[dict[str, Any], list[float]]:
    """A server class: one mode per DVFS level (+ an idle mode).

    Activity = kservers.  Busy mode m: in P_idle + k f^3 [MW/kserver],
    out mu_base f / f_base [ktask/s per kserver], heat = power (liquid +
    air shares).  Idle mode: P_idle, no task, heat = power.
    """
    srv, cool = p["server"], p["cooling"]
    p_idle = srv["Server idle power"] / 1000.0  # MW per server
    kf3 = srv["Power-frequency coefficient"] / 1000.0  # MW/GHz^3 per server
    f_base = srv["Base operating frequency"]
    mu_base = srv["Server base processing speed"]  # tasks/s/server
    liq = cool["Liquid cooling heat load ratio"]
    air = cool["Air cooling heat load ratio"]
    flows_in: list[dict[str, Any]] = []
    flows_out: list[dict[str, Any]] = []
    mode_mw: list[float] = []
    levels: list[float | None] = list(FREQS_GHZ)
    if idle_mode:
        levels.append(None)
    for m, f in enumerate(levels, start=1):
        pw = 1000.0 * (p_idle + (kf3 * f**3 if f is not None else 0.0))
        mode_mw.append(pw)
        flows_in.append(
            {"node_carrier": "electric", "node": "dc_bus", "ratio": pw, "mode": m}
        )
        if f is not None:
            flows_out.append(
                {
                    "node_carrier": "commodity",
                    "node": task_node,
                    "ratio": mu_base * f / f_base,
                    "mode": m,
                }
            )
        flows_out += [
            {
                "node_carrier": "thermal",
                "node": "liquid_loop",
                "ratio": liq * pw,
                "mode": m,
            },
            {
                "node_carrier": "thermal",
                "node": "air_room",
                "ratio": air * pw,
                "mode": m,
            },
        ]
    proc = {
        "uid": uid,
        "name": name,
        "type": "it",
        "inputs": flows_in,
        "outputs": flows_out,
        "capacity": srv["Maximum number of servers"] / 1000.0,  # kservers
    }
    return proc, mode_mw


def deadline_emin(batch: list[float], dt: float, deadline_h: int) -> list[float]:
    """Per-block queue floor that serves every arrival within D blocks.

    Queue level after block b: L_b = Q + S_b - A_b (Q = A_24, S = cumulative
    service, A = cumulative arrivals, both x dt).  The deadline
    S_b >= A_{b-D} is the floor L_b >= Q - (A_b - A_{b-D}).
    """
    cum = [0.0]
    for x in batch:
        cum.append(cum[-1] + x * dt)
    q = cum[-1]
    return [
        round(q - (cum[b] - (cum[b - deadline_h] if b > deadline_h else 0.0)), 9)
        for b in range(1, len(batch) + 1)
    ]


def _ads_process(
    pts: list[tuple[float, ...]],
    p: Params,
    rate: float,
    life: float,
    native: str | None = None,
) -> dict[str, Any]:
    """The ADS CarrierProcess: one mode per (T_gen, T_cond) point.

    ``native`` (stage-1 OperatingMap variants): ``modes`` / ``indexed``
    give a one-mode host whose heat ratios the map sets (placeholders
    1); ``pampl`` / ``ref`` keep only the auxiliary power (the heat
    flows are the ``ads_heat`` / ``ads_chill`` draws).
    """
    ads_aux = p["cooling"]["Per-unit auxiliary power of ADS"] / 1000.0  # MW/unit
    ads_in: list[dict[str, Any]] = []
    if native in ("modes", "indexed"):
        ads_in = [
            {"node_carrier": "thermal", "node": "liquid_loop", "ratio": 1},
            {"node_carrier": "thermal", "node": "air_room", "ratio": 1},
            {"node_carrier": "electric", "node": "dc_bus", "ratio": ads_aux},
        ]
        pts = []
    elif native in ("pampl", "ref"):
        ads_in = [{"node_carrier": "electric", "node": "dc_bus", "ratio": ads_aux}]
        pts = []
    for m, (_, _, cop, q_kw) in enumerate(pts, start=1):
        q = q_kw / 1000.0  # MW_th of chill per running unit
        ads_in += [
            {
                "node_carrier": "thermal",
                "node": "liquid_loop",
                "ratio": round(q / cop, 9),
                "mode": m,
            },
            {"node_carrier": "thermal", "node": "air_room", "ratio": q, "mode": m},
            {"node_carrier": "electric", "node": "dc_bus", "ratio": ads_aux, "mode": m},
        ]
    return {
        "uid": 5,
        "name": "ads",
        "type": "adsorption_chiller",
        "inputs": ads_in,
        "capacity": 0.0,
        "expcap": 1.0,
        "expmod": 100,
        "integer_expmod": True,
        "overnight_capcost": p["planning"]["ADS unit investment cost"],
        "economic_life": life,
        "wacc": rate,
    }


def _pampl(  # pylint: disable=too-many-arguments
    p: Params,
    *,
    server_classes: list[tuple[str, list[float]]],
    ads_pts: list[tuple[float, ...]] | None,
    ads_map8: bool,
    qos_rho: float | None,
    always_on: bool,
    map_form: str | None = None,
    map_nbar: float = 100.0,
    native: str | None = None,
) -> tuple[str, list[dict[str, Any]]]:
    """PAMPL text of every user constraint + the DecisionVariables it uses."""
    n_max = p["server"]["Maximum number of servers"] / 1000.0  # kservers
    pam: list[str] = [
        f"# {CASE}: user constraints (written by make_case.py; do not edit)",
        (
            f"param redundancy = {p['planning']['Capacity redundancy factor']:.9g};"
            "  # capacity redundancy factor [-]"
        ),
        (
            f"param air_share = {p['cooling']['Air cooling heat load ratio']:.9g};"
            "  # air share of the server heat [-]"
        ),
    ]
    heat_terms = [
        f"{pw:.9g} * {_cp(cls, m)}"
        for cls, mws in server_classes
        for m, pw in enumerate(mws, start=1)
    ]
    dvs: list[dict[str, Any]] = []
    cap = ""
    if ads_pts and ads_map8:
        # Units available at operating point m (block scope): running
        # units of mode m <= available, sum of available <= installed.
        avail = []
        for m, (tg, tc, _, q_kw) in enumerate(ads_pts, start=1):
            dvs.append(
                {
                    "uid": m,
                    "name": f"ads_avail_{m}",
                    "description": f"ADS units at T_gen {tg} C, T_cond {tc} C",
                    "lower_bound": 0.0,
                    "upper_bound": 100.0,
                }
            )
            dv = f"decision_variable('ads_avail_{m}').value"
            avail.append(dv)
            pam += [
                (
                    f"param q_ads_{m} = {q_kw / 1000.0:.9g};"
                    f"  # MW_th/unit at T_gen {tg} C, T_cond {tc} C"
                ),
                f"constraint ads_mode_{m}_avail:",
                f"  {_cp('ads', m)} - {dv} <= 0;",
            ]
        pam += [
            "constraint ads_avail_total:",
            "  " + "\n  + ".join(avail) + "\n  - carrier_process('ads').capainst <= 0;",
        ]
        cap = " + ".join(f"q_ads_{m} * {dv}" for m, dv in enumerate(avail, start=1))
        if map_form:
            map_lines, map_dvs = map_coupling_pampl(ads_pts, map_form, map_nbar)
            pam += map_lines
            dvs += map_dvs
    elif ads_pts and native:
        pam += native_map_pampl(native, p["ads_map"])
        cap = native_cap_term(native, p["ads_map"])
    elif ads_pts:
        pam.append(
            f"param q_ads = {ads_pts[0][3] / 1000.0:.9g};  # MW_th chill per ADS unit"
        )
        cap = "q_ads * carrier_process('ads').capainst"
    cap = (cap + "\n  + " if cap else "") + "carrier_process('vcr').capainst"
    pam += [
        (
            'constraint cooling_redundancy "installed cooling >= redundancy x air'
            ' heat load":'
        ),
        f"  {cap}",
        "  - redundancy * air_share * (",
        "      " + "\n    + ".join(heat_terms),
        "    ) >= 0;",
    ]
    all_acts = [
        _cp(cls, m) for cls, mws in server_classes for m in range(1, len(mws) + 1)
    ]
    if qos_rho is not None:
        nb = len(FREQS_GHZ)
        busy = " + ".join(_cp("servers_inter", m) for m in range(1, nb + 1))
        pam += [
            f"param n_servers = {n_max:.9g};  # kservers",
            f"param rho_max = {qos_rho:.9g};  # interactive busy share [-]",
            'constraint server_count "both classes share the servers":',
            "  " + "\n  + ".join(all_acts) + " <= n_servers;",
            'constraint interactive_headroom "busy <= rho_max x on":',
            f"  (1 - rho_max) * ({busy})",
            f"  - rho_max * {_cp('servers_inter', nb + 1)} <= 0;",
        ]
    if always_on:
        pam += [
            f"param n_servers_on = {n_max:.9g};  # kservers",
            'constraint servers_always_on "every server is on":',
            "  " + "\n  + ".join(all_acts) + " = n_servers_on;",
        ]
    return "\n".join(pam) + "\n", dvs


def build_case(  # pylint: disable=too-many-locals,too-many-arguments
    p: Params,
    *,
    ads_point: str = "mean",
    vcr_cop: float = VCR_COP_DEFAULT,
    with_ads: bool = True,
    always_on: bool = False,
    rp_weight: bool = False,
    deadline_h: int | None = None,
    qos_rho: float | None = None,
    ads_map8: bool = False,
    map_form: str | None = None,
    map_nbar: float = 100.0,
    map_native: str | None = None,
) -> tuple[dict[str, Any], str]:
    """Assemble the gtopt planning JSON and its PAMPL constraint file.

    - ``rp_weight``: the day is a representative period
      (``Stage.period_hours = 24``, block durations stay 365 h as weights)
      and the batch queue is a ``daily_cycle`` storage, so its level is in
      physical ktask/s x h of ONE day instead of x 365.
    - ``deadline_h``: batch work is served within D hours of arrival
      (per-block ``emin`` floor of the queue, see ``deadline_emin``).
    - ``qos_rho``: interactive work runs on its own server class whose
      busy share is at most rho (idle headroom mode at P_idle).
    - ``ads_map8``: the ADS runs at 8 map points (modes); per mode the
      available units enter the redundancy row at that point's capacity.
    - ``map_form``: stage-0 OperatingMap prototype (``hull`` / ``simplex``
      / ``select``) on the 8 MAPC points with a cooling tower that makes
      the condenser temperature a priced decision (``map_coupling_pampl``);
      ``map_nbar`` is the perspective bound [ADS units].
    - ``map_native``: stage-1 OperatingMap element.  ``modes``: the 8
      ``map8`` points as a two-choice-axis map (same LP as ``map8``);
      ``indexed``: the 1000-point map (PAMPL table of ``ADS_MAP_CSV``) at
      T_gen = ``MAP_INDEXED_TGEN_C`` and T_cond = wet bulb +
      ``MAP_INDEXED_APPROACH_K``;
      ``pampl``: the same through ``interp()`` coefficients; ``ref``: the
      same coefficients computed by this script.
    """
    pln, cool, carb = p["planning"], p["cooling"], p["carbon"]
    nblk = len(p["price"])
    rate = pln["Annual interest rate"]
    life = pln["Equipment lifetime"]
    if map_form:
        ads_map8 = True
        ads_pts = mapc_points(p["ads_map"])
    elif map_native == "modes":
        ads_map8 = True
        ads_pts = sorted(map8_points(p["ads_map"]))  # = the map's mode order
    elif map_native:
        ads_pts = [(MAP_INDEXED_TGEN_C, 0.0, 0.0, 0.0)]  # meta only
    elif ads_map8:
        ads_pts = map8_points(p["ads_map"])
    else:
        ads_pts = [pick_ads_point(p["ads_map"], ads_point)]

    batch_srv, batch_mw = server_process(
        p, uid=1, name="servers", task_node="compute", idle_mode=always_on
    )
    server_classes = [("servers", batch_mw)]
    processes: list[dict[str, Any]] = [batch_srv]
    inter_node = "compute"
    if qos_rho is not None:
        inter_node = "compute_inter"
        inter_srv, inter_mw = server_process(
            p, uid=6, name="servers_inter", task_node=inter_node, idle_mode=True
        )
        processes.append(inter_srv)
        server_classes.append(("servers_inter", inter_mw))

    inter = [x / 1000.0 for x in p["interactive"]]  # ktask/s
    batch = [x / 1000.0 for x in p["batch"]]
    dt_queue = 1.0 if rp_weight else DAYS_PER_YEAR  # queue time step [h]
    queue_max = sum(batch) * dt_queue  # ktask/s x h over the day
    price_mwh = [round(1000.0 * x, 6) for x in p["price"]]

    processes += [
        {
            "uid": 2,
            "name": "batch_dispatch",
            "inputs": [{"node_carrier": "commodity", "node": "compute", "ratio": 1}],
            "outputs": [{"node_carrier": "commodity", "node": "batch", "ratio": 1}],
            "capacity": 1000.0,
        },
        {
            "uid": 3,
            "name": "liquid_cooler",
            "type": "cooling_tower",
            "inputs": [
                {"node_carrier": "thermal", "node": "liquid_loop", "ratio": 1},
                {
                    "node_carrier": "electric",
                    "node": "dc_bus",
                    "ratio": 1 / cool["Liquid cooling system COP"],
                },
            ],
            "capacity": 100.0,
        },
        {
            "uid": 4,
            "name": "vcr",
            "type": "chiller",
            "inputs": [
                {"node_carrier": "thermal", "node": "air_room", "ratio": 1},
                {"node_carrier": "electric", "node": "dc_bus", "ratio": 1 / vcr_cop},
            ],
            "capacity": 0.0,
            "expcap": 0.001,
            "expmod": 100000,
            "overnight_capcost": 1000.0 * pln["VCR unit capacity investment cost"],
            "economic_life": life,
            "wacc": rate,
        },
    ]
    if with_ads:
        processes.append(_ads_process(ads_pts, p, rate, life, map_native))
    if map_native in ("pampl", "ref"):
        processes += [
            {
                "uid": 8,
                "name": "ads_heat",
                "type": "adsorption_chiller_heat",  # liquid heat into the ADS
                "inputs": [
                    {"node_carrier": "thermal", "node": "liquid_loop", "ratio": 1}
                ],
            },
            {
                "uid": 9,
                "name": "ads_chill",
                "type": "adsorption_chiller_chill",  # air heat the ADS removes
                "inputs": [{"node_carrier": "thermal", "node": "air_room", "ratio": 1}],
            },
        ]
    if map_form:
        span = TOWER_APPROACH_MAX_K - TOWER_APPROACH_MIN_K
        processes.append(
            {
                "uid": 7,
                "name": "tower_fan",
                "type": "cooling_tower_fan",  # activity = approach reduction [K]
                "inputs": [
                    {
                        "node_carrier": "electric",
                        "node": "dc_bus",
                        "ratio": round(TOWER_FAN_MW / span, 9),
                    }
                ],
                "capacity": span,
            }
        )

    pampl, dvs = _pampl(
        p,
        server_classes=server_classes,
        ads_pts=ads_pts if with_ads else None,
        ads_map8=ads_map8,
        qos_rho=qos_rho,
        always_on=always_on,
        map_form=map_form,
        map_nbar=map_nbar,
        native=map_native,
    )

    stage: dict[str, Any] = {"uid": 1, "first_block": 0, "count_block": nblk}
    queue: dict[str, Any] = {
        "uid": 1,
        "name": "batch_queue",
        "type": "queue",
        "commodity_node": "batch",
        "emin": 0.0,
        "emax": queue_max,
        "eini": queue_max,
        "efin": queue_max,
    }
    if rp_weight:
        stage["period_hours"] = 24.0
        queue["daily_cycle"] = True
    else:
        queue["use_state_variable"] = False
    if deadline_h is not None:
        queue["emin"] = [deadline_emin(batch, dt_queue, deadline_h)]

    nodes = [
        {"uid": 1, "name": "compute", "type": "service"},
        {"uid": 2, "name": "batch", "type": "service"},
    ]
    if qos_rho is not None:
        nodes.append({"uid": 3, "name": "compute_inter", "type": "service"})

    system: dict[str, Any] = {
        "name": CASE,
        "bus_array": [{"uid": 1, "name": "dc_bus"}],
        "generator_array": [
            {
                "uid": 1,
                "name": "grid",
                "bus": "dc_bus",
                "capacity": 100.0,
                "gcost": [price_mwh],
            }
        ],
        "emission_array": [{"uid": 1, "name": "co2"}],
        "emission_zone_array": [
            {
                "uid": 1,
                "name": "grid_zone",
                "emission": "co2",
                "price": carb["Carbon price"],
            }
        ],
        "emission_source_array": [
            {
                "uid": 1,
                "name": "grid_co2",
                "generator": "grid",
                "zone": "grid_zone",
                "emission": "co2",
                "rate": carb["Carbon emission intensity"],  # t/MWh
            }
        ],
        "thermal_node_array": [
            {"uid": 1, "name": "liquid_loop"},
            {"uid": 2, "name": "air_room"},
        ],
        "commodity_node_array": nodes,
        "commodity_demand_array": [
            {
                "uid": 1,
                "name": "interactive",
                "commodity_node": inter_node,
                "lmin": [inter],
                "lmax": [inter],
            },
            {
                "uid": 2,
                "name": "batch_arrivals",
                "commodity_node": "batch",
                "lmin": [batch],
                "lmax": [batch],
            },
        ],
        "commodity_storage_array": [queue],
        "carrier_process_array": sorted(processes, key=lambda x: x["uid"]),
    }
    if dvs:
        system["decision_variable_array"] = dvs
    if map_native in ("modes", "indexed"):
        system["operating_map_array"] = [native_ads_map(map_native, ads_pts)]
    case = {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": True,
                "use_kirchhoff": False,
                "scale_objective": 1,
                "demand_fail_cost": 1000,
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [
                {"uid": h + 1, "name": f"h{h + 1:02d}", "duration": DAYS_PER_YEAR}
                for h in range(nblk)
            ],
            "stage_array": [stage],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": system,
        "_meta": {
            "ads_points": [
                {"T_gen_C": tg, "T_cond_C": tc, "COP": cop, "q_cap_kW": q}
                for tg, tc, cop, q in ads_pts
            ],
            "vcr_cop": vcr_cop,
            "qos_rho": qos_rho,
            "deadline_h": deadline_h,
            "rp_weight": rp_weight,
            "map_form": map_form,
            "map_nbar": map_nbar if map_form else None,
            "map_native": map_native,
            "crf": crf(rate, life),
        },
    }
    return case, pampl


VARIANTS: dict[str, dict[str, Any]] = {
    "": {},
    "_best": {"ads_point": "best"},
    "_vcr_only": {"with_ads": False},
    "_always_on": {"always_on": True},
    "_rpw": {"rp_weight": True},
    "_deadline4": {"rp_weight": True, "deadline_h": 4},
    "_qos": {"rp_weight": True, "qos_rho": QOS_RHO_DEFAULT},
    "_map8": {"rp_weight": True, "ads_map8": True},
    "_map_hull8": {"rp_weight": True, "map_form": "hull"},
    "_map_hull8_tight": {"rp_weight": True, "map_form": "hull", "map_nbar": 6.0},
    "_map_simplex8": {"rp_weight": True, "map_form": "simplex"},
    "_map_select8": {"rp_weight": True, "map_form": "select"},
    "_map_modes8": {"rp_weight": True, "map_native": "modes"},
    "_map_indexed": {"rp_weight": True, "map_native": "indexed"},
    "_map_indexed_pampl": {"rp_weight": True, "map_native": "pampl"},
    "_map_indexed_ref": {"rp_weight": True, "map_native": "ref"},
    "_all": {
        "rp_weight": True,
        "deadline_h": 4,
        "qos_rho": QOS_RHO_DEFAULT,
        "ads_map8": True,
    },
}


def write_case(params: Params, out_dir: Path, suffix: str, **kw: Any) -> dict[str, Any]:
    """Write ``<CASE><suffix>.json`` + ``.pampl`` into @p out_dir."""
    case, pampl = build_case(params, **kw)
    meta: dict[str, Any] = case.pop("_meta")
    name = CASE + suffix
    case["system"]["name"] = name
    case["system"]["user_constraint_file"] = f"{name}.pampl"
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / f"{name}.pampl").write_text(pampl, encoding="utf-8")
    out = out_dir / f"{name}.json"
    out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")
    return meta


def write_cases(xlsx: Path, vcr_cop: float) -> None:
    """Write every variant JSON + PAMPL next to this script."""
    params = read_xlsx(xlsx)
    write_ads_map_csv(params["ads_map"], HERE / ADS_MAP_CSV)
    print(f"wrote {ADS_MAP_CSV}: {len(params['ads_map'])} ADS map points")
    for suffix, kw in VARIANTS.items():
        meta = write_case(params, HERE, suffix, vcr_cop=vcr_cop, **kw)
        print(f"wrote {CASE}{suffix}.json/.pampl: {json.dumps(meta)}")


def write_sweep(xlsx: Path, out_dir: Path, vcr_cop: float) -> None:
    """Deadline D = 2, 4, 8, 24 h (and none), with and without rp weight."""
    params = read_xlsx(xlsx)
    for rpw in (False, True):
        for dl in (None, 0, 2, 4, 8, 24):
            tag = "none" if dl is None else str(dl)
            suffix = f"_sw{'_rpw' if rpw else ''}_d{tag}"
            write_case(
                params, out_dir, suffix, vcr_cop=vcr_cop, rp_weight=rpw, deadline_h=dl
            )
            print(f"wrote {CASE}{suffix}")


def _series(path: Path, uid: int, nblk: int = 0) -> list[float]:
    """Values of one uid in a long-format output CSV, by block uid 1..nblk.

    gtopt omits zero entries, so missing blocks are 0.  With nblk = 0 the
    values found (stage-level columns) are returned as they come.  A
    missing file is all zeros.
    """
    if not path.exists():
        return [0.0] * max(nblk, 1)
    with path.open(newline="", encoding="utf-8") as fh:
        rows = [r for r in csv.DictReader(fh) if int(r["uid"]) == uid]
    if nblk == 0:
        return [float(r["value"]) for r in rows] or [0.0]
    by_block = {int(r["block"]): float(r["value"]) for r in rows}
    return [by_block.get(b, 0.0) for b in range(1, nblk + 1)]


def report(out_dir: Path, case_json: Path) -> dict[str, float]:  # pylint: disable=too-many-locals
    """Summarise a solved case (units in the keys)."""
    case = json.loads(case_json.read_text(encoding="utf-8"))
    durations = [b["duration"] for b in case["simulation"]["block_array"]]
    nblk = len(durations)
    procs = {p["name"]: p for p in case["system"]["carrier_process_array"]}
    cp_dir = out_dir / "CarrierProcess"

    def act(mode: int, uid: int) -> list[float]:
        return _series(cp_dir / f"{_act(mode)}_sol_s0.csv", uid, nblk)

    def energy(proc: dict[str, Any], node: str) -> float:
        """Sum over blocks and modes of activity x ratio x duration."""
        return sum(
            a * d * f["ratio"]
            for f in proc["inputs"]
            if f["node"] == node
            for a, d in zip(act(f.get("mode", 1), proc["uid"]), durations)
        )

    grid = _series(out_dir / "Generator" / "generation_sol_s0.csv", 1, nblk)
    it = [0.0] * nblk
    for proc in procs.values():
        if proc.get("type") == "it":
            for f in proc["inputs"]:
                for b, a in enumerate(act(f.get("mode", 1), proc["uid"])):
                    it[b] += a * f["ratio"]
    days = sum(durations) / 24.0
    e_grid = sum(g * d for g, d in zip(grid, durations))
    e_it = sum(x * d for x, d in zip(it, durations))
    res: dict[str, float] = {
        "grid_energy_MWh_per_day": e_grid / days,
        "it_energy_MWh_per_day": e_it / days,
        "cooling_aux_energy_MWh_per_day": (e_grid - e_it) / days,
        "pue": e_grid / e_it,
        "peak_grid_MW": max(grid),
        "peak_it_MW": max(it),
    }
    price = case["system"]["generator_array"][0]["gcost"][0]
    res["energy_cost_USD_per_yr"] = sum(
        g * d * c for g, d, c in zip(grid, durations, price)
    )
    rate = case["system"]["emission_source_array"][0]["rate"]
    res["emissions_tCO2_per_yr"] = e_grid * rate
    res["carbon_cost_USD_per_yr"] = (
        e_grid * rate * case["system"]["emission_zone_array"][0]["price"]
    )
    capex = 0.0
    for name in ("ads", "vcr"):
        if name not in procs:
            continue
        p = procs[name]
        cap = _series(cp_dir / "capainst_sol_s0.csv", p["uid"])[0]
        annual = p["overnight_capcost"] * crf(p["wacc"], p["economic_life"]) * cap
        capex += annual
        if name == "ads":
            res["ads_installed_units"] = cap
        else:
            res["vcr_installed_kW"] = 1000.0 * cap
        res[f"{name}_chill_MWh_th_per_day"] = energy(p, "air_room") / days
        res[f"{name}_annualised_capex_USD_per_yr"] = annual
    res["annualised_capex_USD_per_yr"] = capex
    res["total_annual_cost_USD_per_yr"] = (
        capex + res["energy_cost_USD_per_yr"] + res["carbon_cost_USD_per_yr"]
    )
    level = _series(out_dir / "CommodityStorage" / "energy_sol_s0.csv", 1, nblk)
    res["queue_level_max_ktask_s_x_h"] = max(level)
    with (out_dir / "solution.csv").open(newline="", encoding="utf-8") as fh:
        res["gtopt_obj_value_USD_per_yr"] = float(next(csv.DictReader(fh))["obj_value"])
    return res


def main() -> None:
    """CLI entry point."""
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--xlsx", type=Path, default=DEFAULT_XLSX)
    ap.add_argument("--vcr-cop", type=float, default=VCR_COP_DEFAULT)
    ap.add_argument("--report", type=Path, help="solved output dir")
    ap.add_argument("--json", type=Path, default=HERE / f"{CASE}.json")
    ap.add_argument("--sweep", type=Path, help="write the sweep cases here")
    args = ap.parse_args()
    if args.report:
        for key, val in report(args.report, args.json).items():
            print(f"{key:40s} {val:14.4f}")
    elif args.sweep:
        write_sweep(args.xlsx, args.sweep, args.vcr_cop)
    else:
        write_cases(args.xlsx, args.vcr_cop)


if __name__ == "__main__":
    main()
