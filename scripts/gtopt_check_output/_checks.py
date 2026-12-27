# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Output validation checks and power-system indicators."""

from __future__ import annotations

import logging
from collections.abc import Iterable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared import output_reader
from gtopt_shared.checks import severity_rank
from gtopt_shared.parallel import Task, run_ordered
from gtopt_shared.solution_csv import (
    parse_solution_csv,
    planning_method,
    resolve_objective,
)

from ._loss_arbitrage import (
    THERMAL_COST_INVALIDATED,
    LossArbitrageReport,
    detect_loss_arbitrage,
    detect_loss_thermal_cost_invalidated,
    format_table_lines,
)
from ._battery_simultaneity import (
    CHECK_ID as BATTERY_SIMULTANEITY_CHECK_ID,
    DEFAULT_TOL as DEFAULT_BATTERY_SIMULTANEITY_TOL,
    compute_battery_simultaneity,
    format_simultaneity_lines,
)
from ._loss_exposure import (
    CHECK_ID as LOSS_EXPOSURE_CHECK_ID,
    compute_loss_thermal_cost_exposure,
    format_exposure_lines,
)
from ._negative_dual_attribution import (
    compute_negative_dual_attribution,
    format_attribution_lines,
)
from ._negative_duals import (
    CHECK_ID as NEG_DUAL_CHECK_ID,
    DEFAULT_NEG_DUAL_TOP_N,
    DEFAULT_NEG_DUAL_WARN_SHARE,
    LOSS_ARBITRAGE_HINT,
    compute_negative_dual_stats,
    format_negative_dual_lines,
    status_line,
    top_buses_line,
)
from ._seepage_floor import (
    CHECK_ID as SEEPAGE_FLOOR_CHECK_ID,
    detect_seepage_floor,
    detect_seepage_slack,
    format_slack_hits as format_seepage_slack_hits,
    format_hits as format_seepage_floor_hits,
)
from ._spill_below_vmax import (
    CHECK_ID as SPILL_BELOW_VMAX_CHECK_ID,
    KIND_FICTITIOUS as SPILL_KIND_FICTITIOUS,
    KIND_PULSE as SPILL_KIND_PULSE,
    KIND_RISE as SPILL_KIND_RISE,
    detect_spill_below_vmax,
    format_hits as format_spill_below_vmax_hits,
    summarize as summarize_spill_below_vmax,
)
from ._finding import Finding
from ._fictitious_losses import join_loss_findings
from ._price_split import compute_price_split, format_split_lines
from ._hydro_negative_lmp import (
    CHECK_ID as HYDRO_NEG_LMP_CHECK_ID,
    compute_hydro_negative_lmp,
    format_hydro_lines,
)
from ._neg_lmp_impacts import (
    CHECK_ID as NEG_LMP_IMPACTS_CHECK_ID,
    compute_negative_lmp_impacts,
    format_impact_lines,
)
from . import _sealed
from ._loss_model import resolve_line_specs
from ._partitions import StreamSpec, iter_partitions, open_streams
from ._reader import (
    BlockWeights,
    get_generator_info,
    get_generator_profile_info,
    get_stage_durations,
    open_dataset,
    open_dataset_direct,
    streaming_pairwise_weighted_sum,
    streaming_sol_weighted_sum,
    streaming_sol_weighted_sum_per_uid,
    streaming_sqr_weighted_sum_per_uid,
    streaming_stage_weighted_sum,
    streaming_uid_stats,
)
from ._resolve import CaseFields, fields_of
from ._store import StreamStore

log = logging.getLogger(__name__)

#: A reservoir volume above ``-LEVEL_TOL`` [hm3] is not negative.
LEVEL_TOL = 1e-3


@dataclass
class OutputReport:
    """Aggregated output analysis report."""

    findings: list[Finding] = field(default_factory=list)
    indicators: dict = field(default_factory=dict)

    @property
    def ok(self) -> bool:
        return not any(f.severity == "CRITICAL" for f in self.findings)


# ---------------------------------------------------------------------------
# Individual checks
# ---------------------------------------------------------------------------


def check_expected_files(results_dir: Path) -> list[Finding]:
    """Verify that key output files exist."""
    findings: list[Finding] = []
    required = [
        ("solution", "solution status"),
        ("Generator/generation_sol", "generator dispatch"),
        ("Bus/balance_dual", "bus marginal prices (LMPs)"),
    ]
    # `Demand/fail_sol` is not listed: a sparse stream
    # (`output_dense_continuous = false`) without non-zero rows may have no
    # file (`output_write_empty = false`), so its absence means "no load
    # shedding", reported by `check_load_shedding`.
    expected = [
        ("Demand/load_sol", "demand served"),
        ("Line/flow_sol", "line flows (signed)"),
    ]

    # Cheap existence probe — DO NOT call `read_table` here.  On wide
    # hive-partitioned streams (Generator/generation_sol, etc.)
    # `pd.read_parquet` would materialise the entire ~70 GB dataset in
    # pandas RAM just to answer "does this exist?".  A filesystem
    # `exists()` / glob check is the right tool.
    def _stem_present(stem: str) -> bool:
        if output_reader.find_stream(results_dir, stem) is not None:
            return True
        # Sealed (confidential market mode): present, maybe unreadable.
        return _sealed.stream_present(results_dir, stem)

    for stem, label in required:
        if not _stem_present(stem):
            findings.append(
                Finding(
                    "expected_files",
                    "CRITICAL",
                    f"missing required output: {label} ({stem})",
                )
            )

    for stem, label in expected:
        if not _stem_present(stem):
            findings.append(
                Finding(
                    "expected_files",
                    "INFO",
                    f"optional output not found: {label} ({stem})",
                )
            )

    if not findings:
        findings.append(
            Finding("expected_files", "INFO", "all expected output files present")
        )
    return findings


def check_inputs(planning: dict, results_dir: Path) -> list[Finding]:
    """Input tables of the planning that a check needed and did not find:
    the values they hold are unknown to the checks."""
    missing = sorted(fields_of(planning, results_dir).missing)
    if not missing:
        return []
    return [
        Finding(
            "inputs",
            "INFO",
            f"input table(s) not found, their values are unknown to the checks: "
            f"{', '.join(missing)}",
        )
    ]


def check_load_shedding(results_dir: Path, planning: dict) -> list[Finding]:
    """Check for unserved demand (load shedding).  Streaming aggregation —
    never materialises the full Demand/fail_sol dataset in memory."""
    findings: list[Finding] = []
    fail_ds = open_dataset(results_dir, "Demand/fail_sol")
    if fail_ds is None:
        # No stream: no non-zero unserved load was written (gtopt writes
        # no file for a stream without rows), or demand has no fail column.
        if _sealed.stream_present(results_dir, "Demand/fail_sol"):
            return findings
        if output_reader.find_stream(results_dir, "Demand/load_sol") is None:
            text = "load shedding: not available (no Demand output written)"
        else:
            text = "no load shedding (no Demand/fail_sol rows written)"
        findings.append(Finding("load_shedding", "INFO", text))
        return findings

    stats = streaming_uid_stats(fail_ds)
    if not stats:
        return findings
    total_shed = stats["sum"]
    max_shed = stats["max"]

    if total_shed > 0.01:
        # Energy = Σ fail × duration(block).  Stream over partition batches
        # so even a 70 GB pandas equivalent stays at one batch (~80 MB)
        # in memory at a time.
        durations = BlockWeights(planning)
        energy_shed = streaming_sol_weighted_sum(fail_ds, durations)
        findings.append(
            Finding(
                "load_shedding",
                "WARNING",
                f"load shedding detected: total={total_shed:.2f} MW, "
                f"max={max_shed:.2f} MW, energy={energy_shed:.1f} MWh"
                f"{durations.note}",
            )
        )
    else:
        findings.append(
            Finding("load_shedding", "INFO", "no load shedding (all demand served)")
        )
    return findings


def check_generation_vs_demand(results_dir: Path, planning: dict) -> list[Finding]:
    """Compare the energy generated with the demand served [MWh]."""
    findings: list[Finding] = []
    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    load_ds = open_dataset(results_dir, "Demand/load_sol")

    if gen_ds is None or load_ds is None:
        return findings

    weights = BlockWeights(planning)
    gen_total = streaming_sol_weighted_sum(gen_ds, weights)
    load_total = streaming_sol_weighted_sum(load_ds, weights)

    if gen_total < load_total * 0.99:
        findings.append(
            Finding(
                "gen_vs_demand",
                "WARNING",
                f"total generation ({gen_total:.1f} MWh) < demand "
                f"({load_total:.1f} MWh){weights.note}",
            )
        )
    else:
        ratio = gen_total / load_total if load_total > 0 else float("inf")
        findings.append(
            Finding(
                "gen_vs_demand",
                "INFO",
                f"generation/demand ratio: {ratio:.4f} (gen={gen_total:.1f} MWh, "
                f"demand={load_total:.1f} MWh){weights.note}",
            )
        )
    return findings


