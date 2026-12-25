# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Consistent daily model vs the operator chain (``gtopt-daily compare``).

Inputs: the solved consistent case (``gtopt-daily build`` + gtopt) and
the solved operator baseline (``plexos2gtopt`` on the published PCP week:
PCP hydro model, the operator's per-reservoir water values as one linear
boundary cut).  Per reservoir the report gives the day-D volume, the
end-of-week volume of both runs (hm3, PCP volumes converted with the
``flow_conversion_rate`` ratio), the operator's scalar water value and
the consistent model's marginal water value = gradient of the
end-of-week FCF (the phase-0 cuts) at its own end state, both in $/hm3.
Costs: the week operating cost of both runs (objective minus their own
terminal value) and both end states evaluated on the same FCF (the
consistent model's phase-0 cuts); states the operator model lacks take
the consistent model's end value (reported).

Cut convention (gtopt cut parquet, schema v5): a cut row is
``sum_i val_i x_i + sum_a val_a alpha_a >= rhs`` with the alpha columns
in class ``Sddp``; for one alpha column with coefficient 1 this is
``alpha >= rhs - sum_i val_i x_i`` and the water value of x_i at the
active cut is ``val_i``.  Rows are at UNIT probability (gtopt divides a
scene's cut by its probability on export), so :func:`expected_fcf`
weighs each scene's FCF by its probability exactly once.
"""

from __future__ import annotations

import csv
from collections.abc import Iterable, Mapping
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow.parquet as pq

from gtopt_daily.base import find_case_json
from gtopt_daily.names import load_aliases, match_names
from gtopt_shared import output_reader
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.committed_csv import open_csv_text, resolve_csv_path

StateKey = tuple[str, str, int]

#: Classes whose columns are the future-cost variables of a cut.
ALPHA_CLASSES = frozenset({"Sddp"})


@dataclass(frozen=True)
class Cut:
    """One optimality cut."""

    phase: int
    scene: int
    rhs: float
    coeffs: dict[StateKey, float]
    alpha: dict[StateKey, float]


def read_cuts(paths: Iterable[Path]) -> list[Cut]:
    """Optimality cuts (``type == 0``) of gtopt cut parquet files."""
    out: list[Cut] = []
    for p in paths:
        for row in pq.read_table(p).to_pylist():
            if int(row.get("type", 0)) != 0:
                continue
            coeffs: dict[StateKey, float] = {}
            alpha: dict[StateKey, float] = {}
            for c in row["coeffs"]:
                key = (str(c["cls"]), str(c["var"]), int(c["uid"]))
                (alpha if key[0] in ALPHA_CLASSES else coeffs)[key] = float(c["val"])
            out.append(
                Cut(
                    int(row["phase"]),
                    int(row["scene"]),
                    float(row["rhs"]),
                    coeffs,
                    alpha,
                )
            )
    return out


def find_cut_files(results: Path) -> list[Path]:
    """The final combined cut file of a results directory.

    gtopt writes ``cuts/sddp_cuts.parquet`` (all scenes, last level) plus
    per-iteration snapshots ``sddp_cuts_<k>.parquet`` and per-scene
    copies; the combined file is enough.  Falls back to the newest
    snapshot.
    """
    final = results / "cuts" / "sddp_cuts.parquet"
    if final.exists():
        return [final]
    snaps = sorted(
        (results / "cuts").glob("sddp_cuts_*.parquet"),
        key=lambda p: (
            int(p.stem.rsplit("_", 1)[-1])
            if p.stem.rsplit("_", 1)[-1].isdigit()
            else -1
        ),
    )
    return snaps[-1:]


def fcf_value(
    cuts: Iterable[Cut], state: Mapping[StateKey, float]
) -> tuple[float, dict[StateKey, float], int]:
    """Value of ``sum_a alpha_a`` at *state* and its gradient (``-d/dx``).

    Cuts are grouped by their alpha column; each group gives
    ``alpha_a = max_k (rhs_k - sum_i val_ki x_i) / val_ka`` and the groups
    add up.  The returned gradient is the water value (positive when
    more storage lowers the future cost).  Missing state values count as
    0 and are reported by the caller.
    """
    groups: dict[tuple[StateKey, ...], list[Cut]] = {}
    for c in cuts:
        groups.setdefault(tuple(sorted(c.alpha)), []).append(c)
    total = 0.0
    grad: dict[StateKey, float] = {}
    for akeys, cs in groups.items():
        if len(akeys) != 1:
            raise ValueError(f"cut with {len(akeys)} alpha columns is not supported")
        vals = [
            (c.rhs - sum(val * state.get(k, 0.0) for k, val in c.coeffs.items()))
            / c.alpha[akeys[0]]
            for c in cs
        ]
        i_best = int(np.argmax(vals))
        best, best_cut = vals[i_best], cs[i_best]
        total += best
        a = best_cut.alpha[akeys[0]]
        for k, val in best_cut.coeffs.items():
            grad[k] = grad.get(k, 0.0) + val / a
    return total, grad, len(groups)


def linear_boundary(path: Path) -> tuple[float, dict[str, float]]:
    """``(rhs, {name: rho})`` of a one-cut boundary CSV (alpha >= rhs + rho.x);
    a committed ``.csv.zst`` / ``.csv.gz`` answers for ``.csv``."""
    with open_csv_text(path) as fh:
        rows = list(csv.DictReader(fh))
    if not rows:
        raise ValueError(f"{path}: no cut")
    row = rows[0]
    skip = {"name", "iteration", "scene", "rhs"}
    return float(row["rhs"]), {k: float(v) for k, v in row.items() if k not in skip}


def _read_table(results: Path, cls: str, stem: str) -> pd.DataFrame | None:
    """Stream ``<cls>/<stem>`` in any output layout, with int32 ``scene`` /
    ``phase`` columns (null when the layout has none)."""
    return output_reader.read_stream_pandas(results, f"{cls}/{stem}")


def end_volumes(results: Path, last_stage: int, cls: str = "Reservoir") -> pd.DataFrame:
    """End-of-stage volume of *last_stage* per (scene, uid) (``efin_sol``)."""
    df = _read_table(results, cls, "efin_sol")
    if df is None:
        raise FileNotFoundError(f"{results / cls}: no efin_sol output")
    df = _to_long(df)
    sel = df[df["stage"] == last_stage]
    if "block" in sel.columns:
        idx = sel.groupby(["scene", "uid"])["block"].idxmax()
        sel = sel.loc[idx]
    return sel[["scene", "uid", "value"]].reset_index(drop=True)


def alpha_at(results: Path, phase_uid: int) -> pd.DataFrame | None:
    """``FutureCost/alpha_sol`` of a phase per scene (``None`` if absent)."""
    df = _read_table(results, "FutureCost", "alpha_sol")
    if df is None:
        return None
    df = _to_long(df)
    if "phase" in df.columns and df["phase"].notna().all():
        df = df[df["phase"].astype(int) == phase_uid]
    return df.groupby("scene", as_index=False)["value"].sum()


def _to_long(df: pd.DataFrame) -> pd.DataFrame:
    if "value" in df.columns and "uid" in df.columns:
        out = df
    else:
        idx = [c for c in ("scene", "scenario", "stage", "block") if c in df.columns]
        out = df.melt(id_vars=idx, var_name="uid", value_name="value")
        out["uid"] = (
            out["uid"].astype(str).str.replace("uid:", "", regex=False).astype(int)
        )
    if "scene" not in out.columns or out["scene"].isna().all():
        out = out.assign(scene=out["scenario"] if "scenario" in out.columns else 0)
    return out


def phase_objectives(results: Path) -> pd.DataFrame:
    """``solution.csv`` rows (scene, phase, obj_value)."""
    path = results / "solution.csv"
    df = pd.read_csv(path)
    return df[["scene", "phase", "obj_value"]]


def _scene_weights(case: Mapping[str, Any]) -> dict[int, float]:
    sim = case["simulation"]
    scen = {
        int(s["uid"]): float(s.get("probability_factor", 1.0))
        for s in sim.get("scenario_array", [])
    }
    out: dict[int, float] = {}
    scenario_list = sim.get("scenario_array", [])
    for sc in sim.get("scene_array", []):
        first = int(sc.get("first_scenario", 0))
        cnt = int(sc.get("count_scenario", 1))
        out[int(sc["uid"])] = sum(
            scen[int(x["uid"])] for x in scenario_list[first : first + cnt]
        )
    tot = sum(out.values())
    return {k: v / tot for k, v in out.items()} if tot > 0 else out


def expected_fcf(
    cuts: list[Cut], state: Mapping[StateKey, float], weights: Mapping[int, float]
) -> tuple[float, dict[StateKey, float]]:
    """Probability-weighted FCF value and gradient over the scenes' cuts."""
    by_scene: dict[int, list[Cut]] = {}
    for c in cuts:
        by_scene.setdefault(c.scene, []).append(c)
    if not weights:
        weights = {s: 1.0 / len(by_scene) for s in by_scene}
    val = 0.0
    grad: dict[StateKey, float] = {}
    wsum = sum(weights.get(s, 0.0) for s in by_scene)
    for s, cs in by_scene.items():
        w = weights.get(s, 0.0) / wsum if wsum else 1.0 / len(by_scene)
        v, g, _ = fcf_value(cs, state)
        val += w * v
        for k, x in g.items():
            grad[k] = grad.get(k, 0.0) + w * x
    return val, grad


def published_end_volumes(accdb: Path) -> dict[str, float]:
    """PLEXOS ``End Volume`` of every storage at the last period (RES .accdb).

    Reads the published PCP solution with :mod:`cen2gtopt.pcp_solution`
    (needs ``mdbtools``).  Volumes are in PCP units.
    """
    from cen2gtopt.pcp_solution import (  # pylint: disable=import-outside-toplevel
        extract_property,
    )

    df = extract_property(Path(accdb), property_name="End Volume", collection_id=93)
    last = df.sort_values("datetime").groupby("object_name").tail(1)
    return {
        str(n): float(v)
        for n, v in zip(last["object_name"], last["value"], strict=True)
    }


def compare(
    daily_case: Path,
    daily_results: Path,
    pcp_case: Path,
    pcp_results: Path,
    published: Mapping[str, float] | None = None,
) -> dict[str, Any]:
    """Build the comparison report (see the module docstring).

    *published* maps PCP storage names to the published PLEXOS end-of-week
    volume (PCP units), e.g. from :func:`published_end_volumes`.
    """
    dj = load_case_planning(find_case_json(Path(daily_case)))
    pj = load_case_planning(find_case_json(Path(pcp_case)))
    d_res = {r["name"]: r for r in dj["system"].get("reservoir_array", [])}
    p_res = list(pj["system"].get("reservoir_array", []))
    rmap = match_names(
        "reservoir",
        [r["name"] for r in p_res],
        list(d_res),
        load_aliases(None).get("reservoir"),
    )
    ph0 = dj["simulation"]["phase_array"][0]
    ph0_uid = int(ph0["uid"])
    p0_last_stage = int(
        dj["simulation"]["stage_array"][int(ph0["count_stage"]) - 1]["uid"]
    )
    d_end = end_volumes(Path(daily_results), p0_last_stage)
    scene0 = int(d_end["scene"].min())
    d_end = d_end[d_end["scene"] == scene0]
    p_last_stage = int(pj["simulation"]["stage_array"][-1]["uid"])
    p_end = end_volumes(Path(pcp_results), p_last_stage)
    p_end = p_end[p_end["scene"] == p_end["scene"].min()]
    p_end_by_uid = {
        int(u): float(v) for u, v in zip(p_end["uid"], p_end["value"], strict=True)
    }

    cuts = [
        c for c in read_cuts(find_cut_files(Path(daily_results))) if c.phase == ph0_uid
    ]
    if not cuts:
        raise ValueError(f"{daily_results}: no optimality cuts on the end of phase 0")
    weights = _scene_weights(dj)
    d_state: dict[StateKey, float] = {
        ("Reservoir", "efin", int(u)): float(v)
        for u, v in zip(d_end["uid"], d_end["value"], strict=True)
    }
    fcf_d, grad_d = expected_fcf(cuts, d_state, weights)

    boundary = resolve_csv_path(Path(pcp_case) / "boundary_cuts.csv")
    rhs_op, rho_op = linear_boundary(boundary) if boundary.exists() else (0.0, {})
    op_state = dict(d_state)
    op_terminal = rhs_op
    rows = []
    for p in p_res:
        v_end_p = p_end_by_uid.get(int(p["uid"]))
        if v_end_p is not None and p["name"] in rho_op:
            op_terminal += rho_op[p["name"]] * v_end_p
        tgt = rmap.get(p["name"])
        if tgt is None:
            continue
        d = d_res[tgt]
        conv = float(d.get("flow_conversion_rate", 0.0036)) / float(
            p.get("flow_conversion_rate", 0.0036)
        )
        key = ("Reservoir", "efin", int(d["uid"]))
        if v_end_p is not None:
            op_state[key] = v_end_p * conv
        rows.append(
            {
                "reservoir": tgt,
                "v_start_hm3": d.get("eini"),
                "v_end_consistent_hm3": d_state.get(key),
                "v_end_operator_hm3": v_end_p * conv if v_end_p is not None else None,
                "v_end_published_pcp_hm3": (
                    published[p["name"]] * conv
                    if published and p["name"] in published
                    else None
                ),
                "water_value_operator_usd_hm3": (
                    -rho_op[p["name"]] / conv if p["name"] in rho_op else None
                ),
                "water_value_consistent_usd_hm3": grad_d.get(key),
            }
        )
    fcf_op, _ = expected_fcf(cuts, op_state, weights)
    obj_d = phase_objectives(Path(daily_results))
    obj_d = obj_d[(obj_d["phase"] == ph0_uid) & (obj_d["scene"] == scene0)]
    obj_d_val = float(obj_d["obj_value"].sum())
    alpha_d = alpha_at(Path(daily_results), ph0_uid)
    alpha_val = (
        float(alpha_d[alpha_d["scene"] == scene0]["value"].sum())
        if alpha_d is not None and not alpha_d.empty
        else fcf_d
    )
    week_d = obj_d_val - alpha_val
    obj_p = float(phase_objectives(Path(pcp_results))["obj_value"].sum())
    week_p = obj_p - op_terminal
    return {
        "reservoirs": rows,
        "unmatched_operator_reservoirs": rmap.unmatched_source,
        "consistent_only_reservoirs": rmap.unmatched_target,
        "phase0_cuts": len(cuts),
        "costs_usd": {
            "consistent_week_cost": week_d,
            "consistent_alpha_lp": alpha_val,
            "consistent_fcf_at_own_end": fcf_d,
            "consistent_total": week_d + fcf_d,
            "operator_week_cost": week_p,
            "operator_terminal_value_scalar": op_terminal,
            "operator_fcf_at_end": fcf_op,
            "operator_total_on_fcf": week_p + fcf_op,
        },
        "notes": [
            (
                "week costs come from two different models (PCP vs PLP topology "
                "/ hydro): compare the FCF terms and the volumes; totals are "
                "indicative"
            ),
            "states the operator model lacks keep the consistent model's end value",
        ],
    }
