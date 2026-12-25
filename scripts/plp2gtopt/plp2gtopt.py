"""PLP to GTOPT conversion functions.

Handles:
- Coordinating all parser modules
- Validating input data consistency
- Managing conversion process
- Post-conversion validation via gtopt_check_json
"""

import json
import logging
import shutil
import sys
import tempfile
import time
import zipfile
from pathlib import Path
from typing import Any

from gtopt_shared.case_credential import emit_case_credential, tool_version
from gtopt_shared.case_csv import compress_planning_tables
from gtopt_shared.json_utils import strip_internal_keys
from gtopt_shared.resources import REINSTALL_HINT, MissingDataFileError
from gtopt_shared.sanity_report import run_sanity_report
from plp2gtopt._fast_path import FAST_PATH_METHODS
from plp2gtopt._progress import ConversionProgress, setup_file_logging
from plp2gtopt.excel_writer import build_plp_excel
from plp2gtopt.gtopt_writer import GTOptWriter
from plp2gtopt.plp_parser import PLPParser
from plp2gtopt.element_names import resolve_element_options

# pylint: disable=unused-import
from ._comparison import (  # noqa: F401  — re-exported for backward compat
    _BOLD,
    _CYAN,
    _DIM,
    _GREEN,
    _MAGENTA,
    _RED,
    _RESET,
    _YELLOW,
    _cc,
    _delta_str,
    _extract_flow_central_names,
    _gtopt_element_counts,
    _gtopt_indicators,
    _log_comparison,
    _plp_active_hydrology_indices,
    _plp_element_counts,
    _plp_indicators,
    _use_color,
    _vis_len,
    compute_comparison_indicators,
)

# pylint: enable=unused-import

logger = logging.getLogger(__name__)


def _features_rows(options: dict[str, Any] | None) -> list[tuple[str, str]]:
    """Return ``(name, value)`` rows for the active plp2gtopt feature toggles.

    ``options`` is the CLI-derived opts dict assembled in ``main.build_opts``
    (passed through to writers and reachable here verbatim).  The output
    captures the user-visible *features* — soft-constraint toggles,
    auto-water-fail-cost pricing, topology rewrites, expansion modes —
    not numeric scales (those live in their own arrays).  ``None`` /
    legacy callers that don't pass options yield no rows so the table
    section is silently omitted.
    """
    if not options:
        return []

    o = options  # alias
    rows: list[tuple[str, str]] = []

    # --- Soft constraints / water-shortfall pricing ---
    rows.append(
        ("auto_water_fail_cost", "on" if o.get("auto_water_fail_cost") else "off")
    )
    if o.get("water_fail_cost") is not None:
        rows.append(("water_fail_cost", f"{o['water_fail_cost']} $/MWh (manual)"))
    rows.append(
        ("soft_storage_bounds", "on" if o.get("soft_storage_bounds") else "off")
    )
    # ``pmin_as_flowright`` is the internal opts key for the
    # ``--soft-min-flows`` CLI flag (kept for legacy reasons).  Only show
    # the bool toggle here; the whitelist source (bundled CSV vs. path)
    # is logged elsewhere by the writer.
    pmf = o.get("pmin_as_flowright")
    rows.append(("soft_min_flows", "off" if pmf in (None, False) else "on"))
    if o.get("flow_right_fail_cost") is not None:
        rows.append(("flow_right_fail_cost", f"{o['flow_right_fail_cost']} $/MWh"))
    if (sec := o.get("soft_emin_cost")) is not None:
        rows.append(("soft_emin_cost", f"{sec} $/dam³"))

    # --- Topology / spillway rewrites ---
    rows.append(
        (
            "drop_spillway_waterway",
            "on" if o.get("drop_spillway_waterway") else "off",
        )
    )
    rows.append(("vrebemb_as_sink", "on" if o.get("vrebemb_as_sink") else "off"))
    if o.get("falla_segments", "first") != "first":
        rows.append(("falla_segments", str(o["falla_segments"])))
    # ``vert_cost_cap`` is only consulted by
    # ``junction_writer._resolve_storage_bound_cost`` on the legacy
    # (vrebemb → CVert → CLI default) cascade.  When
    # ``auto_water_fail_cost`` is on the WaterValueResolver branch is
    # taken instead and the cap is dead code — don't show a stale row
    # that suggests it's active.  Mirrors the CLI help text for
    # ``--spillway-cost-cap`` which warns it's "obsolete when
    # --auto-water-fail-cost is on".
    if (vcc := o.get("vert_cost_cap")) is not None and not o.get(
        "auto_water_fail_cost"
    ):
        rows.append(("spillway_cost_cap", f"{vcc} $/hm³"))

    # --- Hydro modelling ---
    if (rar := o.get("ror_as_reservoirs")) is not None:
        rows.append(
            (
                "ror_as_reservoirs",
                (
                    rar
                    if isinstance(rar, str)
                    else "all"
                    if rar is True
                    else (f"{len(rar)} named" if rar else "none")
                ),
            )
        )
    rows.append(
        (
            "embed_reservoir_constraints",
            "on" if o.get("embed_reservoir_constraints") else "off",
        )
    )
    pasada = o.get("pasada_mode")
    if pasada and pasada != "flow-turbine":
        rows.append(("pasada_mode", str(pasada)))

    # --- Expansion ---
    if o.get("expand_water_rights"):
        rows.append(("expand_water_rights", "on"))
    if o.get("expand_lng"):
        rows.append(("expand_lng", "on"))
    if o.get("expand_ror"):
        rows.append(("expand_ror", "on"))

    # --- Bar relocation ---
    reloc = o.get("relocate_centrals")
    if reloc and str(reloc).lower() not in ("none", "off"):
        rows.append(("relocate_centrals", str(reloc)))

    # --- Legacy compat ---
    if o.get("legacy_profile"):
        rows.append(("legacy_profile", str(o["legacy_profile"])))
    elif o.get("plp_legacy"):
        rows.append(("plp_legacy", "on"))

    return rows