def compute_energy_by_type(
    results_dir: Path, planning: dict
) -> tuple[list[Finding], dict]:
    """Compute energy production (MWh) by generator type — streaming.

    Old version materialised `Generator/generation_sol` as a wide pandas
    DataFrame (6.6M rows × 1335 cols × 8 bytes ≈ 71 GB) and then walked
    every cell via a per-uid Python `for idx, val in df[col].items()`
    inner loop.  Both the materialisation and the row-by-row walk were
    catastrophic on the 2-year case — the 80 GB WSL OOM.  The new path
    asks `pyarrow.dataset.scanner()` to yield per-partition record
    batches (~80 MB each), aggregates per-uid sums in C++-backed
    Arrow code, then multiplies by the per-block duration via a
    weighted streaming sum.
    """
    findings: list[Finding] = []
    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    if gen_ds is None:
        return findings, {}

    gen_info = get_generator_info(planning)
    durations = BlockWeights(planning)

    # Build uid → type mapping
    uid_type: dict[int, str] = {}
    for _, row in gen_info.iterrows():
        uid_type[int(row["uid"])] = row["type"]

    # Per-uid energy = Σ value(s,t,b) · duration(b).  Pass `coef_per_uid=1`
    # to get the duration-weighted per-uid totals.  pyarrow streams over
    # partitions; peak memory is one record batch.
    uid_energy = streaming_sol_weighted_sum_per_uid(gen_ds, durations)
    if not uid_energy:
        return findings, {}

    energy_by_type: dict[str, float] = {}
    for uid, energy in uid_energy.items():
        gtype = uid_type.get(uid, "unknown")
        energy_by_type[gtype] = energy_by_type.get(gtype, 0.0) + energy

    # Import classify_type for category grouping
    try:
        from plp2gtopt.tech_classify import classify_type, type_label  # noqa: PLC0415
    except ImportError:

        def classify_type(gtype: str) -> str:
            return gtype

        def type_label(gtype: str) -> str:
            return gtype

    total = sum(energy_by_type.values())
    findings.append(
        Finding(
            "energy_by_type",
            "INFO",
            f"total energy production: {total:.1f} MWh{durations.note}",
        ),
    )

    # Per-type breakdown
    for gtype, energy in sorted(energy_by_type.items(), key=lambda x: -x[1]):
        pct = 100 * energy / total if total > 0 else 0
        label = type_label(gtype)
        findings.append(
            Finding(
                "energy_by_type",
                "INFO",
                f"  {label:30s}: {energy:12.1f} MWh ({pct:5.1f}%)",
            )
        )

    # Category summary (hydro / thermal / renewable)
    energy_by_cat: dict[str, float] = {}
    for gtype, energy in energy_by_type.items():
        cat = classify_type(gtype)
        energy_by_cat[cat] = energy_by_cat.get(cat, 0.0) + energy
    if len(energy_by_cat) > 1:
        findings.append(
            Finding("energy_by_type", "INFO", "  --- by category ---"),
        )
        for cat, energy in sorted(energy_by_cat.items(), key=lambda x: -x[1]):
            pct = 100 * energy / total if total > 0 else 0
            findings.append(
                Finding(
                    "energy_by_type",
                    "INFO",
                    f"  {cat:30s}: {energy:12.1f} MWh ({pct:5.1f}%)",
                )
            )
    return findings, energy_by_type


def _line_loading(results_dir: Path, planning: dict) -> dict[int, tuple[float, float]]:
    """``{line uid: (largest loading, largest |flow| [MW])}``.

    The loading of a block is the flow over the limit of ITS direction in
    that block (``tmax_ab`` / ``tmax_ba``, a schedule or an input table
    too); 0 where the line has no limit or the limit is unknown.
    """
    lines = planning.get("system", {}).get("line_array", []) or []
    fields = fields_of(planning, results_dir)

    def limits(*names: str) -> dict[int, Any]:
        out = {}
        for ln in lines:
            out[int(ln.get("uid", 0))] = next(
                (ln[n] for n in names if ln.get(n) is not None), None
            )
        return out

    sides = ((1.0, limits("tmax_ab", "tmax")), (-1.0, limits("tmax_ba", "tmax")))
    # The signed flow, else the directional pair of older outputs.
    streams: StreamSpec = {"flow": ("Line/flow_sol", None)}
    if open_dataset(results_dir, "Line/flow_sol") is None:
        streams = {
            "flow": ("Line/flowp_sol", None),
            "back": ("Line/flown_sol", None),
        }
    out: dict[int, tuple[float, float]] = {}
    datasets = open_streams(results_dir, streams)
    for frames in iter_partitions(datasets, streams, "flow"):
        parts = [frames["flow"]]
        back = frames.get("back")
        if back is not None:
            parts.append(back.assign(value=-back["value"]))
        frame = pd.concat([p for p in parts if p is not None], ignore_index=True)
        load = np.zeros(len(frame))
        for sign, limit in sides:
            flow = frame["value"].to_numpy() * sign
            rows = np.flatnonzero(flow > 0.0)
            tmax = fields.at("Line", limit, frame.iloc[rows])
            has_limit = tmax > 0.0
            load[rows[has_limit]] = flow[rows[has_limit]] / tmax[has_limit]
        worst = (
            frame.assign(load=load, flow=frame["value"].abs())
            .groupby("uid")[["load", "flow"]]
            .max()
        )
        for uid, use, flow in zip(worst.index, worst["load"], worst["flow"]):
            old = out.get(int(uid), (0.0, 0.0))
            out[int(uid)] = (max(old[0], float(use)), max(old[1], float(flow)))
    return out


def _flowgate_loading(
    results_dir: Path, planning: dict
) -> dict[int, tuple[float, float, str]]:
    """``{flowgate uid: (largest loading, its flow [MW], its limit)}``.

    The loading of a block is ``flow / max_flow`` for a flow above 0 and
    ``flow / min_flow`` for one below 0.  A limit on the other side of 0
    (a flow that is required) has no such ratio: it counts as 1 where the
    flow is at the limit or beyond, else as 0.
    """
    rows = planning.get("system", {}).get("flowgate_array", []) or []
    streams: StreamSpec = {"flow": ("Flowgate/flow_sol", None)}
    datasets = open_streams(results_dir, streams)
    if not rows or datasets["flow"] is None:
        return {}
    fields = fields_of(planning, results_dir)
    out: dict[int, tuple[float, float, str]] = {}
    for frames in iter_partitions(datasets, streams, "flow"):
        frame = frames["flow"]
        if frame is None:
            continue
        for name, sign in (("max_flow", 1.0), ("min_flow", -1.0)):
            raw = {int(r.get("uid", 0)): r.get(name) for r in rows}
            limit = sign * fields.at("Flowgate", raw, frame)
            known = ~np.isnan(limit)
            limit = limit[known]
            flow = sign * frame["value"].to_numpy()[known]
            load = np.where(flow >= limit - 1e-6 * np.abs(limit) - 1e-3, 1.0, 0.0)
            ratio = limit > 0.0
            load[ratio] = np.maximum(flow[ratio] / limit[ratio], 0.0)
            part = pd.DataFrame(
                {"uid": frame["uid"].to_numpy()[known], "load": load, "flow": flow}
            )
            for uid, at in part.groupby("uid")["load"].idxmax().items():
                use, worst = float(part.at[at, "load"]), float(part.at[at, "flow"])
                key = int(str(uid))
                if use > out.get(key, (-1.0,))[0]:
                    out[key] = (use, sign * worst, name)
    return out


def _flowgate_ranking(results_dir: Path, planning: dict, top_n: int) -> list[Finding]:
    """The flowgates by loading, as the lines."""
    loading = _flowgate_loading(results_dir, planning)
    if not loading:
        return []
    names = {
        int(r.get("uid", 0)): str(r.get("name", f"uid:{r.get('uid', 0)}"))
        for r in planning["system"]["flowgate_array"]
    }
    ranked = sorted(loading.items(), key=lambda kv: (-kv[1][0], kv[0]))
    count = sum(1 for _, (use, _, _) in ranked if use > 0.9)
    findings = [
        Finding("congestion", "WARNING", f"{count} flowgate(s) with utilization > 90%")
        if count
        else Finding(
            "congestion", "INFO", "no congested flowgates (all < 90% utilization)"
        )
    ]
    findings += [
        Finding(
            "congestion",
            "INFO",
            f"  flowgate {names.get(uid, f'uid:{uid}')}: {use * 100:.1f}% of "
            f"{limit} (flow={flow:.1f} MW)",
        )
        for uid, (use, flow, limit) in ranked[:top_n]
    ]
    return findings


def compute_congestion_ranking(
    results_dir: Path, planning: dict, top_n: int = 10
) -> list[Finding]:
    """Rank lines (:func:`_line_loading`) and flowgates by loading."""
    findings: list[Finding] = _flowgate_ranking(results_dir, planning, top_n)
    lines = planning.get("system", {}).get("line_array", []) or []
    names = {int(ln.get("uid", 0)): str(ln.get("name", "")) for ln in lines}
    loading = _line_loading(results_dir, planning)
    if not lines or not loading:
        return findings

    ranked = sorted(
        ((names.get(u) or f"uid:{u}", use, flow) for u, (use, flow) in loading.items()),
        key=lambda x: -x[1],
    )
    congested = [row for row in ranked if row[1] > 0.9]

    if congested:
        findings.append(
            Finding(
                "congestion",
                "WARNING",
                f"{len(congested)} line(s) with utilization > 90%",
            )
        )
    else:
        findings.append(
            Finding("congestion", "INFO", "no congested lines (all < 90% utilization)")
        )

    for name, util, flow in ranked[:top_n]:
        findings.append(
            Finding(
                "congestion",
                "INFO",
                f"  {name:30s}: {util * 100:5.1f}% (max flow={flow:.1f} MW)",
            )
        )

    return findings


