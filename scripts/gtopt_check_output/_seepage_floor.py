# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Post-check: stages where the seepage row is what holds the volume up.

The seepage row ``q_filt = constant + slope · efin`` with
``q_filt ≥ fmin`` (0 by default) implies ``efin ≥ (fmin − constant)/slope``
for ``slope > 0``.  When ``constant < 0`` that floor lies above zero and
can sit above the reservoir's declared ``emin``.  This check reads the
solved ``efin`` / ``eini`` and the seepage-row duals and reports the
(scenario, stage) cells where ``efin`` sits at that implied floor while
the seepage row has a nonzero dual — the hidden vmin is binding.

Under ``model_options.seepage_mode = max_of_lines`` (the
default) a piecewise seepage has one row ``q_filt ≥ c_k + s_k · efin`` per
segment: there is no floor, but ``q_filt`` is only pinned to the curve
when the seepage costs something (water value).  For those seepages the
check instead reports the (scenario, stage) cells where ``q_filt`` exceeds
``max(0, max_k(c_k + s_k · efin))`` by more than a tolerance — a slack
envelope, i.e. the model releases extra water through the seepage
outlet because the water has no value there.

Cheap: it only reads the seepage, ``efin`` and ``eini`` columns of the
seepage reservoirs.  Skipped (with a reason) when the output carries no
seepage duals or no ``efin`` / ``eini`` solution.
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pandas as pd
import pyarrow.compute as pc

from ._reader import dataset_layout, open_dataset

CHECK_ID = "seepage_floor"
DEFAULT_VOL_TOL = 1e-3
DEFAULT_DUAL_TOL = 1e-6
DEFAULT_FLOW_TOL = 1e-3  # m³/s, relative to max(1, envelope)
DEFAULT_SEEPAGE_MODE = "max_of_lines"


@dataclass(frozen=True)
class SeepageFloorHit:
    """One (scenario, stage) cell where the hidden seepage floor binds."""

    seepage: str
    reservoir: str
    scenario: int
    stage: int
    efin: float
    floor: float
    dual: float


def _long_frame(dataset: Any, uids: set[int]) -> pd.DataFrame:
    """``scenario, stage[, block], uid, value`` rows of *uids*."""
    names = dataset.schema.names
    keys = [c for c in ("scenario", "stage", "block") if c in names]
    if dataset_layout(dataset) == "long":
        table = dataset.to_table(
            columns=[*keys, "uid", "value"],
            filter=pc.field("uid").isin(sorted(uids)),
        )
        df = table.to_pandas()
        df["uid"] = df["uid"].astype(int)
        return df
    cols = [f"uid:{u}" for u in sorted(uids) if f"uid:{u}" in names]
    if not cols:
        return pd.DataFrame(columns=[*keys, "uid", "value"])
    wide = dataset.to_table(columns=[*keys, *cols]).to_pandas()
    df = wide.melt(id_vars=keys, value_vars=cols, var_name="uid", value_name="value")
    df["uid"] = df["uid"].str.slice(4).astype(int)
    return df


@dataclass(frozen=True)
class SeepageSlackHit:
    """One (scenario, stage) cell where ``q_filt`` sits above the
    ``max_of_lines`` envelope (the envelope is not tight)."""

    seepage: str
    reservoir: str
    scenario: int
    stage: int
    efin: float
    envelope: float
    flow: float


def seepage_mode(planning: dict) -> str:
    """``model_options.seepage_mode`` (``max_of_lines`` when unset)."""
    model = planning.get("options", {}).get("model_options", {}) or {}
    return str(model.get("seepage_mode") or DEFAULT_SEEPAGE_MODE)


def envelope_at(segments: list[dict[str, Any]], efin: float) -> float:
    """``max(0, max_k(c_k + s_k · efin))`` of the ``max_of_lines`` rows."""
    return max(
        [0.0]
        + [
            float(s.get("constant", 0.0)) + float(s.get("slope", 0.0)) * efin
            for s in segments
        ]
    )


def _by_ref(items: list[dict[str, Any]], ref: Any) -> dict[str, Any] | None:
    for it in items:
        if it.get("uid") == ref or it.get("name") == ref:
            return it
    return None