def _log_stats(
    planning: dict[str, Any], elapsed: float, options: dict[str, Any] | None = None
) -> None:
    """Print conversion statistics using styled terminal tables.

    When ``options`` is supplied (the CLI-derived opts dict from
    ``main.build_opts``), the table includes a "Features" group listing
    every active plp2gtopt feature toggle so users can verify which
    soft-constraint / topology / pricing rewrites were applied to the
    case at a glance.
    """
    from gtopt_check_json._terminal import print_table  # noqa: PLC0415

    sys_data = planning.get("system", {})
    sim = planning.get("simulation", {})
    opts = planning.get("options", {})

    # Build all rows for a single results table
    rows: list[tuple[str, str]] = [
        ("System name", sys_data.get("name", "(unnamed)")),
    ]
    version = sys_data.get("version", "")
    if version:
        rows.append(("System version", version))

    # Element counts (skip zero-count for cleaner output)
    all_elems = [
        ("Buses", len(sys_data.get("bus_array", []))),
        ("Generators", len(sys_data.get("generator_array", []))),
        (
            "Capacity profiles",
            len(sys_data.get("capacity_profile_array", []))
            + len(sys_data.get("generator_profile_array", []))
            + len(sys_data.get("demand_profile_array", [])),
        ),
        ("Demands", len(sys_data.get("demand_array", []))),
        ("Lines", len(sys_data.get("line_array", []))),
        ("Batteries", len(sys_data.get("battery_array", []))),
        ("Converters", len(sys_data.get("converter_array", []))),
        ("Reserve zones", len(sys_data.get("reserve_zone_array", []))),
        ("Reserve provisions", len(sys_data.get("reserve_provision_array", []))),
        ("Junctions", len(sys_data.get("junction_array", []))),
        ("Waterways", len(sys_data.get("waterway_array", []))),
        ("Flows", len(sys_data.get("flow_array", []))),
        ("Reservoirs", len(sys_data.get("reservoir_array", []))),
        ("Turbines", len(sys_data.get("turbine_array", []))),
        ("Flow rights", len(sys_data.get("flow_right_array", []))),
        ("Volume rights", len(sys_data.get("volume_right_array", []))),
        ("User constraints", len(sys_data.get("user_constraint_array", []))),
        ("User params", len(sys_data.get("user_param_array", []))),
    ]
    for name, count in all_elems:
        if count > 0:
            rows.append((name, str(count)))

    # User constraint file
    uc_file = sys_data.get("user_constraint_file")
    if uc_file:
        rows.append(("Constraint file", uc_file))

    # Simulation
    blocks = sim.get("block_array", [])
    rows.append(("Blocks", str(len(blocks))))
    rows.append(("Stages", str(len(sim.get("stage_array", [])))))
    rows.append(("Scenarios", str(len(sim.get("scenario_array", [])))))
    apertures = sim.get("aperture_array", [])
    if apertures:
        rows.append(("Apertures", str(len(apertures))))

    # Total period from block durations
    total_hours = sum(b.get("duration", 0) for b in blocks)
    if total_hours > 0:
        months = total_hours / (30.0 * 24.0)
        rows.append(("Total period", f"{total_hours:,.0f} h ({months:.1f} months)"))

    # plpcenpmax three-way check (plp2gtopt.cenpmax_check)
    cenpmax = planning.get("_cenpmax_binding") or {}
    if cenpmax:
        rows.append(
            (
                "cenpmax binding",
                f"{cenpmax.get('pairs', 0)} (central, stage) pair(s), "
                f"--cenpmax-mode {cenpmax.get('mode', '?')}",
            )
        )

    # Boundary cuts
    bc_count = planning.get("_boundary_cuts_count", 0)
    bc_vars = planning.get("_boundary_state_variables", 0)
    if bc_count:
        rows.append(("Boundary cuts", f"{bc_count:,} ({bc_vars} state variables)"))

    # Falla centrals / demand fail cost summary
    demands = sys_data.get("demand_array", [])
    fcost_values = [
        d["fcost"] for d in demands if isinstance(d.get("fcost"), (int, float))
    ]
    if fcost_values:
        lo, hi = min(fcost_values), max(fcost_values)
        cost_str = f"{lo:.2f}" if lo == hi else f"{lo:.2f}\u2013{hi:.2f}"
        rows.append(
            (
                "Falla centrals",
                f"{len(fcost_values)} bus(es), fcost {cost_str} $/MWh",
            )
        )

    # Options
    mo = opts.get("model_options", {})
    rows.append(("use_kirchhoff", str(mo.get("use_kirchhoff", False))))
    rows.append(("use_single_bus", str(mo.get("use_single_bus", False))))
    rows.append(("scale_objective", str(mo.get("scale_objective", 1_000))))
    rows.append(("demand_fail_cost", str(mo.get("demand_fail_cost", 1000))))

    # Features — plp2gtopt-level conversion toggles (soft constraints,
    # auto water-fail-cost, topology rewrites, expansion modes).  Only
    # appears when callers pass ``options`` to ``_log_stats``.  Wrapped
    # in a visible separator row so it stands apart from the system /
    # model-options block above.
    feat_rows = _features_rows(options)
    if feat_rows:
        rows.append(("── Features ──", ""))
        rows.extend(feat_rows)

    # Skipped centrals
    skipped = planning.get("_skipped_isolated", [])
    if skipped:
        for name in sorted(skipped):
            rows.append((f"  skip: {name}", "isolated (bus<=0)"))

    rows.append(("Elapsed", f"{elapsed:.3f}s"))

    print_table(
        headers=["Property", "Value"],
        rows=rows,
        aligns=["left", "right"],
        title="Conversion Results",
    )