def compute_lmp_statistics(
    results_dir: Path,
    planning: dict,
    *,
    legacy_negative_count: bool = True,
    aggregate_only: bool = False,
) -> list[Finding]:
    """Compute LMP (locational marginal price) statistics per bus.
    Streaming: aggregates min/max/sum/count/negative-count per record
    batch via pyarrow; never materialises the wide LMP table.

    ``legacy_negative_count`` keeps the historical one-line WARNING with
    the bare count of negative values; ``run_all_checks`` turns it off
    when the detailed :func:`check_negative_duals` report runs.
    ``aggregate_only`` (``encrypt_outputs`` runs) prints the system mean
    only: min / max / spread are single bus values."""
    findings: list[Finding] = []
    lmp_ds = open_dataset(results_dir, "Bus/balance_dual")
    if lmp_ds is None:
        return findings

    stats = streaming_uid_stats(lmp_ds)
    if not stats or stats.get("count", 0) == 0:
        return findings

    overall_mean = stats["mean"]
    overall_max = stats["max"]
    overall_min = stats["min"]
    spread = overall_max - overall_min

    if aggregate_only:
        text = f"LMP statistics: mean={overall_mean:.2f} $/MWh (aggregates only)"
    else:
        text = (
            f"LMP statistics: mean={overall_mean:.2f}, "
            f"min={overall_min:.2f}, max={overall_max:.2f}, spread={spread:.2f} $/MWh"
        )
    findings.append(Finding("lmp_stats", "INFO", text))

    if spread > 100:
        findings.append(
            Finding(
                "lmp_stats",
                "WARNING",
                "high LMP spread suggests network congestion"
                if aggregate_only
                else f"high LMP spread ({spread:.1f} $/MWh) suggests network congestion",
            )
        )

    # Negative LMPs (legacy bare count)
    neg_count = stats.get("n_neg", 0)
    if legacy_negative_count and neg_count > 0:
        findings.append(
            Finding(
                "lmp_stats",
                "WARNING",
                f"{neg_count} negative LMP values detected (possible over-generation)",
            )
        )

    return findings


def check_negative_duals(
    results_dir: Path,
    planning: dict,
    *,
    tol: float | None = None,
    warn_share: float = DEFAULT_NEG_DUAL_WARN_SHARE,
    top_n: int = DEFAULT_NEG_DUAL_TOP_N,
    attribution: bool = True,
    aggregate_only: bool = False,
    workers: int = 1,
) -> tuple[list[Finding], dict]:
    """Negative bus-dual statistics with an OK/WARN status line.

    The first finding is always the status line (``negative duals: OK
    (...)`` INFO, or ``negative duals: WARN (...)`` WARNING when the
    share of negative bus-hours exceeds ``warn_share``; the default
    ``warn_share = 0`` warns on ANY negative bus-hour).  With
    ``attribution`` (default on) one line per cause follows at the status
    severity, from the split of the prices by binding row
    (:mod:`._price_split`); where that split is not available the
    severity goes to the classes A (KVL angular coupling) / B (other) /
    unattributed of :mod:`._negative_dual_attribution`.  The rest is
    INFO.  Negative LMPs are legitimate signals
    (KVL coupling, activated soft-constraint penalties) and the cause of
    loss arbitrage, so they are reported, never clipped.  The returned
    indicator dict (stats + ``status`` / ``warn_share``) is what
    ``run_all_checks`` stores under ``indicators["negative_duals"]``.
    ``aggregate_only`` (``encrypt_outputs`` runs) prints averages, counts
    and shares only, never a per-bus LMP (the indicator keeps the full
    statistics: it only reaches the SEALED summary).  ``workers`` > 1
    runs the attribution's (scene, phase) partitions in parallel (same
    result).
    """
    stats = compute_negative_dual_stats(results_dir, planning, tol=tol, top_n=top_n)
    severity, message = status_line(stats, warn_share, aggregate_only)
    findings = [Finding(NEG_DUAL_CHECK_ID, severity, message)]
    indicator: dict = {
        "status": "WARN" if severity == "WARNING" else "OK",
        "message": message,
        "warn_share": warn_share,
        "tol": tol,
    }
    if stats is None:
        indicator["status"] = "N/A"
        return findings, indicator
    indicator.update(stats)
    if attribution and stats["neg_cells"]:
        split = compute_price_split(results_dir, planning, tol=tol)
        indicator["price_split"] = split
        causes = format_split_lines(split, top_n)
        findings.extend(
            Finding(NEG_DUAL_CHECK_ID, severity, line) for line in causes[:-1]
        )
        findings.extend(
            Finding(NEG_DUAL_CHECK_ID, "INFO", line) for line in causes[-1:]
        )
        attr = compute_negative_dual_attribution(
            results_dir, planning, dual_tol=tol, top_n=top_n, workers=workers
        )
        indicator["attribution"] = attr
        findings.extend(
            Finding(NEG_DUAL_CHECK_ID, "INFO" if causes else severity, line)
            for line in format_attribution_lines(attr)
        )
    if severity == "WARNING":
        findings.append(
            Finding(NEG_DUAL_CHECK_ID, "INFO", top_buses_line(stats, aggregate_only))
        )
        findings.append(Finding(NEG_DUAL_CHECK_ID, "INFO", LOSS_ARBITRAGE_HINT))
    if stats["neg_cells"] or stats["small_prices"]:
        findings.extend(
            Finding(NEG_DUAL_CHECK_ID, "INFO", f"  {line}")
            for line in format_negative_dual_lines(
                stats, top_n=top_n, aggregate_only=aggregate_only
            )
        )
    return findings, indicator


def check_loss_thermal_cost_exposure(
    results_dir: Path, planning: dict, *, workers: int = 1
) -> tuple[list[Finding], dict]:
    """Residual exposure of the ``loss_thermal_cost`` guard.

    Counts the (line, block) cells with a negative LMP at either end
    (or a negative dual sum) where ``ε < ½·|λ_a + λ_b|`` -- the region
    where ε no longer rules out loss arbitrage -- per loss mode, lists
    the worst lines and says whether fictitious loss or phantom
    bidirectional flow is actually realised there (see
    :mod:`._loss_exposure`).  One streaming pass over the written
    output; missing streams give a "not available" INFO line.  The
    first finding is the status line; the indicator dict is stored under
    ``indicators["loss_thermal_cost_exposure"]``.  ``workers`` > 1: partitions
    on a pool, same result.
    """
    stats = compute_loss_thermal_cost_exposure(results_dir, planning, workers=workers)
    severity = "WARNING" if stats["status"] == "WARN" else "INFO"
    findings = [Finding(LOSS_EXPOSURE_CHECK_ID, severity, stats["message"])]
    findings.extend(
        Finding(LOSS_EXPOSURE_CHECK_ID, "INFO", f"  {line}")
        for line in format_exposure_lines(stats)
    )
    return findings, stats


def check_battery_simultaneity(
    results_dir: Path,
    planning: dict,
    *,
    tol: float = DEFAULT_BATTERY_SIMULTANEITY_TOL,
    workers: int = 1,
) -> tuple[list[Finding], dict]:
    """Battery blocks that charge and discharge at once.

    Flags every (battery, block) with ``min(p_c, p_d) > tol`` MW, the MWh
    it cycles and burns (``min(p_c, p_d)·Δt·(1/η_out − η_in)``), and
    joins the bus ``balance_dual`` so the negative-price blocks -- where
    the battery is paid to burn energy -- are told apart from degenerate
    LP ties (see :mod:`._battery_simultaneity`).  WARNING only when a
    flagged block has a negative bus price.  The indicator dict is
    stored under ``indicators["battery_simultaneity"]``.
    """
    stats = compute_battery_simultaneity(
        results_dir, planning, tol=tol, workers=workers
    )
    severity = "WARNING" if stats["status"] == "WARN" else "INFO"
    findings = [Finding(BATTERY_SIMULTANEITY_CHECK_ID, severity, stats["message"])]
    findings.extend(
        Finding(BATTERY_SIMULTANEITY_CHECK_ID, "INFO", f"  {line}")
        for line in format_simultaneity_lines(stats)
    )
    return findings, stats


def check_hydro_negative_lmp(
    results_dir: Path, planning: dict
) -> tuple[list[Finding], dict]:
    """Hydro generation and spill at a negative bus price (see
    :mod:`._hydro_negative_lmp`); WARNING when any.  The indicator dict is
    stored under ``indicators["hydro_negative_lmp"]``."""
    stats = compute_hydro_negative_lmp(results_dir, planning)
    severity = "WARNING" if stats["status"] == "WARN" else "INFO"
    findings = [Finding(HYDRO_NEG_LMP_CHECK_ID, severity, stats["message"])]
    findings.extend(
        Finding(HYDRO_NEG_LMP_CHECK_ID, "INFO", f"  {line}")
        for line in format_hydro_lines(stats)
    )
    return findings, stats