def _line_at(seep: dict[str, Any], vini: float) -> tuple[float, float] | None:
    """``(slope, constant)`` active at *vini*, or ``None`` when the line
    is a schedule (not inline)."""
    segments = seep.get("segments") or []
    if segments:
        active = segments[0]
        for seg in segments:
            if float(seg.get("volume", 0.0)) <= vini:
                active = seg
            else:
                break
        return float(active.get("slope", 0.0)), float(active.get("constant", 0.0))
    slope = seep.get("slope", 0.0)
    constant = seep.get("constant", 0.0)
    if isinstance(slope, (int, float)) and isinstance(constant, (int, float)):
        return float(slope), float(constant)
    return None


def detect_seepage_floor(
    results_dir: Path,
    planning: dict,
    *,
    vol_tol: float = DEFAULT_VOL_TOL,
    dual_tol: float = DEFAULT_DUAL_TOL,
) -> tuple[list[SeepageFloorHit], str | None]:
    """Return ``(hits, skip_reason)``; ``skip_reason`` is ``None`` when the
    check ran."""
    system = planning.get("system", {})
    seepages = system.get("reservoir_seepage_array", [])
    if not seepages:
        return [], "no reservoir_seepage_array in the planning"
    duals_ds = open_dataset(results_dir, "ReservoirSeepage/seepage_dual")
    if duals_ds is None:
        return [], "no seepage duals in the output (ReservoirSeepage/seepage_dual)"
    efin_ds = open_dataset(results_dir, "Reservoir/efin_sol")
    eini_ds = open_dataset(results_dir, "Reservoir/eini_sol")
    if efin_ds is None or eini_ds is None:
        return [], "no Reservoir efin/eini solution in the output"

    reservoirs = system.get("reservoir_array", [])
    waterways = system.get("waterway_array", [])
    wanted: list[tuple[dict, dict, float]] = []
    for seep in seepages:
        rsv = _by_ref(reservoirs, seep.get("reservoir"))
        if rsv is None:
            continue
        ww = _by_ref(waterways, seep.get("waterway")) or {}
        fmin = ww.get("fmin", 0.0)
        qmin = float(fmin) if isinstance(fmin, (int, float)) else 0.0
        wanted.append((seep, rsv, qmin))
    if not wanted:
        return [], "seepage reservoirs not found in the planning"

    rsv_uids = {int(r["uid"]) for _, r, _ in wanted}
    seep_uids = {int(s["uid"]) for s, _, _ in wanted}
    efin = _long_frame(efin_ds, rsv_uids)
    eini = _long_frame(eini_ds, rsv_uids)
    duals = _long_frame(duals_ds, seep_uids)
    key = ["scenario", "stage", "uid"]
    vols = (
        efin.groupby(key, as_index=False)["value"]
        .last()
        .merge(
            eini.groupby(key, as_index=False)["value"].first(),
            on=key,
            suffixes=("_efin", "_eini"),
        )
    )
    duals["absdual"] = duals["value"].abs()
    max_dual = duals.groupby(key, as_index=False)["absdual"].max()

    max_lines = seepage_mode(planning) == "max_of_lines"
    hits: list[SeepageFloorHit] = []
    for seep, rsv, qmin in wanted:
        if max_lines and seep.get("segments"):
            continue  # no floor: see detect_seepage_slack
        rv = vols[vols["uid"] == int(rsv["uid"])]
        sd = max_dual[max_dual["uid"] == int(seep["uid"])].set_index(
            ["scenario", "stage"]
        )["absdual"]
        for row in rv.itertuples(index=False):
            line = _line_at(seep, float(row.value_eini))
            if line is None:
                continue
            slope, constant = line
            if slope <= 0.0:
                continue
            floor = (qmin - constant) / slope
            if not math.isfinite(floor) or floor <= 0.0:
                continue
            efin_v = float(row.value_efin)
            if abs(efin_v - floor) > vol_tol * max(1.0, abs(floor)):
                continue
            dual = float(sd.get((row.scenario, row.stage), 0.0))
            if dual <= dual_tol:
                continue
            hits.append(
                SeepageFloorHit(
                    seepage=str(seep.get("name", seep["uid"])),
                    reservoir=str(rsv.get("name", rsv["uid"])),
                    scenario=int(row.scenario),
                    stage=int(row.stage),
                    efin=efin_v,
                    floor=floor,
                    dual=dual,
                )
            )
    return hits, None


