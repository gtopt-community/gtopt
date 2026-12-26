#!/usr/bin/env python3
"""Main entry point for PLP to GTOPT conversion."""

import argparse
import logging
import sys
from pathlib import Path
from collections.abc import Iterable, Mapping
from typing import Any

from gtopt_config import DEFAULT_CONFIG_PATH, get_version, load_config, save_section
from gtopt_shared.cli_flags import DEFAULT_LIFT_LINE_CAPS_FACTOR as _SHARED_LIFT_FACTOR
from gtopt_shared.cli_flags import (
    DEFAULT_CONVERTER_SPILL_OM_COST,
    apply_legacy_profile,
)
from gtopt_shared.cyclic_reservoirs import AUTO_BOUNDS, parse_reservoir_bounds
from gtopt_shared.element_options import parse_name_values
from gtopt_shared.operator import add_operator_argument, select_operator
from gtopt_shared.results_writer import (
    RESULTS_AUTO,
    add_results_arguments,
    load_planning,
    report_import,
    results_output_dir,
)
from gtopt_shared.social_costs import social_cost_options
from gtopt_shared.sanity_report import add_sanity_report_argument
from gtopt_shared.source_versions import (
    add_source_version_argument,
    apply_source_variants,
)
from gtopt_shared.cli_signals import (  # pylint: disable=unused-import
    install_termination_handlers,
    signal_handler,  # noqa: F401  re-export for back-compat / tests
)
from gtopt_shared.state_snapshot import (
    write_plp2gtopt_readme,
    write_state_snapshot,
)
from gtopt_shared.check_options import parse_args_checked

from .line_repair import (
    DEFAULT_TRAFO_XPU_MIN,
    DEFAULT_TRAFO_XPU_TARGET,
    parse_line_overrides,
)
from ._fast_path import FAST_PATH_METHODS, apply_iterative_fast_path
from ._parsers import PLP_LEGACY_PROFILES
from .plp2gtopt import (
    convert_plp_case,
    print_pumped_storage_template,
    print_variable_scales_template,
    validate_plp_case,
)
from ._parsers import DEFAULT_METHOD
from .line_writer import DEFAULT_LOSS_TANGENTS, DEFAULT_SINGLE_TRAMO_SEGMENTS
from .pst_table import build_pst_table
from .info_display import display_plp_info
from .source_version import SOURCE_FORMAT, detect_version
from .snowmelt import DEFAULT_SNOWMELT_APERTURES

__version__ = get_version()

_DESCRIPTION = """\
Convert a PLP (PLPMAX/PLPOPT) case directory to gtopt JSON format.

Reads the standard PLP data files (plpblo.dat, plpbar.dat, plpcosce.dat,
plpcnfce.dat, plpcnfli.dat, plpdem.dat, plpeta.dat, …) from INPUT_DIR and
writes either:
  - (default) a self-contained gtopt JSON file + Parquet time-series files, or
  - (with -E) an igtopt-compatible Excel workbook that can later be converted
    using: igtopt <workbook>.xlsx
"""

_EPILOG = """
Quick start:
  plp2gtopt plp_dir                      Convert with default settings
  plp2gtopt plp_dir -y 1-16              Select 16 hydrologies
  plp2gtopt plp_dir -M sddp -a all       SDDP mode with all apertures
  plp2gtopt --info plp_dir               Inspect PLP case structure
  plp2gtopt --validate plp_dir           Validate PLP data only

examples:
  # Convert plp_case_2y using all simulations/apertures, stage 1 only
  plp2gtopt -i plp_case_2y -o gtopt_case_2y -s 1

  # All simulations and all apertures (defaults — same as above without -s)
  plp2gtopt -i plp_case_2y -o gtopt_case_2y

  # Specify directories explicitly
  plp2gtopt -i /data/plp_case -o /data/gtopt_case

  # Generate an igtopt Excel workbook instead of JSON + Parquet
  plp2gtopt -E -i plp_case -o gtopt_case -x plp_case.xlsx

  # Generate a ZIP archive compatible with gtopt_guisrv / gtopt_websrv
  plp2gtopt -z -i plp_case_2y -o gtopt_case_2y

  # Limit conversion to the first 5 stages
  plp2gtopt -i input/ -s 5

  # All simulations (explicit) with all apertures
  plp2gtopt -i input/ -y all -a all

  # Specific simulations: scenarios 1, 2, and 5 through 10 (1-based, Fortran)
  # When plpidsim.dat is present these are simulation indices mapped via idsim;
  # otherwise they are raw hydrology column indices.
  plp2gtopt -i input/ -y 1,2,5-10

  # Two simulation scenarios with explicit probability weights
  plp2gtopt -i input/ -y 1,2 -p 0.6,0.4

  # Select first 5 apertures explicitly
  plp2gtopt -i input/ -a 1-5

  # Group PLP stages 1–4 into phase 1, then one stage per phase after
  plp2gtopt -i input/ -g '1:4,5,6,7,8,9,10,...'

  # Apply a 10% annual discount rate
  plp2gtopt -i input/ -d 0.10

  # Reservoir/battery energy scaling: gtopt auto-scales from emax by default.
  # Override specific reservoirs:
  plp2gtopt -i input/ --reservoir-energy-scale RAPEL=500,COLBUN=15000

  # Override specific battery energy scales:
  plp2gtopt -i input/ --battery-energy-scale BESS1=100

  # Load additional variable scales from a JSON file (lowest priority):
  plp2gtopt -i input/ --variable-scales-file scales.json

  # Generate a variable_scales template, edit, and re-use:
  plp2gtopt -i input/ --variable-scales-template > scales.json
  # Edit scales.json to adjust specific scales...
  plp2gtopt -i input/ --variable-scales-file scales.json

  # Show verbose debug output
  plp2gtopt -i input/ -l DEBUG

  # Validate a PLP case without writing output files
  plp2gtopt --validate -i plp_case_2y
"""


def _parse_name_value_pairs(
    spec: str | Mapping[str, Any] | Iterable[str], option: str = "--energy-scale"
) -> dict[str, float]:
    """Parse ``NAME=VALUE`` pairs (comma list or occurrences) into a dict.

    Example: ``"RAPEL=500,COLBUN=15000"`` returns
    ``{"RAPEL": 500.0, "COLBUN": 15000.0}``.  The old ``NAME:VALUE``
    spelling is still read, with a deprecation warning.  A dict (what the
    ``ElementValueAction`` stores) is returned as floats.

    Raises:
        ValueError: If a token is not ``NAME=number``.
    """
    if isinstance(spec, Mapping):
        return {str(k): float(v) for k, v in spec.items()}
    return parse_name_values(spec, float, option=option, legacy_colon=True)