def _log_cenpmax_binding(planning: dict[str, Any]) -> None:
    """End-of-conversion WARNING block of the plpcenpmax three-way check."""
    cenpmax = planning.get("_cenpmax_binding") or {}
    messages = cenpmax.get("messages", [])
    if not messages:
        return
    logger.warning(
        "plpcenpmax: Pmax(V) is the binding minimum (below pf(V)*qmax and "
        "the plpmance/base pmax) in %d (central, stage) pair(s); "
        "cenpmax_check.csv lists every volume and stage",
        cenpmax.get("pairs", 0),
    )
    for msg in messages:
        logger.warning("%s", msg)


def show_simulation_summary(planning: dict[str, Any]) -> None:
    """Print a detailed summary of the simulation structure."""
    from gtopt_check_json._terminal import (  # noqa: PLC0415
        print_kv_table,
        print_section,
    )

    sim = planning.get("simulation", {})
    opts = planning.get("options", {})
    sddp_opts = opts.get("sddp_options", {})

    print_section("Simulation Structure")

    # --- Scenarios ---
    scenarios = sim.get("scenario_array", [])
    scen_rows = []
    for s in scenarios:
        scen_rows.append(
            (
                f"uid={s['uid']}",
                f"hydrology={s.get('hydrology', '?')} "
                f"prob={s.get('probability_factor', 1.0):.4f}",
            )
        )
    if len(scenarios) > 10:
        scen_rows = scen_rows[:10]
        scen_rows.append(("...", f"({len(scenarios) - 10} more)"))
    print_kv_table(scen_rows, title=f"Scenarios ({len(scenarios)})")

    # --- Stages ---
    stages = sim.get("stage_array", [])
    if stages:
        first = stages[0]
        last = stages[-1]
        print_kv_table(
            [
                ("Count", str(len(stages))),
                (
                    "First",
                    f"uid={first.get('uid')} block_start={first.get('first_block')}",
                ),
                (
                    "Last",
                    f"uid={last.get('uid')} block_start={last.get('first_block')}",
                ),
            ],
            title="Stages",
        )

    # --- Phases ---
    phases = sim.get("phase_array", [])
    if phases:
        print_kv_table(
            [
                ("Count", str(len(phases))),
                ("Stages/phase", str(phases[0].get("count_stage", 1))),
            ],
            title="Phases",
        )

    # --- Scenes ---
    scenes = sim.get("scene_array", [])
    if scenes:
        scene_rows = []
        for sc in scenes[:5]:
            scene_rows.append(
                (
                    f"uid={sc.get('uid')}",
                    f"scenarios={sc.get('first_scenario')}"
                    f"..{sc.get('first_scenario', 0) + sc.get('count_scenario', 1) - 1}"
                    f" (count={sc.get('count_scenario')})",
                )
            )
        if len(scenes) > 5:
            scene_rows.append(("...", f"({len(scenes) - 5} more scenes)"))
        print_kv_table(scene_rows, title=f"Scenes ({len(scenes)})")

    # --- Apertures ---
    apertures = sim.get("aperture_array", [])
    if apertures:
        # Group by source_scenario availability
        scen_uids = {s["uid"] for s in scenarios}
        valid = [a for a in apertures if a["source_scenario"] in scen_uids]
        missing = [a for a in apertures if a["source_scenario"] not in scen_uids]
        ap_rows = [
            ("Total apertures", str(len(apertures))),
            ("Valid (source in scenarios)", str(len(valid))),
            ("Missing (source not found)", str(len(missing))),
        ]
        if sddp_opts.get("aperture_directory"):
            ap_rows.append(("aperture_directory", sddp_opts["aperture_directory"]))
        print_kv_table(ap_rows, title="Apertures")

        # Show per-phase aperture distribution
        phases_with_ap = [p for p in phases if "apertures" in p]
        if phases_with_ap:
            ap_set_sizes = [len(p["apertures"]) for p in phases_with_ap]
            print_kv_table(
                [
                    ("Phases with apertures", str(len(phases_with_ap))),
                    ("Min apertures/phase", str(min(ap_set_sizes))),
                    ("Max apertures/phase", str(max(ap_set_sizes))),
                ],
                title="Phase Aperture Distribution",
            )

    # --- SDDP options ---
    if sddp_opts:
        sddp_rows = [
            (k, str(v))
            for k, v in sddp_opts.items()
            if k not in ("aperture_directory",)
        ]
        if sddp_rows:
            print_kv_table(sddp_rows, title="SDDP Options")