def check_negative_lmp_impacts(
    results_dir: Path, planning: dict
) -> tuple[list[Finding], dict]:
    """Full tier: negative-price pockets, forced injections and the loss
    they buy (see :mod:`._neg_lmp_impacts`).  WARNING when any negative
    bus price; indicator ``indicators["negative_lmp_impacts"]``."""
    stats = compute_negative_lmp_impacts(results_dir, planning)
    severity = "WARNING" if stats["status"] == "WARN" else "INFO"
    findings = [Finding(NEG_LMP_IMPACTS_CHECK_ID, severity, stats["message"])]
    findings.extend(
        Finding(NEG_LMP_IMPACTS_CHECK_ID, "INFO", f"  {line}")
        for line in format_impact_lines(stats)
    )
    return findings, stats


def _scalar_from_planning_field(value: object, fallback: float = 0.0) -> float:
    """Extract a scalar from a planning-JSON cost field.  Returns
    `fallback` when the field is a parquet file reference, a TB
    schedule, or anything other than a single number — those need
    per-(stage, block) handling which the cost breakdown does not
    attempt (file references would also force loading per-element
    parquets, which is out of scope for this top-level summary)."""
    if isinstance(value, (int, float)):
        return float(value)
    return fallback


def _segment_costs(segments: object) -> list[float] | None:
    """Scalar per-segment costs of a ``fail_segments`` list, or ``None``
    when the curve is absent or a cost is not a plain number."""
    if not isinstance(segments, list) or not segments:
        return None
    costs: list[float] = []
    for seg in segments:
        cost = seg.get("cost") if isinstance(seg, dict) else None
        if not isinstance(cost, (int, float)):
            return None
        costs.append(float(cost))
    return costs


def demand_fail_cost_coefs(
    planning: dict,
) -> tuple[dict[int, float], list[dict[int, float]]]:
    """Per-demand failure-cost coefficients for the cost breakdown.

    Returns ``(single, segments)``: ``single`` maps the uid of every
    single-tranche demand to its scalar fail cost (own ``fcost`` else
    the global ``demand_fail_cost``); ``segments[k]`` maps the uid of
    every multi-segment demand to the cost of segment ``k + 1``.
    Precedence mirrors ``DemandLP``: forced → none; own
    ``fail_segments``; own ``fcost``; global ``demand_fail_segments``;
    global ``demand_fail_cost``.  Non-scalar (schedule / file) costs
    contribute 0, as elsewhere in this summary.
    """
    model_opts = planning.get("options", {}).get("model_options", {})
    dfc = _scalar_from_planning_field(model_opts.get("demand_fail_cost"), 0.0)
    global_segs = model_opts.get("demand_fail_segments")
    single: dict[int, float] = {}
    segments: list[dict[int, float]] = []
    for dem in planning.get("system", {}).get("demand_array", []):
        uid = int(dem.get("uid", 0))
        if dem.get("forced"):
            continue
        own_segs = dem.get("fail_segments")
        if own_segs:
            costs = _segment_costs(own_segs)
        elif "fcost" in dem:
            costs = [_scalar_from_planning_field(dem.get("fcost"), 0.0)]
        elif global_segs:
            costs = _segment_costs(global_segs)
        else:
            costs = [dfc]
        if not costs:
            continue
        if len(costs) == 1:
            single[uid] = costs[0]
            continue
        while len(segments) < len(costs):
            segments.append({})
        for k, cost in enumerate(costs):
            segments[k][uid] = cost
    return single, segments


def _objective_text(results_dir: Path) -> str:
    """The objective of ``solution.csv``, to read next to the components."""
    path = results_dir / "solution.csv"
    objective = None
    if path.is_file():
        try:
            row = parse_solution_csv(
                path.read_text(encoding="utf-8"), planning_method(results_dir)
            )
            objective = resolve_objective(row)
        except (OSError, ValueError) as exc:
            log.warning("cannot read %s: %s", path, exc)
    if objective is None:
        return "objective of the run: not available"
    return (
        f"objective of the run: {objective.value:.2f} USD (discounted, all "
        "the costs of the model, future cost included)"
    )


def compute_cost_breakdown(results_dir: Path, planning: dict) -> list[Finding]:
    """Undiscounted cost of the main components of the solution [USD].

    This is not the objective of the run: it is not discounted, and it
    does not hold the cost of the elements not listed here nor the future
    cost.  The objective of ``solution.csv`` is printed next to it.

    Each component is computed from the LP primal solution multiplied
    by its cost coefficient and the block duration:

        cost_component = Σ_{s,t,b,uid}
            sol(s,t,b,uid) · coefficient(uid, s,t,b) · duration(b)

    Earlier versions summed the per-column REDUCED COSTS from
    `*_cost.parquet`.  That is wrong: for an interior basic LP column
    the reduced cost is zero by complementary slackness, so summing
    rcs systematically understates the real component cost.
    Switching to `sol × coefficient × duration` also lets this check
    work without the per-element reduced-cost streams, so a leaner
    `--write-out` flag is enough to produce a correct breakdown.

    Cost coefficients sourced from the planning JSON:
      * Generator → uses `Generator/srmc_sol.parquet` (already in
        physical $/MWh and segment-aware for piecewise heat rate).
      * Demand    → own scalar `fcost` (else `model_options.
        demand_fail_cost`) times `Demand/fail_sol.parquet`; stepwise
        curves (`fail_segments`) use `Demand/fail_seg<k>_sol.parquet`
        × the segment cost.
      * Line      → `tcost` per line (scalar or skipped if file-ref).
      * Capacity  → `<Class>/capacost_sol` of every element class with
        expansion (Generator, Converter = battery power, Battery energy,
        Line, ...): the annuity + fixed O&M rate [$/h] the LP charges
        over the stage, × the stage duration.  One component per class.

    Like the other components, the sums are undiscounted; with several
    scenarios they are expected values.

    Fields stored as a parquet file reference / per-(stage, block)
    schedule are treated as zero contribution here — they need
    per-block resolution that the top-level cost summary does not
    attempt.  The full per-block cost surface is still recoverable
    downstream by joining `*_sol` with the corresponding cost
    schedule (or, for Generator, by reading `vom_cost_sol` and
    `fuel_cost_sol` opt-in via `--write-out extras`).
    """
    findings: list[Finding] = []
    components: dict[str, float] = {}
    durations = BlockWeights(planning)

    # ─── Generation cost: Σ srmc · generation · duration ────────────────
    # Streaming: per partition, multiply srmc batch × generation batch
    # × duration vector and accumulate.  Skips the pandas wide-DF
    # materialisation that previously consumed ~140 GB on the 2y case
    # (srmc + generation = two ~70 GB wide DataFrames plus a product).
    srmc_ds = open_dataset(results_dir, "Generator/srmc_sol")
    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    if srmc_ds is not None and gen_ds is not None:
        gen_total = streaming_pairwise_weighted_sum(srmc_ds, gen_ds, durations)
        if abs(gen_total) > 0.01:
            components["generation"] = gen_total

    # ─── Load-shedding penalty: fail cost · fail · duration ──────────
    # Single-tranche demands: own scalar ``fcost`` (else the global
    # ``demand_fail_cost``) × ``Demand/fail_sol``.  Demands with a
    # stepwise curve (``fail_segments`` / global
    # ``demand_fail_segments``) are priced per segment from
    # ``Demand/fail_seg<k>_sol``.
    fail_ds = open_dataset(results_dir, "Demand/fail_sol")
    if fail_ds is not None:
        model_opts = planning.get("options", {}).get("model_options", {})
        dfc = _scalar_from_planning_field(
            model_opts.get("demand_fail_cost"),
            # gtopt resolves an unset demand_fail_cost to 1000 $/MWh
            # (PlanningOptionsLP::default_demand_fail_cost).
            fallback=1000.0,
        )
        single_coef, seg_coefs = demand_fail_cost_coefs(planning)
        # Uids absent from ``demand_array`` keep the global cost; the
        # adjustment map re-prices listed single-tranche demands and
        # removes segmented ones (priced per segment below).
        adjust = {uid: c - dfc for uid, c in single_coef.items()}
        for coef in seg_coefs:
            adjust.update({uid: -dfc for uid in coef})
        fail_total = streaming_sol_weighted_sum(fail_ds, durations) * dfc
        if any(adjust.values()):
            fail_total += streaming_sol_weighted_sum(fail_ds, durations, adjust)
        for k, coef in enumerate(seg_coefs, start=1):
            seg_ds = open_dataset(results_dir, f"Demand/fail_seg{k}_sol")
            if seg_ds is not None and coef:
                fail_total += streaming_sol_weighted_sum(seg_ds, durations, coef)
        if abs(fail_total) > 0.01:
            components["load shedding penalty"] = fail_total

    # ─── Transmission cost: tcost · flow · duration ────────────────────
    line_tcost: dict[int, float] = {}
    for ln in planning.get("system", {}).get("line_array", []):
        line_tcost[int(ln.get("uid", 0))] = _scalar_from_planning_field(
            ln.get("tcost"), fallback=0.0
        )
    # Unified signed flow when available (one stem covers both directions
    # — ``tcost × |flow|`` integrates the magnitude regardless of sign);
    # fall back to the legacy ``flowp_sol`` / ``flown_sol`` directional
    # pair for older gtopt outputs.
    flow_ds_unified = open_dataset(results_dir, "Line/flow_sol")
    if flow_ds_unified is not None:
        total = streaming_sol_weighted_sum(
            flow_ds_unified, durations, line_tcost, abs_value=True
        )
        if abs(total) > 0.01:
            components["transmission"] = total
    else:
        for stem, label in (
            ("Line/flowp_sol", "transmission (A→B)"),
            ("Line/flown_sol", "transmission (B→A)"),
        ):
            flow_ds = open_dataset(results_dir, stem)
            if flow_ds is None:
                continue
            total = streaming_sol_weighted_sum(flow_ds, durations, line_tcost)
            if abs(total) > 0.01:
                components[label] = total

    # ─── Capacity cost: capacost rate · stage duration ──────────────────
    stage_hours = get_stage_durations(planning)
    if results_dir.is_dir():
        for class_dir in sorted(p for p in results_dir.iterdir() if p.is_dir()):
            if not any(f.name.startswith("capacost_sol") for f in class_dir.iterdir()):
                continue
            cap_total = streaming_stage_weighted_sum(
                open_dataset(results_dir, f"{class_dir.name}/capacost_sol"),
                stage_hours,
                durations.prob,
            )
            if abs(cap_total) > 0.01:
                components[f"capacity ({class_dir.name})"] = cap_total

    grand_total = sum(components.values())
    if grand_total > 0:
        findings.append(
            Finding(
                "cost_breakdown",
                "INFO",
                f"cost of the components below: {grand_total:.2f} USD "
                f"(undiscounted{durations.note}); {_objective_text(results_dir)}",
            )
        )
        for label, cost in sorted(components.items(), key=lambda x: -abs(x[1])):
            pct = 100 * cost / grand_total if grand_total > 0 else 0
            findings.append(
                Finding(
                    "cost_breakdown",
                    "INFO",
                    f"  {label:30s}: {cost:12.2f} ({pct:5.1f}%)",
                )
            )
    return findings