DEFAULT_LIFT_LINE_CAPS_FACTOR = _SHARED_LIFT_FACTOR


def _parse_lift_line_caps(
    spec: str | Mapping[str, Any] | Iterable[str],
) -> dict[str, float]:
    """Parse a --lift-line-caps spec into ``{line_name: factor}``.

    Accepts ``L1=F1,L2=F2`` (per-line factor; ``L1:F1`` deprecated) or
    ``L1,L2`` (the default factor 2.0), or the dict the argparse action
    stores.  The factor multiplies ``tmax_ab`` to produce
    ``loss_envelope``.

    Raises ``ValueError`` if a numeric factor cannot be parsed.
    """
    if isinstance(spec, Mapping):
        return {str(k): float(v) for k, v in spec.items()}
    return parse_name_values(
        spec,
        float,
        option="--lift-line-caps",
        legacy_colon=True,
        bare_value=DEFAULT_LIFT_LINE_CAPS_FACTOR,
    )


def _names_text(value: Any) -> str | None:
    """A subset option (list of tokens or comma string) as a comma string."""
    if value is None or isinstance(value, str):
        return value
    return ",".join(str(x) for x in value)


# ``signal_handler`` is re-exported from gtopt_shared.cli_signals at the
# top of this module.  Existing imports from ``plp2gtopt.main`` continue
# to work.


_CONF_SECTION = "plp2gtopt"


def _conf_defaults() -> dict[str, str]:
    """Read ``[plp2gtopt]`` from ``~/.gtopt.conf`` (empty dict if missing)."""
    cfg = load_config()
    if not cfg.has_section(_CONF_SECTION):
        return {}
    return dict(cfg.items(_CONF_SECTION))


def make_parser() -> argparse.ArgumentParser:
    """Build and return the argument parser for plp2gtopt."""
    from ._parsers import (  # noqa: PLC0415
        add_general_arguments,
        add_io_arguments,
        add_model_arguments,
        add_reservoir_battery_arguments,
        add_ror_arguments,
        add_scenario_arguments,
        add_solver_arguments,
        add_stage_arguments,
        add_tech_arguments,
    )

    conf = _conf_defaults()
    parser = argparse.ArgumentParser(
        prog="plp2gtopt",
        description=_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=_EPILOG,
    )

    add_io_arguments(parser, conf)
    add_stage_arguments(parser, conf)
    add_scenario_arguments(parser, conf)
    add_solver_arguments(parser, conf)
    add_model_arguments(parser, conf)
    add_reservoir_battery_arguments(parser, conf)
    add_ror_arguments(parser, conf)
    add_tech_arguments(parser, conf)
    add_general_arguments(parser, conf)

    parser.add_argument(
        "--solver-invariant",
        dest="solver_invariant",
        action="store_true",
        help=(
            "SDDP/cascade only: configure the forward+backward LP solves for "
            "barrier WITHOUT crossover (crossover=false); the bundled "
            "cplex.prm stays method-neutral.  Makes the solve reproducible across "
            "memory-saving modes (low_memory off == compress): barrier reaches "
            "the unique analytic-center point and the cut path keeps the unique "
            "interior duals, so the degenerate-vertex selection that dual "
            "simplex suffers (different equal-cost trajectory off vs compress) "
            "cannot occur.  Slower per solve and yields a different but "
            "equally valid solution than the dual-simplex default."
        ),
    )
    parser.add_argument(
        "--from-state",
        dest="from_state",
        type=Path,
        default=None,
        metavar="PATH",
        help=(
            "load every parsed argument from a prior run's "
            "``plp2gtopt_state.json`` snapshot (written automatically to "
            "every output directory).  Reproduces the original invocation "
            "byte-for-byte unless overriden by an explicit flag on the "
            "current command line (e.g. ``--from-state foo/plp2gtopt_state.json "
            "-o new_output_dir`` reuses every option except output dir).  "
            "See <output_dir>/README.md for the snapshot format."
        ),
    )
    add_source_version_argument(parser, SOURCE_FORMAT)
    add_operator_argument(parser)
    add_sanity_report_argument(parser)
    add_results_arguments(
        parser,
        source="PLP",
        what="the directory of plpcen.csv, plpbar.csv, plplin.csv, plpemb.csv, "
        "plpess.csv, plpfal.csv, plpcostop.csv",
        auto="the input directory",
    )

    return parser


def _import_results(args: argparse.Namespace, opts: dict[str, Any]) -> int:
    """``--results``: import PLP output files next to the converted case."""
    from .results_import import import_plp_results  # noqa: PLC0415

    src = Path(args.input_dir) if args.results == RESULTS_AUTO else Path(args.results)
    case_json = Path(opts["output_file"])
    out = results_output_dir(Path(opts["output_dir"]), "plp", args.results_output)
    try:
        res = import_plp_results(
            src, load_planning(case_json), out, Path(args.input_dir)
        )
    except (FileNotFoundError, ValueError) as exc:
        print(f"error: --results: {exc}", file=sys.stderr)
        return 1
    report_import(res, out)
    return 0


# Keys and hard-coded defaults for the [plp2gtopt] config section.
#
# IMPORTANT: do NOT add ``demand_fail_cost`` here.  When unset (``None``)
# the writer emits the cheapest FALLA cost of plpcnfce.dat (the VOLL);
# a conf value would silently override it — see
# _parsers.py:add_model_arguments.
_SECTION_DEFAULTS: dict[str, str] = {
    "compression": "zstd",
    # "zstd" matches the gtopt C++ default
    # (`PlanningOptionsLP::default_output_compression`) and is a single
    # unambiguous codec every downstream reader (pandas, polars, duckdb,
    # Power BI / Power Query) opens natively — unlike "lz4", whose
    # deprecated Hadoop-framed variant is frequently unreadable.  We do
    # NOT set a default compression_level here (0 / omitted = the codec's
    # own default); callers who want a higher zstd archival level must
    # pass `--compression-level 1..22` explicitly.
    "output_format": "parquet",
    "input_format": "parquet",
    # On-disk layout for the per-element field Parquet files.  "long"
    # (default) emits the tidy `[<index cols>, uid, value]` shape — read
    # natively by gtopt (auto-sniffed) and ideal for Power BI / Power
    # Query, which prefer long tables and need no unpivot step.  "wide"
    # restores the legacy one-column-per-uid (`uid:N`) shape.
    "layout": "long",
    # `cascade` is the production-grade default since 2026-05-15.  See
    # ``_parsers.py``'s ``--method`` default for the rationale.
    "method": DEFAULT_METHOD,
    # 1000 for every method, matching the C++ default and PLP's
    # ``ScaleObj = 1000`` (2026-11-29; from 2026-05 to then it
    # was 1.0 for sddp/cascade).  ``--scale-objective 1`` stays available
    # and is written verbatim.
    "scale_objective": "1000.0",
    "discount_rate": "0.0",
    "reservoir_scale_mode": "auto",
}