def run_post_check(
    planning: dict[str, Any],
    parser: PLPParser,
    output_dir: str | Path | None = None,
) -> int:
    """Run gtopt_check_json validation on the generated planning dict.

    Prints system statistics, a PLP-vs-gtopt element comparison, and
    runs basic validation checks.  Skips gracefully if gtopt_check_json
    is not importable.

    Parameters
    ----------
    planning
        The planning dict produced by GTOptWriter.
    parser
        The PLPParser instance with parsed PLP data.
    output_dir
        Absolute path to the case output directory.  Passed through to
        :func:`_gtopt_indicators` so that FieldSched file references
        can be resolved from Parquet/CSV files on disk.

    Returns
    -------
    The number of CRITICAL findings.  Callers should exit with status 1
    when this is nonzero — critical findings indicate structural bugs
    (e.g. duplicate entity names) that must be fixed before using the
    converted case.
    """
    base_dir = str(output_dir) if output_dir is not None else ""

    # Derive the active hydrology indices from the PLP case data directly
    # (idsim_parser or aflce_parser), then verify consistency with what
    # the gtopt conversion selected as scenarios.
    hydrology_indices = _plp_active_hydrology_indices(parser)

    # Cross-check: the gtopt scenario_array should reference the same set
    sim = planning.get("simulation", {})
    scenarios = sim.get("scenario_array", [])
    if hydrology_indices is not None and scenarios:
        # Only compare forward scenarios (exclude aperture-only ones that
        # have their own input_directory).
        forward_scenarios = [s for s in scenarios if "input_directory" not in s]
        gtopt_hydrology_indices = sorted(
            s.get("hydrology")
            for s in forward_scenarios
            if s.get("hydrology") is not None
        )
        plp_hydrology_indices = sorted(hydrology_indices)
        if gtopt_hydrology_indices != plp_hydrology_indices:
            logger.warning(
                "PLP active hydrologies %s differ from gtopt scenarios %s",
                plp_hydrology_indices,
                gtopt_hydrology_indices,
            )

    # --- PLP vs gtopt comparison (always available) ---
    plp_counts = _plp_element_counts(parser)
    gtopt_counts = _gtopt_element_counts(planning)
    plp_ind, gtopt_ind = compute_comparison_indicators(
        parser, planning, base_dir=base_dir
    )
    _log_comparison(
        plp_counts,
        gtopt_counts,
        plp_ind,
        gtopt_ind,
        gtopt_options=planning.get("options"),
    )

    # --- gtopt_check_json integration (optional) ---
    try:
        from gtopt_check_json._checks import (  # noqa: PLC0415
            run_all_checks,
            Severity,
        )
        from gtopt_check_json._terminal import (  # noqa: PLC0415
            print_status,
            print_summary,
            print_table,
        )
    except ImportError:
        logger.debug("gtopt_check_json not available; skipping JSON validation checks")
        return 0

    # Run validation checks (all non-AI checks)
    # Check what gtopt will read: the written JSON drops the Python-side
    # ``_``-prefixed metadata (``strip_internal_keys``), so must the check.
    findings = run_all_checks(
        strip_internal_keys(planning),
        enabled_checks=None,
        ai_options=None,
        base_dir=base_dir,
    )

    # Inject conversion-time battery efficiency warnings (the values were
    # clamped to 1.0, so check_battery_efficiency cannot detect them).
    from gtopt_check_json._checks import Finding  # noqa: PLC0415

    for msg in (planning.get("_cenpmax_binding") or {}).get("messages", []):
        findings.append(
            Finding(
                check_id="cenpmax_binding",
                severity=Severity.WARNING,
                message=msg,
                action="Check plpmance.dat pmax (cenpmax_check.csv lists all)",
            )
        )

    for msg in planning.get("_clamped_battery_warnings", []):
        findings.append(
            Finding(
                check_id="battery_efficiency",
                severity=Severity.WARNING,
                message=msg,
                action="Check plpess.dat / plpcenbat.dat efficiency values",
            )
        )

    if not findings:
        print_status("All checks passed — no issues found.", ok=True)
        return 0

    # Collect all findings into the warnings table
    rows: list[tuple[str, str, str]] = []
    critical_count = 0
    warning_count = 0
    note_count = 0
    for finding in findings:
        if finding.severity == Severity.CRITICAL:
            critical_count += 1
        elif finding.severity == Severity.WARNING:
            warning_count += 1
        else:
            note_count += 1
        rows.append(
            (
                finding.severity.name,
                finding.message,
                finding.action,
            )
        )

    if rows:
        print_table(
            headers=["Severity", "Description", "Action / Notes"],
            rows=rows,
            aligns=["left", "left", "left"],
            title="Warnings",
            styles=["warn", "", "dim"],
            min_widths=[8, None, None],
            wraps=[False, True, True],
            show_lines=len(rows) > 1,
        )

    print_summary(critical_count, warning_count, note_count)
    return critical_count


_BUNDLED_SOLVERS_DIR = Path(__file__).resolve().parent / "solvers"


# Header of the iterative cplex.prm: which settings come from where.
_ITERATIVE_PRM_HEADER = """\
# plp2gtopt iterative (sddp / cascade) cplex.prm -- METHOD-NEUTRAL.
#
# This file pins NO LPMethod, Advance, SolutionType or
# Preprocessing_Presolve, and none of the MIP_* knobs of the bundled
# monolithic prm.  The per-solve method and presolve come from gtopt:
#
#   forward pass          barrier, crossover resolved per run (none when
#                         nothing needs a vertex), presolve on, threads 1
#                         (gtopt's SDDP pass defaults)
#   backward 1st aperture barrier + primal crossover, presolve on
#                         (cold anchor of the aperture chain, set in code)
#   warm aperture chain   dual simplex off the resident basis, presolve
#                         off (set in code); cplex_warmstart.prm (next to
#                         this file) adds Advance 1 on those warm solves
#
# Override a pass with sddp_options.forward_solver_options /
# backward_solver_options, not here: gtopt applies this file FIRST and its
# typed options on top of it, so a method / presolve / threads line in
# this file is overridden anyway (gtopt warns about such dead lines).
# Keep only parameters gtopt has no typed option for (tolerances, ...).
# The file must exist: gtopt finds cplex_warmstart.prm through it.
"""


