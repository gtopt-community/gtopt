# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared certification of converter-written cut files (plp2gtopt,
plexos2gtopt, ...).

The converters write their ``boundary_cuts.csv`` themselves; this module
adds the manifest from the generated planning (horizon, stages, phases,
scenes, discount) plus the converter-specific identity (source files,
per-state source variable, unit conversions), optionally validates the
cuts, and signs.  The hashing, manifest layout and signing are those of
:mod:`gtopt_cuts.emit` — one implementation for every origin.
"""

from __future__ import annotations

import math
from collections.abc import Iterable
from pathlib import Path
from typing import Any

from .canonical import read_cut_csv
from .emit import write_cut_file
from .manifest import (
    manifest_path_for,
    new_manifest,
    sha256_file,
    signature_path_for,
)
from .parquet_io import write_cut_parquet
from .signing import SecretKey, parse_secret_key
from .validate import validate_cuts


#: ``--cut-format`` choices of the converters.
CUT_FORMATS = ("text", "parquet")


class CutValidationError(RuntimeError):
    """``--cut-validate`` found a cut above the true cost-to-go."""


def planning_horizon(planning: dict[str, Any]) -> tuple[float, int, int]:
    """(end hours of the last stage, #stages, #phases) of a planning."""
    sim = planning.get("simulation", {})
    durations = [float(b.get("duration", 1.0)) for b in sim.get("block_array", [])]
    stages = sim.get("stage_array", [])
    hours = 0.0
    if stages:
        last = stages[-1]
        first = int(last.get("first_block", 0))
        count = int(last.get("count_block", len(durations) - first))
        hours = sum(durations[: first + count], 0.0)
    return hours, len(stages), len(sim.get("phase_array", [])) or 1


#: Hours per year of gtopt's annual discount (``(1+r)^(-t/8760)``).
_HOURS_PER_YEAR = 8760.0


def planning_discount_rate(planning: dict[str, Any]) -> tuple[float, str]:
    """(annual rate, where it came from) as gtopt resolves it.

    ``simulation.annual_discount_rate``, else ``options.annual_discount_rate``
    (the same precedence as gtopt), else 0.
    """
    for section in ("simulation", "options"):
        rate = planning.get(section, {}).get("annual_discount_rate")
        if rate is not None:
            return float(rate), f"{section}.annual_discount_rate"
    return 0.0, "default (no annual_discount_rate in the planning)"


def _annual_df(rate: float, hours: float) -> float:
    return math.exp(-math.log1p(rate) * hours / _HOURS_PER_YEAR)


def planning_phases(
    planning: dict[str, Any], rate: float
) -> tuple[list[dict[str, Any]], bool]:
    """Manifest phase table of a planning + whether stages override discounts.

    Each phase: ``uid``, ``start_hours``, ``end_hours``, ``num_stages`` and
    ``discount_factor_end`` -- the present-value factor the cost after the
    phase end carries in the generated case, as gtopt applies it
    (``StageLP::discount_factor`` = annual factor x the stage's own
    ``discount_factor``): the annual factor at the phase end times the
    override of the first stage after the phase, or of the phase's last
    stage at the horizon end (PLP discounts its planes with the last
    stage's ``1/FactTasa``); and ``discount_factor_last`` -- the same
    annual factor times the override of the phase's OWN last stage (the
    rule a target applies at its horizon end, which a boundary splice
    compares against; equal to ``discount_factor_end`` for the last
    phase).  Default phase: one phase uid 0 over every
    stage, as gtopt builds it.
    """
    sim = planning.get("simulation", {})
    durations = [float(b.get("duration", 1.0)) for b in sim.get("block_array", [])]
    stages = sim.get("stage_array", [])
    spans: list[tuple[float, float]] = []
    overrides: list[float] = []
    for st in stages:
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", len(durations) - first))
        t0 = sum(durations[:first], 0.0)
        spans.append((t0, t0 + sum(durations[first : first + count], 0.0)))
        df = st.get("discount_factor")
        overrides.append(1.0 if df is None else float(df))
    has_overrides = any(
        st.get("discount_factor") is not None and float(st["discount_factor"]) != 1.0
        for st in stages
    )
    out: list[dict[str, Any]] = []
    for i, ph in enumerate(sim.get("phase_array") or [{"uid": 0}]):
        if ph.get("active", 1) in (0, False):
            continue
        first = int(ph.get("first_stage", 0))
        count = ph.get("count_stage")
        last = len(spans) if count is None else min(len(spans), first + int(count))
        if last <= first:
            continue
        end = spans[last - 1][1]
        ov = overrides[last] if last < len(overrides) else overrides[last - 1]
        annual_end = _annual_df(rate, end)
        out.append(
            {
                "uid": int(ph.get("uid", i)),
                "start_hours": spans[first][0],
                "end_hours": end,
                "num_stages": last - first,
                "discount_factor_end": annual_end * ov,
                "discount_factor_last": annual_end * overrides[last - 1],
            }
        )
    return out, has_overrides


def planning_scenes(planning: dict[str, Any]) -> list[dict[str, Any]]:
    """Scene uids with their (unnormalized) probabilities."""
    sim = planning.get("simulation", {})
    scenarios = sim.get("scenario_array", [])
    out = []
    for i, sc in enumerate(sim.get("scene_array", [])):
        first = int(sc.get("first_scenario", 0))
        count = int(sc.get("count_scenario", len(scenarios) - first))
        prob = sum(
            (
                float(s.get("probability_factor", 1.0))
                for s in scenarios[first : first + count]
            ),
            0.0,
        )
        out.append({"uid": int(sc.get("uid", i)), "probability": prob})
    return out


def element_uids(planning: dict[str, Any], array: str) -> dict[str, int]:
    """``name -> uid`` of one ``system.<array>``."""
    return {
        str(e.get("name")): int(e.get("uid", -1))
        for e in planning.get("system", {}).get(array, [])
    }


def hash_source_files(paths: Iterable[Path]) -> list[dict[str, str]]:
    """``[{name, sha256}]`` of the existing files among @paths."""
    return [{"name": p.name, "sha256": sha256_file(p)} for p in paths if p.is_file()]


def load_sign_key(path: str | Path | None) -> SecretKey | None:
    """The signing key of ``--cut-sign-key`` (None when not given)."""
    if not path:
        return None
    return parse_secret_key(Path(path).read_text(encoding="ascii"))


# pylint: disable-next=too-many-arguments
def certify_converted_cuts(
    csv_path: Path,
    *,
    origin: str,
    tool: str,
    version: str,
    planning: dict[str, Any],
    states: list[dict[str, Any]],
    source: dict[str, Any],
    layout: str,
    sign_key: SecretKey | None = None,
    validate: tuple[Path, str] | None = None,
    cut_format: str = "text",
    **manifest_kw: Any,
) -> Path:
    """Write ``<csv>.manifest.json`` (+ signature) for a converter CSV.

    The representative point is the end of the generated horizon (the cuts
    value the cost after it).  @validate = ``(tail_case, gtopt_bin)`` runs
    the costly lower-bound check first; a passing check with a key
    certifies ``validated``, a failing one raises
    :class:`CutValidationError`.  Extra @manifest_kw go to
    :func:`gtopt_cuts.manifest.new_manifest`.

    @cut_format ``parquet`` also writes ``<csv stem>.parquet`` in the
    certified Parquet layout with the SAME manifest bytes and signature
    embedded (same canonical hash) and returns that path, which the case
    should reference; ``text`` (default) returns @csv_path.
    """
    if cut_format not in CUT_FORMATS:
        raise ValueError(f"unknown cut format '{cut_format}' (text or parquet)")
    table = read_cut_csv(csv_path)
    level = "imported"
    if validate is not None:
        res = validate_cuts(table, Path(validate[0]), validate[1])
        if not res.ok:
            raise CutValidationError(
                f"{csv_path}: {len(res.violations)} invalid cut(s): "
                + "; ".join(res.violations[:5])
            )
        level = "validated"
    hours, nstages, nphases = planning_horizon(planning)
    rate, rate_source = planning_discount_rate(planning)
    manifest_kw.setdefault("annual_discount_rate", rate)
    source = {**source, "discount_rate_from": rate_source}
    phases, has_overrides = planning_phases(
        planning, float(manifest_kw["annual_discount_rate"])
    )
    manifest_kw.setdefault("phases", phases)
    manifest_kw.setdefault("stage_discount_overrides", has_overrides)
    manifest = new_manifest(
        origin=origin,
        tool=tool,
        version=version,
        case_name=str(planning.get("system", {}).get("name", "")),
        horizon_hours=hours,
        num_stages=nstages,
        num_phases=nphases,
        representative_hours=hours,
        layout=layout,
        scenes=planning_scenes(planning),
        states=states,
        source=source,
        **manifest_kw,
    )
    out = write_cut_file(
        table, manifest, csv_path, sign_key=sign_key, level=level, keep_csv=True
    )
    if cut_format == "parquet":
        sig = signature_path_for(csv_path)
        out = write_cut_parquet(
            csv_path.with_suffix(".parquet"),
            table,
            manifest_path_for(csv_path).read_bytes(),
            sig.read_bytes() if sig.is_file() else None,
        )
    return out