def _init_config() -> None:
    """Write ``[plp2gtopt]`` defaults to ``~/.gtopt.conf``."""
    save_section(DEFAULT_CONFIG_PATH, _CONF_SECTION, _SECTION_DEFAULTS)
    print(f"Initialized [{_CONF_SECTION}] in {DEFAULT_CONFIG_PATH}")


def _resolve_input_dir(args: argparse.Namespace) -> Path:
    """Resolve input directory from positional and/or -i arguments.

    Priority: -i flag > positional argument > default 'input'.
    """
    input_dir: Path | None = args.input_dir
    if input_dir is not None:
        return input_dir
    positional: Path | None = args.positional_input
    if positional is not None:
        return positional
    return Path("input")


def _infer_output_dir(input_dir: Path, explicit_output: Path) -> Path:
    """Infer the output directory from the input directory name.

    When only a directory name starting with ``plp_`` is given as the
    positional argument and ``-o`` was not set, the output directory is
    derived by replacing the ``plp_`` prefix with ``gtopt_``.

    For example, ``plp_case_2y`` → ``gtopt_case_2y``.

    If the input directory does not start with ``plp_``, the original
    output directory is returned unchanged.
    """
    dir_name = input_dir.name
    if dir_name.startswith("plp_"):
        return input_dir.parent / ("gtopt_" + dir_name[4:])
    return explicit_output


def _apply_plp_legacy_bundle(
    args: argparse.Namespace, argv: list[str] | None = None
) -> None:
    """Resolve ``--legacy-profile`` (``--plp-legacy`` = ``cen``) in place.

    The profile substitutes defaults so that gtopt output is as close to
    PLP as possible, at the cost of LP quality / size.  Explicit user
    flags take precedence — only values the user did not set on the
    command line are overridden (``gtopt_shared.cli_flags.
    apply_legacy_profile``).  The ``cen`` toggle set is
    ``PLP_LEGACY_PROFILES['cen']``:

      | Option              | Default (clean)        | cen                |
      |---------------------|------------------------|--------------------|
      | method              | sddp                   | sddp (=)           |
      | line_losses_mode    | tangent_signed_flow    | piecewise_direct   |
      | use_line_losses     | unset (→gtopt true)    | true (explicit)    |
      | pasada_mode         | auto                   | flow-turbine       |
      | soft_storage_bounds | false                  | false (=)          |
      | seepage_fix         | adjust                 | raw                |
      | coupler_mode        | tie                    | raw                |
      | seepage_mode        | unset (→convex_hull)   | segment_at_start   |
      | seepage_hull_res... | CIPRESES               | none               |
      | daily_cycle_reser.. | PANGUE, PEHUENCHE      | none               |
      | typical_day_volume  | auto                   | off                |
      | irrigation_model    | agreement              | plp                |
      | expand_water_rights | false                  | true               |
      | snowmelt_apertures  | rebuild                | keep               |
      | controllable_pst    | on (cl_pst.csv)        | off                |
      | production_factor.. | unset (→iterative)     | stage_start        |
      | relocate_centrals   | default (#1031 table)  | none               |
      | fix_battery_bus     | cnfce                  | cenbat             |
      | fix_battery_charge  | on                     | off                |
      | plp_legacy (writer) | false                  | true               |

    ``irrigation_model = plp`` selects the PLP form of every Laja /
    Maule agreement item that differs from the agreement texts
    (``gtopt_expand.irrigation_model``; ``--irrigation-option`` still
    overrides single items).

    ``expand_water_rights = true`` turns the Laja / Maule irrigation
    agreements on (PLP runs with ``PLP_CONVLAJA_MODE`` /
    ``PLP_CONVMAULE_MODE``); without it the case has no agreement rows.

    ``snowmelt_apertures = keep`` reproduces PLP's snowmelt-stage
    apertures (plpeta ``FDesh`` / plpcnfce ``Hid_Indep``, with
    ``dependent_hydrology_mode = persistent``): a modelling flaw of the
    source (one hydrology repeated across the apertures), kept only for
    parity and reachable only through the profile (no plain option).
    The clean default rebuilds the stochasticity: every aperture re-draws
    every inflow (see plp2gtopt.snowmelt).

    ``use_kirchhoff`` / ``discount_rate`` already match PLP;
    ``reservoir_scale_mode`` is intentionally left alone.

    Why pasada_mode = flow-turbine: PLP models every `pasada`
    (run-of-river) central as an independent turbine driven by its own
    afluent — there is no per-RoR junction / waterway / reservoir chain.
    The `auto` default runs name-based tech detection and may divert some
    pasadas to generator-profile mode; under PLP-compat we always want
    flow+turbine so the LP topology matches PLP exactly.  PLP's EmbVMin /
    EmbVFin are HARD bounds (leemanem.f / volfinem.f), hence
    ``soft_storage_bounds`` stays off.
    """
    apply_legacy_profile(
        args,
        PLP_LEGACY_PROFILES,
        alias_dest="plp_legacy",
        alias_flag="--plp-legacy",
        argv=argv,
    )