def _retune_cplex_prm_for_iterative(prm_path: Path, *, invariant: bool = False) -> None:
    """Rewrite a copied ``cplex.prm`` for SDDP / cascade iterative LP solves.

    The bundled ``cplex.prm`` is tuned for plexos2gtopt-derived *monolithic
    MIPs*: barrier (``LPMethod 4``) and MIP cut families (``CPXPARAM_MIP_*``).
    For the iterative methods the copy is made **method-neutral**: every
    ``LPMethod`` / ``Advance`` / ``SolutionType`` /
    ``Preprocessing_Presolve`` line and every ``CPXPARAM_MIP_*`` line is
    dropped, the bundled (monolithic) comment block is replaced by
    ``_ITERATIVE_PRM_HEADER``, and any other parameter line is kept.

    The per-pass method and presolve are left to gtopt, which applies the
    ``.prm`` FIRST and its typed solver options on top of it (so a method
    pinned here never reached an SDDP solve anyway): barrier
    forward (crossover auto, presolve on), barrier + crossover for the
    first aperture of each backward chain, warm dual with presolve off for
    the rest of the chain.  That is the measured-best configuration on the
    CEN 2y case (CPLEX); the dual / no-presolve pins this prm used to carry
    were the slower one.

    ``invariant`` (``--solver-invariant``) no longer changes the file: both
    modes are method-neutral, the forward crossover lives in the JSON
    ``forward_solver_options``.  Only the marker line differs.
    """
    try:
        lines = prm_path.read_text(encoding="utf-8").splitlines()
    except OSError:
        return

    def _is_dropped(ln: str) -> bool:
        s = ln.strip()
        return (
            not s
            or s.startswith("#")
            or s.startswith("CPXPARAM_LPMethod")
            or s.startswith("CPXPARAM_Advance")
            or s.startswith("CPXPARAM_SolutionType")
            or s.startswith("CPXPARAM_Preprocessing_Presolve")
            or s.startswith("CPXPARAM_MIP")
        )

    version = [ln for ln in lines if ln.startswith("CPLEX Parameter File")]
    params = [
        ln
        for ln in lines
        if not ln.startswith("CPLEX Parameter File") and not _is_dropped(ln)
    ]
    marker = (
        "# --- plp2gtopt iterative INVARIANT (method-neutral) ---"
        if invariant
        else "# --- plp2gtopt iterative (method-neutral) ---"
    )
    out = [*version[:1], *_ITERATIVE_PRM_HEADER.splitlines(), marker, *params]
    prm_path.write_text("\n".join(out) + "\n", encoding="utf-8")


def install_solver_param_files(
    output_dir: Path, *, iterative: bool = False, invariant: bool = False
) -> list[Path]:
    """Copy every bundled solver param file into ``<output_dir>/solvers/``.

    gtopt's ``prepare_matrix_options`` auto-loads
    ``<input_directory>/solvers/<solver_name>.prm`` when the user does
    not pass ``solver_options.param_file`` explicitly, so shipping the
    curated parameter files next to the JSON case means a fresh
    plp2gtopt output is solver-tuned out of the box.  Covers ``.prm``
    (CPLEX / Gurobi / MindOpt) and ``.opts`` (HiGHS) — including the
    ``<solver>_warmstart`` siblings loaded for the advanced-basis pass.

    When ``iterative`` is set (SDDP / cascade methods) the copied
    ``cplex.prm`` is made method-neutral via
    ``_retune_cplex_prm_for_iterative`` — see that helper for the rationale.

    Returns the list of installed file paths.

    Raises:
        MissingDataFileError: when the bundled ``plp2gtopt/solvers/`` directory
            is missing or empty (broken install — the case would otherwise
            silently run with untuned solver defaults).
    """
    if not _BUNDLED_SOLVERS_DIR.is_dir():
        raise MissingDataFileError(
            f"bundled solver parameter directory not found: "
            f"{_BUNDLED_SOLVERS_DIR}.  {REINSTALL_HINT}"
        )
    sources = sorted(
        [*_BUNDLED_SOLVERS_DIR.glob("*.prm"), *_BUNDLED_SOLVERS_DIR.glob("*.opts")]
    )
    if not sources:
        raise MissingDataFileError(
            f"no *.prm / *.opts solver parameter files in "
            f"{_BUNDLED_SOLVERS_DIR}.  {REINSTALL_HINT}"
        )
    target_dir = output_dir / "solvers"
    target_dir.mkdir(parents=True, exist_ok=True)
    installed: list[Path] = []
    logger = logging.getLogger(__name__)
    for src in sources:
        dst = target_dir / src.name
        shutil.copyfile(src, dst)
        if iterative and src.name == "cplex.prm":
            _retune_cplex_prm_for_iterative(dst, invariant=invariant)
        installed.append(dst)
        logger.info("installed solver param file: %s", dst)
    return installed


def _zip_root_json(text: str, input_dir_name: str) -> str:
    """Planning JSON *text* with its directories relative to the ZIP root."""
    planning = json.loads(text)
    if not isinstance(planning, dict):
        return text
    options = planning.setdefault("options", {})
    old_input = str(options.get("input_directory", "."))
    options["input_directory"] = input_dir_name
    if options.get("output_directory") in ("results", f"{old_input}/results"):
        options["output_directory"] = f"{input_dir_name}/results"
    return json.dumps(planning, indent=2) + "\n"


