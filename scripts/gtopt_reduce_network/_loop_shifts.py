# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-point loop shifts of a reduced case (``gtopt-net loop-shifts``).

, docs/network-reduction-equivalent-accuracy.md §5. The
reduction error of a corridor equivalent lies in the loop flows: both
networks meet KCL per cluster, so the reduced corridor flows can only be
wrong around loops.  Fixed phase shifts on the reduced AC lines
(``Line.phase_shift_deg``, gtopt's ``f = B (θ_a − θ_b − φ)``) move exactly
those loop flows, so a shift set calibrated at an operating point makes
the reduced flows equal the full network's there.

Calibration, from a solved REDUCED case:

1. project its dispatch on the full network: every generator's
   ``generation_sol`` and every demand's ``load_sol`` at the unit's /
   demand's ORIGINAL bus (the reducer keeps their uids); the per-sample
   imbalance (losses of the reduced run) is spread over the demands pro
   rata of their load;
2. full corridor flows ``F_s``: lossless DC flows of the full network
   (reactance x tap ratio; DC lines open) summed per reduced edge;
3. reduced injections ``P_s = Kᵀ F_s`` and the reduced model with the
   current shifts ``φ``: ``f_s = PTDF_red P_s + H φ`` (``H`` the flow
   response to the shifts);
4. per STAGE (``phase_shift_deg`` is a per-stage schedule) the minimum-
   norm correction ``Δφ`` of the duration-weighted least squares
   ``Σ_s w_s ‖H Δφ − (F_s − f_s)‖²``; ``φ ← φ + damping · Δφ``.

With one block per stage the shifts are exact at the calibration point;
with several blocks per stage they are the best common shift.  Lines that
already carry a ``phase_shift_deg`` of their own (a PST) or a
controllable PST keep it and take no loop shift.  The shifts go to
``<input_directory>/Line/phase_shift_deg_<tag>.parquet`` (long: stage,
uid, value [deg]) and every shifted line's ``phase_shift_deg`` names that
stem.  Iterating (re-solve the reduced case, calibrate again) is the
cascade / SDDP hook of the design note; ``cascade-run
--loop-shift-iterations`` does it for the thin pipeline.
"""

from __future__ import annotations

import logging
import math
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_reduce_network._dc_model import DcNetwork
from gtopt_reduce_network._io import Case, resolve_bus_ref
from gtopt_reduce_network._ptdf_fit import (
    SAMPLE_KEYS,
    ReducedEdges,
    read_long_table,
    block_durations,
    corridor_targets,
)
from gtopt_reduce_network._topology import build_line_graph

logger = logging.getLogger(__name__)

DEFAULT_TAG = "loopshift"


def full_dc_network(full: Case) -> tuple[DcNetwork, Any]:
    """The full case's DC model (AC lines) and graph.  ``graph.line_x``
    already carries the tap ratio (``τ · X``), so no tap is applied
    again here."""
    graph = build_line_graph(full)
    dc = graph.line_is_dc
    ac = (
        np.ones(graph.n_lines, dtype=bool)
        if dc is None
        else np.array([not bool(v) for v in dc], dtype=bool)
    )
    x = np.where(np.isfinite(graph.line_x), graph.line_x, 1.0)
    net = DcNetwork.from_reactance(graph.n_buses, graph.line_a, graph.line_b, x)
    if not ac.all():
        logger.warning(
            "loop shifts: %d DC lines of the full case are left open in the "
            "full DC model",
            int((~ac).sum()),
        )
        net = DcNetwork(
            n_nodes=net.n_nodes, a=net.a[ac], b=net.b[ac], b_mw=net.b_mw[ac]
        )
    return net, graph


def full_injections(full: Case, solution_dir: str | Path) -> pd.DataFrame:
    """Samples x full bus uid [MW]: the reduced solution's generation and
    served load at their original buses (the imbalance spread over the
    loads)."""
    root = Path(solution_dir)
    gen = read_long_table(root / "Generator" / "generation_sol.parquet")
    gen_bus = {
        int(g["uid"]): resolve_bus_ref(full, g.get("bus"))
        for g in full.array("generator_array")
    }
    dem_bus = {
        int(d["uid"]): resolve_bus_ref(full, d.get("bus"))
        for d in full.array("demand_array")
    }
    load_path = root / "Demand" / "load_sol.parquet"
    load = read_long_table(load_path) if load_path.exists() else None
    cols: dict[int, pd.Series] = {}

    def add(bus: int | None, s: pd.Series) -> None:
        if bus is None:
            return
        cols[bus] = cols[bus].add(s, fill_value=0.0) if bus in cols else s

    for uid in gen.columns:
        if uid not in gen_bus:
            raise ValueError(f"generator {uid} of the solution is not in the full case")
        add(gen_bus[uid], gen[uid])
    load_tot = None
    if load is not None:
        load = load.reindex(gen.index).fillna(0.0)
        load_tot = load.sum(axis=1)
        for uid in load.columns:
            if uid not in dem_bus:
                raise ValueError(
                    f"demand {uid} of the solution is not in the full case"
                )
            add(dem_bus[uid], -load[uid])
    inj = pd.DataFrame(cols).reindex(gen.index).fillna(0.0)
    imbalance = inj.sum(axis=1)
    if load is not None and load_tot is not None:
        share = load.div(load_tot.where(load_tot > 0.0, 1.0), axis=0)
        for uid in load.columns:
            bus = dem_bus[uid]
            if bus is not None:
                inj[bus] -= share[uid] * imbalance
    return inj


@dataclass(slots=True)
class ShiftResult:
    """Shifts per stage [deg] by reduced line uid and the DC flow errors
    before / after [MW]."""

    shifts_deg: dict[int, dict[int, float]]  # stage -> line uid -> deg
    rms_before_mw: float
    rms_after_mw: float
    max_before_mw: float
    max_after_mw: float
    shifted_lines: list[int] = field(default_factory=list)


def reduced_edges_of_case(
    reduced: Case, full_line_uids: set[int]
) -> tuple[ReducedEdges, set[int]]:
    """The reduced case's AC lines as fit / shift edges, and the uids of
    the ones the full case also has (protected lines kept as is)."""
    graph = build_line_graph(reduced)
    dc = graph.line_is_dc
    keep = [i for i in range(graph.n_lines) if dc is None or not dc[i]]
    protected = {graph.line_uids[i] for i in keep} & full_line_uids
    return (
        ReducedEdges(
            nodes=list(graph.bus_uids),
            uids=[graph.line_uids[i] for i in keep],
            a=np.asarray(graph.line_a)[keep].astype(np.int64),
            b=np.asarray(graph.line_b)[keep].astype(np.int64),
            x0=np.asarray(graph.line_x)[keep].astype(float),
            fitted=np.ones(len(keep), dtype=bool),
        ),
        protected,
    )


def _current_shift(
    line: dict[str, Any], stem: str, sched: pd.DataFrame | None, stage: int
) -> float | None:
    """The line's current shift [deg] at ``stage``; None when the line is
    not ours to shift (its own PST)."""
    if line.get("phase_shift_mode") == "controllable":
        return None
    v = line.get("phase_shift_deg")
    if v is None:
        return 0.0
    if v == stem:
        if sched is None:
            return 0.0
        row = sched[(sched["stage"] == stage) & (sched["uid"] == int(line["uid"]))]
        return float(row["value"].iloc[0]) if len(row) else 0.0
    return None


def calibrate_loop_shifts(
    full: Case,
    reduced: Case,
    busmap: dict[int, int],
    solution_dir: str | Path,
    *,
    tag: str = DEFAULT_TAG,
    damping: float = 1.0,
    case_dir: str | Path | None = None,
) -> ShiftResult:
    """New per-stage shifts of ``reduced`` from its solution (module doc).

    ``busmap``: full bus uid -> reduced (cluster) bus uid.  ``case_dir``:
    where the reduced case's ``input_directory`` resolves (the reduced
    JSON's directory) for an existing shift schedule.
    """
    if not 0.0 < damping <= 1.0:
        raise ValueError(f"damping must be in (0, 1], got {damping}")
    stem = f"phase_shift_deg_{tag}"
    sched = _read_schedule(reduced, case_dir, stem)
    fnet, fgraph = full_dc_network(full)
    inj = full_injections(full, solution_dir)
    p_full = np.zeros((len(inj), fnet.n_nodes))
    for bus, s in inj.items():
        p_full[:, fgraph.bus_index[int(bus)]] = s.to_numpy()
    f_full = p_full @ fnet.ptdf().T
    ac_uids = [u for u, dc in zip(fgraph.line_uids, fgraph.line_is_dc) if not dc]
    flows = pd.DataFrame(f_full, index=inj.index, columns=ac_uids)

    edges, protected = reduced_edges_of_case(reduced, set(fgraph.line_uids))
    cluster_of_bus = {b: busmap.get(b, b) for b in fgraph.bus_uids}
    targets = corridor_targets(edges, fgraph, cluster_of_bus, protected, flows)
    rnet = edges.network(edges.x0)
    k_inc = rnet.incidence()
    p_red = targets @ k_inc
    h = rnet.shift_response()
    lines = {int(ln["uid"]): ln for ln in reduced.array("line_array")}
    durations = block_durations(reduced.raw)
    stages = inj.index.get_level_values("stage")
    out: dict[int, dict[int, float]] = {}
    err_b: list[np.ndarray] = []
    err_a: list[np.ndarray] = []
    shifted: set[int] = set()
    for stage in sorted(set(int(s) for s in stages)):
        rows = np.flatnonzero(stages == stage)
        phi0 = np.zeros(len(edges.uids))
        free = np.zeros(len(edges.uids), dtype=bool)
        for k, uid in enumerate(edges.uids):
            cur = _current_shift(lines[uid], stem, sched, stage)
            if cur is None:
                v = lines[uid].get("phase_shift_deg")
                phi0[k] = float(v) if isinstance(v, (int, float)) else 0.0
            else:
                phi0[k] = cur
                free[k] = True
        phi0_rad = np.radians(phi0)
        model = p_red[rows] @ rnet.ptdf().T + h @ phi0_rad
        resid = targets[rows] - model
        blocks = inj.index.get_level_values("block")[rows]
        w = np.sqrt(np.array([durations.get(int(b), 1.0) for b in blocks]))
        a_mat = np.vstack([wi * h[:, free] for wi in w])
        rhs = np.concatenate([wi * r for wi, r in zip(w, resid)])
        dphi = np.linalg.lstsq(a_mat, rhs, rcond=None)[0] if free.any() else []
        phi = phi0_rad.copy()
        phi[free] += damping * np.asarray(dphi)
        after = targets[rows] - (p_red[rows] @ rnet.ptdf().T + h @ phi)
        err_b.append(resid)
        err_a.append(after)
        out[stage] = {
            edges.uids[k]: math.degrees(float(phi[k]))
            for k in range(len(edges.uids))
            if free[k]
        }
        shifted.update(edges.uids[k] for k in range(len(edges.uids)) if free[k])
    eb = np.vstack(err_b)
    ea = np.vstack(err_a)
    return ShiftResult(
        shifts_deg=out,
        rms_before_mw=float(np.sqrt(np.mean(eb * eb))),
        rms_after_mw=float(np.sqrt(np.mean(ea * ea))),
        max_before_mw=float(np.max(np.abs(eb))),
        max_after_mw=float(np.max(np.abs(ea))),
        shifted_lines=sorted(shifted),
    )


def _input_dir(reduced: Case, case_dir: str | Path | None) -> Path:
    base = Path(case_dir) if case_dir is not None else Path(".")
    return base / str(reduced.options.get("input_directory", ".") or ".")


def _read_schedule(
    reduced: Case, case_dir: str | Path | None, stem: str
) -> pd.DataFrame | None:
    path = _input_dir(reduced, case_dir) / "Line" / f"{stem}.parquet"
    return pd.read_parquet(path) if path.exists() else None


def apply_loop_shifts(
    reduced: Case,
    result: ShiftResult,
    case_dir: str | Path,
    *,
    tag: str = DEFAULT_TAG,
) -> Path:
    """Write the schedule under the reduced case's input directory and
    point every shifted line's ``phase_shift_deg`` at it (in place)."""
    stem = f"phase_shift_deg_{tag}"
    path = _input_dir(reduced, case_dir) / "Line" / f"{stem}.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    rows = [
        {"stage": stage, "uid": uid, "value": deg}
        for stage, by_uid in sorted(result.shifts_deg.items())
        for uid, deg in sorted(by_uid.items())
    ]
    df = pd.DataFrame(rows, columns=["stage", "uid", "value"]).astype(
        {"stage": "int32", "uid": "int32", "value": "float64"}
    )
    df.to_parquet(path, index=False)
    shifted = set(result.shifted_lines)
    for ln in reduced.array("line_array"):
        if int(ln["uid"]) in shifted:
            ln["phase_shift_deg"] = stem
    return path


def shift_report(result: ShiftResult, tag: str, damping: float) -> dict[str, Any]:
    """JSON-ready summary."""
    return {
        "tag": tag,
        "damping": damping,
        "sample_keys": list(SAMPLE_KEYS),
        "shifted_lines": result.shifted_lines,
        "rms_error_before_mw": result.rms_before_mw,
        "rms_error_after_mw": result.rms_after_mw,
        "max_error_before_mw": result.max_before_mw,
        "max_error_after_mw": result.max_after_mw,
        "stage_array": [
            {"stage": s, "shift_deg": {str(u): v for u, v in sorted(d.items())}}
            for s, d in sorted(result.shifts_deg.items())
        ],
    }
