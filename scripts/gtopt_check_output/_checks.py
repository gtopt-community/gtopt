# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Output validation checks and power-system indicators."""

from __future__ import annotations

import logging
from dataclasses import dataclass, field
from pathlib import Path

from gtopt_shared import output_reader
from gtopt_shared.checks import severity_rank
from gtopt_shared.parallel import Task, run_ordered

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
    DEFAULT_NEG_DUAL_TOL,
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
    detect_spill_below_vmax,
    format_hits as format_spill_below_vmax_hits,
    summarize as summarize_spill_below_vmax,
)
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
from ._reader import (
    dataset_layout,
    dataset_uid_cols,
    get_block_durations,
    get_generator_info,
    get_generator_profile_info,
    get_line_info,
    get_stage_durations,
    open_dataset,
    streaming_abs_weighted_sum_per_uid,
    streaming_pairwise_weighted_sum,
    streaming_sol_weighted_sum,
    streaming_sol_weighted_sum_per_uid,
    streaming_sqr_weighted_sum_per_uid,
    streaming_stage_weighted_sum,
    streaming_uid_stats,
    streaming_uid_sum,
)

log = logging.getLogger(__name__)


@dataclass
class Finding:
    """A single check result."""

    check: str
    severity: str  # "CRITICAL", "WARNING", "INFO"
    message: str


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


def check_load_shedding(results_dir: Path, planning: dict) -> list[Finding]:
    """Check for unserved demand (load shedding).  Streaming aggregation —
    never materialises the full Demand/fail_sol dataset in memory."""
    findings: list[Finding] = []
    fail_ds = open_dataset(results_dir, "Demand/fail_sol")
    if fail_ds is None:
        # No stream: no non-zero unserved load was written (gtopt writes
        # no file for a stream without rows), or demand has no fail column.
        if not _sealed.stream_present(results_dir, "Demand/fail_sol"):
            findings.append(
                Finding(
                    "load_shedding",
                    "INFO",
                    "no load shedding (no Demand/fail_sol rows written)",
                )
            )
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
        durations = get_block_durations(planning)
        energy_shed = streaming_sol_weighted_sum(fail_ds, durations)
        findings.append(
            Finding(
                "load_shedding",
                "WARNING",
                f"load shedding detected: total={total_shed:.2f} MW, "
                f"max={max_shed:.2f} MW, energy={energy_shed:.1f} MWh",
            )
        )
    else:
        findings.append(
            Finding("load_shedding", "INFO", "no load shedding (all demand served)")
        )
    return findings