def create_zip_output(output_file: Path, output_dir: Path, zip_path: Path) -> None:
    """Create a ZIP archive containing the JSON file and all data files.

    The archive layout mirrors what gtopt_guisrv / gtopt_websrv expect:

    - ``{case_name}.json``  at the archive root
    - ``{input_directory}/{subdir}/{file}.parquet`` for data files

    The root JSON's ``options.input_directory`` is rewritten to the data
    prefix (``output_dir.name``): the on-disk JSON points at its own
    location (``"."`` when it sits inside *output_dir*, else the full
    *output_dir* path), which does not resolve inside the archive.  A
    writer-default ``output_directory`` is moved under the same prefix.

    Args:
        output_file: Path to the main JSON configuration file.
        output_dir:  Directory containing Parquet/CSV data files.
        zip_path:    Destination ZIP file path.
    """
    case_name = output_file.stem
    input_dir_name = output_dir.name

    logger.info("Creating ZIP archive: %s", zip_path)

    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as zf:
        # Add main JSON config at archive root, pointing at the data prefix
        zf.writestr(
            f"{case_name}.json",
            _zip_root_json(output_file.read_text(encoding="utf-8"), input_dir_name),
        )

        # Add all data files under the input_directory prefix (the JSON
        # itself, when it lives in output_dir, is already at the root)
        json_resolved = output_file.resolve()
        for data_file in sorted(output_dir.rglob("*")):
            if data_file.is_file() and data_file.resolve() != json_resolved:
                arcname = f"{input_dir_name}/{data_file.relative_to(output_dir)}"
                zf.write(data_file, arcname=arcname)

    logger.info(
        "ZIP archive written: %s (%d bytes)",
        zip_path,
        zip_path.stat().st_size,
    )


def validate_plp_case(options: dict[str, Any]) -> bool:
    """Validate PLP input files without writing any output.

    Parses all PLP files, builds the planning dict in memory, and reports
    element counts.  Returns True if the case is valid, False if errors
    were encountered.

    Args:
        options: Conversion options dict (same keys as convert_plp_case).

    Returns:
        True if the PLP case is valid, False otherwise.
    """
    input_dir = Path(options.get("input_dir", "input"))
    if not input_dir.exists():
        logger.error("Input directory does not exist: '%s'", input_dir)
        return False

    try:
        logger.info("Validating PLP input files from: %s", input_dir)
        parser = PLPParser(options)
        parser.parse_all()

        writer = GTOptWriter(parser)
        planning = writer.to_json(options)

        _log_stats(planning, 0.0, options)
        logger.info("Validation passed.")
        return True
    except (RuntimeError, FileNotFoundError, ValueError, OSError) as exc:
        logger.error("Validation failed: %s", exc)
        return False


