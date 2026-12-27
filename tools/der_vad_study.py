#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""DER scenarios of the VAD demo feeders (T5 IEEE 123, T6 IEEE 34).

Builds the ``opendss2gtopt --study vad`` case of a feeder, turns its
peak day into two representative days (summer + winter, one 48-block
stage), attaches the DER of each scenario with ``opendss2gtopt.prosumer``
/ ``thermal``, solves it with gtopt (LP relaxation of the candidates by
default, ``--mip`` for integer builds) and checks the solved dispatch in
OpenDSS (AC power flow at the peak-load and peak-export blocks).

    python tools/der_vad_study.py --feeder 123 --gtopt build/standalone/gtopt \\
        --out ~/tmp/der-study/t5 [--scenarios S0,PV30,...] [--mip]

Writes ``<out>/results.json`` and a Markdown table on stdout.  The load
and PV day profiles, adoption sizes and temperature days below are
ILLUSTRATIVE (documented in docs/methods/distribution-expansion.md).
"""

from __future__ import annotations

import argparse
import copy
import csv
import json
import math
import os
import shutil
import subprocess
import sys
import time
from collections.abc import Callable
from pathlib import Path
from typing import Any

import numpy as np
from gtopt2opendss import ac
from gtopt2opendss.convert import planning_to_dss, read_dispatch
from gtopt2opendss.main import gtopt_vsq
from gtopt2opendss.tighten import tighten_vmax, tighten_vmin
from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.results_reader import GtoptResults
from opendss2gtopt import der_schedule as ds
from opendss2gtopt import prosumer as pr
from opendss2gtopt import thermal as th

FEEDERS = {
    "123": ("123Bus/IEEE123Master.dss", "ieee123", 1.6),
    "34": ("34Bus/ieee34Mod1.dss", "ieee34-1", 1.6),
}
H = np.arange(24)
# residential p.u. of peak: summer (low, late evening) and winter (evening peak)
RES_SUMMER = 0.45 + 0.25 * np.exp(-(((H - 21) / 2.5) ** 2)) + 0.1 * (H >= 9)
RES_WINTER = 0.5 + 0.5 * np.exp(-(((H - 20) / 2.0) ** 2)) + 0.1 * (H >= 8)
COM_DAY = 0.35 + 0.65 * ((H >= 9) & (H <= 19))
PV_SUMMER = np.clip(np.sin(np.pi * (H + 0.5 - 6.5) / 14.0), 0, None) * 0.85
PV_WINTER = np.clip(np.sin(np.pi * (H + 0.5 - 8.5) / 9.0), 0, None) * 0.55
# Santiago-like days [°C]: winter 1–15, summer 15–31
T_WINTER = 8.0 + 7.0 * np.sin(np.pi * (H - 9.5) / 12.0)
T_SUMMER = 23.0 + 8.0 * np.sin(np.pi * (H - 9.5) / 12.0)
TWO_DAYS_PV = np.concatenate([PV_SUMMER, PV_WINTER])


def _sh(cmd: list[str], **kw: Any) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, check=False, text=True, capture_output=True, **kw)


def base_case(feeder: str, cache: Path, out: Path, mip: bool) -> dict[str, Any]:
    """The VAD case of *feeder* (growth to the dimensioning year)."""
    dss, name, growth = FEEDERS[feeder]
    d = out / "base"
    r = _sh(
        [
            sys.executable,
            "-m",
            "opendss2gtopt",
            str(cache / dss),
            "--study",
            "vad",
            "--growth",
            str(growth),
            "--serve-all-demand",
            "--export-sink",  # surplus DER leaves through the substation
            "-o",
            str(d),
        ]
        + (["--mip"] if mip else [])
    )
    if r.returncode:
        raise RuntimeError(r.stderr)
    return json.loads((d / f"{name}.json").read_text())


def is_sink(dem: dict[str, Any]) -> bool:
    """An export / dump sink, not a customer: ``sink_price`` (no failure
    variable, opendss2gtopt's ``source_export``), or the older
    ``type: export`` Demand priced by ``fcost``.  A managed EV fleet
    (``type: ev``) has a ``sink_price`` too, but it is a customer."""
    return dem.get("type") == "export" or (
        "sink_price" in dem and dem.get("type") != "ev"
    )


def _sink_price(dem: dict[str, Any]) -> float:
    """Value of one exported MWh (``sink_price``, else ``fcost``)."""
    return float(dem.get("sink_price", dem.get("fcost", 0.0)))


def commercial_buses(planning: dict[str, Any], k: int) -> set[str]:
    """The *k* buses with the largest load: the C&I customers."""
    load: dict[str, float] = {}
    for d in planning["system"]["demand_array"]:
        if is_sink(d):
            continue
        load[str(d["bus"])] = load.get(str(d["bus"]), 0.0) + float(d["lmax"][0][0])
    return set(sorted(load, key=lambda b: -load[b])[:k])


def two_days(planning: dict[str, Any], com: set[str]) -> None:
    """Peak day -> summer + winter day in one 48-block stage."""
    sim = planning["simulation"]
    sim["block_array"] = [{"uid": i + 1, "duration": 1} for i in range(48)]
    sim["stage_array"][0]["count_block"] = 48
    for d in planning["system"]["demand_array"]:
        if is_sink(d):  # constant export cap over the 48 blocks
            d["lmax"] = [[float(d["lmax"][0][0])] * 48]
            continue
        peak = float(d["lmax"][0][0])
        if str(d["bus"]) in com:
            shape = np.concatenate([COM_DAY, 0.9 * COM_DAY])
        else:
            shape = np.concatenate([RES_SUMMER, RES_WINTER]) / RES_WINTER.max()
        d["lmax"] = [[round(peak * v, 9) for v in shape]]
    for b in planning["system"].get("battery_array", []):
        b["daily_cycle"] = True


def _res_customers(planning: dict[str, Any], com: set[str]) -> dict[str, int]:
    cust = pr.customers_per_bus(planning, kw_per_customer=3.0)
    sink = {str(d["bus"]) for d in planning["system"]["demand_array"] if is_sink(d)}
    return {b: n for b, n in cust.items() if b not in com and b not in sink}


#: computed hosting capacity [MW] (set by :func:`hosting_capacity`);
#: unset -> PV shares fall back to fractions of the feeder peak load
HOSTING: dict[str, float] = {}
HOST_BUS_MW = 5.0  # PV candidate cap per bus in the hosting study [MW]


def _pv_share(planning: dict[str, Any], com: set[str], frac: float, kw: float) -> float:
    """Adoption share that installs *frac* × hosting capacity of PV
    (× feeder peak load before the hosting study ran)."""
    cust = _res_customers(planning, com)
    ref = HOSTING.get("total_mw")
    if ref is None:
        ref = sum(
            max(d["lmax"][0])
            for d in planning["system"]["demand_array"]
            if not is_sink(d)
        )
    return min(1.0, frac * ref * 1000.0 / (kw * sum(cust.values())))


def freeze_grid(planning: dict[str, Any], built_dir: Path | None) -> None:
    """Drop every expansion candidate: elements keep the capacity a
    solved plan (*built_dir*) installed, unbuilt candidates go away."""
    res = (
        GtoptResults(built_dir, TimeGrid.from_planning(planning)) if built_dir else None
    )
    sysd = planning["system"]
    for arr, cls in (
        ("line_array", "Line"),
        ("battery_array", "Battery"),
        ("generator_array", "Generator"),
        ("capacitor_array", "Capacitor"),
    ):
        keep = []
        for e in sysd.get(arr, []):
            if "expcap" not in e:
                keep.append(e)
                continue
            cap = float(e.get("capacity", 0.0) or 0.0)
            if res is not None and res.has(cls, "capainst_sol"):
                cap = max(cap, float(res.stage_of(cls, "capainst_sol", e["uid"]).max()))
            for k in ("expcap", "expmod", "annual_capcost", "integer_expmod"):
                e.pop(k, None)
            if cap > 1e-6:
                e["capacity"] = round(cap, 9)
                if arr == "line_array" and "tmax_ab" not in e:
                    # without an expansion column the capacity is no flow
                    # limit: rate the frozen line explicitly
                    e["tmax_ab"] = e["tmax_ba"] = round(cap, 9)
                keep.append(e)
        sysd[arr] = keep


def hosting_case(planning: dict[str, Any], com: set[str]) -> dict[str, Any]:
    """Per-bus rooftop PV candidates (zero cost, up to HOST_BUS_MW each) on the
    frozen grid: the LP installs PV up to the binding network limit
    (export is worth the source price)."""
    p = copy.deepcopy(planning)
    sysd = p["system"]
    # load that the existing grid cannot carry at the peak is shed at the
    # failure cost (far above the export value), so the PV limit is
    # still set by the midday blocks
    for d in sysd["demand_array"]:
        d.pop("forced", None)
    gens = sysd["generator_array"]
    profs = sysd.setdefault("generator_profile_array", [])
    peak = int(np.argmax(TWO_DAYS_PV))
    n_blk = len(TWO_DAYS_PV)
    for bus, n in _res_customers(p, com).items():
        if n <= 0:
            continue
        name = f"host_{bus}"
        gens.append(
            {
                "uid": pr._next_uid(gens),  # pylint: disable=protected-access
                "name": name,
                "bus": bus,
                "type": "pv_host",
                "gcost": 0.0,
                "capacity": 0.0,
                # a network limit, not the roofs, must bind
                "expcap": HOST_BUS_MW,
                "expmod": 1,
                "annual_capcost": 1e-3,
            }
        )
        profs.append(
            {
                "uid": pr._next_uid(profs),  # pylint: disable=protected-access
                "name": f"{name}_profile",
                "generator": name,
                # output only in the PV-peak block: any capacity beyond
                # what that block can export would be curtailed there
                # (the hosting definition), and no other block rewards it
                "profile": [[[1.0 if k == peak else 0.0 for k in range(n_blk)]]],
            }
        )
    return p


def hosting_capacity(planning: dict[str, Any], out: Path) -> dict[str, Any]:
    """Installed PV of a solved :func:`hosting_case` [MW], total and per bus."""
    res = GtoptResults(out, TimeGrid.from_planning(planning))
    per_bus: dict[str, float] = {}
    for g in planning["system"]["generator_array"]:
        if g.get("type") == "pv_host":
            mw = float(res.stage_of("Generator", "capainst_sol", g["uid"]).max())
            per_bus[str(g["bus"])] = round(mw, 4)
    roof = sum(
        float(g["expcap"])
        for g in planning["system"]["generator_array"]
        if g.get("type") == "pv_host"
    )
    return {
        "total_mw": round(sum(per_bus.values()), 4),
        "candidate_mw": round(roof, 4),
        "binding_buses": sum(
            1
            for g in planning["system"]["generator_array"]
            if g.get("type") == "pv_host"
            and per_bus[str(g["bus"])] < float(g["expcap"]) - 1e-4
        ),
    }


def add_heating(planning: dict[str, Any], com: set[str], share: float) -> None:
    """Heat-pump / resistive heating demand on the residential buses."""
    seg = th.Segment(households=1, ua=0.15, heat_share=1.0, heater=th.HeatPump())
    t = np.concatenate([T_SUMMER, T_WINTER])
    per_hh = th.heating_kw(seg, t)
    dems = planning["system"]["demand_array"]
    for bus, n in _res_customers(planning, com).items():
        hh = round(n * share)
        if hh:
            dems.append(
                {
                    "uid": pr._next_uid(dems),  # pylint: disable=protected-access
                    "name": f"heat_{bus}",
                    "bus": bus,
                    "lmax": [[round(hh * v / 1000.0, 9) for v in per_hh]],
                    "forced": True,
                    "power_factor": 0.95,
                }
            )


def add_cooling_2040(planning: dict[str, Any], com: set[str], delta: float) -> None:
    """AC demand of a warmer summer day plus ambient-derated line ratings."""
    t_s = th.apply_warming(
        T_SUMMER, [1] * 24, delta, heatwave_quantile=0.75, heatwave_scale=0.3
    )
    t_w = th.apply_warming(T_WINTER, [7] * 24, delta * 0.7)
    t = np.concatenate([t_s, t_w])
    # AC ownership: income 15 k$/yr, CDD of a 120-day summer of such days
    cdd = float(th.degree_hours(t_s, 18.0, heating=False).sum()) / 24.0 * 120
    sat = th.ac_saturation(15.0, cdd)
    seg = th.Segment(households=1, ua=0.15, cool_share=1.0)
    per_hh = th.cooling_kw(seg, t)
    dems = planning["system"]["demand_array"]
    for bus, n in _res_customers(planning, com).items():
        hh = round(n * sat)
        if hh:
            dems.append(
                {
                    "uid": pr._next_uid(dems),  # pylint: disable=protected-access
                    "name": f"ac_{bus}",
                    "bus": bus,
                    "lmax": [[round(hh * v / 1000.0, 9) for v in per_hh]],
                    "forced": True,
                    "power_factor": 0.9,
                }
            )
    # every conductor / transformer loses the same share of its rating:
    # a per-block factor on the installed MVA (follows reinforcements)
    fac = th.derated_rating(1.0, t)
    row = [[round(min(float(f), 1.0), 6) for f in fac]]  # derate only
    for ln in planning["system"]["line_array"]:
        if ln.get("type") != "prosumer_tie" and ("capacity" in ln or "tmax_ab" in ln):
            ln["ldf_rating_factor"] = row


def add_ci(
    planning: dict[str, Any],
    com: set[str],
    *,
    battery: bool,
    genset: bool,
    preset: str = "at43",
) -> dict[str, Any]:
    """C&I bundles (customer-optimal schedule under its tariff)."""
    cal = ds.Calendar(months=(1,) * 24 + (7,) * 24, hours=tuple(range(24)) * 2)
    peaks = ds.at43() if preset == "at43" else ds.cliente_libre(n=8)
    tar = ds.Tariff.flat(0.12, 48, peaks=peaks)
    out = {}
    dems = planning["system"]["demand_array"]
    for bus in sorted(com):
        mine = [d for d in dems if str(d["bus"]) == bus]
        load = 1000.0 * np.sum([np.asarray(d["lmax"][0], float) for d in mine], axis=0)
        for d in mine:
            dems.remove(d)
        pk = float(load.max())
        cust = pr.CiCustomer(
            name=f"ci_{bus}",
            bus=bus,
            load_kw=tuple(load),
            pv_kw=tuple(0.3 * pk * TWO_DAYS_PV),
            battery=ds.BatterySpec(e_max=pk, p_max=0.4 * pk) if battery else None,
            genset=(
                ds.GensetSpec(
                    p_max=0.5 * pk, fuel_cost=0.27, max_hours=8, emission_factor=0.00075
                )
                if genset
                else None
            ),
        )
        out[bus] = pr.attach_ci(planning, cust, tar, cal, mode="optimal")
    return {b: {k: v for k, v in r.items() if k != "schedule"} for b, r in out.items()}


def scenarios(
    planning: dict[str, Any], com: set[str]
) -> dict[str, Callable[[dict[str, Any]], Any]]:
    """Scenario name -> in-place modifier."""

    def pv(frac: float, **kw: Any) -> Callable[[dict[str, Any]], Any]:
        def f(p: dict[str, Any]) -> Any:
            share = _pv_share(p, com, frac, 4.0)
            return pr.attach_prosumers(
                p,
                pr.Adoption(pv_share=share, pv_kw=4.0, **kw),
                TWO_DAYS_PV,
                customers=_res_customers(p, com),
            )

        return f

    def ev(share: float, mode: str) -> Callable[[dict[str, Any]], Any]:
        def f(p: dict[str, Any]) -> Any:
            return pr.attach_prosumers(
                p,
                pr.Adoption(ev_share=share, ev=pr.EvCohort(mode=mode)),
                TWO_DAYS_PV,
                customers=_res_customers(p, com),
            )

        return f

    def bat(mode: str) -> Callable[[dict[str, Any]], Any]:
        def f(p: dict[str, Any]) -> Any:
            share = _pv_share(p, com, 0.6, 4.0)
            return pr.attach_prosumers(
                p,
                pr.Adoption(
                    pv_share=share,
                    bat_share=share,
                    bat_mode=mode,
                    bat_kwh=10.0,
                    bat_kw=5.0,
                ),
                TWO_DAYS_PV,
                customers=_res_customers(p, com),
            )

        return f

    def heat_ev(p: dict[str, Any]) -> Any:
        add_heating(p, com, 0.3)
        return ev(0.3, "uncontrolled")(p)

    def warm(p: dict[str, Any]) -> Any:
        add_cooling_2040(p, com, 2.0)
        return {}

    return {
        "S0": lambda p: {},
        "PV30": pv(0.3),
        "PV60": pv(0.6),
        "PV100": pv(1.0),
        "PV100_Q": pv(1.0, inverter={"q_capability_pu": 0.44}),
        "PV100_LIM": pv(1.0, export_limit_kw=3.0),
        "PV100_VV": pv(
            1.0, inverter={"q_capability_pu": 0.44, "volt_var": {"slope": 4.4}}
        ),
        "EV10_U": ev(0.1, "uncontrolled"),
        "EV30_U": ev(0.3, "uncontrolled"),
        "EV60_U": ev(0.6, "uncontrolled"),
        "EV10_M": ev(0.1, "managed"),
        "EV30_M": ev(0.3, "managed"),
        "EV60_M": ev(0.6, "managed"),
        "BAT_SC": bat("self_consumption"),
        "BAT_OPT": bat("optimal"),
        "CI_BAT": lambda p: add_ci(p, com, battery=True, genset=False),
        "CI_GEN": lambda p: add_ci(
            p, com, battery=False, genset=True, preset="cliente_libre"
        ),
        "HEAT_EV": heat_ev,
        "AC2040": warm,
    }


def run_gtopt(gtopt: str, case: Path, out: Path, extra: list[str]) -> tuple[float, str]:
    """Solve *case* into *out*; return (seconds, status)."""
    env = dict(os.environ)
    t0 = time.time()
    # the host's shared solve queue (nice 10, bounded slots) when present
    runq = shutil.which("runq")
    wrap = [runq, "--"] if runq else ["nice", "-n", "10"]
    r = _sh([*wrap, gtopt, str(case), "-d", str(out), *extra], env=env)
    status = "ok" if r.returncode == 0 else f"rc={r.returncode}: {r.stderr[-400:]}"
    return time.time() - t0, status


def _sum(res: GtoptResults, cls: str, fld: str, uid: Any) -> np.ndarray:
    return np.asarray(res.block_of(cls, fld, uid)[0], float)


def metrics(planning: dict[str, Any], out: Path) -> dict[str, Any]:
    """Investments, curtailment, voltages, loadings and the AC check."""
    res = GtoptResults(out, TimeGrid.from_planning(planning))
    sysd = planning["system"]
    m: dict[str, Any] = {}
    with (out / "solution.csv").open(newline="", encoding="utf-8") as fh:
        m["obj"] = float(next(csv.DictReader(fh))["obj_value"])
    sink = next((d for d in sysd["demand_array"] if is_sink(d)), None)
    exported = np.zeros(len(planning["simulation"]["block_array"]))
    if sink is not None and "sink_price" not in sink:  # old fcost sink
        hours = sum(float(b["duration"]) for b in planning["simulation"]["block_array"])
        m["obj"] -= float(sink["fcost"]) * float(np.max(sink["lmax"])) * hours
    if sink is not None and res.has("Demand", "load_sol"):
        exported = _sum(res, "Demand", "load_sol", sink["uid"])
    built = []
    for ln in sysd["line_array"]:
        if "expcap" in ln and res.has("Line", "capainst_sol"):
            c = float(res.stage_of("Line", "capainst_sol", ln["uid"]).max())
            if c > float(ln.get("capacity", 0.0) or 0.0) + 1e-3:
                built.append(ln["name"])
    m["built_lines"] = len(built)
    m["built"] = built[:8]
    bess = [b for b in sysd.get("battery_array", []) if b.get("expcap")]
    m["bess_mwh"] = round(
        sum(
            float(res.stage_of("Battery", "capainst_sol", b["uid"]).max())
            for b in bess
            if res.has("Battery", "capainst_sol")
        ),
        3,
    )
    curt = 0.0
    avail_tot = 0.0
    prof = {p["generator"]: p for p in sysd.get("generator_profile_array", [])}
    for g in sysd.get("generator_array", []):
        if g.get("type") != "pv" or g["name"] not in prof:
            continue
        avail = float(g["capacity"]) * np.asarray(
            prof[g["name"]]["profile"][0][0], float
        )
        gen = _sum(res, "Generator", "generation_sol", g["uid"])
        curt += float(np.clip(avail - gen, 0, None).sum())
        avail_tot += float(avail.sum())
    m["curt_mwh"] = round(curt, 3)
    m["curt_pct"] = round(100.0 * curt / avail_tot, 2) if avail_tot else 0.0
    w = np.array([_sum(res, "Bus", "vsq_sol", b["uid"]) for b in sysd["bus_array"]])
    v = np.sqrt(np.clip(w, 0, None))
    m["vmax"] = round(float(v.max()), 4)
    m["vmin"] = round(float(v[v > 0.5].min()), 4)
    xf_load, ln_load = 0.0, 0.0
    capex = 0.0
    for ln in sysd["line_array"]:
        if res.has("Line", "capacost_sol"):
            capex += float(res.stage_of("Line", "capacost_sol", ln["uid"]).sum())
        if not res.has("Line", "flow_sol"):
            continue
        f = _sum(res, "Line", "flow_sol", ln["uid"])
        q = _sum(res, "Line", "qflow_sol", ln["uid"])
        mva = np.hypot(f, q)
        cap = float(ln.get("capacity", 0.0) or 0.0)
        if "expcap" in ln and res.has("Line", "capainst_sol"):
            cap = float(res.stage_of("Line", "capainst_sol", ln["uid"]).max()) or cap
        rating = ln.get("tmax_ab")
        if not cap and isinstance(rating, (int, float)):
            cap = float(rating)
        if cap <= 0.0:
            continue
        load = float(mva.max()) / cap
        if ln.get("type") == "transformer":
            xf_load = max(xf_load, load)
        else:
            ln_load = max(ln_load, load)
    for b in sysd.get("battery_array", []):
        if res.has("Battery", "capacost_sol"):
            capex += float(res.stage_of("Battery", "capacost_sol", b["uid"]).sum())
    # investment + O&M = objective minus the energy bought at the source
    src = next(g for g in sysd["generator_array"] if g.get("type") == "import")
    energy = float(_sum(res, "Generator", "generation_sol", src["uid"]).sum())
    exp_value = float(exported.sum()) * _sink_price(sink) if sink else 0.0
    # a sink has no failure variable: it must never report fail_sol
    m["sink_fail_mwh"] = (
        round(float(_sum(res, "Demand", "fail_sol", sink["uid"]).sum()), 6)
        if sink is not None and res.has("Demand", "fail_sol")
        else 0.0
    )
    m["capex"] = round(m["obj"] - energy * float(src.get("gcost", 0.0)) + exp_value, 1)
    m["xf_load"] = round(xf_load, 3)
    m["line_load"] = round(ln_load, 3)
    # net feeder import per block: the peak-load and peak-export blocks
    imp = _sum(res, "Generator", "generation_sol", src["uid"]) - exported
    m["peak_import"] = round(float(imp.max()), 3)
    m["min_import"] = round(float(imp.min()), 3)
    m["ac"] = {}
    m["ac_all"] = ac_all_blocks(planning, out)["summary"]
    for tag, blk in (("peak", int(imp.argmax())), ("export", int(imp.argmin()))):
        try:
            d = read_dispatch(planning, out, blk)
            sol_ac = ac.solve_text(planning_to_dss(planning, block=blk, dispatch=d))
            vpu = ac.vpu_from_vsq(gtopt_vsq(planning, out, blk))
            cmp = ac.compare_voltages(vpu, sol_ac)
            m["ac"][tag] = {
                "block": blk + 1,
                "converged": sol_ac.converged,
                "ac_vmin": round(
                    min(sol_ac.vpu_min.values() or sol_ac.vpu.values()), 4
                ),
                "ac_vmax": round(max(sol_ac.vpu.values()), 4),
                "max_dv": round(cmp.max_abs_dv, 4),
            }
        except (ValueError, KeyError, RuntimeError, OSError) as exc:
            m["ac"][tag] = {"error": str(exc)[:200]}
    return m


def ac_all_blocks(planning: dict[str, Any], out: Path) -> dict[str, Any]:
    """AC power flow of gtopt's dispatch in every block: the worst AC
    voltages and, per block, the LinDistFlow / AC voltages (tightening)."""
    nblk = len(planning["simulation"]["block_array"])
    pairs: list[tuple[dict[str, float], dict[str, float]]] = []
    worst = {"ac_vmin": 9.0, "ac_vmax": 0.0, "max_dv": 0.0, "not_converged": 0}
    for blk in range(nblk):
        try:
            d = read_dispatch(planning, out, blk)
            sol = ac.solve_text(planning_to_dss(planning, block=blk, dispatch=d))
            vpu = ac.vpu_from_vsq(gtopt_vsq(planning, out, blk))
        except (ValueError, KeyError, RuntimeError, OSError):
            worst["not_converged"] += 1
            continue
        if not sol.converged:
            worst["not_converged"] += 1
            continue
        cmp = ac.compare_voltages(vpu, sol)
        worst["ac_vmin"] = min(worst["ac_vmin"], *sol.vpu.values())
        worst["ac_vmax"] = max(worst["ac_vmax"], *sol.vpu.values())
        worst["max_dv"] = max(worst["max_dv"], cmp.max_abs_dv)
        pairs.append((vpu, sol.vpu))
    return {
        "summary": {k: round(v, 4) for k, v in worst.items()},
        "pairs": pairs,
    }


def tighten_case(
    planning: dict[str, Any], out: Path, base: dict[str, Any]
) -> tuple[int, int]:
    """One AC tightening step over every block: raise vmin / lower vmax
    by the worst LinDistFlow-vs-AC gap; return (#vmin, #vmax) changed."""
    base_vmin = {
        b["name"]: b["vmin_pu"] for b in base["system"]["bus_array"] if "vmin_pu" in b
    }
    base_vmax = {
        b["name"]: b["vmax_pu"] for b in base["system"]["bus_array"] if "vmax_pu" in b
    }
    lo: set[str] = set()
    hi: set[str] = set()
    for vpu_ldf, vpu_ac in ac_all_blocks(planning, out)["pairs"]:
        lo |= set(
            tighten_vmin(planning, vpu_ldf, vpu_ac, base_vmin=base_vmin, extra=0.002)
        )
        hi |= set(
            tighten_vmax(planning, vpu_ldf, vpu_ac, base_vmax=base_vmax, extra=0.002)
        )
    return len(lo), len(hi)


def ac_vmax_excess(
    pairs: list[tuple[dict[str, float], dict[str, float]]],
    vmax: dict[str, float],
) -> float:
    """Largest AC overvoltage above the bus limits *vmax* (bus name ->
    original ``vmax_pu``) over the AC-checked blocks *pairs* (LinDistFlow,
    AC voltages, as :func:`ac_all_blocks` returns them); 0 when none."""
    worst = 0.0
    for _, vpu_ac in pairs:
        for name, lim in vmax.items():
            v = vpu_ac.get(name, vpu_ac.get(name.lower()))
            if v is not None:
                worst = max(worst, v - float(lim))
    return worst


def set_vmax_margin(planning: dict[str, Any], margin: float) -> None:
    """``model_options.ldf_vmax_margin`` of *planning* (0 removes it, so
    a gtopt without the option still reads the case)."""
    mo = planning.setdefault("options", {}).setdefault("model_options", {})
    if margin > 0.0:
        mo["ldf_vmax_margin"] = round(margin, 6)
    else:
        mo.pop("ldf_vmax_margin", None)


def calibrate_vmax_margin(
    planning: dict[str, Any],
    out: Path,
    vmax: dict[str, float],
    margin: float,
    extra: float = 0.001,
    tol: float = 1e-4,
) -> tuple[float, float]:
    """One AC calibration step of the uniform LinDistFlow vmax margin:
    the AC overvoltage of the solved case in *out* above *vmax* (all
    blocks) is added to *margin* (+ *extra*).  Returns (new margin,
    excess); the margin is unchanged when the excess is within *tol*."""
    excess = ac_vmax_excess(ac_all_blocks(planning, out)["pairs"], vmax)
    if excess <= tol:
        return margin, excess
    new = margin + excess + extra
    set_vmax_margin(planning, new)
    return new, excess


def parse_vmax_margin(text: str) -> float | None:
    """``--vmax-margin``: a fixed margin [p.u.] or ``auto`` (None)."""
    if text.strip().lower() == "auto":
        return None
    value = float(text)
    if value < 0.0 or not math.isfinite(value):
        raise argparse.ArgumentTypeError(f"--vmax-margin must be >= 0 (got {text})")
    return value


#: (header, alignment) of the summary table, in row order
TABLE_COLUMNS: tuple[tuple[str, str], ...] = (
    ("Scenario", "---"),
    ("obj", "---:"),
    ("capex", "---:"),
    ("built lines", "---:"),
    ("BESS MWh", "---:"),
    ("curt %", "---:"),
    ("Vmin", "---:"),
    ("Vmax", "---:"),
    ("T/D load", "---:"),
    ("line load", "---:"),
    ("AC Vmin/Vmax (peak, export)", "---"),
    ("AC max dV", "---:"),
    ("AC Vmax (all blocks)", "---:"),
)


def _fmt(value: Any) -> str:
    """A table cell: ``-`` for a missing value or NaN."""
    if value is None or (isinstance(value, float) and math.isnan(value)):
        return "-"
    return str(value)


def _table_row(name: str, r: dict[str, Any]) -> list[str]:
    """The cells of one scenario (or the HOSTING study) of the table."""
    ncol = len(TABLE_COLUMNS)
    hosting = r.get("summary") if name == "HOSTING" else None
    if isinstance(hosting, dict) and "total_mw" in hosting:
        note = (
            f"hosting {hosting['total_mw']} MW of {hosting.get('candidate_mw', '-')}"
            f" MW candidates, {hosting.get('binding_buses', '-')} buses binding"
        )
        return [name, note] + [""] * (ncol - 2)
    if "obj" not in r:
        return [name, str(r.get("status", "-"))[:40]] + [""] * (ncol - 2)
    a = r.get("ac", {}).get("peak", {})
    e = r.get("ac", {}).get("export", {})
    ac_vmin = min((x["ac_vmin"] for x in (a, e) if "ac_vmin" in x), default=None)
    ac_vmax = max((x["ac_vmax"] for x in (a, e) if "ac_vmax" in x), default=None)
    max_dv = max((x["max_dv"] for x in (a, e) if "max_dv" in x), default=None)
    cells = [
        name,
        f"{r['obj']:,.0f}",
        f"{r.get('capex', 0):,.0f}",
        _fmt(r.get("built_lines")),
        _fmt(r.get("bess_mwh")),
        _fmt(r.get("curt_pct")),
        _fmt(r.get("vmin")),
        _fmt(r.get("vmax")),
        _fmt(r.get("xf_load")),
        _fmt(r.get("line_load")),
        f"{_fmt(ac_vmin)}/{_fmt(ac_vmax)}",
        _fmt(max_dv),
        _fmt(r.get("ac_all", {}).get("ac_vmax")),
    ]
    return cells


def summary_table(results: dict[str, dict[str, Any]]) -> str:
    """Markdown summary of *results* (``results.json``): one row per
    scenario, the HOSTING study first when present."""
    lines = [
        "| " + " | ".join(h for h, _ in TABLE_COLUMNS) + " |",
        "|" + "|".join(al for _, al in TABLE_COLUMNS) + "|",
    ]
    for name, r in results.items():
        lines.append("| " + " | ".join(_table_row(name, r)) + " |")
    return "\n".join(lines)


def main() -> int:
    ap = argparse.ArgumentParser(
        description=(__doc__ or "").split("\n\n", maxsplit=1)[0]
    )
    ap.add_argument("--feeder", choices=sorted(FEEDERS), default="123")
    ap.add_argument("--gtopt", default="gtopt")
    ap.add_argument("--out", type=Path, required=True)
    ap.add_argument(
        "--cache", type=Path, default=Path.home() / ".cache/gtopt/opendss-feeders"
    )
    ap.add_argument("--scenarios", default="")
    ap.add_argument("--commercial", type=int, default=8)
    ap.add_argument("--mip", action="store_true")
    ap.add_argument("--gtopt-args", default="", help="extra gtopt arguments")
    ap.add_argument(
        "--hosting",
        action="store_true",
        help="size PV shares on the hosting capacity of the existing grid",
    )
    ap.add_argument(
        "--tighten",
        type=int,
        default=0,
        metavar="K",
        help="up to K AC tightening re-solves (vmin and vmax, all blocks)",
    )
    ap.add_argument(
        "--vmax-margin",
        type=parse_vmax_margin,
        default=0.0,
        metavar="EPS|auto",
        help=(
            "LinDistFlow vmax margin [p.u.] (model_options.ldf_vmax_margin; "
            "default 0 = none): a fixed EPS, or 'auto' = calibrate a uniform "
            "margin from the AC overvoltage of every block, re-solving up to "
            "--margin-iters times"
        ),
    )
    ap.add_argument("--margin-iters", type=int, default=3, metavar="K")
    ap.add_argument(
        "--inscribed-polygon",
        action="store_true",
        help=(
            "model_options.mva_polygon_inscribed: the MVA polygons lie inside "
            "the circle, so the LP flows respect the MVA ratings exactly "
            "(default: circumscribed, up to 1/cos(pi/n) above)"
        ),
    )
    args = ap.parse_args()
    args.out.mkdir(parents=True, exist_ok=True)
    base = base_case(args.feeder, args.cache, args.out, args.mip)
    com = commercial_buses(base, args.commercial)
    if args.inscribed_polygon:
        base.setdefault("options", {}).setdefault("model_options", {})[
            "mva_polygon_inscribed"
        ] = True
    vmax0 = {
        str(b["name"]): float(b["vmax_pu"])
        for b in base["system"]["bus_array"]
        if "vmax_pu" in b
    }
    two_days(base, com)
    scen = scenarios(base, com)
    pick = [s for s in args.scenarios.split(",") if s] or list(scen)
    rpath = args.out / "results.json"
    results = json.loads(rpath.read_text()) if rpath.exists() else {}
    gargs = args.gtopt_args.split()
    if args.hosting:
        # hosting capacity of the EXISTING grid (no reinforcement)
        frozen = copy.deepcopy(base)
        freeze_grid(frozen, None)
        hp = hosting_case(frozen, com)
        hd = args.out / "HOSTING"
        hd.mkdir(exist_ok=True)
        (hd / "case.json").write_text(json.dumps(hp, indent=1))
        _, hstat = run_gtopt(args.gtopt, hd / "case.json", hd / "output", gargs)
        if hstat != "ok":
            raise RuntimeError(f"hosting study failed: {hstat}")
        HOSTING.update(hosting_capacity(hp, hd / "output"))
        results["HOSTING"] = {"status": "ok", "summary": dict(HOSTING)}
        print("HOSTING", json.dumps(HOSTING), flush=True)
    for name in pick:
        p = copy.deepcopy(base)
        summary = scen[name](p)
        d = args.out / name
        d.mkdir(exist_ok=True)
        case = d / "case.json"
        margin = args.vmax_margin or 0.0
        set_vmax_margin(p, margin)
        case.write_text(json.dumps(p, indent=1))
        secs, status = run_gtopt(args.gtopt, case, d / "output", gargs)
        msteps: list[list[float]] = []
        for _ in range(args.margin_iters if args.vmax_margin is None else 0):
            if status != "ok":
                break
            new, excess = calibrate_vmax_margin(p, d / "output", vmax0, margin)
            msteps.append([round(margin, 5), round(excess, 5)])
            if new == margin:
                break
            margin = new
            case.write_text(json.dumps(p, indent=1))
            dt, status = run_gtopt(args.gtopt, case, d / "output", gargs)
            secs += dt
        steps: list[list[int]] = []
        for _ in range(args.tighten if status == "ok" else 0):
            nlo, nhi = tighten_case(p, d / "output", base)
            steps.append([nlo, nhi])
            if not nlo and not nhi:
                break
            case.write_text(json.dumps(p, indent=1))
            dt, status = run_gtopt(args.gtopt, case, d / "output", gargs)
            secs += dt
            if status != "ok":
                break
        r: dict[str, Any] = {"time_s": round(secs, 1), "status": status}
        if args.tighten:
            r["tighten_steps"] = steps
        if margin or msteps:
            r["vmax_margin"] = round(margin, 5)
            r["margin_steps"] = msteps
        if status == "ok":
            r.update(metrics(json.loads(case.read_text()), d / "output"))
        r["summary"] = summary if isinstance(summary, dict) else {}
        results[name] = r
        rpath.write_text(json.dumps(results, indent=1, default=str))
        print(
            name,
            json.dumps({k: v for k, v in r.items() if k != "summary"}, default=str),
            flush=True,
        )
    print()
    print(summary_table(results))
    return 0


if __name__ == "__main__":
    sys.exit(main())