def build_options(args: argparse.Namespace) -> dict[str, Any]:
    """Convert parsed CLI arguments to a conversion options dict."""
    _apply_plp_legacy_bundle(args)
    input_dir = _resolve_input_dir(args)

    # When -o is not given, infer the output dir:
    # - If input dir starts with "plp_", replace prefix with "gtopt_"
    # - Otherwise, default to "output"
    output_dir = args.output_dir
    if output_dir is None:
        output_dir = _infer_output_dir(input_dir, Path("output"))

    output_file = args.output_file
    if output_file is None:
        output_file = output_dir / Path(output_dir.name).with_suffix(".json")
    name = args.name if args.name is not None else Path(output_file).stem
    input_format = args.input_format if args.input_format else args.output_format
    opts: dict[str, Any] = {
        "input_dir": input_dir,
        "output_dir": output_dir,
        "output_file": output_file,
        "last_stage": args.last_stage,
        "last_time": args.last_time,
        "compression": args.compression,
        "compression_level": args.compression_level,
        "layout": getattr(args, "layout", "long"),
        "output_format": args.output_format,
        "input_format": input_format,
        "hydrologies": "first" if args.first_scenario else args.hydrologies,
        "show_simulation": args.show_simulation,
        "probability_factors": args.probability_factors,
        "discount_rate": args.discount_rate,
        "management_factor": args.management_factor,
        "zip_output": args.zip_output,
        "excel_output": args.excel_output,
        "travel_time_table": getattr(args, "travel_time_table", None),
        "regulation_ponds_table": getattr(args, "regulation_ponds_table", None),
        "regulation_default_hours": getattr(args, "regulation_default_hours", 4.0),
        "regulation_default_scope": getattr(args, "regulation_default_scope", "named"),
        "regulation_ponds": getattr(args, "regulation_ponds", "off"),
        "topology_subtract_min_share": getattr(
            args, "topology_subtract_min_share", 0.95
        ),
        "topology_override": getattr(args, "topology_override", None),
        "excel_file": args.excel_file,
        "name": name,
        "sys_version": args.sys_version,
        "method": args.method,
        # plp2gtopt-meta (consumed at install + fast-path; never emitted to
        # the gtopt JSON, which is built explicitly from this config dict).
        "solver_invariant": getattr(args, "solver_invariant", False),
        # Forwarded to ``options.write_out`` (see
        # ``gtopt_writer.write_planning_options``).  ``getattr`` with the
        # canonical default keeps in-tree fixtures that build a minimal
        # Namespace (test_main_coverage.py) working without rewiring.
        "write_out": getattr(args, "write_out", None),
        # cascade-reduced runtime knobs.  ``getattr`` with defaults makes
        # this resilient to test fixtures that build a minimal Namespace
        # by hand (e.g. test_main_coverage.py) — the actual CLI parser
        # always populates every attr from add_solver_arguments.
        "cascade_l0_hydrology": getattr(args, "cascade_l0_hydrology", "p0"),
        "cascade_reduced_opts": {
            "l1_reduce_ratio": getattr(args, "cascade_l1_reduce_ratio", 6),
            "l2_reduce_ratio": getattr(args, "cascade_l2_reduce_ratio", 3),
            "l1_min_buses": getattr(args, "cascade_l1_min_buses", 4),
            "l2_min_buses": getattr(args, "cascade_l2_min_buses", 8),
            "l1_uplift_pct": getattr(args, "cascade_l1_uplift_pct", 0.0),
            "l2_uplift_pct": getattr(args, "cascade_l2_uplift_pct", 0.0),
            "l1_uplift_collision": getattr(
                args, "cascade_l1_uplift_collision", "replace"
            ),
            "l2_uplift_collision": getattr(
                args, "cascade_l2_uplift_collision", "replace"
            ),
            "l1_aperture_ratio": getattr(args, "cascade_l1_aperture_ratio", 4),
            "l2_aperture_ratio": getattr(args, "cascade_l2_aperture_ratio", 2),
            "l1_distance": getattr(
                args, "cascade_l1_distance", "reactance-shortest-path"
            ),
            "l2_distance": getattr(args, "cascade_l2_distance", "ptdf"),
            "disable_l1": getattr(args, "cascade_disable_l1", False),
            "disable_l2": getattr(args, "cascade_disable_l2", False),
        },
        "stages_phase": args.stages_phase,
        "num_apertures": args.num_apertures,
        "aperture_directory": args.aperture_directory,
        # ``--inflow-model ar1`` (default None = off): estimate a
        # per-central AR(1) inflow model from the plpaflce hydrology
        # ensemble and attach it to each generated Flow element.  See
        # inflow_model.py and docs/formulation/sddp-ar-inflows.md.
        "inflow_model": getattr(args, "inflow_model", None),
        # PLP-faithful soft volume bounds: routes per-reservoir efin
        # through the C++ ``Reservoir.efin_cost`` slack and per-stage
        # maintenance emin through the soft_emin / soft_emin_cost slack
        # mechanism instead of hard constraints.  See add_model_arguments
        # in _parsers.py for cost-source priority.  Default True;
        # ``--plp-legacy`` also enforces True.
        "soft_storage_bounds": args.soft_storage_bounds,
        # Cap on the spillage-cost source used for ``efin_cost`` /
        # ``soft_emin_cost`` when ``--soft-storage-bounds`` is on.
        # Caps the per-reservoir vrebemb / global CVert before it
        # becomes a slack price; 0 disables the cap.
        "vert_cost_cap": args.vert_cost_cap,
        # ``--drop-spillway-waterway`` (default False, opt-in): when on,
        # suppress every ``_ver`` waterway and rely on junction-level
        # drain to shed surplus water.  See JunctionWriter._process_central.
        "drop_spillway_waterway": args.drop_spillway_waterway,
        # ``--vrebemb-as-sink`` (default False, opt-in): for centrals in
        # plpvrebemb.dat, route ``_ver`` to a synthetic ocean drain and drop
        # ``fmax``/``fcost``.  See JunctionWriter._process_central.
        "vrebemb_as_sink": args.vrebemb_as_sink,
        # ``--plp-spill-costs`` (default False, opt-in): price the reservoir
        # storage-drain column at the raw plpvrebemb ``Costo de Rebalse``
        # (fallback plpmat CVert) for PLP-parity studies.  See
        # JunctionWriter._spillway_fields.  ``getattr`` keeps minimal-
        # Namespace test fixtures working.
        "plp_spill_costs": getattr(args, "plp_spill_costs", False),
        # Snowmelt (plpeta FDesh) treatment, no plain option: ``rebuild``
        # (default, stagewise-independent apertures) or ``keep``
        # (``--legacy-profile cen``: Stage.dependent_hydrology,
        # Flow.independent_hydrology, dependent_hydrology_mode =
        # persistent).  See plp2gtopt.snowmelt.  ``getattr`` keeps
        # minimal-Namespace test fixtures working (-> rebuild).
        "snowmelt_apertures": getattr(
            args, "snowmelt_apertures", DEFAULT_SNOWMELT_APERTURES
        ),
        # ``--falla-segments {first,all}`` (default "first"): see
        # plp2gtopt/falla_segments.py.
        "falla_segments": getattr(args, "falla_segments", "first"),
        # ``--reservoir-flow-estimate`` (default True): topology-driven
        # per-reservoir extraction-flow bounds (gtopt_shared.reservoir_flow).
        # ``getattr`` keeps minimal-Namespace test fixtures working.
        "reservoir_flow_estimate": getattr(args, "reservoir_flow_estimate", True),
        # Plexos overlay: source of heat-rate / Fuel data to merge into
        # the PLP-derived planning.  Resolved by _plexos_overlay.
        "plexos_overlay": getattr(args, "plexos_overlay", None),
        "plexos_overlay_report": getattr(args, "plexos_overlay_report", None),
        "plexos_overlay_mode": getattr(args, "plexos_overlay_mode", "full"),
        # IPCC defaults fill-in for missing CO2 emission factors on Fuel
        # elements (after the PLEXOS overlay).  Master switch +
        # optional file / report overrides.  Resolved by
        # ``gtopt_shared.emissions``.
        "emissions": getattr(args, "emissions", False),
        "emissions_file": getattr(args, "emissions_file", None),
        "emissions_report": getattr(args, "emissions_report", None),
        # ``--only-emissions`` (issue #519) implies ``--emissions``
        # and stamps the carbon price + objective_mode = "emissions"
        # on the planning JSON so gtopt runs the pure-emissions LP.
        "only_emissions": getattr(args, "only_emissions", False),
        "carbon_price": getattr(args, "carbon_price", None),
        "ghg_weights": getattr(args, "ghg_weights", "gwp100") or "gwp100",
        # Social prices of emissions.
        **social_cost_options(args),
        # Synthetic emissions ray (#520) — used by gtopt_writer when
        # --only-emissions is set to build the boundary_cuts.csv.
        "emissions_discount_rate": getattr(args, "emissions_discount_rate", 0.05),
        "emissions_horizon_years": getattr(args, "emissions_horizon_years", None),
        "emissions_ray_mode": getattr(args, "emissions_ray_mode", "volume"),
    }
    # Model-specific options nested under model_options.
    model_opts: dict[str, Any] = {
        "demand_fail_cost": args.demand_fail_cost,
        "scale_objective": args.scale_objective,
        "use_single_bus": args.use_single_bus,
        "use_kirchhoff": args.use_kirchhoff,
        # Default to the node-angle (B–θ) KVL formulation: it mirrors PLP's
        # voltage-angle model and, although the LP is slightly larger (one θ
        # per bus + one KVL row per line vs one per fundamental cycle), its
        # sparse per-line rows solve faster under CPLEX than the dense
        # per-cycle loop rows of cycle_basis (see --kirchhoff-mode help).
        "kirchhoff_mode": args.kirchhoff_mode,
        # Reservoir-gate spill O&M tie-break [USD/hm3] (--spill-om-cost,
        # default 0.1; 0 = off).  Independent of --plp-spill-costs: the
        # CVert drain prices stay as they are, this cost is added on top.
        "spill_om_cost": getattr(
            args, "spill_om_cost", DEFAULT_CONVERTER_SPILL_OM_COST
        ),
    }
    if getattr(args, "spill_profile", None) is not None:
        model_opts["reservoir_spill_profile"] = args.spill_profile
    typical_day = getattr(args, "typical_day_volume", None) or "off"
    if typical_day != "off":
        model_opts["periodic_storage"] = True
        # auto: one name per stage in each reservoir (junction_writer)
        if typical_day != AUTO_BOUNDS:
            model_opts["reservoir_periodic_bounds"] = typical_day
    if getattr(args, "storage_cap_margin", None) is not None:
        model_opts["storage_cap_margin"] = args.storage_cap_margin
    if args.scale_theta is not None:
        model_opts["scale_theta"] = args.scale_theta
    # Otherwise leave scale_theta unset: the θ scale (and the adaptive
    # theta_max bound) is decided on the C++ side by
    # PlanningLP::auto_scale_theta, uniformly for every input source.
    if args.reserve_fail_cost is not None:
        # §11.10 rename: gtopt canonical is `reserve_shortage_cost`;
        # legacy `reserve_fail_cost` JSON key still accepted via the
        # naming-dialects registry.  CLI arg keeps the legacy spelling.
        model_opts["reserve_shortage_cost"] = args.reserve_fail_cost
    if getattr(args, "seepage_mode", None):
        model_opts["seepage_mode"] = args.seepage_mode
    if getattr(args, "production_factor_mode", None):
        model_opts["production_factor_mode"] = args.production_factor_mode
    if args.use_line_losses is not None:
        model_opts["use_line_losses"] = args.use_line_losses
    if args.line_losses_mode is not None:
        model_opts["line_losses_mode"] = args.line_losses_mode
    if getattr(args, "loss_thermal_cost", None) is not None:
        model_opts["loss_thermal_cost"] = args.loss_thermal_cost
    if getattr(args, "battery_cost_eps", None) is not None:
        model_opts["battery_cost_eps"] = args.battery_cost_eps
    if getattr(args, "loss_secant_segments", None) is not None:
        model_opts["loss_secant_segments"] = args.loss_secant_segments
    # The loss-row PWL shape only matters under tangent_signed_flow.
    if (
        getattr(args, "line_losses_pwl", None)
        and model_opts.get("line_losses_mode") == "tangent_signed_flow"
    ):
        model_opts["line_losses_pwl"] = args.line_losses_pwl
    opts["model_options"] = model_opts

    if getattr(args, "aperture_chunk_mode", None) is not None:
        sddp_opts = opts.setdefault("sddp_options", {})
        sddp_opts["aperture_chunk_mode"] = args.aperture_chunk_mode
    if getattr(args, "aperture_chunk_size", None) is not None:
        sddp_opts = opts.setdefault("sddp_options", {})
        sddp_opts["aperture_chunk_size"] = args.aperture_chunk_size

    # Iterative fast-path defaults (benchmarked plp2gtopt -> gtopt pipeline,
    # ~PLP parity on the CEN65 2-year case): provably-zero LP-column elision
    # (``lp_reduction``, ~-19% wall) + dual aperture warm-start
    # (``aperture_solve_mode = warm`` with ``aperture_chunk_mode =
    # per_scene`` — every aperture of a scene warm-chained on one clone) +
    # gtopt's per-pass solver defaults (barrier forward, barrier + crossover
    # anchor then warm dual per aperture chain).  The ``tangent_signed_flow``
    # loss model is the default (see ``line_losses_mode`` above).  All are
    # overridable.  Applied to BOTH ``sddp`` and ``cascade``: these top-level
    # ``sddp_options`` become the cascade base options (``m_base_opts_`` in
    # cascade_method.cpp), which every cascade level copies wholesale via
    # ``build_level_sddp_opts`` (it never overrides aperture/solver fields), so
    # the same warm/reduction config flows through L0..L3.  The bundled
    # ``cplex.prm`` is made method-neutral for these methods (see
    # ``install_solver_param_files``): gtopt applies the prm FIRST and its
    # typed per-pass options on top, so method / presolve lines there were
    # dead anyway (internal #933).
    if args.method in FAST_PATH_METHODS:
        sddp_opts = opts.setdefault("sddp_options", {})
        apply_iterative_fast_path(
            model_opts,
            sddp_opts,
            invariant=getattr(args, "solver_invariant", False),
        )
        # PLP-faithful cut sharing: each scene-LP carries N dedicated
        # future-cost columns (varphi_0..N-1) and scenario-s's backward
        # cut lands on varphi_s in every scene-LP, priced 1/N — matching
        # PLP's source-scenario indexing (plp-agrespd.f:94) + 1/N
        # averaging (defprbpd.f:810).  Replaces the prior `none` default
        # (no sharing).  An explicit --cut-sharing-mode wins (applied
        # below, where args.cut_sharing_mode is not None).  Set on the
        # top-level opts dict (CLI plumbing); the writer threads it into
        # sddp_options.cut_sharing_mode.
        opts.setdefault("cut_sharing_mode", "multicut")
    # Per-line tangent count policy for tangent_signed_flow (LineWriter).
    opts["loss_tangents"] = getattr(args, "loss_tangents", DEFAULT_LOSS_TANGENTS)
    opts["single_tramo_segments"] = getattr(
        args, "single_tramo_segments", DEFAULT_SINGLE_TRAMO_SEGMENTS
    )
    if getattr(args, "lift_line_caps", None):
        opts["lift_line_caps"] = _parse_lift_line_caps(args.lift_line_caps)
    # internal #1031 bar relocation (clean default; off under
    # --legacy-profile cen).  `getattr`: hand-built Namespaces in tests.
    opts["relocate_centrals"] = getattr(args, "relocate_centrals", "default")
    opts["relocate_min_confidence"] = getattr(args, "relocate_min_confidence", "high")
    opts["fix_battery_bus"] = getattr(args, "fix_battery_bus", "cnfce")
    opts["fix_battery_charge"] = getattr(args, "fix_battery_charge", "on")
    pst_spec = getattr(args, "controllable_pst", "on")
    pst_table = build_pst_table(pst_spec, getattr(args, "pst", None))
    if pst_table:
        opts["controllable_pst"] = pst_table
    if getattr(args, "line_override", None):
        opts["line_overrides"] = parse_line_overrides(args.line_override)
    opts["trafo_rating_repair"] = getattr(args, "trafo_rating_repair", "off")
    opts["trafo_xpu_min"] = getattr(args, "trafo_xpu_min", DEFAULT_TRAFO_XPU_MIN)
    opts["trafo_xpu_target"] = getattr(
        args, "trafo_xpu_target", DEFAULT_TRAFO_XPU_TARGET
    )

    if args.cut_sharing_mode is not None:
        opts["cut_sharing_mode"] = args.cut_sharing_mode
    # `getattr` defensively — hand-built Namespaces in tests may omit it.
    if getattr(args, "forward_sampling_mode", None) is not None:
        opts["forward_sampling_mode"] = args.forward_sampling_mode
    if getattr(args, "integer_cuts_mode", None) is not None:
        opts["integer_cuts_mode"] = args.integer_cuts_mode
    if args.boundary_cuts_mode is not None:
        opts["boundary_cuts_mode"] = args.boundary_cuts_mode
    if getattr(args, "cut_sign_key", None):
        opts["cut_sign_key"] = args.cut_sign_key
    if getattr(args, "cut_validate", None):
        opts["cut_validate"] = args.cut_validate
    opts["cut_manifest"] = getattr(args, "cut_manifest", True)
    opts["cut_format"] = getattr(args, "cut_format", "text") or "text"
    opts["case_credential"] = getattr(args, "case_credential", True)
    opts["compress_csv"] = getattr(args, "compress_csv", None)
    if getattr(args, "author", None):
        opts["author"] = args.author
    if getattr(args, "case_sign_key", None):
        opts["case_sign_key"] = args.case_sign_key
    if args.boundary_max_iterations is not None:
        opts["boundary_max_iterations"] = args.boundary_max_iterations
    if getattr(args, "boundary_cut_filter", None) is not None:
        opts["boundary_cut_filter"] = args.boundary_cut_filter
    opts["cuts_govern_terminal"] = getattr(args, "cuts_govern_terminal", True)
    opts["terminal_volume_policy"] = getattr(args, "terminal_volume_policy", "clamp")
    if args.no_boundary_cuts:
        opts["no_boundary_cuts"] = True
        # Keep the gtopt JSON consistent with the missing CSV: an
        # explicit user-set boundary_cuts_mode wins; otherwise force
        # `noload` so the solver doesn't try to load a file we never
        # wrote.
        opts.setdefault("boundary_cuts_mode", "noload")
    # ``--hot-start-cuts`` was retired in 2026-05 alongside
    # ``write_hot_start_cuts_csv``; internal hot-start cuts now travel
    # via the typed Parquet path (``cuts_input_file``).
    if args.alias_file is not None:
        opts["alias_file"] = args.alias_file
    if args.stationary_tol is not None:
        opts["stationary_tol"] = args.stationary_tol
    if args.stationary_window is not None:
        opts["stationary_window"] = args.stationary_window
    # `getattr` defensively — `test_main_coverage` builds Namespaces by
    # hand and may not declare these attrs.  Defaults flow through the
    # writer-side fallback (gtopt_writer.process_options).
    if getattr(args, "min_iterations", None) is not None:
        opts["min_iterations"] = args.min_iterations
    if getattr(args, "convergence_confidence", None) is not None:
        opts["convergence_confidence"] = args.convergence_confidence
    opts["reservoir_scale_mode"] = args.reservoir_scale_mode
    if args.reservoir_energy_scale is not None:
        opts["reservoir_energy_scale"] = _parse_name_value_pairs(
            args.reservoir_energy_scale, "--reservoir-energy-scale"
        )
    opts["auto_reservoir_energy_scale"] = args.auto_reservoir_energy_scale
    if args.battery_energy_scale is not None:
        opts["battery_energy_scale"] = _parse_name_value_pairs(
            args.battery_energy_scale, "--battery-energy-scale"
        )
    opts["auto_battery_energy_scale"] = args.auto_battery_energy_scale
    if args.variable_scales_file is not None:
        opts["variable_scales_file"] = args.variable_scales_file
    opts["soft_emin_cost"] = args.soft_emin_cost
    opts["embed_reservoir_constraints"] = args.embed_reservoir_constraints
    opts["plp_legacy"] = args.plp_legacy
    opts["seepage_fix"] = getattr(args, "seepage_fix", "adjust") or "adjust"
    opts["coupler_mode"] = getattr(args, "coupler_mode", "tie") or "tie"
    opts["pricing_nodes"] = bool(getattr(args, "pricing_nodes", True))
    opts["pricing_node_map"] = getattr(args, "pricing_node_map", None)
    opts["seepage_anchor"] = getattr(args, "seepage_anchor", "floor") or "floor"
    opts["seepage_auto_scope"] = getattr(args, "seepage_auto_scope", "on") or "on"
    opts["cenpmax_mode"] = getattr(args, "cenpmax_mode", "off") or "off"
    opts["cenpmax_check"] = bool(getattr(args, "cenpmax_check", False))
    opts["seepage_overflow"] = getattr(args, "seepage_overflow", "sink") or "sink"
    opts["seepage_hull_reservoirs"] = getattr(
        args, "seepage_hull_reservoirs", "CIPRESES"
    )
    opts["seepage_orphan_target"] = (
        getattr(args, "seepage_orphan_target", "drain") or "drain"
    )
    opts["legacy_profile"] = getattr(args, "legacy_profile", None)
    # Hard-first hydro rules (plp2gtopt.rules_policy).
    opts["rules_mode"] = getattr(args, "rules_mode", None) or "hard_first"
    opts["infeasible_rules"] = getattr(args, "infeasible_rules", None) or "adjust"
    opts["rule_split_cost"] = getattr(args, "rule_split_cost", None)
    opts["pmin_min_flow"] = getattr(args, "pmin_min_flow", None) or "on"
    opts["soft_efin"] = getattr(args, "soft_efin", None) or "on"
    opts["invernada_embalsar"] = getattr(args, "invernada_embalsar", None) or "priced"
    # plpmanqeco.dat ecological minimum flows (plp2gtopt.eco_flow_writer).
    opts["eco_flow_mode"] = getattr(args, "eco_flow_mode", None) or "cap"
    opts["eco_flow_fcost"] = getattr(args, "eco_flow_fcost", None)
    opts["eco_flow_mode_for"] = getattr(args, "eco_flow_mode_for", None)
    opts["eco_flow_vol_ref"] = getattr(args, "eco_flow_vol_ref", None)
    opts["eco_flow_vol_threshold"] = getattr(args, "eco_flow_vol_threshold", None)
    opts["eco_flow_vol_threshold_for"] = getattr(
        args, "eco_flow_vol_threshold_for", None
    )
    opts["legacy_toggles"] = list(getattr(args, "legacy_toggles", None) or ())
    # Auto water-shortfall pricing (see plp2gtopt._water_value).
    opts["auto_water_fail_cost"] = getattr(args, "auto_water_fail_cost", False)
    opts["water_fail_cost"] = getattr(args, "water_fail_cost", None)
    opts["cenpmax_form"] = getattr(args, "cenpmax_form", "range") or "range"
    opts["spill_destination"] = getattr(args, "spill_destination", "sink") or "sink"
    opts["spill_downstream"] = _names_text(getattr(args, "spill_downstream", None))
    opts["spill_mode"] = getattr(args, "spill_mode", "free") or "free"
    opts["spillway_capacity"] = getattr(args, "spillway_capacity", "source")
    opts["pehuenche_spill_route"] = getattr(args, "pehuenche_spill_route", "direct")
    opts["cipreses_outlet"] = getattr(args, "cipreses_outlet", "river")
    opts["typical_day_volume"] = getattr(args, "typical_day_volume", None) or "off"
    opts["typical_day_reservoir"] = parse_reservoir_bounds(
        getattr(args, "typical_day_reservoir", None)
    )
    opts["daily_cycle_reservoirs"] = _names_text(
        getattr(args, "daily_cycle_reservoirs", None)
    )
    opts["flow_ramp"] = list(getattr(args, "flow_ramp", None) or [])
    opts["ralco_net_drawdown"] = bool(getattr(args, "ralco_net_drawdown", True))
    if getattr(args, "disable_discharge_limit_for", None):
        opts["disable_discharge_limit_for"] = _names_text(
            args.disable_discharge_limit_for
        )
    # ``--pmin-as-flowright`` may be:
    #   - absent (None): feature disabled
    #   - flag without value (""): use bundled default CSV
    #   - a CSV path on disk: use that whitelist
    #   - a comma-separated list of names: use those names
    if getattr(args, "pmin_as_flowright", None) is not None:
        opts["pmin_as_flowright"] = args.pmin_as_flowright
    if getattr(args, "flow_right_fail_cost", None) is not None:
        opts["flow_right_fail_cost"] = args.flow_right_fail_cost
    opts["expand_water_rights"] = args.expand_water_rights
    opts["cascade_exclude_agreements"] = getattr(
        args, "cascade_exclude_agreements", True
    )
    opts["emin_step"] = getattr(args, "emin_step", "stage_end")
    opts["irrigation_couplings"] = getattr(args, "irrigation_couplings", True)
    if getattr(args, "maule_agreements", None):
        opts["maule_agreements"] = args.maule_agreements
    opts["pin_agreement_costs"] = getattr(args, "pin_agreement_costs", True)
    # Agreement-text vs PLP variants (gtopt_expand.irrigation_model):
    # None leaves the canonical config / the agreement default.
    opts["irrigation_model"] = getattr(args, "irrigation_model", None)
    opts["irrigation_options"] = dict(getattr(args, "irrigation_option", None) or [])
    # State / objective sign form of the agreements (None: picked by
    # --method, cascade -> balance_cost).
    opts["irrigation_sign_form"] = getattr(args, "irrigation_sign_form", None)
    # --maule-savings-agreement (own option; the cen profile sets off):
    # maps onto the maule_savings item unless --irrigation-option names it.
    savings = getattr(args, "maule_savings_agreement", None)
    if savings is not None:
        opts["irrigation_options"].setdefault(
            "maule_savings", "model" if savings == "a2025" else "none"
        )
    opts["expand_lng"] = args.expand_lng
    opts["expand_ror"] = args.expand_ror
    ps_files = getattr(args, "pumped_storage_files", None)
    if ps_files:
        opts["pumped_storage_files"] = [Path(p) for p in ps_files]
    if args.ror_as_reservoirs is not None:
        opts["ror_as_reservoirs"] = args.ror_as_reservoirs
    if args.ror_as_reservoirs_file is not None:
        opts["ror_as_reservoirs_file"] = args.ror_as_reservoirs_file
    opts["ror_as_reservoirs_min_mwh"] = getattr(args, "ror_as_reservoirs_min_mwh", 0.5)
    opts["run_check"] = args.run_check
    opts["sanity_report"] = getattr(args, "sanity_report", None)
    # Technology detection
    opts["auto_detect_tech"] = args.auto_detect_tech
    # Maintenance split (plpmance → Generator.outage_fraction); default off.
    opts["mance_split"] = getattr(args, "mance_split", "off") or "off"
    opts["mance_xlsm"] = getattr(args, "mance_xlsm", None)
    # Generator.pmin policy by PLP central type (plp2gtopt.pmin_policy).
    opts["thermal_pmin"] = getattr(args, "thermal_pmin", "keep") or "keep"
    opts["pmin_clamp"] = getattr(args, "pmin_clamp", "clamp") or "clamp"
    if opts["mance_split"] == "xlsm" and opts["mance_xlsm"] is None:
        raise ValueError("--mance-split xlsm needs --mance-xlsm FILE")
    if args.tech_overrides is not None:
        from .tech_detect import load_overrides  # noqa: PLC0415

        specs = args.tech_overrides
        merged: dict[str, str] = {}
        for spec in [specs] if isinstance(specs, str) else specs:
            merged.update(load_overrides(spec))
        opts["tech_overrides"] = merged
    # Pasada mode: "hydro", "flow-turbine", or "profile"
    pasada_mode = getattr(args, "pasada_mode", "flow-turbine") or "flow-turbine"
    opts["pasada_mode"] = pasada_mode
    # Backward compat: pasada_hydro = True when mode is "hydro", "flow-turbine", or "auto"
    opts["pasada_hydro"] = pasada_mode in ("hydro", "flow-turbine", "auto")
    opts["log_file"] = getattr(args, "log_file", None)
    opts["strict_names"] = bool(getattr(args, "strict_names", False))
    return opts