def check_battery_soc(results_dir: Path, planning: dict) -> list[Finding]:
    """Energy of the batteries within ``[emin, emax]`` in every block.

    The tolerance is 1e-3 MWh or 1e-5 of the bound.  A bound that is
    absent or unknown is not checked, nor the ``emax`` of a battery with
    expansion; without ``emin`` the lower bound is 0.
    """
    rows = planning.get("system", {}).get("battery_array", []) or []
    fields = fields_of(planning, results_dir)
    low = {int(r.get("uid", 0)): r.get("emin") for r in rows}
    high = {
        int(r.get("uid", 0)): r.get("emax")
        for r in rows
        if not any(r.get(k) for k in ("expcap", "expmod", "capmax"))
    }
    names = {int(r.get("uid", 0)): str(r.get("name", r.get("uid"))) for r in rows}
    streams: StreamSpec = {"energy": ("Battery/energy_sol", None)}
    datasets = open_streams(results_dir, streams)
    if datasets["energy"] is None:
        return []
    bad: list[pd.DataFrame] = []
    for frames in iter_partitions(datasets, streams, "energy"):
        frame = frames["energy"]
        if frame is None:
            continue
        emin = np.nan_to_num(fields.at("Battery", low, frame), nan=0.0)
        emax = fields.at("Battery", high, frame)
        value = frame["value"].to_numpy()
        for bound, over in ((emin, emin - value), (emax, value - emax)):
            out = over > np.fmax(1e-3, 1e-5 * np.abs(bound))
            if out.any():
                bad.append(frame[out].assign(bound=bound[out], over=over[out]))
    if not bad:
        return [Finding("battery_soc", "INFO", "battery SoC within bounds")]
    cells = pd.concat(bad, ignore_index=True)
    worst = cells.loc[cells["over"].idxmax()]
    uid = int(worst["uid"])
    return [
        Finding(
            "battery_soc",
            "WARNING",
            f"battery SoC: {len(cells)} value(s) outside [emin, emax] in "
            f"{cells['uid'].nunique()} battery(ies); worst "
            f"{names.get(uid, f'uid:{uid}')} scenario {int(worst['scenario'])} "
            f"stage {int(worst['stage'])} block {int(worst['block'])}: "
            f"{worst['value']:.6g} MWh, bound {worst['bound']:.6g} MWh",
        )
    ]


def check_transmission_losses(
    results_dir: Path, planning: dict
) -> tuple[list[Finding], dict]:
    """Losses of the network: energy balance against the booked loss.

    * **Balance method** (energy-conservation closure):

        losses_balance = Σ_gen − Σ_load
                       = Σ_gen + Σ_(bat_dis) − Σ_(load_real) − Σ_(bat_chg)

      where ``Generator/generation_sol`` is exported by gtopt with one
      phantom generator per battery (whose energy equals
      ``Battery/fout_sol``) and ``Demand/load_sol`` is exported with
      one phantom demand per battery (whose energy equals
      ``Battery/finp_sol``).  The phantoms cancel on both sides so a
      naive ``Σ_gen − Σ_load`` over the whole datasets gives the right
      closure (line losses + battery round-trip losses + reservoir /
      storage net change).

    * **Analytical method**: ``Σ_lines (R / V²) · Σ flow² · dur``, the
      physical loss of the flows, whatever loss model the run has.

    The balance has to equal the loss the run books (``Line/loss_sol``;
    0 in a lossless run; the analytical loss when the stream is not
    written) plus the battery round-trip loss.  A residue above 5 % of
    the demand is a WARNING.
    """
    findings: list[Finding] = []
    indicators: dict = {}

    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    load_ds = open_dataset(results_dir, "Demand/load_sol")
    if gen_ds is None or load_ds is None:
        return findings, indicators

    durations = BlockWeights(planning)

    # --- Balance method (full datasets — phantoms cancel) -----------------
    gen_energy = streaming_sol_weighted_sum(gen_ds, durations)
    load_energy = streaming_sol_weighted_sum(load_ds, durations)
    losses_balance = gen_energy - load_energy

    # Battery round-trip loss (optional — appears as the bulk of the
    # balance-vs-analytical gap when batteries cycle a lot).
    bat_chg_ds = open_dataset(results_dir, "Battery/finp_sol")
    bat_dis_ds = open_dataset(results_dir, "Battery/fout_sol")
    bat_chg_e = streaming_sol_weighted_sum(bat_chg_ds, durations) if bat_chg_ds else 0.0
    bat_dis_e = streaming_sol_weighted_sum(bat_dis_ds, durations) if bat_dis_ds else 0.0
    battery_roundtrip_loss = bat_chg_e - bat_dis_e

    # --- Analytical method ------------------------------------------------
    flow_ds = open_dataset(results_dir, "Line/flow_sol")
    fields = fields_of(planning, results_dir)
    lines = {
        int(ln.get("uid", 0)): ln
        for ln in planning.get("system", {}).get("line_array", []) or []
    }
    coef_per_uid: dict[int, float] = {}
    for uid, ln in lines.items():
        res = fields.largest("Line", uid, ln.get("resistance")) or 0.0
        volt = fields.largest("Line", uid, ln.get("voltage")) or 0.0
        if res > 0.0 and volt > 0.0:
            coef_per_uid[uid] = res / (volt * volt)
    losses_analytical: float | None = None
    loss_per_line: dict[int, float] = {}
    if flow_ds is not None and coef_per_uid:
        loss_per_line = streaming_sqr_weighted_sum_per_uid(
            flow_ds, durations, coef_per_uid
        )
        losses_analytical = sum(loss_per_line.values())
    lossless = not resolve_line_specs(planning, fields)
    loss_ds = open_dataset(results_dir, "Line/loss_sol")
    booked: float | None = losses_analytical
    source = "analytical"
    if loss_ds is not None or lossless:
        booked = streaming_sol_weighted_sum(loss_ds, durations) if loss_ds else 0.0
        source = "lossless run" if lossless else "Line/loss_sol"

    # --- Report -----------------------------------------------------------
    findings.append(
        Finding(
            "losses",
            "INFO",
            f"transmission losses (balance method): {losses_balance:.1f} MWh "
            f"(gen − load = {losses_balance / max(load_energy, 1.0) * 100:.2f}% "
            f"of served demand{durations.note})",
        )
    )
    if losses_analytical is not None:
        pct_demand = losses_analytical / max(load_energy, 1.0) * 100
        findings.append(
            Finding(
                "losses",
                "INFO",
                f"transmission losses (analytical Σ R·P²/V²): "
                f"{losses_analytical:.1f} MWh ({pct_demand:.2f}% of demand)",
            )
        )
    if losses_analytical is not None and booked is not None:
        residue = losses_balance - booked - battery_roundtrip_loss
        findings.append(
            Finding(
                "losses",
                "INFO",
                f"balance = {booked:.1f} MWh of line losses ({source}) + "
                f"{battery_roundtrip_loss:.1f} MWh of battery round trip + "
                f"{residue:.1f} MWh of residue",
            )
        )
        if abs(residue) > 0.05 * load_energy:
            findings.append(
                Finding(
                    "losses",
                    "WARNING",
                    f"large residue after battery roundtrip "
                    f"({residue:.1f} MWh = "
                    f"{abs(residue) / max(load_energy, 1.0) * 100:.1f}% of demand): "
                    f"generation and served demand do not balance",
                )
            )

    if loss_per_line:
        top_loss = sorted(loss_per_line.items(), key=lambda kv: -kv[1])[:10]
        findings.append(
            Finding(
                "losses",
                "INFO",
                "top 10 lines by analytical loss energy (per-line R·P²/V² · dur, MWh):",
            )
        )
        for uid, energy in top_loss:
            findings.append(
                Finding(
                    "losses",
                    "INFO",
                    f"  {lines[uid].get('name', f'uid:{uid}'):<35} "
                    f"{energy:>12.1f} MWh  (R/V²={coef_per_uid[uid]:.3g} 1/MW)",
                )
            )

    indicators["losses"] = {
        "balance_method_MWh": losses_balance,
        "analytical_method_MWh": losses_analytical,
        "booked_MWh": booked,
        "battery_roundtrip_MWh": battery_roundtrip_loss,
        "demand_MWh": load_energy,
        "loss_per_line_MWh": dict(loss_per_line),
    }
    return findings, indicators