def convert_plp_case(options: dict[str, Any]) -> int:
    """Convert PLP input files to GTOPT format.

    Args:
        options: Conversion options dict with keys:
            input_dir, output_dir, output_file, last_stage, last_time,
            compression, hydrologies, probability_factors, discount_rate,
            management_factor, zip_output (optional, default False),
            excel_output (optional, default False),
            excel_file (optional, defaults to output_file with .xlsx suffix),
            run_check (optional, default True) — run post-conversion
            validation via gtopt_check_json.

    Returns:
        The number of CRITICAL findings from post-conversion validation
        (0 on a clean conversion).  Nonzero indicates a structural bug
        in the generated planning — callers (main) must propagate this
        as a nonzero process exit status so CI / shell callers notice.

    Raises:
        RuntimeError: If any step of the conversion fails.
    """
    input_dir = Path(options.get("input_dir", "input"))
    if not input_dir.exists():
        raise RuntimeError(
            f"PLP to GTOPT conversion failed. "
            f"Details: Input directory does not exist: '{input_dir}'"
        )

    excel_output = options.get("excel_output", False)
    do_check = options.get("run_check", True)

    output_dir = Path(options.get("output_dir", "output"))
    output_file = Path(options.get("output_file", output_dir / "gtopt.json"))
    output_dir.parent.mkdir(parents=True, exist_ok=True)

    # Work in a temporary directory next to the final output, then swap
    # atomically on success.  This prevents orphaned files from previous
    # conversions and ensures the output is always consistent.
    tmp_dir = None
    log_handler: logging.Handler | None = None
    try:
        with ConversionProgress() as progress:
            t0 = time.monotonic()

            # Parse all files
            progress.step("parse")
            logger.debug("Parsing PLP input files from: %s", input_dir)
            parser = PLPParser(options)
            parser.parse_all()
            # Per-element options: check names, expand globs (in place).
            resolve_element_options(parser.parsed_data, options)

            # Create temp dir in the same parent as output_dir so rename
            # is atomic
            tmp_dir = Path(
                tempfile.mkdtemp(
                    prefix=f".{output_dir.name}.tmp.",
                    dir=output_dir.parent,
                )
            )

            # Set up file logging into the temp dir (moved to final dir on
            # success)
            log_handler = setup_file_logging(tmp_dir, log_file=options.get("log_file"))

            # Redirect output_dir to temp; keep output_file location as-is
            # when it lives outside the output_dir (e.g. -f flag).
            json_inside = output_file.parent == output_dir
            tmp_output_file = tmp_dir / output_file.name if json_inside else output_file
            tmp_options = {
                **options,
                "output_dir": tmp_dir,
                "output_file": tmp_output_file,
                "_progress": progress,
            }

            # Convert to GTOPT format (writes Parquet time-series to
            # tmp_dir).  The to_json / write methods call
            # progress.step() for each sub-step.
            logger.debug("Building gtopt planning model...")
            writer = GTOptWriter(parser)

            if excel_output:
                logger.debug("Building planning data for Excel output...")
                planning = writer.to_json(tmp_options)

                excel_file = options.get("excel_file")
                if excel_file is None:
                    excel_file = output_dir.parent / (output_dir.name + ".xlsx")
                else:
                    excel_file = Path(excel_file)

                progress.step("write")
                logger.debug("Writing igtopt Excel workbook to: %s", excel_file)
                build_plp_excel(planning, tmp_dir, excel_file, tmp_options)
            else:
                logger.debug("Writing GTOPT output to: %s", output_file)
                writer.write(tmp_options)

            elapsed = time.monotonic() - t0

            # --- Conversion succeeded: swap temp → final output_dir ---
            # When logging to the default temp-dir path, close the handler
            # before renaming.  When --log points to a persistent file,
            # keep it open so post-check output is also logged.
            if log_handler is not None and options.get("log_file") is None:
                logging.getLogger().removeHandler(log_handler)
                log_handler.close()
                log_handler = None

            if output_dir.exists():
                shutil.rmtree(output_dir)
            tmp_dir.rename(output_dir)
            tmp_dir = None  # Prevent cleanup in finally

            # If JSON was written inside the temp dir, it's now at the
            # final path.
            if json_inside:
                output_file = output_dir / output_file.name

            # Fix temp dir paths in the planning dict and re-write the
            # JSON.
            if not json_inside:
                tmp_str = str(tmp_options["output_dir"])
                final_str = str(output_dir)
                plan_json = json.dumps(writer.planning)
                if tmp_str in plan_json:
                    plan_json = plan_json.replace(tmp_str, final_str)
                    writer.planning = json.loads(plan_json)
                # The main document (agreements in their own files).
                main_json = json.dumps(writer.main_planning())
                if tmp_str in main_json:
                    main_json = main_json.replace(tmp_str, final_str)
                with open(output_file, "w", encoding="utf-8") as f:
                    json.dump(strip_internal_keys(json.loads(main_json)), f, indent=4)

            # Mark last build step done before printing tables
            progress.step("validate")
            progress.done()

        # Install any bundled <solver>.prm files into <output_dir>/solvers/
        # so gtopt's prepare_matrix_options auto-loads them when this case
        # is later solved (source/gtopt_lp_runner.cpp).  See the
        # ``solvers/`` package directory for the curated parameter files.
        # For the iterative methods (sddp/cascade) the cplex.prm is made
        # method-neutral: gtopt's per-pass defaults choose the method and
        # presolve of every SDDP solve.
        install_solver_param_files(
            output_dir,
            iterative=options.get("method") in FAST_PATH_METHODS,
            invariant=bool(options.get("solver_invariant")),
        )

        # CSV tables >= 4 KiB -> .csv.zst (--compress-csv; the named
        # boundary cuts stay as written), before the credential pins them.
        if not excel_output:
            compress_planning_tables(
                output_file,
                strip_internal_keys(writer.planning),
                options.get("compress_csv"),
            )

        # Case credential: pins the JSON, every table, the solver
        # parameter files and the boundary cuts, with the PLP source hash.
        if not excel_output and options.get("case_credential", True):
            _emit_plp_credential(output_file, writer.planning, options)

        # --- Outside the progress context: print tables ---
        _log_stats(writer.planning, elapsed, options)
        _log_cenpmax_binding(writer.planning)

        if options.get("show_simulation", False):
            show_simulation_summary(writer.planning)

        if not excel_output and options.get("zip_output", False):
            # Place the zip next to (not inside) the output directory to
            # avoid rglob picking it up during creation.
            zip_path = output_dir.parent / f"{output_dir.name}.zip"
            create_zip_output(output_file, output_dir, zip_path)

        # Post-conversion validation
        critical_count = 0
        if do_check:
            critical_count = run_post_check(
                writer.planning, parser, output_dir=output_dir
            )
            # Data-quality report (warnings only; --sanity-report PATH
            # also writes it as JSON).
            run_sanity_report(
                strip_internal_keys(writer.planning),
                output_file.parent,
                json_path=options.get("sanity_report"),
                log=logger,
            )

        # Field tables now land in long layout DIRECTLY at write time
        # (``BaseWriter.write_dataframe`` / the aperture + waterway-fmin
        # writers reshape via ``to_long_layout``), so the old whole-tree
        # ``convert_tree_to_long`` post-pass — which re-read and rewrote
        # every Parquet after the fact — is no longer needed.  gtopt's
        # input reader is long-ONLY (wide-format input was removed
        # 2026-06-27); ``layout: "wide"`` / excel output opt every writer
        # out of the reshape for tooling that inspects the intermediate
        # wide tables (such a tree cannot be fed to gtopt).  The
        # ``convert_tree_to_long`` helper is retained for external callers
        # (``gtopt2pbi``, tests) that post-process a foreign wide tree.

    except RuntimeError:
        raise
    except FileNotFoundError as e:
        raise RuntimeError(
            f"PLP to GTOPT conversion failed. Details: Required file not found: {e}\n"
            f"  Hint: Run 'plp2gtopt --validate -i {input_dir}' to check which "
            f"files are present, or 'plp2gtopt --info -i {input_dir}' for case "
            f"information."
        ) from e
    except ValueError as e:
        raise RuntimeError(
            f"PLP to GTOPT conversion failed. Details: Invalid data format: {e}\n"
            f"  Hint: Check that input files use the expected encoding and "
            f"format (PLP .dat text files)."
        ) from e
    except Exception as e:
        raise RuntimeError(f"PLP to GTOPT conversion failed. Details: {e}") from e
    finally:
        if log_handler is not None:
            logging.getLogger().removeHandler(log_handler)
            log_handler.close()
        if tmp_dir is not None and tmp_dir.exists():
            shutil.rmtree(tmp_dir, ignore_errors=True)

    return critical_count