def check_generation_vs_demand(results_dir: Path, planning: dict) -> list[Finding]:
    """Compare total generation to total demand served.  Streaming —
    aggregates `sum()` directly from per-partition record batches."""
    findings: list[Finding] = []
    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    load_ds = open_dataset(results_dir, "Demand/load_sol")

    if gen_ds is None or load_ds is None:
        return findings

    gen_total = streaming_uid_sum(gen_ds)
    load_total = streaming_uid_sum(load_ds)

    if gen_total < load_total * 0.99:
        findings.append(
            Finding(
                "gen_vs_demand",
                "WARNING",
                f"total generation ({gen_total:.1f} MW) < demand ({load_total:.1f} MW)",
            )
        )
    else:
        ratio = gen_total / load_total if load_total > 0 else float("inf")
        findings.append(
            Finding(
                "gen_vs_demand",
                "INFO",
                f"generation/demand ratio: {ratio:.4f} "
                f"(gen={gen_total:.1f}, demand={load_total:.1f})",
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
    durations = get_block_durations(planning)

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
        Finding("energy_by_type", "INFO", f"total energy production: {total:.1f} MWh"),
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


def _streaming_uid_abs_max_per_col(dataset) -> dict[int, float]:
    """Per-uid `max(|value|)` aggregated via pyarrow streaming.

    Layout-aware (mirrors ``_reader.streaming_uid_sum_per_col``): the
    long-form path groups ``|value|`` by ``uid`` per batch, the wide-form
    path iterates the ``uid:N`` columns.  A sparse long stream has no zero
    rows, so a uid that is identically zero may be absent — which
    is the right semantics for the congestion ranking (a never-flowing
    line has zero utilization and is not congested)."""
    if dataset is None:
        return {}
    import pyarrow as pa  # noqa: PLC0415
    import pyarrow.compute as pc  # noqa: PLC0415

    out: dict[int, float] = {}
    if dataset_layout(dataset) == "long":
        for batch in dataset.scanner(columns=["uid", "value"]).to_batches():
            tbl = pa.table({"uid": batch["uid"], "absv": pc.abs(batch["value"])})
            grouped = tbl.group_by("uid").aggregate([("absv", "max")])
            uids = grouped["uid"].to_pylist()
            maxes = grouped["absv_max"].to_pylist()
            for u, m in zip(uids, maxes):
                if u is None or m is None:
                    continue
                ui = int(u)
                if float(m) > out.get(ui, 0.0):
                    out[ui] = float(m)
        return out
    cols = dataset_uid_cols(dataset)
    out = {int(c.split(":")[1]): 0.0 for c in cols}
    for batch in dataset.scanner(columns=cols).to_batches():
        for col in cols:
            arr = pc.abs(batch[col])
            mx = pc.max(arr).as_py()
            if mx is not None and mx > out[int(col.split(":")[1])]:
                out[int(col.split(":")[1])] = float(mx)
    return out


def compute_congestion_ranking(
    results_dir: Path, planning: dict, top_n: int = 10
) -> list[Finding]:
    """Rank transmission lines by congestion (utilization of capacity).
    Streaming: per-uid max(|flow|) accumulated across record batches —
    never materialises the wide Line/flow_sol table.

    Prefers the unified ``Line/flow_sol`` signed primal; falls back to
    the legacy directional pair ``Line/flowp_sol`` + ``Line/flown_sol``
    when reading a pre-unified-flow gtopt output.
    """
    findings: list[Finding] = []
    flow_ds = open_dataset(results_dir, "Line/flow_sol")
    if flow_ds is not None:
        fp_max = _streaming_uid_abs_max_per_col(flow_ds)
        fn_max: dict[int, float] = {}
    else:
        flowp_ds = open_dataset(results_dir, "Line/flowp_sol")
        if flowp_ds is None:
            return findings
        flown_ds = open_dataset(results_dir, "Line/flown_sol")
        fp_max = _streaming_uid_abs_max_per_col(flowp_ds)
        fn_max = (
            _streaming_uid_abs_max_per_col(flown_ds) if flown_ds is not None else {}
        )

    line_info = get_line_info(planning)
    if line_info.empty:
        return findings

    uid_tmax: dict[int, float] = {}
    uid_name: dict[int, str] = {}
    for _, row in line_info.iterrows():
        uid_tmax[int(row["uid"])] = float(row["tmax"]) if row["tmax"] > 0 else 1e9
        uid_name[int(row["uid"])] = row["name"]

    utilizations: list[tuple[str, float, float]] = []
    for uid, fp in fp_max.items():
        tmax = uid_tmax.get(uid, 1e9)
        name = uid_name.get(uid, f"uid:{uid}")
        max_flow = max(fp, fn_max.get(uid, 0.0))
        utilization = max_flow / tmax if tmax > 0 else 0.0
        utilizations.append((name, utilization, max_flow))

    utilizations.sort(key=lambda x: -x[1])
    congested = [(n, u, f) for n, u, f in utilizations if u > 0.9]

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

    for name, util, flow in utilizations[:top_n]:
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
    tol: float = DEFAULT_NEG_DUAL_TOL,
    warn_share: float = DEFAULT_NEG_DUAL_WARN_SHARE,
    top_n: int = DEFAULT_NEG_DUAL_TOP_N,
    attribution: bool = True,
    aggregate_only: bool = False,
    workers: int = 1,
) -> tuple[list[Finding], dict]:
    """Negative bus-dual statistics with an OK/WARN status line.

    The first finding is always the status line (``negative duals: OK
    (...)`` INFO, or ``negative duals: WARN (...)`` WARNING when the
    share of bus-hours below ``-tol`` exceeds ``warn_share``; the default
    ``warn_share = 0`` warns on ANY negative bus-hour).  A WARN adds the
    top-N buses and, with ``attribution`` (default on), the split of the
    negative cells into A (KVL angular coupling) / B (other, actionable,
    with the binding element) / unattributed -- see
    :mod:`._negative_dual_attribution` -- at the status severity; the
    detail lines follow as INFO.  Negative LMPs are legitimate signals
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
    if severity == "WARNING":
        findings.append(
            Finding(NEG_DUAL_CHECK_ID, "WARNING", top_buses_line(stats, aggregate_only))
        )
    if attribution and stats["neg_cells"]:
        attr = compute_negative_dual_attribution(
            results_dir, planning, dual_tol=tol, top_n=top_n, workers=workers
        )
        indicator["attribution"] = attr
        findings.extend(
            Finding(NEG_DUAL_CHECK_ID, severity, line)
            for line in format_attribution_lines(attr)
        )
    if severity == "WARNING":
        findings.append(Finding(NEG_DUAL_CHECK_ID, "WARNING", LOSS_ARBITRAGE_HINT))
    if stats["neg_cells"]:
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


def compute_cost_breakdown(results_dir: Path, planning: dict) -> list[Finding]:
    """Total system cost broken down by component.

    Each component is computed from the LP primal solution multiplied
    by its cost coefficient and the block duration:

        cost_component = Σ_{s,t,b,uid}
            sol(s,t,b,uid) · coefficient(uid, s,t,b) · duration(b)

    Earlier versions summed the per-column REDUCED COSTS from
    `*_cost.parquet`.  That is wrong: for an interior basic LP column
    the reduced cost is zero by complementary slackness, so summing
    rcs systematically understates the real component cost (and the
    "total system cost" headline never matched the LP objective).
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

    Like the other components, the sums are undiscounted and not
    probability-weighted.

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
    durations = get_block_durations(planning)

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
            )
            if abs(cap_total) > 0.01:
                components[f"capacity ({class_dir.name})"] = cap_total

    grand_total = sum(components.values())
    if grand_total > 0:
        findings.append(
            Finding("cost_breakdown", "INFO", f"total system cost: {grand_total:.2f}")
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
    """Check battery state-of-charge bounds (streaming)."""
    findings: list[Finding] = []
    soc_ds = open_dataset(results_dir, "Battery/energy_sol")
    if soc_ds is None:
        return findings

    stats = streaming_uid_stats(soc_ds)
    neg = stats.get("n_neg", 0) if stats else 0
    if neg > 0:
        findings.append(
            Finding("battery_soc", "WARNING", f"{neg} negative battery SoC values")
        )
    else:
        findings.append(Finding("battery_soc", "INFO", "battery SoC within bounds"))
    return findings


def check_transmission_losses(
    results_dir: Path, planning: dict
) -> tuple[list[Finding], dict]:
    """Estimate transmission losses two complementary ways and report
    the gap (= battery / storage internal losses + numerical residue).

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

    * **Analytical method** (DC-OPF quadratic loss approximation):

        losses_analytical = Σ_lines (R / V²) · Σ_(s,t,b) flow²(s,t,b) · dur(b)

      where R is line resistance [Ω], V is the line nominal voltage [kV],
      and flow [MW] comes from ``Line/flow_sol``.  This captures
      transmission losses only (no battery, no reservoir).

    The difference ``balance − analytical`` is dominated by the battery
    round-trip loss ``Σ_(bat_chg − bat_dis)`` plus any storage
    net-change over the horizon.  A small residue after subtracting
    those is expected (DC-OPF linearisation + line-loss segmentation).
    """
    findings: list[Finding] = []
    indicators: dict = {}

    gen_ds = open_dataset(results_dir, "Generator/generation_sol")
    load_ds = open_dataset(results_dir, "Demand/load_sol")
    if gen_ds is None or load_ds is None:
        return findings, indicators

    durations = get_block_durations(planning)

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
    line_info = get_line_info(planning)
    losses_analytical: float | None = None
    loss_per_line: dict[int, float] = {}
    throughput_per_line: dict[int, float] = {}
    if flow_ds is not None and not line_info.empty:
        # Coefficient per line: R / V²  (MW per MW²).  Lines with
        # zero R or zero V contribute zero (skip — no loss model).
        coef_per_uid: dict[int, float] = {}
        for _, row in line_info.iterrows():
            R = float(row.get("resistance", 0.0))
            V = float(row.get("voltage", 0.0))
            if R > 0.0 and V > 0.0:
                coef_per_uid[int(row["uid"])] = R / (V * V)
        if coef_per_uid:
            # Per-line analytical loss energy (used both for the total
            # and for ranking + arbitrage detection).  The total is
            # just `sum(loss_per_line.values())` — no need for the
            # separate scalar streaming pass.
            loss_per_line = streaming_sqr_weighted_sum_per_uid(
                flow_ds, durations, coef_per_uid
            )
            losses_analytical = sum(loss_per_line.values())
            # Per-line throughput (Σ |flow| × dur) — used as the
            # denominator in loss / throughput ratio.  A line whose
            # ratio is much higher than its sister lines (or higher
            # than the loss-percentage you'd get from R · I_max² at
            # nameplate flow) is a loss-arbitrage candidate.
            throughput_per_line = streaming_abs_weighted_sum_per_uid(flow_ds, durations)

    # --- Report -----------------------------------------------------------
    findings.append(
        Finding(
            "losses",
            "INFO",
            f"transmission losses (balance method): {losses_balance:.1f} MWh "
            f"(gen − load = {losses_balance / max(load_energy, 1.0) * 100:.2f}% "
            f"of served demand)",
        )
    )
    if losses_analytical is not None:
        gap = losses_balance - losses_analytical
        pct_demand = losses_analytical / max(load_energy, 1.0) * 100
        findings.append(
            Finding(
                "losses",
                "INFO",
                f"transmission losses (analytical Σ R·P²/V²): "
                f"{losses_analytical:.1f} MWh ({pct_demand:.2f}% of demand)",
            )
        )
        # Most of the gap should be battery round-trip loss.
        residue = gap - battery_roundtrip_loss
        findings.append(
            Finding(
                "losses",
                "INFO",
                f"balance − analytical = {gap:.1f} MWh "
                f"(battery roundtrip = {battery_roundtrip_loss:.1f}; "
                f"residue = {residue:.1f})",
            )
        )
        # Sanity flag: large positive residue after battery accounting
        # suggests either DC-OPF linearisation error (large dur ≠ 1
        # blocks under heavy flow) or that the gtopt LP secant
        # over-estimates losses on the LP side.
        if abs(residue) > 0.05 * load_energy:
            findings.append(
                Finding(
                    "losses",
                    "WARNING",
                    f"large residue after battery roundtrip "
                    f"({residue:.1f} MWh = "
                    f"{abs(residue) / max(load_energy, 1.0) * 100:.1f}% of demand) — "
                    f"check line-loss model or reservoir / storage net change",
                )
            )

    # --- Per-line ranking + loss-arbitrage detection ------------------------
    # Two complementary per-line views:
    #   1. Top-10 lines by analytical loss energy — where physical losses
    #      concentrate (long high-flow corridors).
    #   2. Top-10 lines by loss / throughput ratio — where the LP may be
    #      cycling flow back-and-forth across a lossy line ("loss
    #      arbitrage"), inflating both directional flows beyond the net
    #      transfer the line actually accomplishes.  Without the
    #      per-direction `Line/loss_*_sol` streams in the output (this
    #      run uses `write_out: sol,dual,rc:Generator,Line` which omits
    #      them), the symptom shows up as a loss-fraction much larger
    #      than the line's `(R · tmax) / V² ≈ I²R` baseline.
    if loss_per_line:
        line_name = dict(zip(line_info["uid"], line_info["name"], strict=False))
        line_R = dict(zip(line_info["uid"], line_info["resistance"], strict=False))
        line_V = dict(zip(line_info["uid"], line_info["voltage"], strict=False))
        line_tmax = dict(zip(line_info["uid"], line_info["tmax"], strict=False))

        top_loss = sorted(loss_per_line.items(), key=lambda kv: -kv[1])[:10]
        findings.append(
            Finding(
                "losses",
                "INFO",
                "top 10 lines by analytical loss energy (per-line R·P²/V² · dur, MWh):",
            )
        )
        for uid, e in top_loss:
            findings.append(
                Finding(
                    "losses",
                    "INFO",
                    f"  {line_name.get(uid, f'uid:{uid}'):<35} {e:>12.1f} MWh  "
                    f"(R={float(line_R.get(uid, 0.0)):.2f} Ω, "
                    f"V={float(line_V.get(uid, 0.0)):.0f} kV)",
                )
            )

        # Loss-arbitrage candidates.  Baseline upper bound on physical
        # loss-fraction = (R · tmax) / V² ≈ I²R / P at nameplate flow.
        # A line whose `loss / throughput` exceeds this by a large
        # factor (heuristic: 3×) is suspicious — the LP is cycling
        # flow beyond what's needed to transfer power.
        candidates = []
        for uid, loss_e in loss_per_line.items():
            thr = throughput_per_line.get(uid, 0.0)
            if thr <= 0.0 or loss_e <= 0.0:
                continue
            ratio = loss_e / thr
            R = float(line_R.get(uid, 0.0))
            V = float(line_V.get(uid, 0.0))
            tmax = float(line_tmax.get(uid, 0.0))
            baseline = (R * tmax) / (V * V) if (V > 0 and tmax > 0) else 0.0
            # Skip tiny lines (avoid divide-by-near-zero noise).
            if thr < 1.0:
                continue
            if baseline > 0 and ratio > 3.0 * baseline:
                candidates.append((uid, loss_e, ratio, baseline, thr))
        if candidates:
            candidates.sort(key=lambda r: -r[2] / r[3] if r[3] > 0 else 0)
            findings.append(
                Finding(
                    "losses",
                    "WARNING",
                    f"potential loss-arbitrage candidates: {len(candidates)} "
                    f"line(s) with loss / throughput >> nameplate I²R baseline "
                    f"(top 10 shown)",
                )
            )
            for uid, loss_e, ratio, baseline, thr in candidates[:10]:
                factor = ratio / baseline if baseline > 0 else float("inf")
                findings.append(
                    Finding(
                        "losses",
                        "WARNING",
                        f"  {line_name.get(uid, f'uid:{uid}'):<35} "
                        f"loss={loss_e:>10.1f} MWh, "
                        f"flow_energy={thr:>10.1f} MWh, "
                        f"loss_frac={ratio * 100:.3f}% vs baseline "
                        f"{baseline * 100:.3f}% ({factor:.1f}×)",
                    )
                )

    indicators["losses"] = {
        "balance_method_MWh": losses_balance,
        "analytical_method_MWh": losses_analytical,
        "battery_roundtrip_MWh": battery_roundtrip_loss,
        "demand_MWh": load_energy,
        "loss_per_line_MWh": dict(loss_per_line),
        "throughput_per_line_MWh": dict(throughput_per_line),
    }
    return findings, indicators


def check_reservoir_levels(results_dir: Path, planning: dict) -> list[Finding]:
    """Check reservoir energy levels (streaming)."""
    findings: list[Finding] = []
    energy_ds = open_dataset(results_dir, "Reservoir/energy_sol")
    if energy_ds is None:
        return findings

    stats = streaming_uid_stats(energy_ds)
    neg = stats.get("n_neg", 0) if stats else 0
    if neg > 0:
        findings.append(
            Finding("reservoir_levels", "WARNING", f"{neg} negative reservoir levels")
        )
    else:
        findings.append(
            Finding("reservoir_levels", "INFO", "reservoir levels within bounds")
        )
    return findings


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
    """Large reservoirs (scalar emax >= 50 hm³) spilling below their
    effective vmax: fictitious spills and intra-stage spill pulses."""
    hits, skipped, reason = detect_spill_below_vmax(results_dir, planning)
    findings: list[Finding] = []
    kinds = {
        kind: [h for h in hits if h.kind == kind]
        for kind in (SPILL_KIND_FICTITIOUS, SPILL_KIND_PULSE)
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
                "emax schedule, not checked: " + ", ".join(skipped),
            )
        )
    return findings, {
        "hits": len(hits),
        "fictitious": len(kinds[SPILL_KIND_FICTITIOUS]),
        "pulses": len(kinds[SPILL_KIND_PULSE]),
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
    durations = get_block_durations(planning)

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
                f"({total_pct:.1f}% of potential generation)",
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
    excess loss ``ℓ − (R/V²)·f²`` booked on the bus's lines (the *top*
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
                f"{THERMAL_COST_INVALIDATED}: bus {v.bus} block {v.block} "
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
    neg_dual_tol: float = DEFAULT_NEG_DUAL_TOL,
    neg_dual_warn_share: float = DEFAULT_NEG_DUAL_WARN_SHARE,
    neg_dual_top_n: int = DEFAULT_NEG_DUAL_TOP_N,
    neg_dual_attribution: bool = True,
    loss_thermal_cost_exposure: bool = True,
    battery_simultaneity: bool = True,
    battery_simultaneity_tol: float = DEFAULT_BATTERY_SIMULTANEITY_TOL,
    hydro_negative_lmp: bool = True,
    negative_lmp_impacts: bool = False,
    workers: int = 1,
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
    serial path."""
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
    run.finish()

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

    def finish(self) -> None:
        tasks = [
            Task(name, _run_step, (self.ctx, name, call))
            for name, call, _ in self.pending
        ]
        outs = run_ordered(tasks, self.workers, "thread")
        for (name, _, indicator), (out, child) in zip(self.pending, outs):
            self.ctx.merge_child(child)
            self._apply(name, out, indicator, child)
        self.pending.clear()
        super().finish()