def check_reservoir_levels(results_dir: Path, planning: dict) -> list[Finding]:
    """Negative reservoir volumes, beyond 1e-3 hm3.

    ``emin`` / ``emax`` are not tested: inside a stage the volume of a
    block may leave them by design (typical days, periodic storage).
    """
    streams: StreamSpec = {"energy": ("Reservoir/energy_sol", None)}
    datasets = open_streams(results_dir, streams)
    if datasets["energy"] is None:
        return []
    count = 0
    lowest = 0.0
    for frames in iter_partitions(datasets, streams, "energy"):
        frame = frames["energy"]
        if frame is None:
            continue
        below = frame.loc[frame["value"] < -LEVEL_TOL, "value"]
        count += len(below)
        lowest = min(lowest, float(below.min()) if len(below) else 0.0)
    if count:
        return [
            Finding(
                "reservoir_levels",
                "WARNING",
                f"{count} negative reservoir levels, lowest {lowest:.6g} hm3",
            )
        ]
    return [Finding("reservoir_levels", "INFO", "no negative reservoir level")]


def check_seepage_floor(results_dir: Path, planning: dict) -> list[Finding]:
    """Stages where efin sits at the hidden seepage floor with a nonzero
    seepage dual."""
    hits, skipped = detect_seepage_floor(results_dir, planning)
    findings: list[Finding] = []
    if skipped is not None:
        findings.append(Finding(SEEPAGE_FLOOR_CHECK_ID, "INFO", f"skipped: {skipped}"))
    elif not hits:
        findings.append(
            Finding(
                SEEPAGE_FLOOR_CHECK_ID,
                "INFO",
                "no stage held at an implied seepage floor",
            )
        )
    else:
        findings.append(
            Finding(SEEPAGE_FLOOR_CHECK_ID, "WARNING", format_seepage_floor_hits(hits))
        )
    # Curve-at-efin modes: flag fictitious seepage above the curve.
    slack, slack_skipped = detect_seepage_slack(results_dir, planning)
    if slack:
        findings.append(
            Finding(SEEPAGE_FLOOR_CHECK_ID, "WARNING", format_seepage_slack_hits(slack))
        )
    elif slack_skipped is None:
        findings.append(
            Finding(
                SEEPAGE_FLOOR_CHECK_ID,
                "INFO",
                "no fictitious seepage: every curve-at-efin seepage on its "
                "curve in every block",
            )
        )
    return findings


def check_spill_below_vmax(
    results_dir: Path, planning: dict
) -> tuple[list[Finding], dict]:
    """Large reservoirs (emax >= 50 hm³) spilling below their
    effective vmax: fictitious spills and intra-stage spill pulses."""
    hits, skipped, reason = detect_spill_below_vmax(results_dir, planning)
    findings: list[Finding] = []
    kinds = {
        kind: [h for h in hits if h.kind == kind]
        for kind in (SPILL_KIND_FICTITIOUS, SPILL_KIND_PULSE, SPILL_KIND_RISE)
    }
    if reason is not None:
        findings.append(
            Finding(SPILL_BELOW_VMAX_CHECK_ID, "INFO", f"skipped: {reason}")
        )
    elif hits:
        for kind, sub in kinds.items():
            if sub:
                findings.append(
                    Finding(
                        SPILL_BELOW_VMAX_CHECK_ID,
                        "WARNING",
                        format_spill_below_vmax_hits(sub, kind=kind),
                    )
                )
    else:
        findings.append(
            Finding(
                SPILL_BELOW_VMAX_CHECK_ID,
                "INFO",
                "no large reservoir spills below its maximum level",
            )
        )
    if skipped:
        findings.append(
            Finding(
                SPILL_BELOW_VMAX_CHECK_ID,
                "INFO",
                "emax unknown, not checked: " + ", ".join(skipped),
            )
        )
    return findings, {
        "hits": len(hits),
        "fictitious": len(kinds[SPILL_KIND_FICTITIOUS]),
        "pulses": len(kinds[SPILL_KIND_PULSE]),
        "rise_limited": len(kinds[SPILL_KIND_RISE]),
        "per_reservoir": summarize_spill_below_vmax(hits).to_dict(orient="records"),
        "per_reservoir_fictitious": summarize_spill_below_vmax(
            kinds[SPILL_KIND_FICTITIOUS]
        ).to_dict(orient="records"),
    }


def check_renewable_curtailment(
    results_dir: Path, planning: dict, top_n: int = 10
) -> tuple[list[Finding], dict]:
    """Check renewable energy curtailment (spillover) from generator profiles.

    Curtailment occurs when a profiled renewable generator (solar, wind)
    produces less than its available capacity.  The solver reports this
    as the ``GeneratorProfile/spillover_sol`` output.  This check reads
    that output and computes curtailment energy (MWh) per profile and
    as a percentage of potential generation.
    """
    findings: list[Finding] = []
    curtailment_data: dict[str, float] = {}

    spill_ds = open_dataset(results_dir, "GeneratorProfile/spillover_sol")
    if spill_ds is None:
        return findings, curtailment_data

    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    profile_info = get_generator_profile_info(planning)
    gen_info = get_generator_info(planning)
    durations = BlockWeights(planning)

    if profile_info.empty:
        return findings, curtailment_data

    # Build uid→name mappings
    profile_uid_name: dict[int, str] = {}
    profile_uid_gen: dict[int, int] = {}
    for _, row in profile_info.iterrows():
        profile_uid_name[int(row["uid"])] = row["name"]
        profile_uid_gen[int(row["uid"])] = int(row["generator_uid"])

    gen_uid_name: dict[int, str] = {}
    for _, row in gen_info.iterrows():
        gen_uid_name[int(row["uid"])] = row["name"]

    # Per-profile curtailment energy = Σ spillover · duration(block).
    # Per-linked-generator actual energy = Σ generation · duration(block).
    # Both via streaming aggregators — never materialises the wide
    # spillover or generation tables in memory.  The old per-row Python
    # iteration (`for idx, val in df[col].items()` × every uid) was the
    # second-worst memory + CPU offender after the wide-DF
    # materialisation itself.
    spill_energy_per_uid = streaming_sol_weighted_sum_per_uid(spill_ds, durations)
    gen_energy_per_uid = (
        streaming_sol_weighted_sum_per_uid(gen_ds, durations) if gen_ds else {}
    )

    if not spill_energy_per_uid:
        # A sparse long stream has no zero rows, so an empty map means
        # zero curtailment — emit the same INFO finding as the explicit
        # all-zero wide-form case rather than returning silently.
        findings.append(
            Finding(
                "renewable_curtailment",
                "INFO",
                "no renewable curtailment (all profiled generators at full output)",
            )
        )
        # Populate ``curtailment_data`` with zero for every profile so
        # downstream consumers (e.g. the bat4b24 igtopt smoke test) can
        # assert ``data[profile_name] == 0`` without first checking
        # whether the spillover dataset had any rows.  Mirrors the
        # wide-form all-zero path below where each profile is added to
        # ``curtailment_data`` with its computed (zero) energy.
        for pname in profile_uid_name.values():
            curtailment_data[pname] = 0.0
        return findings, curtailment_data

    total_curtailment_energy = 0.0
    total_potential_energy = 0.0
    per_profile: list[tuple[str, str, float, float, float]] = []

    for profile_uid, curtail_energy in spill_energy_per_uid.items():
        pname = profile_uid_name.get(profile_uid, f"uid:{profile_uid}")
        gen_uid = profile_uid_gen.get(profile_uid, -1)
        gen_name = gen_uid_name.get(gen_uid, f"uid:{gen_uid}")

        actual_energy = gen_energy_per_uid.get(gen_uid, 0.0)
        potential_energy = actual_energy + curtail_energy
        pct = 100 * curtail_energy / potential_energy if potential_energy > 0 else 0.0

        per_profile.append(
            (pname, gen_name, curtail_energy, potential_energy, pct),
        )
        curtailment_data[pname] = curtail_energy
        total_curtailment_energy += curtail_energy
        total_potential_energy += potential_energy

    total_pct = (
        100 * total_curtailment_energy / total_potential_energy
        if total_potential_energy > 0
        else 0.0
    )

    if total_curtailment_energy > 0.01:
        findings.append(
            Finding(
                "renewable_curtailment",
                "WARNING",
                f"renewable curtailment detected: {total_curtailment_energy:.1f} MWh "
                f"({total_pct:.1f}% of potential generation{durations.note})",
            )
        )
    else:
        findings.append(
            Finding(
                "renewable_curtailment",
                "INFO",
                "no renewable curtailment (all profiled generators at full output)",
            )
        )

    # Breakdown of the curtailed profiles (dense output also has the
    # uncurtailed ones, at 0), by curtailment energy descending
    per_profile = [row for row in per_profile if row[2] > 0.0]
    per_profile.sort(key=lambda x: -x[2])
    for pname, gen_name, curtail_e, potential_e, pct in per_profile[:top_n]:
        findings.append(
            Finding(
                "renewable_curtailment",
                "INFO",
                f"  {pname:20s} (gen={gen_name:15s}): "
                f"{curtail_e:10.1f} MWh curtailed "
                f"of {potential_e:10.1f} MWh potential ({pct:5.1f}%)",
            )
        )

    return findings, curtailment_data