def _resolve_args(
    parser: argparse.ArgumentParser, args: argparse.Namespace, cli_argv: list[str]
) -> argparse.Namespace:
    """``--from-state PATH`` reload, then the ``--legacy-profile`` toggles.

    The reload rebuilds args from a prior snapshot so the current
    invocation reproduces the original byte-for-byte (modulo any
    explicit overrides on the current CLI line).  The snapshot file is
    written at the END of every plp2gtopt run to
    ``<output_dir>/plp2gtopt_state.json`` — see the per-output
    ``README.md`` for the format.
    """
    if getattr(args, "from_state", None) is not None:
        from gtopt_shared.state_snapshot import (  # noqa: PLC0415
            apply_state_to_args,
            load_state_snapshot,
        )

        try:
            payload = load_state_snapshot(Path(args.from_state))
        except (FileNotFoundError, ValueError) as exc:
            parser.error(f"--from-state: {exc}")
        else:
            args = apply_state_to_args(parser, payload["args"], cli_argv)
    _apply_plp_legacy_bundle(args, cli_argv)
    return args


def main(argv: list[str] | None = None) -> None:
    """Parse arguments and initiate conversion."""
    install_termination_handlers()

    no_args = len(sys.argv) == 1

    parser = make_parser()
    cli_argv = list(argv) if argv is not None else sys.argv[1:]
    # --from-state and --legacy-profile resolve inside parse_args_checked
    # so that --check-options prints the options the run would use.
    args = parse_args_checked(
        parser, argv, resolve=lambda a: _resolve_args(parser, a, cli_argv)
    )

    if args.init_config:
        _init_config()
        return

    # Reconcile positional and -i input dir
    args.input_dir = _resolve_input_dir(args)

    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(message)s",
    )

    # Use clean formatter for non-DEBUG levels (no timestamps on INFO lines)
    try:
        from gtopt_check_json._terminal import CleanFormatter, init  # noqa: PLC0415

        if args.log_level != "DEBUG":
            for handler in logging.getLogger().handlers:
                handler.setFormatter(CleanFormatter())
        init(force_color=None)
    except ImportError:
        pass

    if args.show_info:
        try:
            display_plp_info(
                {
                    "input_dir": args.input_dir,
                    "last_stage": args.last_stage,
                    "hydrologies": args.hydrologies,
                }
            )
        except (RuntimeError, FileNotFoundError, OSError) as exc:
            print(
                f"error: {exc}\n"
                "Usage: plp2gtopt --info -i <input_dir>\n"
                "       plp2gtopt --info <input_dir>",
                file=sys.stderr,
            )
            sys.exit(1)
        return

    if args.tech_list:
        from .tech_classify import type_label  # noqa: PLC0415
        from .tech_detect import available_types  # noqa: PLC0415

        print("Known generator technology types:")
        for t in available_types():
            label = type_label(t)
            if label != t:
                print(f"  {t:<25s} {label}")
            else:
                print(f"  {t}")
        return

    if args.validate:
        valid = validate_plp_case(build_options(args))
        sys.exit(0 if valid else 1)

    if args.variable_scales_template:
        sys.exit(print_variable_scales_template(build_options(args)))

    if getattr(args, "pumped_storage_template", False):
        sys.exit(print_pumped_storage_template())

    # Resolve options once so the snapshot + the converter share the
    # exact same parsed-options dict (incl. resolved output_dir).
    select_operator(getattr(args, "operator", None), "plp", args.input_dir, args)
    _opts_for_snapshot = build_options(args)
    apply_source_variants(
        SOURCE_FORMAT,
        detect_version(args.input_dir),
        getattr(args, "source_version", None),
        provenance=_opts_for_snapshot,
        log=logging.getLogger("plp2gtopt"),
    )
    if getattr(args, "results_only", False):
        if getattr(args, "results", None) is None:
            parser.error("--results-only needs --results")
        if _import_results(args, _opts_for_snapshot):
            sys.exit(1)
        return
    try:
        critical_count = convert_plp_case(_opts_for_snapshot)
    except (RuntimeError, FileNotFoundError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        if no_args:
            print(
                "Usage: plp2gtopt [INPUT_DIR] -o <output_dir> [options]\n"
                "Run 'plp2gtopt -h' for the full list of options, "
                "or 'plp2gtopt --info <input_dir>' to inspect a case.",
                file=sys.stderr,
            )
        sys.exit(1)

    # Post-conversion state snapshot + README.  Written AFTER
    # ``convert_plp_case`` because the converter atomically replaces
    # the entire output directory via temp-dir + rename, which would
    # wipe any pre-conversion writes.  Best-effort — snapshot failure
    # must not turn a successful conversion into an error.  See
    # ``gtopt_shared.state_snapshot`` for the file format +
    # reproducibility contract.
    try:
        _snapshot_out_dir = Path(_opts_for_snapshot["output_dir"])
        write_state_snapshot(
            output_dir=_snapshot_out_dir,
            tool_name="plp2gtopt",
            args=args,
            tool_version=__version__,
            extra=_opts_for_snapshot,
        )
        write_plp2gtopt_readme(_snapshot_out_dir)
    except (OSError, KeyError, ValueError) as exc:
        print(f"warning: failed to write state snapshot: {exc}", file=sys.stderr)

    if getattr(args, "results", None) is not None and _import_results(
        args, _opts_for_snapshot
    ):
        sys.exit(1)

    # A structural bug in the generated planning (duplicate entity names,
    # missing references, etc.) surfaces as a CRITICAL finding from
    # gtopt_check_json.  Exit nonzero so CI and shell callers notice —
    # a silent success on a broken conversion is worse than a hard error.
    if critical_count > 0:
        print(
            f"error: conversion completed with {critical_count} CRITICAL "
            f"finding(s) — fix the underlying issue before using the output.",
            file=sys.stderr,
        )
        sys.exit(1)


if __name__ == "__main__":
    main()
