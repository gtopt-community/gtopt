# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Summary computation logic for gtopt_results_summary.

The public entry points are:

- :func:`summarize_results` — operates on a directory or ZIP file path.
- :func:`summarize_output_dict` — operates on a parsed results dict with the
  shape produced by :func:`guiservice.app._parse_results_zip`.
"""

from __future__ import annotations

import io
import os
import zipfile
from pathlib import Path
from typing import Any

import pandas as pd

from gtopt_shared import output_reader
from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.solution_csv import (
    method_of,
    parse_solution_csv,
    read_run_planning,
    resolve_objective,
    run_planning,
)
from .water_rights import right_penalties


# Known output file patterns (relative to the output directory) that the
# summary aggregator understands.  All other files are ignored — callers
# always get a well-defined KPI dict even when the output is incomplete.
_GEN_PATH = "Generator/generation_sol"
_SRMC_PATH = "Generator/srmc_sol"
_LOAD_PATH = "Demand/load_sol"
_FAIL_PATH = "Demand/fail_sol"
_BAL_DUAL = "Bus/balance_dual"
_FLOW_PATH = "Line/flow_sol"
_SOC_PATH = "Battery/vfin_sol"
_RIGHT_PATH = "FlowRight/flow_sol"
_SOLUTION = "solution"

# Group labels used when breaking down totals by technology.  Since the
# C++ solver does not tag generators with a technology, the GUI Plus
# frontend may provide a per-generator-uid technology mapping via the
# optional ``tech_map`` argument.
_DEFAULT_TECH = "other"

# Index columns of every per-block table.
_INDEX_COLS = frozenset({"scenario", "stage", "block", "phase", "scene"})

HOURS_PER_YEAR = 8760.0


def _sum_numeric(df: pd.DataFrame, skip_cols: set[str]) -> dict[str, float]:
    """Return column-wise sums for every numeric column not in skip_cols."""
    totals: dict[str, float] = {}
    for col in df.columns:
        if col in skip_cols:
            continue
        try:
            totals[col] = float(pd.to_numeric(df[col], errors="coerce").fillna(0).sum())
        except (TypeError, ValueError):
            continue
    return totals


def _is_long(df: pd.DataFrame) -> bool:
    """True for the long output layout (bare ``uid`` + ``value`` columns,
    no per-element ``uid:N`` columns).  Mirrors
    ``gtopt_check_output._reader.dataset_layout``: gtopt switched the
    solution output to long (``output_layout: "long"``) in 2026-05, so the
    summary must read both shapes.  A wide dataset always has ``uid:N``
    columns and never a bare ``uid`` column; a long one is the reverse."""
    cols = {str(c) for c in df.columns}
    return (
        "uid" in cols
        and "value" in cols
        and not any(c.startswith("uid:") for c in cols)
    )


def _per_uid_totals(df: pd.DataFrame, skip_cols: set[str]) -> dict[str, float]:
    """Per-element column sums, layout-aware.

    Wide: sum each ``uid:N`` column (keyed by that column name).  Long:
    group the single ``value`` column by ``uid`` (keyed by the bare uid
    string).  Both feed ``_extract_tech_total`` and the element counts.
    """
    if _is_long(df):
        vals = pd.to_numeric(df["value"], errors="coerce").fillna(0)
        grouped = vals.groupby(df["uid"]).sum()
        return {str(k): float(v) for k, v in grouped.items()}
    return _sum_numeric(df, skip_cols)


class _Periods:
    """Expected hours and discount factor of every output row.

    From the ``simulation`` of the run's ``planning.json``: hours = block
    duration x scenario probability.  Without it every row counts one hour
    at probability 1 and the energy totals are sums of MW.
    """

    def __init__(self, planning: dict[str, Any]) -> None:
        self.known = bool((planning.get("simulation") or {}).get("block_array"))
        if not self.known:
            return
        grid = TimeGrid.from_planning(planning)
        total = sum(grid.probabilities)
        self.prob = {
            uid: p / total if total > 0 else 1.0
            for uid, p in zip(grid.scenario_uids, grid.probabilities, strict=True)
        }
        self.hours = dict(zip(grid.block_uids, grid.durations, strict=True))
        sim = planning["simulation"]
        rate = sim.get("annual_discount_rate")
        if rate is None:
            rate = (planning.get("options") or {}).get("annual_discount_rate")
        self.discount: dict[int, float] = {}
        start = 0.0
        for st in grid.stages:
            years = start / HOURS_PER_YEAR
            factor = (1.0 + float(rate or 0.0)) ** -years
            self.discount[st.uid] = factor * st.discount_factor
            first = st.first_block
            start += sum(grid.durations[first : first + st.count_block])

    def weights(self, df: pd.DataFrame, *, discount: bool = False) -> pd.Series:
        """Hours x probability (x discount factor) of each row of *df*."""
        out = pd.Series(1.0, index=df.index)
        if not self.known:
            return out
        maps = [("scenario", self.prob), ("block", self.hours)]
        if discount:
            maps.append(("stage", self.discount))
        for col, factors in maps:
            if col in df.columns:
                out *= pd.to_numeric(df[col]).map(factors).fillna(0.0)
        return out


def _weighted(df: pd.DataFrame, weights: pd.Series) -> pd.DataFrame:
    """*df* with its element values multiplied by the row *weights*."""
    out = df.copy()
    for col in ["value"] if _is_long(df) else _value_cols(df):
        out[col] = pd.to_numeric(df[col], errors="coerce").fillna(0) * weights
    return out


def _value_cols(df: pd.DataFrame) -> list[str]:
    return [c for c in df.columns if c not in _INDEX_COLS]


def _melted(df: pd.DataFrame) -> pd.DataFrame:
    """Long frame with a string ``uid`` (accepts both layouts)."""
    if _is_long(df):
        return df.assign(uid=df["uid"].astype(str))
    ids = [c for c in df.columns if c in _INDEX_COLS]
    out = df.melt(id_vars=ids, var_name="uid", value_name="value")
    return out.assign(uid=out["uid"].str.split(":").str[-1])


def _dispatch_cost(gen: pd.DataFrame, srmc: pd.DataFrame, periods: _Periods) -> float:
    """``Σ srmc · MW · hours · probability · discount`` of the generators."""
    left, right = _melted(gen), _melted(srmc)
    keys = [
        c for c in ("scenario", "stage", "block", "uid") if c in left and c in right
    ]
    both = left.merge(right[[*keys, "value"]], on=keys, suffixes=("", "_srmc"))
    cost = pd.to_numeric(both["value"]) * pd.to_numeric(both["value_srmc"])
    return float((cost * periods.weights(both, discount=True)).sum())


def _extract_tech_total(
    per_uid_totals: dict[str, float], tech_map: dict[str, str] | None
) -> dict[str, float]:
    """Aggregate per-UID totals into per-technology totals.

    Column names are expected to follow the ``uid:<N>`` convention used by
    the gtopt output files.  When no technology map is provided, everything
    falls under ``_DEFAULT_TECH``.
    """
    by_tech: dict[str, float] = {}
    for col, val in per_uid_totals.items():
        uid_str = col.split(":", 1)[1] if col.startswith("uid:") else col
        tech = (tech_map or {}).get(uid_str, _DEFAULT_TECH)
        by_tech[tech] = by_tech.get(tech, 0.0) + val
    return by_tech


def _find_path(outputs: dict[str, Any], relpath: str) -> dict[str, Any] | None:
    """Return the outputs entry matching a parent/basename path.

    The outputs dict produced by _parse_results_zip uses keys with the
    pattern ``<parent>/<basename>``.  We look up ``Generator/generation_sol``
    directly and also under a bare ``generation_sol`` key for robustness.
    """
    if relpath in outputs:
        return outputs[relpath]
    # Fall back to just the basename
    base = relpath.split("/")[-1]
    if base in outputs:
        return outputs[base]
    return None


def _rows_to_df(entry: dict[str, Any]) -> pd.DataFrame:
    """Turn a ``{columns, data}`` entry into a pandas DataFrame."""
    cols = entry.get("columns", [])
    data = entry.get("data", [])
    if not cols or not data:
        return pd.DataFrame(columns=cols)
    return pd.DataFrame(data, columns=cols)


# ---------------------------------------------------------------------------
# Public API (dict-based)
# ---------------------------------------------------------------------------


def summarize_output_dict(
    results: dict[str, Any],
    tech_map: dict[str, str] | None = None,
    scale_objective: float | None = None,
) -> dict[str, Any]:
    """Compute KPI summary from a parsed results dict.

    The ``results`` dict has the shape produced by
    :func:`guiservice.app._parse_results_zip`:

    - ``solution``: flat dict (e.g. ``obj_value``, ``status``)
    - ``outputs``: ``{"<parent>/<basename>": {"columns": [...], "data": [...]}}``
    - ``planning`` (optional): ``simulation`` and ``options`` of the run

    Args:
        results: The parsed results dict.
        tech_map: Optional dict mapping generator UIDs (as strings) to a
            technology label.  When provided, generation is broken down by
            technology; otherwise, everything falls under ``other``.
        scale_objective: Optional override / check of the objective scale
            factor.  ``solution.csv`` already reports ``obj_value`` in
            physical units and records ``scale_objective`` in its own column,
            so this is only needed for legacy outputs written before that
            column existed (see :mod:`gtopt_shared.solution_csv`).  When it
            disagrees with the column a
            :class:`~gtopt_shared.solution_csv.ScaleObjectiveMismatchError`
            is raised.

    Returns:
        A dict with the following keys (all values are plain Python types):

        - ``status`` (int | str | None) — solver status from ``solution.csv``
        - ``obj_value`` (float | None) — objective in physical cost units
        - ``obj_value_raw`` (float | None) — LP-raw objective
          (``obj_value / scale_objective``; ``None`` if the factor is unknown)
        - ``scale_objective`` (float | None) — objective scale factor
        - ``obj_convention`` (str | None) — how ``obj_value`` was read
          (``column`` / ``physical`` / ``legacy-raw``)
        - ``energy_in_mwh`` (bool) — whether the totals below are expected
          energies [MWh] (MW x block hours x scenario probability); False
          without ``planning``: they are then plain sums of MW
        - ``total_generation`` (float) — Generator/generation_sol
        - ``generation_by_tech`` (dict[str, float])
        - ``total_cost_generation`` (float | None) — variable cost of the
          dispatch, Σ Generator/srmc_sol x energy x stage discount factor
          [USD]; None without ``srmc_sol``
        - ``total_load`` (float) — Demand/load_sol
        - ``total_unserved`` (float) — Demand/fail_sol
        - ``peak_unserved`` (float) — max single-block unserved load
        - ``n_generators`` (int)
        - ``n_buses`` (int)
        - ``n_lines`` (int)
        - ``lmp_min`` / ``lmp_max`` / ``lmp_mean`` (float | None) — from
          Bus/balance_dual [USD/MWh]; the mean is over the buses, weighted by
          hours and probability
        - ``water_right_penalties`` (dict[str, float]) — per FlowRight, the
          priced shortfall or use [USD, expected, discounted]: a model term,
          not part of ``total_cost_generation``
        - ``total_water_right_penalty`` (float) — their sum [USD]
        - ``water_right_undelivered_hm3`` (dict[str, float]) — water missing
          to each right [hm3, expected]
        - ``n_blocks`` (int) — number of (scenario, stage, block) rows in Generator/generation_sol
    """
    outputs = results.get("outputs", {})
    solution = results.get("solution", {})

    summary: dict[str, Any] = {
        "status": solution.get("status"),
        "obj_value": None,
        "obj_value_raw": None,
        "scale_objective": None,
        "obj_convention": None,
        "energy_in_mwh": False,
        "total_generation": 0.0,
        "generation_by_tech": {},
        "total_cost_generation": None,
        "total_load": 0.0,
        "total_unserved": 0.0,
        "peak_unserved": 0.0,
        "n_generators": 0,
        "n_buses": 0,
        "n_lines": 0,
        "lmp_min": None,
        "lmp_max": None,
        "lmp_mean": None,
        "n_blocks": 0,
        "water_right_penalties": {},
        "total_water_right_penalty": 0.0,
        "water_right_undelivered_hm3": {},
    }

    objective = resolve_objective(solution, scale_objective=scale_objective)
    if objective is not None:
        summary["obj_value"] = objective.value
        summary["obj_value_raw"] = objective.raw
        summary["scale_objective"] = objective.scale_objective
        summary["obj_convention"] = objective.convention

    # Indexing columns present in every per-block CSV.
    skip_cols = set(_INDEX_COLS)
    periods = _Periods(results.get("planning") or {})
    summary["energy_in_mwh"] = periods.known

    def _energy(df: pd.DataFrame) -> dict[str, float]:
        """Expected energy per element [MWh]."""
        return _per_uid_totals(_weighted(df, periods.weights(df)), skip_cols)

    def _n_blocks(df: pd.DataFrame) -> int:
        """Distinct block count (long) or row count (wide fallback)."""
        if _is_long(df) and "block" in df.columns:
            return int(df["block"].nunique())
        return len(df)

    def _n_elements(df: pd.DataFrame, per_uid: dict[str, float]) -> int:
        """Element count — distinct ``uid`` (long) or ``uid:N`` column
        count (wide, == len(per_uid))."""
        if _is_long(df):
            return int(df["uid"].nunique())
        return len(per_uid)

    def _value_series(df: pd.DataFrame):
        """Numeric data series for min/max/mean stats, layout-aware: the
        ``value`` column (long) or every non-index column flattened (wide)."""
        if _is_long(df):
            return pd.to_numeric(df["value"], errors="coerce").dropna()
        cols = [c for c in df.columns if c not in skip_cols]
        if not cols:
            return pd.Series(dtype=float)
        return pd.to_numeric(df[cols].stack(), errors="coerce").dropna()

    # Generation
    gen = _find_path(outputs, _GEN_PATH)
    if gen is not None:
        df = _rows_to_df(gen)
        totals = _energy(df)
        summary["total_generation"] = float(sum(totals.values()))
        summary["generation_by_tech"] = _extract_tech_total(totals, tech_map)
        summary["n_generators"] = _n_elements(df, totals)
        summary["n_blocks"] = _n_blocks(df)

        srmc = _find_path(outputs, _SRMC_PATH)
        if srmc is not None:
            summary["total_cost_generation"] = _dispatch_cost(
                df, _rows_to_df(srmc), periods
            )

    # Water rights: penalties and missing water, apart from the cost.
    rights = _find_path(outputs, _RIGHT_PATH)
    if rights is not None and periods.known:
        found = right_penalties(
            results["planning"], _melted(_rows_to_df(rights)), periods.weights
        )
        summary["water_right_penalties"] = found["penalty"]
        summary["total_water_right_penalty"] = float(sum(found["penalty"].values()))
        summary["water_right_undelivered_hm3"] = found["undelivered"]

    # Load
    load = _find_path(outputs, _LOAD_PATH)
    if load is not None:
        df = _rows_to_df(load)
        summary["total_load"] = float(sum(_energy(df).values()))

    # Unserved demand
    fail = _find_path(outputs, _FAIL_PATH)
    if fail is not None:
        df = _rows_to_df(fail)
        summary["total_unserved"] = float(sum(_energy(df).values()))
        # Peak single-cell unserved across all cells
        vals = _value_series(df)
        summary["peak_unserved"] = float(vals.max()) if not vals.empty else 0.0

    # LMPs from balance_dual
    bal = _find_path(outputs, _BAL_DUAL)
    if bal is not None:
        df = _rows_to_df(bal)
        vals = _value_series(df)
        if not vals.empty:
            summary["lmp_min"] = float(vals.min())
            summary["lmp_max"] = float(vals.max())
            hours = periods.weights(df)
            total = sum(_per_uid_totals(_weighted(df, hours), skip_cols).values())
            n_cols = 1 if _is_long(df) else len(_value_cols(df))
            weight = float(hours.sum()) * n_cols
            summary["lmp_mean"] = float(total / weight) if weight > 0 else None
        summary["n_buses"] = _n_elements(df, _per_uid_totals(df, skip_cols))

    # Line count (from flow_sol) if available.  Falls back to the legacy
    # ``flowp_sol`` stem when the case was produced by a pre-unified-flow
    # gtopt build.
    flow = _find_path(outputs, _FLOW_PATH) or _find_path(outputs, "Line/flowp_sol")
    if flow is not None:
        df = _rows_to_df(flow)
        summary["n_lines"] = _n_elements(df, _per_uid_totals(df, skip_cols))

    return summary


# ---------------------------------------------------------------------------
# Public API (filesystem-based)
# ---------------------------------------------------------------------------


# Stream keys of every output layout come from
# :func:`gtopt_shared.output_reader.stream_key` (``per_phase`` / ``per_scene``
# hive Parquet, CSV shards ``_s<N>[_p<M>]``, single files).
# Partition columns: pandas materialises them from a hive leaf's directories
# (per_phase) or reads ``phase`` from the file (per_scene); they duplicate
# scenario/stage, so they are dropped and both layouts yield the same frame.
_PARTITION_COLS = ("scene", "phase")


def _output_key(parts: list[str]) -> str | None:
    """Map a relative output path (split on ``/``) to ``<Class>/<stem>``,
    or ``None`` for files that are not output tables."""
    return output_reader.stream_key("/".join(parts))


def _read_table(name: str, raw: bytes | Path) -> pd.DataFrame:
    """Read one CSV / Parquet output file (path or in-memory bytes)."""
    src: Any = raw if isinstance(raw, Path) else io.BytesIO(raw)
    if name.lower().endswith(".parquet"):
        df = pd.read_parquet(src)
        return df.drop(columns=[c for c in _PARTITION_COLS if c in df.columns])
    compression: Any = "infer"
    if not isinstance(raw, Path):
        if name.endswith(".gz"):
            compression = "gzip"
        elif name.endswith(".zst"):
            compression = "zstd"
    df = pd.read_csv(src, compression=compression)
    return df.drop(columns=[c for c in _PARTITION_COLS if c in df.columns])


def _collect(
    results: dict[str, Any], frames: dict[str, list[pd.DataFrame]]
) -> dict[str, Any]:
    """Concatenate the per-shard frames into ``results['outputs']``."""
    for key, parts in sorted(frames.items()):
        df = pd.concat(parts, ignore_index=True) if len(parts) > 1 else parts[0]
        results["outputs"][key] = {
            "columns": list(df.columns),
            "data": df.values.tolist(),
        }
    return results


def _read_output_dir(path: Path) -> dict[str, Any]:
    """Walk an output directory and build a dict mimicking _parse_results_zip."""
    results: dict[str, Any] = {"solution": {}, "outputs": {}, "terminal_output": ""}
    results["planning"] = read_run_planning(path)
    frames: dict[str, list[pd.DataFrame]] = {}
    for full in sorted(path.rglob("*")):
        if not full.is_file():
            continue
        parts = list(full.relative_to(path).parts)
        try:
            if parts == ["solution.csv"]:
                results["solution"] = parse_solution_csv(
                    full.read_text(encoding="utf-8"), method_of(results["planning"])
                )
                continue
            key = _output_key(parts)
            if key is None:
                continue
            # Read before registering the key: an unreadable shard must not
            # leave an empty frame list behind (``_collect`` indexes [0]).
            df = _read_table(full.name, full)
            frames.setdefault(key, []).append(df)
        except (OSError, ValueError, pd.errors.ParserError):
            continue
    return _collect(results, frames)


def _read_zip(path: Path) -> dict[str, Any]:
    """Parse a results ZIP into the same dict shape as _parse_results_zip."""
    # Defer the import to avoid creating a circular dependency at import time.
    try:
        # pylint: disable=import-outside-toplevel
        from guiservice.app import _parse_results_zip
    except ImportError:
        _parse_results_zip = None

    if _parse_results_zip is not None:
        with open(path, "rb") as fh:
            return _parse_results_zip(fh.read())

    # Fallback: do the parse inline
    results: dict[str, Any] = {"solution": {}, "outputs": {}, "terminal_output": ""}
    frames: dict[str, list[pd.DataFrame]] = {}
    with zipfile.ZipFile(path, "r") as zf:
        plan = next((n for n in zf.namelist() if n.endswith("planning.json")), None)
        results["planning"] = {} if plan is None else run_planning(zf.read(plan))
        for name in sorted(zf.namelist()):
            parts = [p for p in name.split("/") if p]
            if not parts or name.endswith("/"):
                continue
            try:
                if parts[-1] == "solution.csv":
                    results["solution"] = parse_solution_csv(
                        zf.read(name).decode("utf-8"), method_of(results["planning"])
                    )
                    continue
                key = _output_key(parts)
                if key is None:
                    continue
                df = _read_table(parts[-1], zf.read(name))
                frames.setdefault(key, []).append(df)
            except (OSError, ValueError, pd.errors.ParserError):
                continue
    return _collect(results, frames)


def summarize_results(
    source: str | os.PathLike[str],
    tech_map: dict[str, str] | None = None,
    scale_objective: float | None = None,
) -> dict[str, Any]:
    """Summarize results from a directory or ZIP file path.

    Args:
        source: Path to a directory or ZIP file containing gtopt output files.
        tech_map: Optional per-UID technology mapping (see
            :func:`summarize_output_dict`).
        scale_objective: Optional objective-scale override for legacy
            outputs / consistency check (see :func:`summarize_output_dict`).

    Returns:
        A KPI summary dict (see :func:`summarize_output_dict`).
    """
    path = Path(source)
    if not path.exists():
        raise FileNotFoundError(f"No such file or directory: {path}")
    if path.is_dir():
        results = _read_output_dir(path)
    elif path.suffix.lower() == ".zip":
        results = _read_zip(path)
    else:
        raise ValueError(f"Expected a directory or .zip file, got {path}")
    return summarize_output_dict(
        results, tech_map=tech_map, scale_objective=scale_objective
    )