def check_loss_arbitrage(
    results_dir: Path,
    planning: dict,
    *,
    tol: float = 1e-3,
    circulation_factor: float = 3.0,
) -> tuple[list[Finding], LossArbitrageReport]:
    """Flag loss-arbitrage symptoms per line (phantom circulation, loss
    inflation, idle-line loss) and report the worst bus-dual pair-sum
    per flagged line — the sizing input for ``loss_thermal_cost``.

    See :mod:`._loss_arbitrage` for the channel taxonomy and the
    override sizing rule.  The full diagnosis (incl. the override
    snippet builder) rides on the returned report object, which
    ``run_all_checks`` stores under ``indicators["loss_arbitrage"]``.
    """
    findings: list[Finding] = []
    la_report = detect_loss_arbitrage(
        results_dir, planning, tol=tol, circulation_factor=circulation_factor
    )
    if la_report.diagnoses:
        findings.append(
            Finding(
                "loss_arbitrage",
                "WARNING",
                f"{len(la_report.diagnoses)} line(s) show loss-arbitrage "
                f"symptoms (tol={tol:g}, k={circulation_factor:g})",
            )
        )
        for line in format_table_lines(la_report):
            findings.append(Finding("loss_arbitrage", "INFO", f"  {line}"))
    else:
        findings.append(
            Finding("loss_arbitrage", "INFO", "no loss-arbitrage symptoms detected")
        )
    for note in la_report.notes:
        severity = "WARNING" if note.startswith("the fictitious-loss") else "INFO"
        findings.append(Finding("loss_arbitrage", severity, note))
    return findings, la_report


def check_loss_thermal_cost(
    results_dir: Path, planning: dict, *, tol: float = 1e-3, top: int = 20
) -> list[Finding]:
    """Loss-thermal-cost acceptance: one WARNING per bus-hour priced below ``−ε``.

    ``loss_thermal_cost`` keeps fictitious losses unprofitable only while
    every bus price stays at or above ``−ε``; below it the guard is
    invalidated.  Each finding names the bus, hour, ``λ``, ``ε`` and the
    loss booked above the loss model on the bus's lines (the *top*
    most negative bus-hours are listed, then a count).
    """
    viol = detect_loss_thermal_cost_invalidated(results_dir, planning, tol=tol)
    if not viol:
        return [
            Finding(
                "loss_thermal_cost",
                "INFO",
                "loss thermal cost holds: no bus price below -thermal_cost",
            )
        ]
    findings = [
        Finding(
            "loss_thermal_cost",
            "WARNING",
            f"{THERMAL_COST_INVALIDATED}: {len(viol)} bus-hour(s) priced below -thermal_cost "
            f"({sum(1 for v in viol if v.excess_mw > 0.0)} with excess loss)",
        )
    ]
    for v in viol[:top]:
        where = f" on {', '.join(v.lines)}" if v.lines else ""
        findings.append(
            Finding(
                "loss_thermal_cost",
                "WARNING",
                f"{THERMAL_COST_INVALIDATED}: bus {v.bus} scenario {v.scenario} "
                f"stage {v.stage} block {v.block} "
                f"lambda={v.lam:.3f} < -thermal_cost={-v.thermal_cost:g}, "
                f"excess loss {v.excess_mw:.3f} MW{where}",
            )
        )
    if len(viol) > top:
        findings.append(
            Finding(
                "loss_thermal_cost", "INFO", f"  ... {len(viol) - top} more bus-hour(s)"
            )
        )
    return findings


# ---------------------------------------------------------------------------
# Orchestrator
# ---------------------------------------------------------------------------


def run_all_checks(  # pylint: disable=too-many-arguments
    results_dir: Path,
    planning: dict,
    *,
    loss_arbitrage_tol: float = 1e-3,
    circulation_factor: float = 3.0,
    negative_dual_stats: bool = True,
    neg_dual_tol: float | None = None,
    neg_dual_warn_share: float = DEFAULT_NEG_DUAL_WARN_SHARE,
    neg_dual_top_n: int = DEFAULT_NEG_DUAL_TOP_N,
    neg_dual_attribution: bool = True,
    loss_thermal_cost_exposure: bool = True,
    battery_simultaneity: bool = True,
    battery_simultaneity_tol: float = DEFAULT_BATTERY_SIMULTANEITY_TOL,
    hydro_negative_lmp: bool = True,
    negative_lmp_impacts: bool = False,
    workers: int = 1,
    case_dirs: Iterable[Path] = (),
) -> OutputReport:
    """Run all output checks and return an aggregated report.

    ``negative_dual_stats=False`` restores the legacy behaviour (a bare
    negative-LMP count inside ``lmp_stats``, no ``negative_duals``
    check or indicator); ``neg_dual_warn_share`` (default 0: any negative
    bus-hour warns; 0.01 = the old 1 % threshold) and
    ``neg_dual_attribution=False`` (no A/B split) tune it.
    ``loss_thermal_cost_exposure=False`` skips the
    residual ε-guard exposure check; ``battery_simultaneity=False``
    the battery simultaneous charge/discharge check;
    ``hydro_negative_lmp=False`` the hydro generation / spill at a
    negative price check.  ``negative_lmp_impacts=True`` (the ``full``
    tier, off by default) adds the negative-price pockets, forced
    injections and loss impacts.

    ``workers`` > 1 runs the independent checks concurrently on a thread
    pool (:class:`_ParallelStepRunner`) and the negative-dual attribution
    partitions on its own pool; the report (findings order, indicators,
    redaction, SKIPPED lines) is identical to ``workers = 1``, the
    serial path.

    Every check reads through one shared :class:`._store.StreamStore`, so
    each stream is opened and read once per output set, and resolves the
    schedules and input tables of the planning with one
    :class:`._resolve.CaseFields` (*case_dirs*: where to look for them)."""
    ctx = _sealed.current()
    previous, ctx.store = ctx.store, StreamStore(results_dir, open_dataset_direct)
    ctx.store.fields = CaseFields(
        planning, (*case_dirs, results_dir, results_dir.parent)
    )
    try:
        return _run_all_checks(
            results_dir,
            planning,
            loss_arbitrage_tol=loss_arbitrage_tol,
            circulation_factor=circulation_factor,
            negative_dual_stats=negative_dual_stats,
            neg_dual_tol=neg_dual_tol,
            neg_dual_warn_share=neg_dual_warn_share,
            neg_dual_top_n=neg_dual_top_n,
            neg_dual_attribution=neg_dual_attribution,
            loss_thermal_cost_exposure=loss_thermal_cost_exposure,
            battery_simultaneity=battery_simultaneity,
            battery_simultaneity_tol=battery_simultaneity_tol,
            hydro_negative_lmp=hydro_negative_lmp,
            negative_lmp_impacts=negative_lmp_impacts,
            workers=workers,
        )
    finally:
        ctx.store = previous


