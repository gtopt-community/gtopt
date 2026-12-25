# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""VAD study of synthetic área-típica feeders, compared with RE CNE 908.

Pipeline per representative feeder (:func:`run_feeder`):

1. :func:`build_case` -- the synthetic feeder (:mod:`.atd_feeders`)
   converted to a LinDistFlow planning (:mod:`.convert`), with the VAD
   candidates of :func:`.expansion.add_vad_candidates` re-priced from the
   ATD catalogue: heavier conductors as replacement alternatives of every
   section (incremental conductor cost), transformer upgrade modules
   (next standard size), switched capacitors and line regulators;
   demand grown to the dimensioning year and hard; NTD voltage bands
   (MV on MV buses, LV on LV buses); optional typical day;
2. LP relaxation -> safe shortlist (:func:`.expansion.feasible_shortlist`)
   -> MIP -> AC check (OpenDSS, :mod:`gtopt2opendss`) at the peak block;
3. :func:`feeder_result` -- VNR of the plan (base design + built
   upgrades) by component, annual losses, MIP objective.

:func:`aggregate` scales the K feeders to the ATD with their weights and
:func:`compare` sets the result beside the RE 908 numbers.  The CLI
(``opendss2gtopt-atd``) drives fetch / params / build / run / compare.
"""

from __future__ import annotations

import argparse
import copy
import csv
import json
import logging
import os
import shlex
import subprocess
import sys
import time
from collections.abc import Callable
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any

from gtopt_shared import output_reader
from gtopt_shared.gtopt_binary import require_gtopt_binary
from gtopt_shared.check_options import parse_args_checked

from . import atd_bench, atd_data, atd_vad
from .atd_feeders import (
    TX_SIZES_KVA,
    FeederSpec,
    build_feeder,
    feeder_specs,
    next_section,
)
from .atd_params import (
    CLP_PER_USD_DEC2019,
    ATDParams,
    _anexo5_path,
    conductor_amps,
    conductor_cost_km,
    conductor_r_x,
    derive_params,
    reference_results,
    transformer_cost,
)
from .convert import build_planning
from .dss_parser import DssParser
from .expansion import (
    _add_regulators,
    _distances,
    add_vad_candidates,
    crf,
    item,
    feasible_shortlist,
    load_vad_params,
)
from .network import build_network


def tighten_vmin(*args: Any, **kw: Any) -> dict[str, float]:
    """:func:`gtopt2opendss.tighten.tighten_vmin` (imported lazily)."""
    from gtopt2opendss.tighten import tighten_vmin as _t  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    return _t(*args, **kw)


log = logging.getLogger(__name__)

#: NTD voltage bands: MV +/-6 % (high / medium density) or +/-8 % (lower
#: densities); LV +/-7.5 % or +/-10 % (NTD de Calidad de Servicio para
#: Sistemas de Distribución, art. 3-? ; see docs).
BANDS = {"dense": (0.06, 0.075), "rural": (0.08, 0.10)}

#: VAD lives [years] (consultant reports, Cuadro 3-10).
LIFE_CIVIL, LIFE_CONDUCTOR, LIFE_EQUIPMENT = 50.0, 40.0, 30.0


@dataclass
class StudyOptions:  # pylint: disable=too-many-instance-attributes
    """Options of one ATD study."""

    k: int = 3
    spread: float = 0.5
    seed: int = 1
    growth: float = 1.3
    upgrade_steps: int = 2
    regulators: int = 2
    capacitors: int = 3
    typical_day: bool = True
    peak_blocks: int = 8
    loss_segments: int = 8
    #: AC re-solves: buses whose OpenDSS voltage is below their band by
    #: more than ``ac_tol`` get ``vmin_pu`` raised by the LinDistFlow-AC
    #: gap (:func:`gtopt2opendss.tighten.tighten_vmin`) and the MIP is
    #: solved again, at most ``ac_iters`` times
    ac_iters: int = 3
    ac_tol: float = 0.002
    tx_sizing: str = "peak"
    typical_blocks: int = 6
    feeder_mw: float = 6.0
    max_km_feeder: float = 120.0
    max_mw_feeder: float = 7.0
    max_mv_sections: int = 60
    max_tx_groups: int = 30
    source_pu: float = 1.02
    calibration: str = "sec"
    threshold: float = 0.05
    mip_gap: float = 0.01
    threads: int = 4
    solver: str = "cplex"
    #: civil / equipment / SD unit costs: ``"sec"`` (reference company's
    #: SEC inventory) or ``"modelo"`` (empresa modelo, Cuadro 3-9)
    unit_cost_source: str = "sec"
    #: MT three-phase share override (None: SEC lengths)
    mt_3ph_share: float | None = None


# --------------------------------------------------------------------------
# case construction
# --------------------------------------------------------------------------
def _usd(clp: float) -> float:
    return clp / CLP_PER_USD_DEC2019


def _bus_names(planning: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {str(b["name"]).lower(): b for b in planning["system"]["bus_array"]}


def _groups(n: int, k: int) -> list[list[int]]:
    """Split ``range(n)`` into *k* consecutive groups of near-equal size."""
    k = max(1, min(k, n))
    return [list(range(i * n // k, (i + 1) * n // k)) for i in range(k)]


def set_time_blocks(
    planning: dict[str, Any],
    *,
    peak_blocks: int = 8,
    typical_blocks: int = 6,
    typical_ratio: float = 0.8,
    typical_days: float = 364.0,
) -> None:
    """Re-block a 24-hour peak-day *planning*.

    The peak day keeps *peak_blocks* blocks (each the MAX of its hours,
    so the design peak is kept); with *typical_blocks* > 0 a typical day
    follows, *typical_blocks* blocks of the hourly MEAN times
    *typical_ratio*, each lasting its hours x *typical_days*.  With a
    typical day the stage spans a year (8,760 h), so annual costs and
    energy losses enter at their full weight; without one the objective
    is per peak day.
    """
    sim = planning["simulation"]
    n = len(sim["block_array"])
    pk = _groups(n, peak_blocks)
    ty = _groups(n, typical_blocks) if typical_blocks > 0 else []
    blocks = [{"uid": i + 1, "duration": float(len(g))} for i, g in enumerate(pk)]
    blocks += [
        {"uid": len(pk) + i + 1, "duration": float(len(g)) * typical_days}
        for i, g in enumerate(ty)
    ]
    sim["block_array"] = blocks
    for st in sim["stage_array"]:
        st["first_block"] = 0
        st["count_block"] = len(blocks)
    for d in planning["system"].get("demand_array", []):
        lmax = d.get("lmax")
        if not (isinstance(lmax, list) and lmax and isinstance(lmax[0], list)):
            continue
        rows = []
        for row in lmax:
            new = [max(row[h] for h in g) for g in pk]
            new += [typical_ratio * sum(row[h] for h in g) / len(g) for g in ty]
            rows.append([round(v, 9) for v in new])
        d["lmax"] = rows


def _reprice_lines(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    manifest: dict[str, Any],
    costs: dict[str, Any],
    steps: int,
) -> None:
    """Re-price the ``<name>_rc`` replacement candidates written by
    :func:`.expansion.add_vad_candidates` from the conductor catalogue and
    add the further size steps."""
    lines = planning["system"]["line_array"]
    by_name = {str(ln["name"]): ln for ln in lines}
    out: list[dict[str, Any]] = []
    for ln in lines:
        name = str(ln["name"])
        if not name.endswith("_rc"):
            out.append(ln)
            continue
        base_name = name[:-3]
        sec = manifest["sections"].get(base_name)
        base = by_name.get(base_name)
        if sec is None or base is None:
            continue
        cls, s0 = sec["cls"], int(sec["section"])
        r0, _ = conductor_r_x(cls, s0)
        rating0 = float(base.get("tmax_ab") or 0.0)
        for st in range(1, steps + 1):
            s1 = next_section(cls, s0, st)
            if s1 is None:
                break
            r1, _ = conductor_r_x(cls, s1)
            k_amp = conductor_amps(cls, s1) / conductor_amps(cls, s0)
            dcost = (
                (conductor_cost_km(costs, cls, s1) - conductor_cost_km(costs, cls, s0))
                * sec["km"]
                * sec["units"]
                * sec["wires"]
            )
            new_rating = rating0 * k_amp
            cand = dict(ln)
            cand["name"] = f"{base_name}_c{s1}"
            cand["resistance"] = round(float(base["resistance"]) * r1 / r0, 9)
            cand["reactance"] = base["reactance"]
            cand["expcap"] = round(new_rating, 6)
            unit = _usd(max(dcost, 0.0)) / max(new_rating, 1e-9)
            cand["overnight_capcost"] = round(unit, 6)
            cand["fixed_om_cost"] = round(unit * _coym(planning), 6)
            cand["economic_life"] = LIFE_CONDUCTOR
            cand["section"] = s1  # bookkeeping, removed before writing
            out.append(cand)
    for i, ln in enumerate(out, start=1):
        ln["uid"] = i
    planning["system"]["line_array"] = out


def _coym(planning: dict[str, Any]) -> float:
    return float(planning.get("_coym", 0.0))


def _reprice_transformers(
    planning: dict[str, Any], manifest: dict[str, Any], costs: dict[str, Any]
) -> None:
    """MV/LV transformer groups: one upgrade module to the next standard
    size at its incremental cost; the substation-level module of
    :func:`.expansion.add_vad_candidates` is dropped."""
    for ln in planning["system"]["line_array"]:
        name = str(ln["name"])
        grp = manifest["groups"].get(name)
        if grp is None:
            continue
        size = int(grp["kva"])
        bigger = [s for s in TX_SIZES_KVA if s > size]
        if not bigger:
            for k in (
                "expcap",
                "expmod",
                "integer_expmod",
                "overnight_capcost",
                "fixed_om_cost",
                "economic_life",
            ):
                ln.pop(k, None)
            continue
        nxt = bigger[0]
        m = float(grp["units"])
        dmva = (nxt - size) * m / 1000.0
        dcost = (transformer_cost(costs, nxt) - transformer_cost(costs, size)) * m
        unit = _usd(max(dcost, 0.0)) / dmva
        ln["capacity"] = round(size * m / 1000.0, 9)
        ln["expcap"] = round(dmva, 9)
        ln["expmod"] = 1
        ln["overnight_capcost"] = round(unit, 6)
        ln["fixed_om_cost"] = round(unit * _coym(planning), 6)
        ln["economic_life"] = LIFE_EQUIPMENT


def _mv_path(planning: dict[str, Any], mv: set[str]) -> list[tuple[str, float]]:
    """(line, distance) from the slack to the MV bus farthest in series
    resistance (MV lines only)."""
    dist, via = _distances(planning)
    end = max((b for b in dist if b.lower() in mv), key=lambda k: dist[k])
    by_name = {str(ln["name"]): ln for ln in planning["system"]["line_array"]}
    path: list[tuple[str, float]] = []
    bus = end
    while bus in via:
        name = via[bus]
        path.append((name, dist[bus]))
        ln = by_name[name]
        bus = str(ln["bus_a"]) if str(ln["bus_b"]) == bus else str(ln["bus_b"])
    path.reverse()
    return path


def add_mv_devices(
    planning: dict[str, Any],
    manifest: dict[str, Any],
    vp: dict[str, Any],
    regulators: int,
    capacitors: int,
    *,
    capacitor_mvar: float = 0.3,
    capacitor_modules: int = 4,
) -> None:
    """Line regulators on the MV path to the farthest MV bus and switched
    capacitor banks at the *capacitors* farthest MV buses (the generic
    placement of :mod:`.expansion` would pick LV buses)."""
    mv = {b.lower() for b in manifest["mv_buses"]}
    coym = float(vp["coym_pct"])
    life = float(vp["lives"]["electromechanical_equipment_yr"])
    if regulators > 0:
        path = [(n, d) for n, d in _mv_path(planning, mv) if n in manifest["sections"]]
        _add_regulators(
            planning,
            path,
            regulators,
            item(vp, "line_voltage_regulator_12kv"),
            life,
            coym,
            integer=True,
            discrete=True,
        )
    if capacitors > 0:
        dist, _ = _distances(planning)
        far = sorted((b for b in dist if b.lower() in mv), key=lambda k: -dist[k])
        caps = planning["system"].setdefault("capacitor_array", [])
        rate = float(planning["simulation"].get("annual_discount_rate", 0.06))
        usd_mvar = item(vp, "capacitor_bank_3ph_300kvar") / 0.3
        for bname in far[:capacitors]:
            caps.append(
                {
                    "uid": len(caps) + 1,
                    "name": f"cap_{bname}",
                    "bus": bname,
                    "q_step": capacitor_mvar,
                    "switched": True,
                    "integer_steps": True,
                    "capacity": 0.0,
                    "expcap": capacitor_mvar,
                    "expmod": capacitor_modules,
                    "annual_capcost": round(usd_mvar * (crf(rate, life) + coym), 6),
                    "integer_expmod": True,
                }
            )


def build_case(  # pylint: disable=too-many-locals
    spec: FeederSpec,
    costs: dict[str, Any],
    opts: StudyOptions,
    *,
    typical_ratio: float = 0.8,
    vad_params: dict[str, Any] | None = None,
) -> tuple[dict[str, Any], dict[str, Any], str]:
    """(planning, manifest, dss script) of the VAD study of *spec*."""
    script, manifest = build_feeder(
        spec, costs, seed=opts.seed, growth=opts.growth, source_pu=opts.source_pu
    )
    net = build_network(DssParser().parse_text(script))
    # no DER in the synthetic feeders: the substation only imports (no
    # export sink), as in the VAD study runs of the 2020-24 comparison
    planning = build_planning(
        net,
        name=spec.name,
        network_model="lindistflow",
        time_mode="daily",
        export_cap=0.0,
    )
    vp = vad_params or load_vad_params()
    band_mv, band_lv = BANDS["dense" if spec.layout == "grid" else "rural"]
    add_vad_candidates(
        planning,
        net,
        params=vp,
        growth=opts.growth,
        voltage_band=band_mv,
        integer=True,
        line_candidates="replace",
        regulators=0,
        capacitors=0,
        serve_all=True,
    )
    planning["_coym"] = float(vp["coym_pct"])
    planning["system"].pop("battery_array", None)
    _reprice_lines(planning, manifest, costs, opts.upgrade_steps)
    _reprice_transformers(planning, manifest, costs)
    planning.pop("_coym", None)
    add_mv_devices(planning, manifest, vp, opts.regulators, opts.capacitors)
    lv = {b.lower() for b in manifest["lv_buses"]}
    for name, bus in _bus_names(planning).items():
        if name in lv:
            bus["vmin_pu"] = round(1.0 - band_lv, 6)
            bus["vmax_pu"] = round(1.0 + band_lv, 6)
    planning["options"].setdefault("model_options", {})["loss_segments"] = (
        opts.loss_segments
    )
    set_time_blocks(
        planning,
        peak_blocks=opts.peak_blocks,
        typical_blocks=opts.typical_blocks if opts.typical_day else 0,
        typical_ratio=typical_ratio,
    )
    for ln in planning["system"]["line_array"]:
        ln.pop("section", None)
    return planning, manifest, script


# --------------------------------------------------------------------------
# solving
# --------------------------------------------------------------------------
@dataclass
class RunResult:
    """Outcome of one gtopt run."""

    ok: bool
    seconds: float
    objective: float | None
    out_dir: Path


#: LP algorithm of the LP (relaxation) stage.  Dual simplex is the fastest
#: on the área-típica LPs: CPLEX 22.1 on atd1_f1 (72 k rows, 8 threads)
#: dual + dual presolve 1534 ticks / 1.8 s, dual 1854 / 2.4 s, automatic
#: 1864 / 3.1 s, barrier + crossover (the gtopt default) 2718 / 3.1 s,
#: primal 5769; HiGHS runs dual simplex too (IPM 15 s vs 10 s).
LP_STAGE_ALGORITHM = "dual"

#: CPLEX parameter file of the LP stage: presolve on the dual
#: (``Preprocessing_Dual 1``, -17 % ticks with dual simplex above; gtopt
#: never writes this key, so the file sets it).  CPLEX only: HiGHS's
#: ``simplex_dualize_strategy = 1`` doubles the time on the same LP.
LP_STAGE_CPLEX_PRM = (
    "CPLEX Parameter File Version 22.1.1.0\n"
    "CPXPARAM_Preprocessing_Dual                      1\n"
)


class GtoptRunner:  # pylint: disable=too-few-public-methods
    """Runs the gtopt binary on a planning JSON (no time limit)."""

    def __init__(
        self,
        binary: str,
        solver: str = "cplex",
        threads: int = 4,
        prefix: list[str] | None = None,
    ) -> None:
        self.binary = binary
        self.prefix = list(prefix or [])
        self.solver = solver
        self.threads = threads

    def __call__(
        self,
        planning: dict[str, Any],
        work: Path,
        *,
        lp: bool = False,
        gap: float = 0.01,
    ) -> RunResult:
        work.mkdir(parents=True, exist_ok=True)
        case = work / "case.json"
        pl = copy.deepcopy(planning)
        pl["options"]["output_format"] = "csv"
        if lp:
            so = pl["options"].setdefault("solver_options", {})
            so.setdefault("algorithm", LP_STAGE_ALGORITHM)
            if self.solver == "cplex" and "param_file" not in so:
                prm = work / "solvers" / "cplex.prm"
                prm.parent.mkdir(parents=True, exist_ok=True)
                prm.write_text(LP_STAGE_CPLEX_PRM, encoding="utf-8")
                so["param_file"] = str(prm.resolve())
        case.write_text(json.dumps(pl), encoding="utf-8")
        out = work / "out"
        cmd = [
            *self.prefix,
            self.binary,
            str(case),
            "-d",
            str(out),
            "--solver",
            self.solver,
            "--set",
            f"solver_options.threads={self.threads}",
        ]
        if lp:
            cmd.append("--no-mip")
        else:
            cmd += ["--set", f"solver_options.mip_gap={gap}"]
        t0 = time.time()
        with open(work / "log.txt", "w", encoding="utf-8") as fh:
            proc = subprocess.run(cmd, stdout=fh, stderr=subprocess.STDOUT, check=False)  # noqa: S603
        dt = time.time() - t0
        obj = read_objective(out)
        return RunResult(
            ok=proc.returncode == 0 and obj is not None,
            seconds=dt,
            objective=obj,
            out_dir=out,
        )


def read_objective(out_dir: Path) -> float | None:
    """Objective value from ``solution.csv`` (None when missing or not
    optimal)."""
    path = out_dir / "solution.csv"
    if not path.is_file():
        return None
    with open(path, encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        return None
    row = rows[0]
    status = str(row.get("status", "0")).strip()
    if status not in ("0", "optimal", "Optimal", "1"):
        return None
    for key in ("obj_value", "objective", "obj"):
        if key in row and row[key] not in ("", None):
            return float(row[key])
    return None


def read_long(
    out_dir: Path, cls: str, field: str
) -> dict[int, list[tuple[int, float]]]:
    """``(block, value)`` rows by element uid of the gtopt output stream
    ``<cls>/<field>`` of @p out_dir (every ``output_partition`` / format
    layout, through :mod:`gtopt_shared.output_reader`); missing output ->
    empty."""
    out: dict[int, list[tuple[int, float]]] = {}
    df = output_reader.read_stream_pandas(out_dir, f"{cls}/{field}")
    if df is None:
        return out
    for uid, block, value in zip(df["uid"], df["block"], df["value"], strict=True):
        out.setdefault(int(uid), []).append((int(block), float(value)))
    return out


def built_fractions(planning: dict[str, Any], out_dir: Path) -> dict[str, float]:
    """Installed share of every expansion element: candidates (capacity
    0) as ``capainst / (expcap expmod)``, expandable transformers as
    ``(capainst - capacity) / (expcap expmod)``."""
    out: dict[str, float] = {}
    for cls, arr in (("Line", "line_array"), ("Capacitor", "capacitor_array")):
        inst = read_long(out_dir, cls, "capainst_sol")
        for e in planning["system"].get(arr, []):
            if "expcap" not in e:
                continue
            full = float(e["expcap"]) * float(e.get("expmod", 1) or 1)
            base = float(e.get("capacity", 0.0) or 0.0)
            rows = inst.get(int(e["uid"]))
            val = max(v for _, v in rows) if rows else base
            out[str(e["name"])] = (val - base) / full if full > 0 else 0.0
    return out


def energy_losses(planning: dict[str, Any], out_dir: Path) -> dict[str, float]:
    """Energy injected and lost [MWh over the stage: a year with the
    typical day, else the peak day] from the source generation minus the
    served demand."""
    dur = {
        i + 1: float(b["duration"])
        for i, b in enumerate(planning["simulation"]["block_array"])
    }

    def total(cls: str, field: str) -> float:
        return sum(
            v * dur.get(b, 0.0)
            for rows in read_long(out_dir, cls, field).values()
            for b, v in rows
        )

    gen = total("Generator", "generation_sol")
    load = total("Demand", "load_sol")
    return {"injected_mwh": gen, "served_mwh": load, "losses_mwh": gen - load}


def line_class(name: str, manifest: dict[str, Any]) -> str:
    """Loss class of a line of the case: ``MT`` (MV section or its
    replacement alternative), ``SD`` (MV/LV transformer group), ``BT``
    (LV section) or ``other`` (regulators, source)."""
    if name in manifest.get("groups", {}):
        return "SD"
    base = name.rsplit("_c", 1)[0] if "_c" in name else name
    sec = manifest.get("sections", {}).get(base)
    if sec is None:
        return "other"
    return "MT" if str(sec["cls"]).startswith("MT") else "BT"


def losses_by_class(
    planning: dict[str, Any], manifest: dict[str, Any], out_dir: Path
) -> dict[str, float]:
    """Series losses [MWh over the stage] by :func:`line_class`, from the
    per-line ``Line/loss_sol`` output (missing output -> zeros)."""
    dur = {
        i + 1: float(b["duration"])
        for i, b in enumerate(planning["simulation"]["block_array"])
    }
    names = {int(ln["uid"]): str(ln["name"]) for ln in planning["system"]["line_array"]}
    out = dict.fromkeys(("MT", "SD", "BT", "other"), 0.0)
    for uid, rows in read_long(out_dir, "Line", "loss_sol").items():
        cls = line_class(names.get(uid, ""), manifest)
        out[cls] += sum(v * dur.get(b, 0.0) for b, v in rows)
    return {f"losses_{k.lower()}_mwh": v for k, v in out.items()}


def ac_check(planning: dict[str, Any], out_dir: Path) -> dict[str, Any]:
    """OpenDSS AC power flow of the solved plan at the peak block: min
    voltage and the largest LinDistFlow-vs-AC gap."""
    from gtopt2opendss import ac  # noqa: PLC0415  # pylint: disable=import-outside-toplevel
    from gtopt2opendss.convert import planning_to_dss, read_dispatch  # noqa: PLC0415  # pylint: disable=import-outside-toplevel
    from gtopt2opendss.main import gtopt_vsq  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    loads = [
        sum(row[b] for d in planning["system"]["demand_array"] for row in d["lmax"][:1])
        for b in range(len(planning["simulation"]["block_array"]))
    ]
    block = max(range(len(loads)), key=lambda b: loads[b])
    dispatch = read_dispatch(planning, out_dir, block)
    script = planning_to_dss(planning, block=block, dispatch=dispatch)
    sol = ac.solve_text(script)
    vpu_ldf = ac.vpu_from_vsq(gtopt_vsq(planning, out_dir, block))
    cmp = ac.compare_voltages(vpu_ldf, sol) if vpu_ldf else None
    return {
        "converged": sol.converged,
        "block": block + 1,
        "vmin_ac": min(sol.vpu_min.values()),
        "max_dv": cmp.max_abs_dv if cmp else None,
        "losses_kw_ac": sol.losses_kw,
        "_vpu_ldf": vpu_ldf,
        "_vpu_ac": sol.vpu_min,
    }


def ac_violations(
    planning: dict[str, Any],
    vpu_ac: dict[str, float],
    base_vmin: dict[str, float],
    tol: float,
) -> list[str]:
    """Buses whose AC voltage is below their original ``vmin_pu`` by
    more than *tol*."""
    out = []
    for bus in planning["system"]["bus_array"]:
        name = str(bus["name"])
        v = vpu_ac.get(name, vpu_ac.get(name.lower()))
        if name in base_vmin and v is not None and v < base_vmin[name] - tol:
            out.append(name)
    return out


def feeder_result(
    planning: dict[str, Any],
    manifest: dict[str, Any],
    costs: dict[str, Any],
    fractions: dict[str, float],
    *,
    usd_per_mvar: float | None = None,
) -> dict[str, Any]:
    """VNR [CLP] of the plan by component: the base design plus the
    built upgrades (replaced conductors at their new size, transformer
    modules, capacitors and regulators at their gtopt capex)."""
    vnr = {k: v for k, v in manifest["base_vnr_clp"].items() if k != "total"}
    devices = 0.0
    lines = {str(ln["name"]): ln for ln in planning["system"]["line_array"]}
    for name, frac in fractions.items():
        if frac < 0.5 and name not in manifest["groups"]:
            continue
        ln = lines.get(name)
        if name in manifest["groups"] and ln is not None and frac > 1e-6:
            grp = manifest["groups"][name]
            mva = float(ln["expcap"]) * float(ln.get("expmod", 1) or 1) * frac
            vnr["SD"] += mva * float(ln["overnight_capcost"]) * CLP_PER_USD_DEC2019
            del grp
            continue
        if ln is not None and "_c" in name and "replaces" in ln:
            base = name.rsplit("_c", 1)[0]
            sec = manifest["sections"].get(base)
            if sec is not None:
                s1 = int(name.rsplit("_c", 1)[1])
                d = (
                    (
                        conductor_cost_km(costs, sec["cls"], s1)
                        - conductor_cost_km(costs, sec["cls"], sec["section"])
                    )
                    * sec["km"]
                    * sec["units"]
                    * sec["wires"]
                )
                vnr[sec["cls"]] += max(d, 0.0)
                continue
        if ln is not None:  # regulator
            devices += (
                float(ln["overnight_capcost"])
                * float(ln["expcap"])
                * CLP_PER_USD_DEC2019
            )
    for cap in planning["system"].get("capacitor_array", []):
        frac = fractions.get(str(cap["name"]), 0.0)
        if frac > 1e-6:
            mvar = float(cap["expcap"]) * float(cap.get("expmod", 1)) * frac
            per_mvar = usd_per_mvar if usd_per_mvar is not None else _cap_usd_per_mvar()
            devices += mvar * per_mvar * CLP_PER_USD_DEC2019
    vnr["MT-devices"] = devices
    vnr["total"] = sum(vnr.values())
    return {"vnr_clp": vnr}


def _cap_usd_per_mvar() -> float:
    return item(load_vad_params(), "capacitor_bank_3ph_300kvar") / 0.3


def run_feeder(  # pylint: disable=too-many-locals
    spec: FeederSpec,
    costs: dict[str, Any],
    opts: StudyOptions,
    runner: Callable[..., RunResult],
    work: Path,
    *,
    typical_ratio: float = 0.8,
    ac: bool = True,
) -> dict[str, Any]:
    """LP -> safe shortlist -> MIP -> AC check of one feeder."""
    planning, manifest, script = build_case(
        spec, costs, opts, typical_ratio=typical_ratio
    )
    work.mkdir(parents=True, exist_ok=True)
    (work / "feeder.dss").write_text(script, encoding="utf-8")
    (work / "manifest.json").write_text(
        json.dumps(manifest, indent=1), encoding="utf-8"
    )
    res: dict[str, Any] = {
        "feeder": spec.name,
        "weight": spec.weight,
        "spec": asdict(spec),
    }
    res["n_buses"] = len(planning["system"]["bus_array"])
    res["n_lines"] = len(planning["system"]["line_array"])
    lp = runner(planning, work / "lp", lp=True)
    res["lp"] = {"ok": lp.ok, "seconds": lp.seconds, "objective": lp.objective}
    if not lp.ok:
        return res
    fr = built_fractions(planning, lp.out_dir)

    def feasible(pl: dict[str, Any]) -> bool:
        return runner(pl, work / "allbuilt", lp=True).ok

    short, dropped, hops = feasible_shortlist(
        planning, fr, feasible, threshold=opts.threshold, keep_reactive=True
    )
    res["shortlist"] = {"dropped": len(dropped), "hops": hops}
    base_vmin = {
        str(b["name"]): float(b["vmin_pu"])
        for b in short["system"]["bus_array"]
        if b.get("vmin_pu") is not None
    }
    for it in range(opts.ac_iters + 1):
        mip = runner(
            short, work / ("mip" if it == 0 else f"mip{it}"), lp=False, gap=opts.mip_gap
        )
        res["mip"] = {"ok": mip.ok, "seconds": mip.seconds, "objective": mip.objective}
        if not mip.ok:
            return res
        if not ac:
            break
        try:
            info = ac_check(short, mip.out_dir)
        except (ImportError, ValueError, RuntimeError) as exc:  # pragma: no cover - env
            res["ac"] = {"error": str(exc)}
            break
        vpu_ldf, vpu_ac = info.pop("_vpu_ldf"), info.pop("_vpu_ac")
        viol = ac_violations(short, vpu_ac, base_vmin, opts.ac_tol)
        res["ac"] = dict(info, iterations=it, violations=len(viol))
        if not viol or it == opts.ac_iters:
            break
        tighten_vmin(short, vpu_ldf, vpu_ac, base_vmin=base_vmin, extra=opts.ac_tol)
    frac = built_fractions(short, mip.out_dir)
    res["built"] = {k: round(v, 4) for k, v in frac.items() if v > 1e-4}
    res.update(feeder_result(short, manifest, costs, frac))
    res["base_vnr_clp"] = manifest["base_vnr_clp"]
    res["energy"] = energy_losses(short, mip.out_dir)
    res["energy"].update(losses_by_class(short, manifest, mip.out_dir))
    (work / "result.json").write_text(
        json.dumps(res, indent=1, default=str), encoding="utf-8"
    )
    return res


# --------------------------------------------------------------------------
# aggregation and comparison
# --------------------------------------------------------------------------
def aggregate(p: ATDParams, results: list[dict[str, Any]]) -> dict[str, Any]:
    """Scale the feeder results to the whole ATD (weights = feeders each
    representative stands for)."""
    keys = ("MT-A", "MT-S", "MT-devices", "SD", "BT-A", "BT-S", "total")
    vnr = dict.fromkeys(keys, 0.0)
    base = dict.fromkeys(keys, 0.0)
    inj = loss = 0.0
    split = dict.fromkeys(("mt", "sd", "bt", "other"), 0.0)
    solved = [r for r in results if "vnr_clp" in r]
    for r in solved:
        w = float(r["weight"])
        for k in keys:
            vnr[k] += w * float(r["vnr_clp"].get(k, 0.0))
            base[k] += w * float(r["base_vnr_clp"].get(k, 0.0))
        e = r.get("energy", {})
        inj += w * float(e.get("injected_mwh", 0.0))
        loss += w * float(e.get("losses_mwh", 0.0))
        for k in split:
            split[k] += w * float(e.get(f"losses_{k}_mwh", 0.0))
    # unsolved feeders: scale the solved ones up to the full weight
    w_all = sum(float(r["weight"]) for r in results)
    w_ok = sum(float(r["weight"]) for r in solved)
    scale = w_all / w_ok if w_ok > 0 else 0.0
    for d in (vnr, base):
        for k in d:
            d[k] *= scale
    km = p.km_mt + p.km_bt
    return {
        "atd": p.atd,
        "solved": f"{len(solved)}/{len(results)}",
        "vnr_clp": vnr,
        "base_vnr_clp": base,
        "vnr_per_km_clp": vnr["total"] / max(km, 1e-9),
        "vnr_per_customer_clp": vnr["total"] / max(p.customers, 1.0),
        "vnr_per_kw_clp": vnr["total"] / max(p.kw_at, 1.0),
        "loss_pct": 100.0 * loss / inj if inj > 0 else None,
        "loss_split_pct": (
            {k: 100.0 * v / inj for k, v in split.items()}
            if inj > 0 and any(split.values())
            else None
        ),
        "annuity_clp": annual_cost(vnr),
    }


def annual_cost(vnr: dict[str, float], rate: float = 0.06) -> float:
    """aVNR [CLP/yr] at *rate*: transformers and devices over 30 years,
    the rest split 60 / 40 between civil works (50 yr) and conductors (40
    yr) -- a rough mix (ASSUMPTION) for the comparison only."""
    eq = vnr.get("SD", 0.0) + vnr.get("MT-devices", 0.0)
    rest = vnr.get("total", 0.0) - eq
    return (
        eq * crf(rate, LIFE_EQUIPMENT)
        + 0.6 * rest * crf(rate, LIFE_CIVIL)
        + 0.4 * rest * crf(rate, LIFE_CONDUCTOR)
    )


def compare(p: ATDParams, agg: dict[str, Any], ref: dict[str, Any]) -> dict[str, Any]:
    """Synthetic-study figures beside RE 908 for ATD *p*."""
    r = ref["re908_vnr"]
    a5 = ref["anexo5"]["network"]
    re_total = float(r["total"])
    re_at = float(r["AT-A"]) + float(r["AT-S"])
    re_sd = float(r["SD-A"]) + float(r["SD-S"]) + float(r["SD-O"])
    re_bt = float(r["BT-A"]) + float(r["BT-S"])
    ntd = sum(float(v.get("vnr_ntd", 0.0)) for v in a5.values())
    avnr = sum(float(v.get("avnr", 0.0)) for v in a5.values())
    coym = sum(float(v.get("coym", 0.0)) for v in a5.values())
    v = agg["vnr_clp"]
    bal = ref["balance"]
    loss_ref = (
        bal.get("at_losses", {}).get("energy_mwh", 0.0)
        + bal.get("bt_losses", {}).get("energy_mwh", 0.0)
    ) / max(bal["at_input"]["energy_mwh"], 1e-9)
    km = p.km_mt + p.km_bt
    modelo_km = sum(
        float(ref["modelo"][k]["qty"])
        for k in ("AT-A-km", "AT-S-km", "BT-A-km", "BT-S-km")
    )
    return {
        "atd": p.atd,
        "company": p.company,
        "synthetic": {
            "vnr_total": v["total"],
            "vnr_at": v["MT-A"] + v["MT-S"] + v["MT-devices"],
            "vnr_sd": v["SD"],
            "vnr_bt": v["BT-A"] + v["BT-S"],
            "vnr_per_km": agg["vnr_per_km_clp"],
            "vnr_per_customer": agg["vnr_per_customer_clp"],
            "vnr_per_kw": agg["vnr_per_kw_clp"],
            "loss_pct": agg["loss_pct"],
            "km": km,
            "avnr": agg["annuity_clp"],
            "loss_split_pct": agg.get("loss_split_pct"),
        },
        "re908": {
            "vnr_total": re_total,
            "vnr_at": re_at,
            "vnr_sd": re_sd,
            "vnr_bt": re_bt,
            "vnr_ntd": ntd,
            "vnr_per_km": re_total / max(modelo_km, 1e-9),
            "vnr_per_customer": re_total / max(p.customers, 1.0),
            "vnr_per_kw": re_total / max(p.kw_at, 1.0),
            "loss_pct": 100.0 * loss_ref,
            "km": modelo_km,
            "avnr": avnr,
            "coym": coym,
            "vad": ref["re908_vad"],
        },
        "ratio_total": v["total"] / max(re_total, 1.0),
    }


# --------------------------------------------------------------------------
# CLI
# --------------------------------------------------------------------------
def _params_for(
    atds: list[int], paths: dict[str, Path], opts: StudyOptions
) -> list[ATDParams]:
    cache: dict[str, Any] = {}
    return [
        derive_params(
            a,
            paths,
            calibration=opts.calibration,
            cache=cache,
            feeder_mw=opts.feeder_mw,
            unit_cost_source=opts.unit_cost_source,
            mt_3ph_share=opts.mt_3ph_share,
        )
        for a in atds
    ]


_SCALED = ("km_mt", "n_tx", "customers_bt", "kw_bt", "km_bt", "customers_mv", "kw_mv")


def specs_for(p: ATDParams, opts: StudyOptions) -> list[FeederSpec]:
    """Representative feeders of *p* under *opts*.  A representative
    longer than ``max_km_feeder`` or with a design peak (grown) above
    ``max_mw_feeder`` is shrunk to the limit and its weight raised in
    proportion, so the ATD totals are kept (a model company would split
    such feeders)."""
    specs = feeder_specs(
        p,
        k=opts.k,
        spread=opts.spread,
        feeder_mw=opts.feeder_mw,
        max_mv_sections=opts.max_mv_sections,
        max_tx_groups=opts.max_tx_groups,
        tx_sizing=opts.tx_sizing,
    )
    for s in specs:
        mw = opts.growth * (s.kw_bt + s.kw_mv) / 1000.0
        f = min(
            1.0,
            opts.max_km_feeder / max(s.km_mt, 1e-9),
            opts.max_mw_feeder / max(mw, 1e-9),
        )
        if f < 1.0:
            for attr in _SCALED:
                setattr(s, attr, getattr(s, attr) * f)
            s.weight /= f
    return specs


def params_table(params: list[ATDParams]) -> str:
    """Markdown table of the per-ATD design parameters."""
    head = (
        "| ATD | Company | Customers | Cust/km | kW/cust (LV) | MT kW [MW] | MT km | "
        "MT ug % | MT 3ph % | LV km | LV ug % | Tx | kVA/tx | Cust/tx | LF MT | "
        "Loss MT/LV % | kV |"
    )
    sep = "|" + "---|" * 17
    rows = [head, sep]
    for p in params:
        rows.append(
            f"| {p.atd} | {p.company} | {p.customers:,.0f} | {p.customers_per_km:.1f} | "
            f"{p.kw_per_customer_bt:.2f} | {p.kw_at / 1000:,.1f} | {p.km_mt:,.0f} | "
            f"{100 * p.mt_underground_share:.1f} | {100 * p.mt_3ph_share:.0f} | {p.km_bt:,.0f} | "
            f"{100 * p.bt_underground_share:.1f} | {p.n_transformers:,.0f} | {p.avg_tx_kva:.0f} | "
            f"{p.customers_per_tx:.1f} | {p.lf_at:.2f} | {p.loss_at_pct:.1f}/{p.loss_bt_pct:.1f} | "
            f"{p.kv:g} |"
        )
    return "\n".join(rows)


def comparison_table(rows: list[dict[str, Any]]) -> str:
    """Markdown table synthetic vs RE 908 (MCLP of Dec 2019)."""
    out = [
        "| ATD | VNR synth [bn CLP] | VNR RE 908 [bn CLP] | ratio | AT s/r | SD s/r | BT s/r | "
        "VNR/km synth / RE [M CLP] | VNR/cust [k CLP] | VNR/kW [k CLP] | losses synth / RE % |",
        "|" + "---|" * 11,
    ]
    for c in rows:
        s, r = c["synthetic"], c["re908"]
        loss = s["loss_pct"]
        out.append(
            f"| {c['atd']} | {s['vnr_total'] / 1e9:,.1f} | {r['vnr_total'] / 1e9:,.1f} | "
            f"{c['ratio_total']:.2f} | {s['vnr_at'] / max(r['vnr_at'], 1):.2f} | "
            f"{s['vnr_sd'] / max(r['vnr_sd'], 1):.2f} | {s['vnr_bt'] / max(r['vnr_bt'], 1):.2f} | "
            f"{s['vnr_per_km'] / 1e6:.1f} / {r['vnr_per_km'] / 1e6:.1f} | "
            f"{s['vnr_per_customer'] / 1e3:,.0f} / {r['vnr_per_customer'] / 1e3:,.0f} | "
            f"{s['vnr_per_kw'] / 1e3:,.0f} / {r['vnr_per_kw'] / 1e3:,.0f} | "
            f"{'-' if loss is None else f'{loss:.1f}'} / {r['loss_pct']:.1f} |"
        )
    return "\n".join(out)


def bench_report(params: list[ATDParams], work_dir: Path, bench_dir: Path) -> str:
    """Structural indicators of the built feeders of every ATD in
    *params* (manifests under *work_dir*), the same indicators from the
    ATD inputs, and the published benchmarks (:mod:`.atd_bench`)."""
    rows: list[tuple[str, dict[str, float]]] = []
    for p in params:
        mans, weights = [], []
        for path in sorted((work_dir / f"atd{p.atd}").glob("*/manifest.json")):
            man = json.loads(path.read_text(encoding="utf-8"))
            mans.append(man)
            weights.append(float(man["spec"]["weight"]))
        rows.append((f"ATD {p.atd} data", atd_bench.atd_input_stats(p)))
        if mans:
            rows.append(
                (f"ATD {p.atd} synthetic", atd_bench.synthetic_stats(mans, weights))
            )
    rows += atd_bench.published_rows()
    sm = atd_bench.smartds_stats(atd_bench.fetch_smartds(bench_dir / "smartds"))
    rows += [(f"SMART-DS {k} (n={v['n']:.0f})", v) for k, v in sm.items()]
    tx = atd_bench.taxonomy_stats(atd_bench.fetch_taxonomy(bench_dir / "taxonomy"))
    rows.append((f"PNNL taxonomy (n={tx['n']:.0f})", tx))
    table = atd_bench.bench_table(rows)
    (work_dir / "bench.md").write_text(table + "\n", encoding="utf-8")
    return table


def design_report(
    params: list[ATDParams], paths: dict[str, Path], opts: StudyOptions, work_dir: Path
) -> str:
    """Base design (no optimisation) of every ATD under *opts* against
    RE 908; writes ``<work_dir>/design.json``."""
    rows = []
    for p in params:
        mans = []
        for spec in specs_for(p, opts):
            _script, man = build_feeder(
                spec,
                p.unit_costs,
                seed=opts.seed,
                growth=opts.growth,
                source_pu=opts.source_pu,
            )
            mans.append((man, spec.weight))
        ref = reference_results(p.atd, paths)
        rows.append(
            atd_vad.design_row(
                p.atd,
                mans,
                ref["re908_vnr"],
                ref["modelo"],
                float(p.unit_costs.get("MT_conductor_per_km_inventory", 0.0)),
            )
        )
    (work_dir / "design.json").write_text(json.dumps(rows, indent=1), encoding="utf-8")
    return atd_vad.design_table(rows)


def stack_report(
    work_dir: Path, paths: dict[str, Path], atds: list[int], *, year: int = 2020
) -> str:
    """VAD cost stack, loss and cross-process tables of the solved study
    in *work_dir* (``comparison.json`` of ``run`` / ``compare``); writes
    ``<work_dir>/stack.json``."""
    rows = [
        r
        for r in json.loads((work_dir / "comparison.json").read_text(encoding="utf-8"))
        if int(r["atd"]) in atds
    ]
    text = atd_data.pdf_text(paths["re908_pdf"])
    stack = atd_data.parse_re908_stack(text, year)
    vnr = atd_data.parse_re908_vnr(text, year)
    pub = atd_data.parse_re908_vad(text, year)
    pairs, refs, losses = [], [], []
    for r in rows:
        atd = int(r["atd"])
        kw = atd_data.read_anexo5(_anexo5_path(paths["anexo5_dir"], atd), year)["kw"]
        ref = atd_vad.re908_stack(stack, vnr[atd], kw, atd)
        syn = atd_vad.synthetic_stack(ref, atd_vad.comparison_level_vnr(r))
        refs.append(ref)
        pairs.append((ref, syn, pub.get(atd, {})))
        bal = reference_results(atd, paths, re908_text=text)["balance"]
        losses.append(atd_vad.loss_rows(r, bal, ref["fep"]))
    itp = None
    if paths["itp58_pdf"].is_file():
        itp = atd_data.parse_itp58_totals(atd_data.pdf_text(paths["itp58_pdf"]))
    parts = [
        f"RE 908 VAD cost by item ({year}):",
        atd_vad.composition_table(refs),
        "",
        "VAD per kW, published / rebuilt RE 908 stack / synthetic network:",
        atd_vad.vad_table(pairs),
        "",
        "Technical losses, % of the energy into the AT network:",
        atd_vad.loss_table(losses),
        "",
        "Reference companies across the 2020-2024 and 2024-2028 processes:",
        atd_vad.cross_process_table(
            rows, itp, atd_data.ATD_REFERENCE_2428, atd_data.ATD_REFERENCE
        ),
    ]
    (work_dir / "stack.json").write_text(
        json.dumps(
            {"pairs": [[a, b, c] for a, b, c in pairs], "losses": losses, "itp58": itp},
            indent=1,
            default=str,
        ),
        encoding="utf-8",
    )
    return "\n".join(parts)


def make_parser() -> argparse.ArgumentParser:
    """CLI parser of ``opendss2gtopt-atd``."""
    ap = argparse.ArgumentParser(
        prog="opendss2gtopt-atd",
        description="Synthetic área-típica feeders, VAD study with gtopt and "
        "comparison with RE CNE 908 (VAD 2020-2024).  The public CNE / SEC "
        "files are downloaded at run time into --data-dir (never committed).",
    )
    ap.add_argument(
        "command",
        choices=(
            "fetch",
            "params",
            "build",
            "run",
            "compare",
            "bench",
            "design",
            "stack",
        ),
        help="design: base design (no solve) vs RE 908 by level; stack: VAD "
        "cost stack, losses and 2020-24 / 2024-28 tables from <work-dir>/comparison.json",
    )
    ap.add_argument(
        "--bench-dir",
        type=Path,
        default=None,
        help="download dir of the SMART-DS / PNNL taxonomy benchmark files "
        "(default: <work-dir>/bench)",
    )
    ap.add_argument(
        "--data-dir",
        type=Path,
        default=Path(os.environ.get("GTOPT_VAD_DATA", str(atd_data.DEFAULT_DATA_DIR))),
        help="public CNE / SEC files: a 'fuentes' mirror (cne/vad, sec/inventario_vnr) "
        "or a flat dir written by 'fetch' (default: $GTOPT_VAD_DATA or ~/data/fuentes)",
    )
    ap.add_argument(
        "--work-dir", type=Path, default=Path("vad_atd"), help="case / result directory"
    )
    ap.add_argument("--atd", type=int, nargs="*", default=list(range(1, 13)))
    ap.add_argument(
        "--gtopt",
        default=None,
        help="gtopt binary (default: $GTOPT_BIN, else this install's gtopt)",
    )
    ap.add_argument("--solver", default="cplex")
    ap.add_argument(
        "--runner-prefix",
        default=os.environ.get("GTOPT_RUNNER_PREFIX", ""),
        help="command prefix of every gtopt run, e.g. 'runq --' for a shared "
        "solve queue (default: $GTOPT_RUNNER_PREFIX)",
    )
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--k", type=int, default=3, help="representative feeders per ATD")
    ap.add_argument(
        "--growth", type=float, default=1.3, help="dimensioning demand growth"
    )
    ap.add_argument("--calibration", choices=("sec", "modelo"), default="sec")
    ap.add_argument("--mip-gap", type=float, default=0.01)
    ap.add_argument(
        "--tx-sizing",
        choices=("peak", "data"),
        default="peak",
        help="MV/LV transformers sized to the design peak, or at least the "
        "ATD's average installed kVA",
    )
    ap.add_argument(
        "--unit-costs",
        choices=("sec", "modelo"),
        default="sec",
        help="civil / equipment / SD unit costs from the reference company's "
        "SEC inventory or from the empresa modelo (consultant report, Cuadro 3-9)",
    )
    ap.add_argument(
        "--mt-3ph-share",
        type=float,
        default=None,
        help="three-phase share of the MT km (default: SEC network lengths)",
    )
    ap.add_argument(
        "--stack-year", type=int, default=2020, help="RE 908 year of the 'stack' tables"
    )
    ap.add_argument("--no-typical-day", action="store_true", help="peak day only")
    ap.add_argument("--no-ac", action="store_true", help="skip the OpenDSS AC check")
    ap.add_argument(
        "--feeder", type=int, nargs="*", default=None, help="run only these (1-based)"
    )
    return ap


def main(argv: list[str] | None = None) -> None:  # pylint: disable=too-many-locals
    """CLI entry point."""
    args = parse_args_checked(make_parser(), argv)
    logging.basicConfig(level=logging.INFO, format="%(message)s")
    opts = StudyOptions(
        k=args.k,
        growth=args.growth,
        calibration=args.calibration,
        mip_gap=args.mip_gap,
        typical_day=not args.no_typical_day,
        threads=args.threads,
        solver=args.solver,
        tx_sizing=args.tx_sizing,
        unit_cost_source=args.unit_costs,
        mt_3ph_share=args.mt_3ph_share,
    )
    if args.command == "fetch":
        paths = atd_data.fetch(args.data_dir)
        print(json.dumps({k: str(v) for k, v in paths.items()}, indent=1))
        return
    paths = atd_data.default_paths(args.data_dir)
    args.work_dir.mkdir(parents=True, exist_ok=True)
    if args.command == "stack":
        print(stack_report(args.work_dir, paths, args.atd, year=args.stack_year))
        return
    params = _params_for(args.atd, paths, opts)
    if args.command == "params":
        (args.work_dir / "params.json").write_text(
            json.dumps([p.to_dict() for p in params], indent=1, default=str),
            encoding="utf-8",
        )
        print(params_table(params))
        return
    if args.command == "design":
        print(design_report(params, paths, opts, args.work_dir))
        return
    if args.command == "bench":
        print(
            bench_report(
                params, args.work_dir, args.bench_dir or args.work_dir / "bench"
            )
        )
        return
    # only ``run`` solves: ``build`` / ``compare`` need no gtopt binary
    runner = (
        GtoptRunner(
            require_gtopt_binary(args.gtopt),
            args.solver,
            args.threads,
            shlex.split(args.runner_prefix),
        )
        if args.command == "run"
        else None
    )
    rows = []
    for p in params:
        specs = specs_for(p, opts)
        ratio = min(1.0, p.lf_at / min(0.95, p.lf_at + 0.15))
        results = []
        for i, spec in enumerate(specs, start=1):
            work = args.work_dir / f"atd{p.atd}" / spec.name
            if args.command == "build":
                pl, man, script = build_case(
                    spec, p.unit_costs, opts, typical_ratio=ratio
                )
                work.mkdir(parents=True, exist_ok=True)
                (work / "case.json").write_text(json.dumps(pl), encoding="utf-8")
                (work / "manifest.json").write_text(json.dumps(man), encoding="utf-8")
                (work / "feeder.dss").write_text(script, encoding="utf-8")
                continue
            done = work / "result.json"
            if runner is None or (args.feeder and i not in args.feeder):
                if done.is_file():
                    results.append(json.loads(done.read_text(encoding="utf-8")))
                else:
                    results.append({"feeder": spec.name, "weight": spec.weight})
                continue
            r = run_feeder(
                spec,
                p.unit_costs,
                opts,
                runner,
                work,
                typical_ratio=ratio,
                ac=not args.no_ac,
            )
            log.info(
                "%s: %s",
                spec.name,
                json.dumps({k: r.get(k) for k in ("lp", "shortlist", "mip", "ac")}),
            )
            results.append(r)
        if args.command == "build" or not results:
            continue
        agg = aggregate(p, results)
        ref = reference_results(p.atd, paths)
        rows.append(compare(p, agg, ref))
    if rows:
        (args.work_dir / "comparison.json").write_text(
            json.dumps(rows, indent=1), encoding="utf-8"
        )
        print(comparison_table(rows))


if __name__ == "__main__":  # pragma: no cover
    main(sys.argv[1:])