def format_hits(hits: list[SeepageFloorHit], top_n: int = 5) -> str:
    """One-line summary naming the first *top_n* cells."""
    shown = ", ".join(
        f"{h.reservoir} sc{h.scenario}/st{h.stage} efin={h.efin:.4g} "
        f"floor={h.floor:.4g} hm³ |dual|={h.dual:.3g}"
        for h in hits[:top_n]
    )
    more = f" (+{len(hits) - top_n} more)" if len(hits) > top_n else ""
    return (
        f"{len(hits)} (scenario, stage) cell(s) where efin sits at the "
        f"implied seepage floor with a nonzero seepage dual: {shown}{more}"
    )


def detect_seepage_slack(
    results_dir: Path,
    planning: dict,
    *,
    flow_tol: float = DEFAULT_FLOW_TOL,
) -> tuple[list[SeepageSlackHit], str | None]:
    """Cells where a ``max_of_lines`` seepage flow exceeds the envelope at
    the solved ``efin``.  Returns ``(hits, skip_reason)``."""
    if seepage_mode(planning) != "max_of_lines":
        return [], "seepage_mode is not max_of_lines"
    system = planning.get("system", {})
    reservoirs = system.get("reservoir_array", [])
    wanted: list[tuple[dict, dict]] = []
    for seep in system.get("reservoir_seepage_array", []):
        rsv = _by_ref(reservoirs, seep.get("reservoir"))
        if rsv is not None and seep.get("segments"):
            wanted.append((seep, rsv))
    if not wanted:
        return [], "no piecewise seepage in the planning"
    flow_ds = open_dataset(results_dir, "ReservoirSeepage/seepage_sol")
    efin_ds = open_dataset(results_dir, "Reservoir/efin_sol")
    if flow_ds is None or efin_ds is None:
        return [], "no seepage flow or Reservoir efin solution in the output"

    key = ["scenario", "stage", "uid"]
    efin = (
        _long_frame(efin_ds, {int(r["uid"]) for _, r in wanted})
        .groupby(key, as_index=False)["value"]
        .last()
    )
    flows = (
        _long_frame(flow_ds, {int(s["uid"]) for s, _ in wanted})
        .groupby(key, as_index=False)["value"]
        .max()
    )
    hits: list[SeepageSlackHit] = []
    for seep, rsv in wanted:
        ev = efin[efin["uid"] == int(rsv["uid"])].set_index(["scenario", "stage"])[
            "value"
        ]
        fv = flows[flows["uid"] == int(seep["uid"])]
        for row in fv.itertuples(index=False):
            cell = (row.scenario, row.stage)
            if cell not in ev.index:
                continue
            efin_v = float(ev[cell])
            env = envelope_at(seep["segments"], efin_v)
            flow = float(row.value)
            if flow - env <= flow_tol * max(1.0, abs(env)):
                continue
            hits.append(
                SeepageSlackHit(
                    seepage=str(seep.get("name", seep["uid"])),
                    reservoir=str(rsv.get("name", rsv["uid"])),
                    scenario=int(row.scenario),
                    stage=int(row.stage),
                    efin=efin_v,
                    envelope=env,
                    flow=flow,
                )
            )
    return hits, None


def format_slack_hits(hits: list[SeepageSlackHit], top_n: int = 5) -> str:
    """One-line summary of the non-tight ``max_of_lines`` cells."""
    shown = ", ".join(
        f"{h.reservoir} sc{h.scenario}/st{h.stage} efin={h.efin:.4g} hm³ "
        f"q={h.flow:.4g} > envelope={h.envelope:.4g} m³/s"
        for h in hits[:top_n]
    )
    more = f" (+{len(hits) - top_n} more)" if len(hits) > top_n else ""
    return (
        f"{len(hits)} (scenario, stage) cell(s) where the seepage flow exceeds "
        f"max_k(c_k + s_k·efin) (max_of_lines envelope not tight: the water "
        f"is worth more downstream than in the reservoir): {shown}{more}"
    )