def _run_all_checks(  # pylint: disable=too-many-arguments,too-many-locals
    results_dir: Path,
    planning: dict,
    *,
    loss_arbitrage_tol: float,
    circulation_factor: float,
    negative_dual_stats: bool,
    neg_dual_tol: float | None,
    neg_dual_warn_share: float,
    neg_dual_top_n: int,
    neg_dual_attribution: bool,
    loss_thermal_cost_exposure: bool,
    battery_simultaneity: bool,
    battery_simultaneity_tol: float,
    hydro_negative_lmp: bool,
    negative_lmp_impacts: bool,
    workers: int,
) -> OutputReport:
    """:func:`run_all_checks` with the shared reader installed."""
    report = OutputReport()
    run: _StepRunner = (
        _ParallelStepRunner(report, workers) if workers > 1 else _StepRunner(report)
    )
    # encrypt_outputs: every output is sealed -- plaintext shows no dual
    # value and no per-bus LMP, only averages, counts and shares.
    aggregate_only = run.ctx.info.encrypt_outputs

    run("expected_files", lambda: check_expected_files(results_dir))
    run("load_shedding", lambda: check_load_shedding(results_dir, planning))
    run("generation_balance", lambda: check_generation_vs_demand(results_dir, planning))
    run(
        "energy_by_type",
        lambda: compute_energy_by_type(results_dir, planning),
        indicator="energy_by_type",
    )
    run(
        "renewable_curtailment",
        lambda: check_renewable_curtailment(results_dir, planning),
        indicator="renewable_curtailment",
    )
    run("congestion", lambda: compute_congestion_ranking(results_dir, planning))
    run(
        "lmp_stats",
        lambda: compute_lmp_statistics(
            results_dir,
            planning,
            legacy_negative_count=not negative_dual_stats,
            aggregate_only=aggregate_only,
        ),
    )
    if negative_dual_stats:
        run(
            NEG_DUAL_CHECK_ID,
            lambda: check_negative_duals(
                results_dir,
                planning,
                tol=neg_dual_tol,
                warn_share=neg_dual_warn_share,
                top_n=neg_dual_top_n,
                attribution=neg_dual_attribution,
                aggregate_only=aggregate_only,
                workers=workers,
            ),
            indicator="negative_duals",
        )
    if loss_thermal_cost_exposure:
        run(
            LOSS_EXPOSURE_CHECK_ID,
            lambda: check_loss_thermal_cost_exposure(
                results_dir, planning, workers=workers
            ),
            indicator="loss_thermal_cost_exposure",
        )
    run("cost_breakdown", lambda: compute_cost_breakdown(results_dir, planning))
    run("battery_soc", lambda: check_battery_soc(results_dir, planning))
    if battery_simultaneity:
        run(
            BATTERY_SIMULTANEITY_CHECK_ID,
            lambda: check_battery_simultaneity(
                results_dir, planning, tol=battery_simultaneity_tol, workers=workers
            ),
            indicator="battery_simultaneity",
        )
    if hydro_negative_lmp:
        run(
            HYDRO_NEG_LMP_CHECK_ID,
            lambda: check_hydro_negative_lmp(results_dir, planning),
            indicator="hydro_negative_lmp",
        )
    if negative_lmp_impacts:
        run(
            NEG_LMP_IMPACTS_CHECK_ID,
            lambda: check_negative_lmp_impacts(results_dir, planning),
            indicator="negative_lmp_impacts",
        )
    run("reservoir_levels", lambda: check_reservoir_levels(results_dir, planning))
    run(SEEPAGE_FLOOR_CHECK_ID, lambda: check_seepage_floor(results_dir, planning))
    run(
        SPILL_BELOW_VMAX_CHECK_ID,
        lambda: check_spill_below_vmax(results_dir, planning),
        indicator="spill_below_vmax",
    )

    def _losses() -> tuple[list[Finding], dict]:
        findings, indicators = check_transmission_losses(results_dir, planning)
        return findings, indicators.get("losses", {})

    run("transmission_losses", _losses, indicator="losses")
    run(
        "loss_arbitrage",
        lambda: check_loss_arbitrage(
            results_dir,
            planning,
            tol=loss_arbitrage_tol,
            circulation_factor=circulation_factor,
        ),
        indicator="loss_arbitrage",
    )
    run(
        "loss_thermal_cost",
        lambda: check_loss_thermal_cost(results_dir, planning, tol=loss_arbitrage_tol),
    )
    run.drain()  # every check has asked for its inputs by now
    run("inputs", lambda: check_inputs(planning, results_dir))
    run.finish()
    if loss_thermal_cost_exposure:
        join_loss_findings(report.findings, report.indicators)

    return report


class _StepRunner:
    """Runs the checks one step at a time under the sealed-output context.

    Each step's reads are attributed to it (:mod:`._sealed`).  In
    confidential mode a step that read a decrypted price-revealing stream
    whose values it may show gets its findings replaced by one redacted
    line per check id and its indicator dropped; :meth:`finish` adds one
    SKIPPED warning per stream a step needed but could not read (sealed
    without a key, undecryptable, or omitted)."""

    def __init__(self, report: OutputReport) -> None:
        self.report = report
        self.ctx = _sealed.current()
        self.redacted: dict[str, list[str]] = {}

    def __call__(self, name: str, call, indicator: str | None = None) -> None:
        with self.ctx.in_step(name):
            out = call()
        self._apply(name, out, indicator, self.ctx)

    def _apply(
        self, name: str, out, indicator: str | None, ctx: _sealed.SealedContext
    ) -> None:
        """Record the output *out* of step *name* (bookkeeping in *ctx*)."""
        start = len(self.report.findings)
        if isinstance(out, tuple):
            findings, value = out
            if indicator is not None:
                self.report.indicators[indicator] = value
        else:
            findings = out
        self.report.findings.extend(findings)
        stems = ctx.tainted(name)
        if stems:
            self._redact(name, start, stems, indicator)

    def _redact(
        self, name: str, start: int, stems: list[str], indicator: str | None
    ) -> None:
        group = self.report.findings[start:]
        del self.report.findings[start:]
        self.redacted[name] = stems
        if indicator is not None:
            self.report.indicators.pop(indicator, None)
        worst: dict[str, str] = {}
        for f in group:
            prev = worst.get(f.check, "INFO")
            if severity_rank(f.severity) >= severity_rank(prev):
                worst[f.check] = f.severity
        for check, severity in worst.items():
            self.report.findings.append(
                Finding(
                    check,
                    severity,
                    f"{check}: values redacted (confidential mode: computed "
                    f"from sealed {', '.join(stems)})",
                )
            )

    def drain(self) -> None:
        """Wait for the steps queued so far (the serial runner has none)."""

    def finish(self) -> None:
        """Add the SKIPPED lines and the ``sealed_outputs`` indicator."""
        ctx = self.ctx
        skipped = []
        for stem, entry in sorted(ctx.unavailable.items()):
            steps = ", ".join(sorted(entry.steps)) or "-"
            files = entry.files[: _sealed.MAX_FILES_LISTED]
            more = len(entry.files) - len(files)
            listed = ", ".join(files) + (f", ... ({more} more)" if more > 0 else "")
            msg = f"SKIPPED {steps}: {stem} {entry.reason}"
            if listed:
                msg += f" [{listed}]"
            self.report.findings.append(Finding(_sealed.CHECK_ID, "WARNING", msg))
            skipped.append(
                {
                    "stem": stem,
                    "reason": entry.reason,
                    "checks": sorted(entry.steps),
                    "files": files,
                    "n_files": len(entry.files),
                }
            )
        info = ctx.info
        if info.confidential or skipped or ctx.decrypted:
            self.report.indicators["sealed_outputs"] = {
                "confidential": info.confidential,
                "encrypt_outputs": info.encrypt_outputs,
                "evidence": info.evidence,
                "decrypted": ctx.key is not None and bool(ctx.decrypted),
                "skipped": skipped,
                "redacted": dict(sorted(self.redacted.items())),
            }


def _run_step(parent: _sealed.SealedContext, name: str, call) -> tuple:
    """Run one step in a worker thread under its own child context."""
    child = parent.child(name)
    with _sealed.using(child):
        return call(), child


class _ParallelStepRunner(_StepRunner):
    """:class:`_StepRunner` that queues the steps and runs them together
    on a THREAD pool in :meth:`finish`, then records them in step order.

    Threads, not processes: the steps share the in-memory planning dict
    and, in confidential mode, read sealed streams decrypted in memory
    with the key -- neither is pickled to another process.  Their work is
    pyarrow dataset scans and Arrow / NumPy kernels, which release the
    GIL; the one pandas-heavy step (the negative-dual attribution) runs
    its partitions on its own pool.  Each step reads under a child
    :class:`._sealed.SealedContext` (its own step name and records),
    folded back into the parent in step order, so redaction and the
    SKIPPED lines match the serial run exactly."""

    def __init__(self, report: OutputReport, workers: int) -> None:
        super().__init__(report)
        self.workers = workers
        self.pending: list[tuple[str, object, str | None]] = []

    def __call__(self, name: str, call, indicator: str | None = None) -> None:
        self.pending.append((name, call, indicator))

    def drain(self) -> None:
        """Run the queued steps and record them in step order."""
        tasks = [
            Task(name, _run_step, (self.ctx, name, call))
            for name, call, _ in self.pending
        ]
        outs = run_ordered(tasks, self.workers, "thread")
        for (name, _, indicator), (out, child) in zip(self.pending, outs):
            self.ctx.merge_child(child)
            self._apply(name, out, indicator, child)
        self.pending.clear()

    def finish(self) -> None:
        self.drain()
        super().finish()