def _emit_plp_credential(
    output_file: Path, planning: dict[str, Any], options: dict[str, Any]
) -> None:
    """Write ``gtopt_case.cred.json`` next to the converted case."""
    # pylint: disable-next=import-outside-toplevel
    from plp2gtopt import __version__ as plp2gtopt_version

    input_dir = Path(options.get("input_dir", "") or ".")
    sources = (
        sorted(f for f in input_dir.iterdir() if f.is_file())
        if input_dir.is_dir()
        else []
    )
    emit_case_credential(
        output_file,
        strip_internal_keys(planning),
        enabled=True,
        tool="plp2gtopt",
        version=tool_version(plp2gtopt_version),
        author=str(options.get("author") or ""),
        source=f"PLP case {input_dir.resolve().name}",
        source_files=sources,
        source_root=input_dir,
        sign_key=options.get("case_sign_key"),
    )


def generate_variable_scales_template(options: dict[str, Any]) -> str:
    """Generate a pre-computed variable_scales JSON template from PLP case data.

    Parses the PLP case (same initial steps as convert_plp_case) and builds
    a JSON array of VariableScale objects for reservoirs and batteries.

    For each reservoir, the energy scale is computed from FEscala
    (``10^(FEscala - 6)``), falling back to the Escala field from
    plpcnfce.dat if FEscala is not available.

    For each battery/ESS, energy_scale defaults to 0.01.

    Informational fields prefixed with ``_`` (``_name``, ``_fescala``) are
    included as comments; gtopt ignores unknown fields starting with ``_``.

    Args:
        options: Conversion options dict (same keys as convert_plp_case).

    Returns:
        Pretty-printed JSON string of the variable_scales array.

    Raises:
        RuntimeError: If parsing or conversion fails.
    """
    input_dir = Path(options.get("input_dir", "input"))
    if not input_dir.exists():
        raise RuntimeError(f"Input directory does not exist: '{input_dir}'")

    # Parse PLP files
    parser = PLPParser(options)
    parser.parse_all()

    # Build planning dict to get reservoir/battery arrays with UIDs
    writer = GTOptWriter(parser)
    planning = writer.to_json(options)

    scales: list[dict[str, Any]] = []

    # --- Reservoir volume scales ---
    planos = parser.parsed_data.get("planos_parser")
    fescala_map: dict[str, int] = {}
    if planos is not None:
        fescala_map = planos.reservoir_fescala

    central_parser = parser.parsed_data.get("central_parser")
    central_energy_scale: dict[str, float] = {}
    if central_parser is not None:
        for central in central_parser.centrals:
            if central.get("type") == "embalse" and "energy_scale" in central:
                central_energy_scale[str(central["name"])] = central["energy_scale"]

    reservoirs = planning.get("system", {}).get("reservoir_array", [])
    for rsv in reservoirs:
        name = rsv["name"]
        uid = rsv["uid"]
        scale: float | None = None
        fescala_val: int | None = None

        # Priority 1: FEscala from plpplem1.dat
        fescala = fescala_map.get(name)
        if fescala is not None:
            scale = 10.0 ** (fescala - 6)
            fescala_val = fescala
        else:
            # Fallback: Escala from plpcnfce.dat (already divided by 1e6)
            cvs = central_energy_scale.get(name)
            if cvs is not None:
                scale = cvs

        resolved_scale = scale if scale is not None else 1.0
        entry: dict[str, Any] = {
            "class_name": "Reservoir",
            "variable": "energy",
            "uid": uid,
            "scale": resolved_scale,
            "name": name,
        }
        if fescala_val is not None:
            entry["_fescala"] = fescala_val
        scales.append(entry)
        # Scale flow (extraction) variables: flow_scale = energy_scale / 1000
        scales.append(
            {
                "class_name": "Reservoir",
                "variable": "flow",
                "uid": uid,
                "scale": resolved_scale / 1000.0,
                "name": name,
            }
        )

    # --- Battery energy scales ---
    batteries = planning.get("system", {}).get("battery_array", [])
    for bat in batteries:
        name = bat["name"]
        uid = bat["uid"]
        scales.append(
            {
                "class_name": "Battery",
                "variable": "energy",
                "uid": uid,
                "scale": 0.01,
                "name": name,
            }
        )
        # Scale flow (finp/fout) with the same factor so
        # energy-balance coefficients stay O(1).
        scales.append(
            {
                "class_name": "Battery",
                "variable": "flow",
                "uid": uid,
                "scale": 0.01,
                "name": name,
            }
        )

    return json.dumps(scales, indent=2, ensure_ascii=False)


def print_variable_scales_template(options: dict[str, Any]) -> int:
    """Print a pre-computed variable_scales JSON template to stdout.

    Calls :func:`generate_variable_scales_template` and prints the result.

    Args:
        options: Conversion options dict (same keys as convert_plp_case).

    Returns:
        0 on success, 1 on error.
    """
    try:
        output = generate_variable_scales_template(options)
        print(output)
        return 0
    except (RuntimeError, FileNotFoundError, ValueError, OSError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


def print_pumped_storage_template() -> int:
    """Print a pumped-storage parameters JSON template to stdout.

    The template is :func:`gtopt_expand.pumped_storage_default_config`
    populated with HB Maule reference values (pump.pdf §4) and
    ``vmin`` / ``vmax`` set to ``0.0`` — those two fields, when left at
    zero, fall back to the upper reservoir's ``emin`` / ``emax`` in
    ``plpcnfce.dat`` at expansion time.  The ``name`` field drives all
    emitted element names; change it to match the plant before use
    (or leave the default and rely on the filename stem).

    Returns:
        0 on success, 1 on error.
    """
    try:
        from gtopt_expand import pumped_storage_default_config  # noqa: PLC0415

        template = pumped_storage_default_config(
            name="pumped_storage", vmin=0.0, vmax=0.0
        )
        print(json.dumps(template, indent=2))
        return 0
    except (RuntimeError, ImportError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
