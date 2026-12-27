"""Argument-parser builders for plp2gtopt, grouped by domain.

Each ``add_*_arguments(parser, conf)`` function registers a group of related
CLI flags on the given *parser*.  The *conf* dict carries defaults read from
``~/.gtopt.conf`` (may be empty).

These helpers are composed by :func:`plp2gtopt.main.make_parser`.
"""

from __future__ import annotations

import argparse
import math
import logging
from pathlib import Path

from gtopt_expand.irrigation_model import help_text as irrigation_help_text
from gtopt_expand.irrigation_model import parse_option as parse_irrigation_option
from gtopt_config import (
    conf_bool,
    conf_number,
    add_color_argument,
    add_log_level_argument,
    add_version_argument,
)
from gtopt_shared.cli_flags import (
    LegacyToggle,
    _non_negative_float,
    add_aperture_chunk_mode_argument,
    add_aperture_chunk_size_argument,
    add_demand_fail_cost_argument,
    add_demand_tier_segments_argument,
    add_legacy_profile_argument,
    add_lift_line_caps_argument,
    add_line_losses_mode_argument,
    add_loss_thermal_cost_argument,
    add_loss_secant_segments_argument,
    add_scale_objective_argument,
    add_spill_om_cost_argument,
    add_scale_theta_argument,
    add_soft_storage_bounds_argument,
    add_use_kirchhoff_argument,
    add_use_single_bus_argument,
    add_write_out_argument,
)
from gtopt_shared.case_credential import add_case_credential_arguments
from gtopt_shared.case_csv import add_compress_csv_argument
from gtopt_shared.cyclic_reservoirs import add_daily_cycle_argument
from gtopt_shared.element_options import (
    ElementListAction,
    ElementValueAction,
    add_strict_names_argument,
)
from gtopt_shared.pst_table import pst_spec_type
from gtopt_shared.resources import package_data_path

from .snowmelt import DEFAULT_SNOWMELT_APERTURES
from .line_repair import (
    DEFAULT_TRAFO_XPU_MIN,
    DEFAULT_TRAFO_XPU_TARGET,
    TRAFO_REPAIR_MODES,
    line_override_type,
)
from .central_relocation import (
    CONFIDENCE_LEVELS,
    FIX_BATTERY_BUS_MODES,
    FIX_BATTERY_CHARGE_MODES,
)
from .falla_segments import DEFAULT_FALLA_SEGMENTS
from .eco_flow_writer import DEFAULT_ECO_FLOW_MODE, ECO_FLOW_MODES
from .rules_policy import (
    DEFAULT_INFEASIBLE_RULES,
    DEFAULT_INVERNADA_EMBALSAR,
    DEFAULT_PMIN_MIN_FLOW,
    DEFAULT_SOFT_EFIN,
    DEFAULT_RULE_SPLIT_COST,
    INVERNADA_EMBALSAR_MODES,
    PMIN_MIN_FLOW_MODES,
    SOFT_EFIN_MODES,
    DEFAULT_RULES_MODE,
    INFEASIBLE_RULES,
    RULES_MODES,
)
from .line_writer import (
    DEFAULT_LINE_LOSSES_PWL,
    DEFAULT_LOSS_TANGENTS,
    LINE_LOSSES_PWL_CHOICES,
    DEFAULT_SINGLE_TRAMO_SEGMENTS,
    parse_loss_tangents,
    parse_single_tramo_segments,
)

#: Default ``--method`` (also the ``[plp2gtopt] method`` conf default).
DEFAULT_METHOD = "cascade"
#: Default ``--line-losses-mode`` (always emitted as
#: ``model_options.line_losses_mode``).
DEFAULT_LINE_LOSSES_MODE = "tangent_signed_flow"

_logger = logging.getLogger(__name__)


# ---------------------------------------------------------------------------
# Packaged data templates
# ---------------------------------------------------------------------------

# Default RoR-equivalence and pmin-as-flowright whitelists.  The single
# canonical copy of each ships as package data of ``gtopt_expand``
# (``gtopt_expand/templates/``) so plp2gtopt and ``gtopt_expand`` agree on
# the central lists.  Resolved via ``find_spec`` (no import of
# gtopt_expand) so it works for source, editable and wheel installs.
DEFAULT_ROR_RESERVOIRS_FILE: Path = package_data_path(
    "gtopt_expand", "templates", "ror_equivalence.csv"
)
DEFAULT_PMIN_FLOWRIGHT_FILE: Path = package_data_path(
    "gtopt_expand", "templates", "pmin_as_flowright.csv"
)

#: CEN reservoirs whose spill flowed to the PLP ``ser_ver`` junction under
#: the ``sink`` destination before 2026-12-23 (owner decision 2026-12-06):
#: head ponds whose spilled water is turbined downstream.  Since 2026-12-23
#: (owner rule: spill is NOT turbinable downstream, it leaves the generating
#: chain, so spilling is never profitable below vmax) the default list is
#: empty and this list is kept only under ``--legacy-profile cen`` (or an
#: explicit ``--spill-downstream``).  RALCO was never here: spill routed to
#: PANGUE would bypass Ralco's discharge cap.
CEN_SPILL_DOWNSTREAM = "PEHUENCHE,PANGUE,PILMAIQUEN,CIPRESES"

#: ``--legacy-profile`` toggle sets (``--plp-legacy`` = ``cen``): the
#: PLP-compatibility defaults that bring gtopt closer to PLP at the cost
#: of LP quality / size.  ``discount_rate``, ``use_kirchhoff`` already
#: match PLP; ``reservoir_scale_mode`` is left alone (user preference).
PLP_LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "cen": (
        LegacyToggle("method", "sddp", "PLP's SDDP", ("-M", "--method")),
        LegacyToggle(
            "line_losses_mode",
            "piecewise_direct",
            "PLP genpdlin.f loss segments",
            ("--line-losses-mode",),
        ),
        LegacyToggle(
            "use_line_losses",
            True,
            "use_line_losses emitted explicitly",
            ("-L", "--use-line-losses", "--no-use-line-losses"),
        ),
        LegacyToggle(
            "pasada_mode",
            "flow-turbine",
            "every pasada central a turbine on its own afluent",
            ("--pasada-mode", "--pasada-hydro", "--no-pasada-hydro"),
        ),
        LegacyToggle(
            "typical_day_volume",
            "off",
            "the blocks of a month as one long sequence in the volume balance",
            ("--typical-day-volume",),
        ),
        LegacyToggle(
            "soft_storage_bounds",
            False,
            "hard EmbVMin / EmbVFin as in PLP",
            ("--soft-storage-bounds", "--no-soft-storage-bounds"),
        ),
        LegacyToggle(
            "seepage_anchor",
            "emin",
            "first seepage segment anchored at q(emin) = 0",
            ("--seepage-anchor",),
        ),
        LegacyToggle(
            "seepage_fix",
            "raw",
            "raw PLP seepage segments (no v0 correction)",
            ("--seepage-fix",),
        ),
        LegacyToggle(
            "coupler_mode",
            "raw",
            "PLP placeholder reactances on bus couplers / aux-bus ties",
            ("--coupler-mode",),
        ),
        LegacyToggle(
            "seepage_mode",
            "segment_at_start",
            "seepage segment selected at the start-of-stage volume (PLP)",
            ("--seepage-mode",),
        ),
        LegacyToggle(
            "seepage_hull_reservoirs",
            "none",
            "CIPRESES seepage on the segment of the stage-start volume, like "
            "every other reservoir (PLP)",
            ("--seepage-hull-reservoirs",),
        ),
        LegacyToggle(
            "cipreses_outlet",
            "plp",
            "La Invernada release through the drain, no bottom outlet (PLP)",
            ("--cipreses-outlet",),
        ),
        LegacyToggle(
            "daily_cycle_reservoirs",
            "none",
            "every embalse carries its volume between stages (PLP)",
            ("--daily-cycle-reservoirs",),
        ),
        LegacyToggle(
            "irrigation_model",
            "plp",
            "PLP form of every Laja / Maule agreement item "
            "(gtopt_expand.irrigation_model)",
            ("--irrigation-model",),
        ),
        LegacyToggle(
            "maule_savings_agreement",
            "off",
            "no 2025 Colbun savings / return agreement (PLP has none); "
            "an explicit --maule-savings-agreement wins",
            ("--maule-savings-agreement",),
        ),
        LegacyToggle(
            "snowmelt_apertures",
            "keep",
            "PLP snowmelt stages (FDesh): the apertures repeat the scene's "
            "own hydrology except the Hid_Indep inflows, and the phase "
            "prices the own future-cost column (Stage.dependent_hydrology, "
            "Flow.independent_hydrology, dependent_hydrology_mode = "
            "persistent); default rebuild = stagewise-independent apertures",
        ),
        LegacyToggle(
            "expand_water_rights",
            True,
            "Laja / Maule irrigation agreements on (plplajam.dat / "
            "plpmaulen.dat), as PLP runs them",
            ("--expand-water-rights", "--no-expand-water-rights"),
        ),
        LegacyToggle(
            "controllable_pst",
            "off",
            "PLP's fixed reactance for phase-shifting transformers",
            ("--controllable-pst",),
        ),
        LegacyToggle(
            "rules_mode",
            "legacy",
            "soft hydro pmin / min flows at the "
            "water-value anchor, no rules screen, no cost eps",
            ("--rules-mode",),
        ),
        LegacyToggle(
            "production_factor_mode",
            "stage_start",
            "plpcenre efficiency at the stage-start volume (PLP Rendim)",
            ("--production-factor-mode",),
        ),
        LegacyToggle(
            "relocate_centrals",
            "none",
            "PLP's central / battery bars, no relocation table",
            ("--relocate-centrals",),
        ),
        LegacyToggle(
            "fix_battery_bus",
            "cenbat",
            "plpcenbat.dat battery bar even where plpcnfce.dat differs",
            ("--fix-battery-bus",),
        ),
        LegacyToggle(
            "fix_battery_charge",
            "off",
            "plpcenbat.dat charge centrals as written (crossed ones kept)",
            ("--fix-battery-charge",),
        ),
        LegacyToggle(
            "spill_downstream",
            CEN_SPILL_DOWNSTREAM,
            "spill of the CEN head ponds (PEHUENCHE, PANGUE, PILMAIQUEN, "
            "CIPRESES) routed to the PLP ser_ver junction, turbinable "
            "downstream (pre 2026-12-23 routing)",
            ("--spill-downstream",),
        ),
        LegacyToggle(
            "plp_legacy",
            True,
            "raw PLP filtration segments (no q(vmin)=0 anchoring) and "
            "PLP's capped seepage-outlet topology (no free drain)",
        ),
    ),
}


# ---------------------------------------------------------------------------
# Utility type used by several argument groups
# ---------------------------------------------------------------------------


def _cascade_l0_hydrology(text: str) -> str:
    """``--cascade-l0-hydrology``: ``p0``, ``pNN`` (NN in 0..100) or ``legacy``."""
    value = text.strip().lower()
    if value == "legacy" or (
        value.startswith("p") and value[1:].isdigit() and int(value[1:]) <= 100
    ):
        return value
    raise argparse.ArgumentTypeError(
        f"expected p0, pNN (NN in 0..100) or legacy, got {text!r}"
    )


def _irrigation_option(text: str) -> tuple[str, str]:
    """argparse type of ``--irrigation-option ITEM=VALUE``."""
    try:
        return parse_irrigation_option(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc


def _conf_irrigation_options(conf: dict[str, str]) -> list[tuple[str, str]] | None:
    """``[plp2gtopt] irrigation_options`` as a list of (item, value)."""
    raw = conf.get("irrigation_options", "")
    items = [part.strip() for part in raw.split(",") if part.strip()]
    if not items:
        return None
    parsed = []
    for item in items:
        try:
            parsed.append(parse_irrigation_option(item))
        except ValueError as exc:
            # a malformed conf item must not kill the parser (even --help)
            _logger.warning("[plp2gtopt] irrigation_options: %s (ignored)", exc)
    return parsed or None


def _parse_time_arg(value: str) -> float:
    """Parse a time argument with optional suffix into hours.

    Supported formats:
        - Plain number: interpreted as hours (e.g. ``8760``)
        - ``Ny`` or ``Ny``: years (x 8760 h), e.g. ``1y``, ``1.5y``
        - ``Nm`` or ``Nm``: months (x 730 h), e.g. ``6m``, ``18m``

    Returns:
        Time value in hours.

    Raises:
        argparse.ArgumentTypeError: If the value cannot be parsed.
    """
    value = value.strip().lower()
    try:
        if value.endswith("y"):
            return float(value[:-1]) * 8760.0
        if value.endswith("m"):
            return float(value[:-1]) * 730.0
        return float(value)
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"invalid time value '{value}': "
            "use a number (hours), or suffixed format like '1y', '6m', '1.5y'"
        ) from None


# ---------------------------------------------------------------------------
# 1. Input / output arguments
# ---------------------------------------------------------------------------


def add_io_arguments(parser: argparse.ArgumentParser, conf: dict[str, str]) -> None:
    """Register input-dir, output-dir, file, format, compression, zip, excel."""
    parser.add_argument(
        "positional_input",
        nargs="?",
        type=Path,
        default=None,
        metavar="INPUT_DIR",
        help="directory containing PLP input files (same as -i)",
    )
    parser.add_argument(
        "-i",
        "--input-dir",
        type=Path,
        metavar="DIR",
        default=None,
        help="directory containing PLP input files (default: input)",
    )
    parser.add_argument(
        "-o",
        "--output-dir",
        type=Path,
        metavar="DIR",
        default=None,
        help=(
            "directory for gtopt output files "
            "(default: output, or gtopt_NAME if input is plp_NAME)"
        ),
    )
    parser.add_argument(
        "-f",
        "--output-file",
        type=Path,
        metavar="FILE",
        default=None,
        help="output JSON file path (default: <output-dir>/<output-dir-name>.json)",
    )
    parser.add_argument(
        "-F",
        "--output-format",
        dest="output_format",
        metavar="FORMAT",
        default=conf.get("output_format", "parquet"),
        choices=["parquet", "csv"],
        help="output file format: parquet or csv (default: %(default)s)",
    )
    parser.add_argument(
        "-I",
        "--input-format",
        dest="input_format",
        metavar="FORMAT",
        default=conf.get("input_format"),
        choices=["parquet", "csv"],
        help=(
            "input format for gtopt to read time-series files "
            "(default: same as output-format)"
        ),
    )
    parser.add_argument(
        "-c",
        "--compression",
        dest="compression",
        metavar="ALG",
        default=conf.get("compression", "zstd"),
        help="compression codec for output files (default: %(default)s)",
    )
    parser.add_argument(
        "--layout",
        dest="layout",
        choices=["wide", "long"],
        default=conf.get("layout", "long"),
        help=(
            "on-disk layout for per-element field Parquet files: 'long' "
            "(default) emits tidy [<index cols>, uid, value] tables (read "
            "natively by gtopt, ideal for Power BI); 'wide' emits the "
            "legacy one-column-per-uid (uid:N) shape (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--compression-level",
        dest="compression_level",
        type=int,
        metavar="N",
        default=conf_number(conf, "compression_level", 0, int, "plp2gtopt") or None,
        help=(
            "compression level for the codec, e.g. 1-22 for zstd "
            "(default: %(default)s; 0 or omitted = codec default)"
        ),
    )
    parser.add_argument(
        "-z",
        "--zip",
        dest="zip_output",
        action="store_true",
        default=False,
        help=(
            "create a ZIP archive <output-dir>.zip containing the JSON file "
            "and all Parquet/CSV data files (compatible with gtopt_guisrv and "
            "gtopt_websrv)"
        ),
    )
    parser.add_argument(
        "-E",
        "--excel-output",
        dest="excel_output",
        action="store_true",
        default=False,
        help=(
            "produce an igtopt-compatible Excel workbook instead of the "
            "JSON + Parquet files. The workbook can later be converted with: "
            "igtopt <workbook>.xlsx"
        ),
    )
    parser.add_argument(
        "-x",
        "--excel-file",
        dest="excel_file",
        type=Path,
        metavar="FILE",
        default=None,
        help=(
            "output Excel workbook path when -E/--excel-output is used "
            "(default: <output-file>.xlsx)"
        ),
    )
    # Emissions flags live in gtopt_shared.cli_flags so plexos2gtopt
    # picks up exactly the same surface (issue #507 Phase 2).
    from gtopt_shared.cli_flags import (  # noqa: PLC0415
        add_emissions_arguments,
    )

    add_emissions_arguments(parser)

    # PLEXOS overlay — adopt heat-rate / Fuel / per-generator metadata
    # from a converter-side PLEXOS planning JSON (typically the output
    # of ``plexos2gtopt`` on a recent CEN PCP bundle).  The overlay
    # rewires matching PLP-side generators with the richer PLEXOS data
    # so the LP can apply per-fuel cost + emission accounting.  When
    # the overlay JSON doesn't carry the data for a specific generator
    # (cogen / geothermal / waste-heat units PLEXOS leaves at
    # ``HR = 0``), the converter falls back to the ``--emissions-file``
    # (see :class:`gtopt_shared.emissions.GeneratorOverride`) to apply
    # the canonical ``Generator.type`` tag and drop the spurious fuel
    # ref.  Pass ``latest`` to auto-pick the most recent registered
    # plexos2gtopt run (see ``plp2gtopt._plexos_overlay``).
    parser.add_argument(
        "--plexos-overlay",
        dest="plexos_overlay",
        metavar="PATH",
        default=None,
        help=(
            "PLEXOS planning JSON (or a directory containing one) to "
            "overlay on top of the PLP-derived planning.  Adopts "
            "heat_rate / Fuel attachments / per-Fuel emission_factors "
            "for generators matched by name.  Pass the literal "
            "'latest' to auto-pick the most recent plexos2gtopt run "
            "(see _plexos_overlay._PLEXOS_RUN_REGISTRY)."
        ),
    )
    parser.add_argument(
        "--plexos-overlay-mode",
        dest="plexos_overlay_mode",
        choices=("full", "emissions"),
        default="full",
        help=(
            "What --plexos-overlay adopts.  'full' (default): heat rates, "
            "fuels with their PLEXOS prices and offtake limits, VO&M "
            "gcost, lossfactor and cogen_mode.  'emissions': only the "
            "emission accounting (heat_rate, fuel, Fuel.heat_content / "
            "emission_factors) — the PLP costs stay as they are; use it "
            "for long-term cases, where one PLEXOS week of fuel prices "
            "and offtake limits does not apply."
        ),
    )
    parser.add_argument(
        "--plexos-overlay-report",
        dest="plexos_overlay_report",
        metavar="FILE",
        type=Path,
        default=None,
        help=(
            "Write a JSON audit of the PLEXOS overlay (matched / "
            "unmatched generators, fuels added / reused) to FILE.  "
            "Defaults to <output-dir>/plexos_overlay_report.json when "
            "--plexos-overlay is set."
        ),
    )


# ---------------------------------------------------------------------------
# 2. Stage / time selection arguments
# ---------------------------------------------------------------------------


def add_stage_arguments(parser: argparse.ArgumentParser, _conf: dict[str, str]) -> None:
    """Register stage/time selection arguments."""
    parser.add_argument(
        "-s",
        "--last-stage",
        dest="last_stage",
        type=int,
        metavar="N",
        default=-1,
        help="last stage to include (default: all stages)",
    )
    parser.add_argument(
        "-t",
        "--last-time",
        dest="last_time",
        type=_parse_time_arg,
        metavar="TIME",
        default=-1,
        help=(
            "include stages up to this accumulated time.  "
            "Accepts hours (plain number), or suffixed values: "
            "'1y' = 1 year (8760 h), '6m' = 6 months (4380 h), "
            "'1.5y' = 1.5 years (13140 h).  "
            "The last stage whose cumulative block duration reaches "
            "this threshold is included.  "
            "Use -s N for stage-count selection instead. "
            "(default: all stages)"
        ),
    )
    parser.add_argument(
        "-g",
        "--stages-phase",
        dest="stages_phase",
        metavar="SPEC",
        default=None,
        help=(
            "Map PLP stages to gtopt phases using 1-based stage indices. "
            "Format: comma-separated tokens where each token is a single stage N "
            "or a range N:M, and the trailing token '...' auto-expands one stage "
            "per phase until all stages are covered. "
            "Example: '1:4,5,6,7,8,9,10,...' assigns stages 1-4 to phase 1, "
            "stages 5-10 each to their own phase, then one stage per phase for "
            "any remaining stages. "
            "When omitted, the phase layout is controlled by --method. "
            "(default: not set)"
        ),
    )


# ---------------------------------------------------------------------------
# 3. Scenario / hydrology arguments
# ---------------------------------------------------------------------------


def add_scenario_arguments(
    parser: argparse.ArgumentParser, _conf: dict[str, str]
) -> None:
    """Register hydrology/scenario selection and aperture arguments."""
    parser.add_argument(
        "-y",
        "--hydrologies",
        dest="hydrologies",
        metavar="SPEC",
        default="all",
        help=(
            "Simulation/hydrology scenario selector using 1-based (Fortran) "
            "indices.  Accepts 'all' (default), 'first' (first available), "
            "a single index, comma-separated values, or ranges: "
            "'51', '51,52', '51,52,55-60'. "
            "Use '--info' to list available scenarios. "
            "When plpidsim.dat is present the indices are the hydrology "
            "columns from plpidsim.dat; otherwise raw 1-based hydrology "
            "column indices from plpaflce.dat.  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--first-scenario",
        action="store_true",
        default=False,
        help=(
            "Select only the first available scenario (equivalent to "
            "'-y first').  Safe shortcut that works regardless of the "
            "case's hydrology numbering."
        ),
    )
    parser.add_argument(
        "--show-simulation",
        action="store_true",
        default=False,
        help=(
            "After conversion, print a detailed summary of the simulation "
            "structure: scenarios, stages, phases, apertures, and their "
            "relationships."
        ),
    )
    parser.add_argument(
        "-p",
        "--probability-factors",
        dest="probability_factors",
        metavar="P1[,P2,…]",
        default=None,
        help=(
            "comma-separated probability weights for each hydrology scenario "
            "(default: equal distribution 1/N)"
        ),
    )
    parser.add_argument(
        "-a",
        "--apertures",
        "--num-apertures",  # deprecated alias — the `num-` prefix
        # implied an integer but the flag accepts 'all', '1-5', '1,2,3'.
        dest="num_apertures",
        metavar="SPEC",
        type=str,
        default="all",
        help=(
            "SDDP backward-pass aperture selector. "
            "Accepts 'all' (default), a single count N, a range '1-5', or a "
            "comma-separated list '1,2,3'. "
            "'all' auto-detects the count from plpidap2.dat; "
            "0 disables apertures; N > 0 uses the first N apertures. "
            "(--num-apertures is kept as a deprecated alias) "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--inflow-model",
        dest="inflow_model",
        choices=["ar1"],
        default=None,
        help=(
            "estimate a per-central autoregressive inflow model from the "
            "plpaflce.dat hydrology ensemble and emit it as the "
            "'inflow_model' object on each generated Flow element.  "
            "'ar1' fits phi as the pooled lag-1 autocorrelation of the "
            "stage-mean residuals and sigma as the residual std-dev "
            "(see docs/formulation/sddp-ar-inflows.md).  The discharge "
            "schedule itself is unchanged; a gtopt build with AR-inflow "
            "support then prices hydrological memory in the SDDP cuts "
            "(default: off)"
        ),
    )
    parser.add_argument(
        "-A",
        "--aperture-directory",
        dest="aperture_directory",
        metavar="DIR",
        default=None,
        help=(
            "directory for aperture-specific scenario data files. "
            "When PLP aperture index files (plpidape.dat / plpidap2.dat) "
            "reference hydrology classes not in the forward-scenario set, "
            "the extra affluent data is written to this directory. "
            "If not set, defaults to <output-dir>/apertures when needed."
        ),
    )
    add_aperture_chunk_mode_argument(parser)
    add_aperture_chunk_size_argument(parser)
    # ``--write-out`` injects ``options.write_out`` into the planning
    # JSON so the standalone ``gtopt`` binary writes the right output
    # streams (Generator/generation_cost, Bus/balance_dual, etc.) for
    # downstream tools (``gtopt_marginal_units``, loss-audit, the
    # LMP-attribution pipeline).  Default is the canonical
    # ``DEFAULT_WRITE_OUT`` (``sol,dual,rc:Generator,Line``); pass
    # ``--write-out all`` for the full audit-grade dump or
    # ``--write-out sol`` for primal-only.
    add_write_out_argument(parser)


# ---------------------------------------------------------------------------
# 4. Solver / SDDP arguments
# ---------------------------------------------------------------------------


def add_solver_arguments(parser: argparse.ArgumentParser, conf: dict[str, str]) -> None:
    """Register solver type, cut-sharing, boundary cuts, convergence args."""
    parser.add_argument(
        "-M",
        "--method",
        dest="method",
        metavar="METHOD",
        # Default `cascade` since 2026-05-15: the 5-level multi-fidelity
        # ladder (warmup/uninodal/transport/full_network_lossless/
        # full_network; #1125) is the
        # production-grade path on full-CEN-PLP-scale problems — plain
        # `sddp` is retained as a CLI choice for diagnostic / one-level
        # runs but no longer the default.  `--plp-legacy` still pins
        # `sddp` to match the legacy PLP equivalence shim.
        default=conf.get("method", DEFAULT_METHOD),
        # `mono` is kept as a deprecated alias for `monolithic` —
        # simulation_writer.py:58 normalises it back to `monolithic`.
        choices=[
            "sddp",
            "monolithic",
            "mono",
            "cascade",
            "cascade-reduced",
            "cascade_reduced",
        ],
        help=(
            "planning method controlling the simulation structure: "
            "'sddp' produces one scene per scenario and one phase "
            "per stage (for Stochastic Dual Dynamic Programming); "
            "'cascade' uses a 5-level cascade with the full topology at "
            "every level (warmup, uninodal, transport, "
            "full_network_lossless, full_network; a lossless case drops "
            "full_network_lossless); "
            "'cascade-reduced' uses a 4-level multi-fidelity cascade where "
            "L1 and L2 are reduced grids produced by the gtopt_reduce_network "
            "package (L1: ONB/6 buses, transport-only; L2: ONB/3 buses, "
            "Kirchhoff on, lossless; --cascade-l2-uplift-pct adds a "
            "per-demand lossfactor); "
            "'monolithic' produces a single scene with all scenarios and a "
            "single phase with all stages (for the monolithic solver; "
            "'mono' is kept as a deprecated alias for 'monolithic'). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--cut-sharing-mode",
        dest="cut_sharing_mode",
        metavar="MODE",
        default=None,
        choices=[
            "none",
            "multicut",
            "markov",
            "one_phi",
            "exchangeable",
        ],
        help=(
            "SDDP cut sharing mode: how the hydrologies (scenes) share the "
            "future cost. "
            "'none' (default for sddp/cascade): every scene keeps its own "
            "cuts, each one the average over the backward apertures; "
            "'one_phi': one future-cost variable per phase and every cut "
            "serves every scene, as in textbook SDDP; valid only when the "
            "scenes face the same future (else a warning gives the reason); "
            "'multicut' (default under --legacy-profile cen): one "
            "future-cost variable per scene, scene s's cuts go to its own "
            "variable in every scene-LP, priced at the probability of s, "
            "as PLP does; "
            "'exchangeable' shares as one_phi, only between scenes proven "
            "to have the same future; "
            "'markov' (opt-in, EXPERIMENTAL) is Markov-chain SDDP — one "
            "varphi column per Markov state; it additionally requires "
            "'markov_states' (scene-to-state array) and "
            "'markov_transition' (row-stochastic MxM matrix) in the "
            "planning JSON's sddp_options, which this tool does not "
            "emit (see docs/formulation/sddp-markov.md). "
            "The legacy broadcast_mean/expected/accumulate/max modes were "
            "REMOVED from gtopt on 2026-07-08 (invalid broadcasts; see "
            "docs/formulation/sddp-cut-validity.md section 7). "
            "(monolithic: not written)"
        ),
    )
    parser.add_argument(
        "--forward-sampling-mode",
        dest="forward_sampling_mode",
        metavar="MODE",
        default=None,
        choices=[
            "persistent",
            "resampled",
            "apertures",
        ],
        help=(
            "SDDP forward-pass sampling mode: "
            "'persistent' keeps each scene-driver on its own scenario "
            "path at every phase (the historical behaviour); "
            "'resampled' re-draws a probability-weighted scene "
            "realization at every phase boundary (deterministic seed "
            "per iteration/scene/phase), so the forward UB estimates "
            "the same stagewise-resampled process the "
            "cut_sharing_mode=multicut lower bound certifies (see "
            "docs/formulation/sddp-cut-validity.md section 8); "
            "'apertures' draws one aperture of the phase per phase "
            "boundary, so the forward pass visits the states the backward "
            "apertures reach. "
            "(default: not set; gtopt uses persistent)"
        ),
    )
    parser.add_argument(
        "--integer-cuts-mode",
        dest="integer_cuts_mode",
        metavar="MODE",
        default=None,
        choices=[
            "none",
            "strengthened",
        ],
        help=(
            "SDDP integer-cut mode for backward-pass subproblems that "
            "carry integer columns (integer expansion modules, "
            "unit-commitment binaries): "
            "'none' keeps the legacy behaviour (LP cells certified; "
            "integer cells convexified/unsound); "
            "'strengthened' emits strengthened Benders cuts -- the "
            "LP-relaxation cut whose intercept is tightened by one "
            "extra MIP solve (Lagrangian at the LP duals; valid by "
            "weak duality, never looser than the LP cut).  Requires a "
            "MIP-capable solver.  See docs/analysis/investigations/"
            "sddp/sddip_integer_expansion_2026-07.md. "
            "(default: not set; gtopt uses none)"
        ),
    )
    parser.add_argument(
        "--boundary-cuts-mode",
        dest="boundary_cuts_mode",
        metavar="MODE",
        default=None,
        choices=["noload", "separated", "combined", "phi_expectation", "average"],
        help=(
            "Controls how PLP boundary cuts (plpplaem/plpplem files) are "
            "loaded by gtopt (written as FutureCost 'mode' in "
            "system.future_cost_array, honoured by every method). "
            "'noload' disables boundary-cut loading; "
            "'separated' loads each cut into the scene matching its ISimul; "
            "'combined' broadcasts all cuts to every scene (CSV is "
            "pre-divided by NVarPhi); "
            "'phi_expectation' is PLP-literal: NVarPhi per-plane-hydrology "
            "phi_j terminal columns priced p_s/NVarPhi, cuts emitted RAW, "
            "and the terminal E_j[FCF_j] carried in both bounds (the multicut "
            "expectation); "
            "'average' builds, per PLP iteration with one cut of every plane, "
            "the equal-weight average cut (NEWAVE/DECOMP single cut) on the "
            "single alpha. "
            "(default when planos cuts exist: phi_expectation)"
        ),
    )
    parser.add_argument(
        "--boundary-cut-filter",
        dest="boundary_cut_filter",
        metavar="FILTER",
        default="dominated",
        choices=["none", "dominated"],
        help=(
            "FutureCost 'cut_filter' of the boundary cuts: 'none' keeps every "
            "cut; 'dominated' drops, after the mode's cut set is built, the "
            "cuts dominated on the box of the terminal reservoir volumes "
            "(same LP optimum, fewer rows; PLP's planes come unfiltered). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--cut-sign-key",
        dest="cut_sign_key",
        metavar="PATH",
        default=None,
        help=(
            "Unencrypted minisign secret key (gtopt-case keygen): sign the "
            "boundary_cuts.csv manifest, status 'imported'). "
            "Without it the cuts are written unsigned ('uncertified') with "
            "a warning.  Never commit the key."
        ),
    )
    parser.add_argument(
        "--cut-validate",
        dest="cut_validate",
        metavar="TAIL_CASE",
        default=None,
        help=(
            "Costly opt-in lower-bound check of the boundary cuts: solve "
            "TAIL_CASE (planning JSON of the system after the horizon) at "
            "sampled reservoir states with $GTOPT_BIN and refuse invalid "
            "cuts; with --cut-sign-key the status becomes 'validated'."
        ),
    )
    parser.add_argument(
        "--cut-format",
        dest="cut_format",
        choices=("text", "parquet"),
        default="text",
        help=(
            "Certified boundary-cut file format: 'text' "
            "(boundary_cuts.csv + manifest sidecars, default) or 'parquet' "
            "(boundary_cuts.parquet with the same manifest and signature "
            "embedded; the case loads it, the CSV stays for reference)."
        ),
    )
    parser.add_argument(
        "--no-cut-manifest",
        dest="cut_manifest",
        action="store_false",
        default=True,
        help="Do not write the boundary_cuts.csv audit manifest.",
    )
    add_case_credential_arguments(parser)
    add_compress_csv_argument(parser)
    parser.add_argument(
        "--boundary-max-iterations",
        dest="boundary_max_iterations",
        metavar="N",
        type=int,
        default=None,
        help=(
            "Keep only boundary cuts from the last N PLP SDDP iterations "
            "(the most-converged ones); 0 means keep all.  Written as "
            "FutureCost 'iteration_limit'.  Bounding this "
            "limits a large tail of stale / foreign-system boundary cuts "
            "(which over-tighten the terminal alpha and drive LB > UB). "
            "(default: not set; gtopt uses 0 = all)"
        ),
    )
    parser.add_argument(
        "--cuts-govern-terminal",
        dest="cuts_govern_terminal",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "When boundary cuts are loaded in 'combined' mode, drop the "
            "soft efin/efin_cost terminal-volume slack from every "
            "cut-covered reservoir so the loaded FCF cuts are the sole "
            "terminal-value mechanism (PLP EmbCFUE behaviour; "
            "volfinem.f gates its hard vol_end>=EmbVFin bound to "
            "non-CFUE reservoirs).  Removes the double-counted terminal "
            "penalty that over-hoards reservoirs with unreachable "
            "EmbVFin targets.  ON by default (plp2gtopt replicates PLP); "
            "--no-cuts-govern-terminal restores the legacy soft slack."
        ),
    )
    parser.add_argument(
        "--terminal-volume-policy",
        dest="terminal_volume_policy",
        choices=("clamp", "plp", "legacy"),
        default="clamp",
        help=(
            "End-of-horizon reservoir volume (PLP VolFin -> efin).  'clamp': "
            "the previous behaviour, except that an efin above the "
            "last-stage emax is clamped to it (warned); CFUE reservoirs "
            "without boundary cuts keep VolFin as a hard floor (warned).  "
            "'plp': PLP's rules -- CFUE reservoirs that no loaded boundary "
            "cut governs get no efin floor (volfinem.f pins only non-CFUE "
            "reservoirs; with --no-boundary-cuts this drops every CFUE "
            "VolFin, warned), the plpmanem last-stage override applies "
            "with or without cuts, plus the clamp.  Use 'plp' for "
            "monolithic runs without cuts whose VolFin is unreachable "
            "(e.g. a CEN 2-year PLP case).  'legacy': the previous behaviour "
            "exactly.  (default: clamp)"
        ),
    )
    parser.add_argument(
        "--no-boundary-cuts",
        dest="no_boundary_cuts",
        action="store_true",
        default=False,
        help=(
            "Disable boundary-cut export entirely: skip writing "
            "boundary_cuts.csv and set no FutureCost cuts_file "
            "in the gtopt JSON.  Strictly stronger than "
            "--boundary-cuts-mode=noload, which still emits the CSV "
            "but tells gtopt to ignore it on load."
        ),
    )
    # ``--hot-start-cuts`` / ``--no-hot-start-cuts`` retired 2026-05
    # alongside ``write_hot_start_cuts_csv``.  Hot-start cuts are an
    # internal gtopt format and now use the typed Parquet path
    # (``--cuts-input-file`` on the gtopt side).
    parser.add_argument(
        "--alias-file",
        dest="alias_file",
        metavar="JSON",
        type=Path,
        default=None,
        help=(
            "Path to a JSON file containing a flat {old_name: new_name} map "
            "of state-variable renames applied when writing the "
            "boundary_cuts.csv header.  Use this to reconcile PLP "
            "reservoir/junction names with gtopt names without editing data "
            "files.  Unknown keys are ignored; missing keys pass through "
            'unchanged.  Example: {"CANUTILLAR": "CHAPO"}.'
        ),
    )
    parser.add_argument(
        "--stationary-tol",
        dest="stationary_tol",
        metavar="TOL",
        type=float,
        default=None,
        help=(
            "Secondary convergence tolerance for stationary-gap detection. "
            "When the relative change in the SDDP gap over the last "
            "--stationary-window iterations falls below this value, the "
            "solver declares convergence even if gap > --convergence-tol. "
            "This handles problems where the gap converges to a non-zero "
            "stationary value rather than to 0. "
            "Example: 0.01 declares convergence when the gap improves by "
            "less than 1%% over the look-back window. "
            "Default: same as --convergence-tol."
        ),
    )
    parser.add_argument(
        "--stationary-window",
        dest="stationary_window",
        metavar="N",
        type=int,
        default=None,
        help=(
            "Number of iterations to look back when checking gap stationarity "
            "(secondary convergence criterion). "
            "(default: not set; gtopt uses 4)"
        ),
    )
    parser.add_argument(
        "--min-iterations",
        dest="min_iterations",
        metavar="N",
        type=int,
        default=None,
        help=(
            "Minimum SDDP iterations before any convergence test fires.  "
            "Forces the solver to train at least N iterations regardless of "
            "gap / CI / stationary criteria.  "
            "(default: not written, gtopt's sddp_options.min_iterations applies; "
            "the cascade-reduced levels write their own)"
        ),
    )
    parser.add_argument(
        "--convergence-confidence",
        dest="convergence_confidence",
        metavar="P",
        type=float,
        default=None,
        help=(
            "Confidence level for the statistical CI convergence test (0-1).  "
            "When > 0 with multiple scenes, declare convergence when "
            "UB - LB <= z_{α/2} * σ where α = 1 - P.  P=0.95 → z=1.96, "
            "P=0.99 → z=2.576 — note higher P gives a *wider* CI, so the "
            "test fires more easily (i.e. higher P = looser, lower P = "
            "tighter).  Set to 0 to disable the CI test entirely.  "
            "(default: not written, gtopt's default 0 = test disabled)"
        ),
    )

    # ── cascade-reduced knobs ────────────────────────────────────────────
    # All optional; only consumed when --method=cascade-reduced.  Defaults
    # reproduce the design in docs/network_reduction_proposal.md.
    parser.add_argument(
        "--cascade-l1-reduce-ratio",
        dest="cascade_l1_reduce_ratio",
        type=int,
        default=6,
        metavar="R",
        help=(
            "cascade-reduced L1 reduction ratio: K1 = max(ONB // R, "
            "--cascade-l1-min-buses).  Only consumed when "
            "--method=cascade-reduced.  (default: 6)"
        ),
    )
    parser.add_argument(
        "--cascade-l2-reduce-ratio",
        dest="cascade_l2_reduce_ratio",
        type=int,
        default=3,
        metavar="R",
        help=(
            "cascade-reduced L2 reduction ratio: K2 = max(ONB // R, "
            "--cascade-l2-min-buses).  (default: 3)"
        ),
    )
    parser.add_argument(
        "--cascade-l1-min-buses",
        dest="cascade_l1_min_buses",
        type=int,
        default=4,
        metavar="N",
        help="cascade-reduced L1 floor on K1.  (default: 4)",
    )
    parser.add_argument(
        "--cascade-l2-min-buses",
        dest="cascade_l2_min_buses",
        type=int,
        default=8,
        metavar="N",
        help="cascade-reduced L2 floor on K2.  (default: 8)",
    )
    parser.add_argument(
        "--cascade-l1-uplift-pct",
        dest="cascade_l1_uplift_pct",
        type=_non_negative_float,
        default=0.0,
        metavar="PCT",
        help=(
            "cascade-reduced L1 per-demand lossfactor value (= PCT / 100).  "
            "Same semantics as --cascade-l2-uplift-pct but applied to the "
            "L1 (transport-only) reduced grid; 0 = no uplift.  (default: 0.0)"
        ),
    )
    parser.add_argument(
        "--cascade-l2-uplift-pct",
        dest="cascade_l2_uplift_pct",
        type=_non_negative_float,
        default=0.0,
        metavar="PCT",
        help=(
            "cascade-reduced L2 per-demand lossfactor value (= PCT / 100).  "
            "Models transport losses as a lumped demand uplift instead of "
            "explicit line losses.  An uplifted level costs more than the "
            "full network, so it is no relaxation of it and the optimality "
            "cuts it passes on over-tighten the next level: keep 0 when "
            "the levels inherit cuts (0 = no uplift, losses off).  (default: 0.0)"
        ),
    )
    parser.add_argument(
        "--cascade-l1-uplift-collision",
        dest="cascade_l1_uplift_collision",
        choices=["replace", "add", "compound"],
        default="replace",
        help=(
            "cascade-reduced L1 collision rule when a demand already has a "
            "scalar lossfactor.  (default: replace)"
        ),
    )
    parser.add_argument(
        "--cascade-l2-uplift-collision",
        dest="cascade_l2_uplift_collision",
        choices=["replace", "add", "compound"],
        default="replace",
        help=(
            "cascade-reduced L2 collision rule when a demand already has a "
            "scalar lossfactor: 'replace' overwrites; 'add' sums; "
            "'compound' applies (1+old)(1+new)-1.  (default: replace)"
        ),
    )
    parser.add_argument(
        "--cascade-l0-hydrology",
        dest="cascade_l0_hydrology",
        type=_cascade_l0_hydrology,
        default="p0",
        metavar="{p0,pNN,legacy}",
        help=(
            "cascade / cascade-reduced L0 hydrology.  L0 is a fast "
            "deterministic Benders: one aperture per phase and one "
            "representative scene (forward_scenes = 1).  p0 = the wettest "
            "aperture (head); pNN = the aperture at exceedance probability "
            "NN/100 (aperture_quantile, p10 = P10); legacy = the pre-1.5 L0 "
            "(head, every scene).  (default: p0)"
        ),
    )
    parser.add_argument(
        "--cascade-l1-aperture-ratio",
        dest="cascade_l1_aperture_ratio",
        type=int,
        default=4,
        metavar="R",
        help=(
            "cascade-reduced L1 num_apertures = max(ONA // R, 1) where ONA "
            "is the max apertures referenced by any phase.  L1 is coarser "
            "than L2 so the default ratio is larger.  (default: 4)"
        ),
    )
    parser.add_argument(
        "--cascade-l2-aperture-ratio",
        dest="cascade_l2_aperture_ratio",
        type=int,
        default=2,
        metavar="R",
        help=(
            "cascade-reduced L2 num_apertures = max(ONA // R, 1).  L2 is "
            "finer than L1 so the default ratio is smaller (more apertures).  "
            "(default: 2)"
        ),
    )
    parser.add_argument(
        "--cascade-l1-distance",
        dest="cascade_l1_distance",
        choices=["reactance-shortest-path", "zbus", "ptdf"],
        default="reactance-shortest-path",
        help=(
            "cascade-reduced L1 clustering metric.  (default: reactance-shortest-path)"
        ),
    )
    parser.add_argument(
        "--cascade-l2-distance",
        dest="cascade_l2_distance",
        choices=["reactance-shortest-path", "zbus", "ptdf"],
        default="ptdf",
        help=(
            "cascade-reduced L2 clustering metric.  PTDF is preferred when "
            "Kirchhoff is on.  (default: ptdf)"
        ),
    )
    parser.add_argument(
        "--cascade-disable-l1",
        dest="cascade_disable_l1",
        action="store_true",
        default=False,
        help=(
            "skip L1 (reduced_transport) in the cascade-reduced mode; "
            "useful when corridor structure isn't expected to help."
        ),
    )
    parser.add_argument(
        "--cascade-disable-l2",
        dest="cascade_disable_l2",
        action="store_true",
        default=False,
        help=(
            "skip L2 (reduced_dcopf) in the cascade-reduced mode; "
            "useful for early screening with only L0+L1+L3."
        ),
    )


# ---------------------------------------------------------------------------
# 5. Model / scaling arguments
# ---------------------------------------------------------------------------


def add_model_arguments(parser: argparse.ArgumentParser, conf: dict[str, str]) -> None:
    """Register demand-fail-cost, scale factors, kirchhoff, line losses, etc."""
    # `default=None` signals "not given": the writer emits the cheapest
    # FALLA cost of plpcnfce.dat (the VOLL; see falla_cost_floor).
    # Explicit `--demand-fail-cost NNNN` or `demand_fail_cost = NNNN` in
    # the conf overrides it.
    add_demand_fail_cost_argument(
        parser,
        default=(
            None
            if math.isnan(
                _dfc := conf_number(
                    conf, "demand_fail_cost", math.nan, float, "plp2gtopt"
                )
            )
            else _dfc
        ),
        help_text=(
            "value of lost load in $/MWh, emitted as "
            "model_options.demand_fail_cost (prices every demand without "
            "its own fcost and the SDDP elastic slacks).  Default: the "
            "cheapest FALLA cost of plpcnfce.dat / plpcosce.dat; demands "
            "whose bus prices curtailment differently keep a per-demand "
            "fcost.  Required when the case has no FALLA central"
        ),
    )
    # Hard volume bounds by default (PLP-faithful): PLP's ``EmbVMin`` /
    # ``EmbVFin`` (leemanem.f / volfinem.f) are HARD lower bounds — verified
    # empirically against the PLP-written last-stage LP — so plp2gtopt keeps
    # ``efin`` (and the per-stage maintenance ``emin`` schedule) as hard
    # variable bounds.  Opt into the soft behaviour with
    # ``--soft-storage-bounds``: the hard ``efin >=`` row becomes soft via
    # the C++ ``Reservoir.efin_cost`` slack and the maintenance emin is
    # routed through the ``soft_emin`` / ``soft_emin_cost`` mechanism, with
    # slack costs from plpvrebemb.dat (Costo de Rebalse), then plpmat.dat
    # ``CVert``, then a 1000 $/hm³ fallback.
    _default_ssb = conf.get("soft_storage_bounds")
    add_soft_storage_bounds_argument(
        parser,
        default=conf_bool(conf, "soft_storage_bounds", False, "plp2gtopt"),
    )
    # Cap on the per-reservoir spillage cost (``Costo de Rebalse`` from
    # plpvrebemb.dat / ``CVert`` from plpmat.dat) used as ``efin_cost``
    # / ``soft_emin_cost`` when ``--soft-storage-bounds`` is on.  PLP
    # production cases sometimes carry vrebemb costs of 5000 \$/hm³,
    # which dominates the SDDP objective on iter-0 forward passes and
    # produces an enormous UB (~10⁹) until enough Benders cuts steer
    # the trajectory to avoid the slack.  Capping the cost lets the
    # gap close in fewer iterations at the price of allowing slightly
    # more spillage in the LP optimum.  The cap is INCLUSIVE — costs
    # at or below it pass through unchanged.  Set to 0 to disable.
    parser.add_argument(
        "--spillway-cost-cap",
        "--vert-cost-cap",  # deprecated alias — "vert" is the PLP
        # Spanish abbreviation (vertimiento) and is opaque to users
        # outside the CEN ecosystem.
        dest="vert_cost_cap",
        type=float,
        default=conf_number(conf, "vert_cost_cap", 500.0, float, "plp2gtopt"),
        help=(
            "cap ($/hm³) for the spillway / vrebemb / CVert cost emitted as "
            "Reservoir.efin_cost / soft_emin_cost (only effective when "
            "--soft-storage-bounds is on; 0 disables the cap; "
            "obsolete when --auto-water-fail-cost is on; "
            "default: %(default)s)"
        ),
    )
    # ``--drop-spillway-waterway`` (default False, opt-in): when enabled,
    # suppress every ``_ver`` (spillway / vert) waterway emission and let
    # excess water leave the system through the central's own junction
    # (``drain = True``).  The trade-off is physical accuracy: PLP routes
    # spill water to the downstream central named in ``ser_ver`` (the water
    # can be reused) and charges per-flow ``CVert`` / ``Costo de Rebalse``.
    # Dropping the arc loses the routing AND the cost — all spillover
    # becomes a free leak — but in exchange every ``_ver`` arc and its
    # associated ``fcost`` disappears from the LP, which improves scaling
    # and removes a class of spurious binding-bound duals.
    #
    # Default flipped to False after the a large hydrothermal case investigation
    # (2026-04-28): the suppress-mode topology was implicated in the
    # SDDP elastic-cut degeneracy chain at LMAULE / ELTORO that produced
    # ``no recoverable feasibility cut`` failures.  PLP-faithful spillway
    # topology is the safer default; opt into suppress mode only when LP
    # scaling outweighs routing fidelity for the case at hand.
    _default_drop_spillway = conf.get("drop_spillway_waterway")
    parser.add_argument(
        "--drop-spillway-waterway",
        dest="drop_spillway_waterway",
        action=argparse.BooleanOptionalAction,
        default=conf_bool(conf, "drop_spillway_waterway", False, "plp2gtopt"),
        help=(
            "suppress ``_ver`` (spillway/vert) waterway emission and "
            "rely on a junction-level drain to discharge surplus water "
            "(default: %(default)s; opt-in — disables ``fcost`` on "
            "spillways and improves LP scaling at the cost of routing "
            "fidelity)"
        ),
    )
    # ``--vrebemb-as-sink`` (default False, opt-in): for centrals listed in
    # ``plpvrebemb.dat``, route their ``_ver`` waterway to the synthetic
    # ``<name>_ocean`` drain (rather than to ``ser_ver`` central) and drop
    # both ``fmax`` and ``fcost`` on the arc.  This restores PLP semantics
    # for the qrb (sink-bound, costed) rebalse mechanism that gtopt
    # previously translated as a parallel-pipe `_ver` to `ser_ver`,
    # producing "fictitious water" feeding downstream demand via cap
    # arbitrage.  Non-vrebemb centrals are untouched.  See
    # JunctionWriter._process_central.
    _default_vas = conf.get("vrebemb_as_sink")
    parser.add_argument(
        "--vrebemb-as-sink",
        dest="vrebemb_as_sink",
        action=argparse.BooleanOptionalAction,
        default=conf_bool(conf, "vrebemb_as_sink", False, "plp2gtopt"),
        help=(
            "for centrals in plpvrebemb.dat, route the ``_ver`` waterway to a "
            "synthetic ``<name>_ocean`` drain and drop ``fmax``/``fcost``. "
            "Restores PLP qrb-to-sink semantics; eliminates cap-arbitrage "
            "fictitious-water generation through the spillway arc. "
            "(default: %(default)s)"
        ),
    )
    # ``--plp-spill-costs`` (default False, opt-in): price the reservoir
    # storage-drain (spillway) column at the RAW plpvrebemb.dat ``Costo de
    # Rebalse`` (fallback plpmat.dat ``CVert``) instead of the free
    # ``spillway_cost = 0`` default.  Unit-identical mapping: PLP's
    # ``FO(qrb) = CostoReb·edur/(ScaleObj·FactTasa)`` (genpdreb.f /
    # pdmatvar.f) equals gtopt's ``drain_cost·duration·discount /
    # scale_objective`` when ``spillway_cost = CostoReb`` — both are
    # $/(m³/s·h).  NO ``--spillway-cost-cap`` clamp is applied: parity
    # studies need the raw PLP prices (e.g. LMAULE 5000).  Default OFF
    # because pricing physical spill inflates the reservoir energy-balance
    # duals (marginal water values) wherever spill is active — this flag
    # exists ONLY for PLP-parity experiments.
    _default_psc = conf.get("plp_spill_costs")
    parser.add_argument(
        "--plp-spill-costs",
        dest="plp_spill_costs",
        action=argparse.BooleanOptionalAction,
        default=conf_bool(conf, "plp_spill_costs", False, "plp2gtopt"),
        help=(
            "emit plpvrebemb ``Costo de Rebalse`` (fallback plpmat CVert) as "
            "the reservoir spillway/drain cost for PLP-parity studies "
            "(raw prices, no --spillway-cost-cap clamp; default: %(default)s "
            "— off because pricing physical spill inflates marginal water "
            "values)"
        ),
    )
    # PLP's snowmelt (FDesh) model has no plain option: the default
    # rebuilds the stochasticity (stagewise-independent apertures), PLP's
    # repeated own hydrology is reachable only through
    # ``--legacy-profile cen`` (``snowmelt_apertures = keep``, see
    # plp2gtopt.snowmelt).
    parser.set_defaults(snowmelt_apertures=DEFAULT_SNOWMELT_APERTURES)
    parser.add_argument(
        "--reserve-fail-cost",
        dest="reserve_fail_cost",
        type=float,
        metavar="COST",
        default=None,
        help="cost penalty for reserve shortfall in $/MWh (default: not set)",
    )
    # ``--falla-segments`` (default ``first``): how the PLP falla tiers
    # (FALLA_<bus>_1..N, increasing cost, plpmance capacity = fraction of
    # the bus demand) map onto gtopt's single ``Demand.fcost``.  ``first``
    # keeps the historical output (cheapest tier only); ``all`` splits each
    # demand into ``<name>_falla<k>`` siblings, one per tier.  See
    # plp2gtopt/falla_segments.py.
    add_demand_tier_segments_argument(
        parser,
        dialect="plp",
        default=conf.get("falla_segments", DEFAULT_FALLA_SEGMENTS),
    )
    # ``--reservoir-flow-estimate`` (default True): replace the generic
    # C++ ReservoirLP -9000/6000 m³/s extraction defaults with tight,
    # per-reservoir fmin/fmax estimated from the hydraulic network
    # (downstream waterway + turbine release caps for fmax; a NetworkX
    # max-flow bottleneck on natural inflows for fmin).  Tight bounds
    # remove free-below extraction columns that block GPU first-order /
    # heuristic LP solvers.  Disable with ``--no-reservoir-flow-estimate``.
    _default_rfe = conf.get("reservoir_flow_estimate")
    parser.add_argument(
        "--reservoir-flow-estimate",
        dest="reservoir_flow_estimate",
        action=argparse.BooleanOptionalAction,
        default=conf_bool(conf, "reservoir_flow_estimate", True, "plp2gtopt"),
        help=(
            "estimate per-reservoir extraction-flow bounds (fmin/fmax) from "
            "the hydraulic network topology instead of the generic gtopt "
            "-9000/6000 m³/s defaults (default: %(default)s)"
        ),
    )
    add_scale_objective_argument(
        parser, default=conf_number(conf, "scale_objective", 1000.0, float, "plp2gtopt")
    )
    add_scale_theta_argument(parser)
    # Reservoir-gate O&M tie-break (model_options.spill_om_cost); stacks
    # on top of the --plp-spill-costs CVert drain prices, never replaces them.
    add_spill_om_cost_argument(parser)
    add_use_single_bus_argument(parser)
    add_use_kirchhoff_argument(parser)
    parser.add_argument(
        "--travel-time-table",
        dest="travel_time_table",
        metavar="CSV",
        default=None,
        help=(
            "CSV of water travel times (columns element, link, "
            "travel_time_h [, travel_mode, travel_buffers, "
            "initial_transit_flow_m3s]); link = waterway / turbined / "
            "spill / filtration / flow_right.  Fills the travel-time "
            "fields of the matching elements, creates none (PLP itself "
            "has no travel times).  Default: the packaged geographic "
            "table gtopt_shared/data/hydro_network/water_travel_times.csv (names absent "
            "from the case are only logged at debug).  'none' disables "
            "it.  The fields are data only: gtopt delays water only with "
            "model_options.use_water_travel_time = true (default off: "
            "unvalidated, own calculations)."
        ),
    )
    parser.add_argument(
        "--no-travel-time-table",
        dest="travel_time_table",
        action="store_const",
        const="none",
        help="same as --travel-time-table none",
    )
    parser.add_argument(
        "--regulation-ponds-table",
        dest="regulation_ponds_table",
        metavar="CSV",
        default=None,
        help=(
            "CSV of regulation ponds (columns plant, "
            "regulation_volume_hm3 [, regulation_vmin_hm3, "
            "regulation_cycle, regulation_energy_mwh, regulation_class, "
            "usable_volume_hm3, real_production_factor, source]).  Writes "
            "Turbine.regulation_volume / regulation_vmin / "
            "regulation_cycle / regulation_energy / regulation_source on "
            "the turbine of the same name.  Default: the packaged table "
            "gtopt_shared/data/hydro_network/regulation_ponds.csv; 'none' disables it.  "
            "Data only: gtopt builds a pond from them only with "
            "model_options.regulation_ponds = cyclic."
        ),
    )
    parser.add_argument(
        "--regulation-ponds",
        dest="regulation_ponds",
        choices=("off", "cyclic"),
        default="off",
        help=(
            "'cyclic' writes model_options.regulation_ponds = cyclic (gtopt "
            "builds a daily-cyclic pond on each plant with regulation_* "
            "data) and converts every flow-driven PLP pasada that gets a "
            "pond into a junction plant (intake junction, inflow in m3/s "
            "with the real production factor, as --topology-override "
            "does), so the pond has an intake; a pond plant without a real "
            "production factor is an error.  'off' writes the data fields "
            "only and leaves the LP as without the tables.  "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--regulation-default-hours",
        dest="regulation_default_hours",
        type=float,
        metavar="H",
        default=4.0,
        help=(
            "owner rule for serie / pasada plants without a documented pond "
            "in the regulation-ponds table: regulation_hours = H (volume "
            "H x Qmax x 0.0036 hm3, Qmax = pmax / production_factor, capped "
            "by the table's usable_volume_hm3), daily cycle, "
            "regulation_source = assumed_<H>h, on the plants of "
            "--regulation-default-scope.  Plants the table marks "
            "b1_evidence / no_pond (no flexibility, canal-fed) stay at "
            "0.  0 disables it; --regulation-ponds-table none disables "
            "it too.  Data only, like the table.  "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--regulation-default-scope",
        dest="regulation_default_scope",
        choices=("named", "all"),
        default="named",
        help=(
            "plants the --regulation-default-hours rule applies to: 'named' "
            "= only plants the regulation-ponds table marks assumed (own "
            "named reservoir / estanque, no documented volume: e.g. NUBLE, "
            "CONVENTO_VIEJO, RIO_HUASCO, PULLINQUE); 'all' = every serie / "
            "pasada without a documented pond (except b1_evidence / "
            "no_pond / canal-fed).  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--topology-subtract-min-share",
        dest="topology_subtract_min_share",
        type=float,
        metavar="S",
        default=0.95,
        help=(
            "--topology-override subtract_inflow rows: subtract U's inflow "
            "from D's only when D's PLP series is a total one, i.e. D >= U "
            "in at least this share of the periods; otherwise D's series is "
            "incremental (intermediate basin) and the row is routed "
            "without subtraction.  In [0, 1]; 0 always subtracts.  "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--topology-override",
        dest="topology_override",
        metavar="CSV",
        default=None,
        help=(
            "re-route hydro plants the PLP topology leaves unconnected "
            "(opt-in, changes the network).  'default' = the packaged "
            "gtopt_shared/data/hydro_network/topology_override.csv (from "
            "docs/analysis/hydro_travel_time/topology_review.csv), or a "
            "CSV path.  Row kinds: 'series' U -> D sends U's turbined "
            "flow and spill into D's intake junction and, with "
            "subtract_inflow, removes U's original inflow from D's "
            "(clipped at 0) when D's series is a total one "
            "(--topology-subtract-min-share); 'insert' puts plant P on "
            "canal waterway W "
            "(W ends at P, P turbines/spills to W's old end, P's own "
            "inflow -> 0).  A pasada flow-turbine is first given a "
            "junction and its MW-equivalent inflow is divided by "
            "real_pf / PLP Rendi (physical m3/s); without a real "
            "production factor the row is skipped.  Rows with apply = "
            "false (check / unverified verdicts) are only listed.  "
            "Writes <output_dir>/topology_override_report.json with the "
            "water balance [hm3].  (default: off)"
        ),
    )
    parser.add_argument(
        "--kirchhoff-mode",
        dest="kirchhoff_mode",
        metavar="MODE",
        default="node_angle",
        choices=["node_angle", "cycle_basis"],
        help=(
            "Kirchhoff Voltage Law (KVL) formulation: "
            "'node_angle' = classical B–θ form (one θ per bus + one KVL "
            "per line, gauge-pinned reference bus per island); "
            "'cycle_basis' = loop-flow form (one KVL per fundamental cycle, "
            "no θ, no theta-scale tuning).  Default: %(default)s — the B–θ "
            "form mirrors PLP's voltage-angle model and, despite a slightly "
            "larger LP, usually solves faster (sparse per-line KVL rows "
            "vs dense per-cycle loop rows)."
        ),
    )
    parser.add_argument(
        "-L",
        "--use-line-losses",
        dest="use_line_losses",
        action=argparse.BooleanOptionalAction,
        default=None,
        help=(
            "model transmission line losses; pass --no-use-line-losses to "
            "explicitly disable (omit to inherit the gtopt default: true)"
        ),
    )
    # plp2gtopt defaults to ``tangent_signed_flow`` (Coffrin-Van Hentenryck
    # outer approximation): one signed-flow column + K tangents + an |f|-aux
    # chord upper bracket — the strongest LP relaxation with no
    # bidirectional-flow degeneracy by construction; K per line follows
    # --loss-tangents (default: K = 8 (4 per direction), with the
    # centered shape of --line-losses-pwl).  The
    # PLP-faithful ``piecewise_direct`` (PLP ``genpdlin.f``) remains
    # available via --line-losses-mode (and is bundled by --plp-legacy)
    # for PLP-replication / LP-diff runs ONLY: it has no loss rows, so a
    # negative bus price makes the LP burn energy in fictitious losses
    # (and hides negative CMg) — it is NOT arbitrage-safe.
    add_line_losses_mode_argument(parser, default=DEFAULT_LINE_LOSSES_MODE)
    # ``loss_thermal_cost``: UNSET by default — gtopt's built-in 0.1 $/MWh
    # applies (strictly breaks the PWL bidirectional-flow degeneracy and
    # the tangent_signed_flow |f|-aux slack with negligible LMP
    # distortion).  An explicit value, including ``--loss-thermal-cost 0``
    # to disable, is emitted as ``model_options.loss_thermal_cost``.
    add_loss_thermal_cost_argument(parser, dialect="plp")
    parser.add_argument(
        "--loss-tangents",
        dest="loss_tangents",
        metavar="SPEC",
        type=parse_loss_tangents,
        default=DEFAULT_LOSS_TANGENTS,
        help=(
            "piece count K per lossy line for "
            "--line-losses-mode tangent_signed_flow (the default mode), "
            "TOTAL over the signed flow range: K = 8 (4 per direction) "
            "(gtopt loss_segments). "
            "'double' = K = 2*Num.Tramos (plpcnfli.dat Num.Tramos counts "
            "tramos per flow direction), i.e. one tangent per PLP tramo "
            "per direction (PLP-equal worst-case error); "
            "'tramos' = K = Num.Tramos (smallest LP, half the loss rows, "
            "max loss under-estimate R*fmax^2/(V^2*K^2)); "
            "an integer K >= 2 = that count on every piecewise "
            "lossy line.  Other modes keep Num.Tramos verbatim, which "
            "counts PER DIRECTION, as gtopt's loss_segments does there.  "
            "(default: %(default)s; the previous default was 'double' "
            "with --line-losses-pwl tangent)"
        ),
    )
    parser.add_argument(
        "--line-losses-pwl",
        dest="line_losses_pwl",
        choices=LINE_LOSSES_PWL_CHOICES,
        default=DEFAULT_LINE_LOSSES_PWL,
        help=(
            "model_options.line_losses_pwl of the tangent_signed_flow loss "
            "rows: 'tangent' (outer approximation, underestimates c*f^2), "
            "'secant' (inner approximation, overestimates) or 'centered' "
            "(secants lowered by c*w^2/8: error +-c*F^2/(8m^2), exact at 0, "
            "same rows as secant).  Emitted only under tangent_signed_flow.  "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--single-tramo-segments",
        dest="single_tramo_segments",
        metavar="K",
        type=parse_single_tramo_segments,
        default=DEFAULT_SINGLE_TRAMO_SEGMENTS,
        help=(
            "piece count K for a lossy line with Num.Tramos = 1 (PLP's "
            "single secant R*tmax*|f|/V^2, which books 2-3x the AC loss at "
            "usual loadings), TOTAL over the signed flow range like "
            "--loss-tangents: K = 8 (4 per direction).  Written as "
            "loss_segments = K under tangent_signed_flow and ceil(K/2) under "
            "the per-direction modes (piecewise, bidirectional, adaptive).  "
            "1 keeps PLP's secant; piecewise_direct always keeps 1.  "
            "(default: %(default)s)"
        ),
    )
    # ``loss_secant_segments`` default: UNSET (gtopt resolves S=1, the
    # single-secant chord).  Extra secants are inert in pure LP — the
    # chord is inactive at benign optima (accuracy is governed by the
    # K tangents) and the arbitrage ceiling c·env² is S-independent —
    # so a global S>1 only adds dead columns to the SDDP LPs.  S>1
    # belongs PER LINE, together with ``loss_use_sos2``, on flagged
    # corridors where the SOS2 exact bracket is wanted (MIP runs).
    add_loss_secant_segments_argument(parser, default=None)
    add_lift_line_caps_argument(parser, dialect="plp")
    parser.add_argument(
        "--controllable-pst",
        dest="controllable_pst",
        metavar="off|on|CSV",
        nargs="?",
        const="on",
        default="on",
        help=(
            "phase-shifting transformers as controllable lines "
            "(Line.phase_shift_mode = controllable): the LP optimises their "
            "angle within [phase_shift_min_deg, phase_shift_max_deg] instead "
            "of PLP's fixed reactance.  'on' (default; bare flag too): the "
            "bundled cited table plp2gtopt/data/cl_pst.csv (S/E Cerro Navia "
            "220 kV, +/-18.5 deg no-load nameplate); a path: a CSV with "
            "columns name, phase_shift_min_deg, phase_shift_max_deg[, "
            "reactance][, source] (blank reactance: PLP's X).  A table row "
            "overrides PLP's branch type (LinDC = F or T).  'off': the "
            "PLP mapping (fixed X, or DC branch for LinDC = T).  --legacy-profile cen selects "
            "'off' unless this flag is given."
        ),
    )
    parser.add_argument(
        "--relocate-centrals",
        dest="relocate_centrals",
        metavar="default|none|CSV",
        default="default",
        help=(
            "move centrals / batteries whose PLP bar is not at their "
            "physical site, with a warning per move and "
            "a plp_bar_relocation_report.json next to the case.  'default': "
            "the bundled reviewed table plp2gtopt/data/plp_bar_relocation."
            "csv.zst (CEN PLP 2026-10 audit; Infotécnica / CNE sources); a "
            "path: a CSV with columns central, from_bar, to_bar, reason, "
            "source, confidence[, source_format].  A row whose central is "
            "no longer on from_bar is ignored with a warning; a missing "
            "to_bar is an error.  A battery moves with its _LOAD phantom "
            "and co-located charge plant.  'none': PLP's bars.  "
            "--legacy-profile cen selects 'none'.  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--relocate-min-confidence",
        dest="relocate_min_confidence",
        choices=CONFIDENCE_LEVELS,
        default="high",
        help=(
            "lowest table confidence that --relocate-centrals applies; "
            "lower rows are listed in the report only.  (default: "
            "%(default)s)"
        ),
    )
    parser.add_argument(
        "--fix-battery-bus",
        dest="fix_battery_bus",
        choices=FIX_BATTERY_BUS_MODES,
        default="cnfce",
        help=(
            "bar of a battery when plpcenbat.dat (BatBar) and plpcnfce.dat "
            "(Barra of the BAT central) disagree: 'cnfce' takes plpcnfce.dat "
            "(with a warning; BAT_ARENA, BAT_LAS_SALINAS_FV, "
            "BAT_SANTA_MARTA_MAIPO_FV in CEN 2026-10), 'cenbat' keeps "
            "plpcenbat.dat as PLP does.  --legacy-profile cen selects "
            "'cenbat'.  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--fix-battery-charge",
        dest="fix_battery_charge",
        choices=FIX_BATTERY_CHARGE_MODES,
        default="on",
        help=(
            "'on': two batteries whose plpcenbat.dat charge centrals are "
            "crossed (BAT_A charges from B, BAT_B from A) get their own "
            "plant back, with a warning (BAT_PLANCHON_FV / "
            "BAT_ISIDORA_SOLAR_FV in CEN 2026-10).  'off': PLP's charge "
            "centrals.  --legacy-profile cen selects 'off'.  (default: "
            "%(default)s)"
        ),
    )
    parser.add_argument(
        "--pst",
        dest="pst",
        metavar="NAME:MIN:MAX",
        action="append",
        type=pst_spec_type,
        default=None,
        help=(
            "declare a controllable phase-shifting transformer (repeatable): "
            "line NAME gets phase_shift_mode = controllable with the angle "
            "range [MIN, MAX] deg.  Adds to the --controllable-pst table or "
            "replaces its row of the same name (a table reactance is kept); "
            "with --controllable-pst off only the --pst lines.  Default: none."
        ),
    )
    parser.add_argument(
        "--line-override",
        dest="line_override",
        metavar="SPEC",
        action="append",
        type=line_override_type,
        default=None,
        help=(
            "replace plpcnfli.dat data of one line before conversion "
            "(repeatable): NAME:field=value[,field=value...] or a CSV "
            "file with a 'name' column plus any of tmax, tmax_ab, "
            "tmax_ba, x (Ohm), r (Ohm), voltage (kV); empty cells keep "
            "the PLP value.  Use it to correct a bad impedance or rating "
            "from a better source (a newer PLP base, the CEN "
            "Infotecnica).  A name that matches no line is an error.  "
            "plpmanli.dat schedules still apply on top.  Default: none."
        ),
    )
    parser.add_argument(
        "--trafo-rating-repair",
        dest="trafo_rating_repair",
        choices=TRAFO_REPAIR_MODES,
        default="off",
        help=(
            "transformers whose short-circuit impedance on their own "
            "rating, x_pu = X/V^2 * max(tmax), is below --trafo-xpu-min "
            "have an understated rating for their impedance (power "
            "transformers are built to >= 4-12.5%% x_pu, IEC 60076-5).  "
            "'raise' lifts such a rating to --trafo-xpu-target / (X/V^2) "
            "(never lowers it; X is kept, so the loop-flow split does not "
            "change); 'off' keeps the PLP rating.  The sanity report flags "
            "them either way.  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--trafo-xpu-min",
        dest="trafo_xpu_min",
        type=float,
        metavar="PU",
        default=DEFAULT_TRAFO_XPU_MIN,
        help="x_pu below which --trafo-rating-repair acts (default: %(default)s)",
    )
    parser.add_argument(
        "--trafo-xpu-target",
        dest="trafo_xpu_target",
        type=float,
        metavar="PU",
        default=DEFAULT_TRAFO_XPU_TARGET,
        help=(
            "x_pu a repaired transformer rating is raised to meet "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--rules-mode",
        dest="rules_mode",
        choices=RULES_MODES,
        default=conf.get("rules_mode", DEFAULT_RULES_MODE),
        help=(
            "hydro rules policy.  'hard_first' (default): hydro pmin, "
            "waterway minimum flows, emin schedules and "
            "a hard efin are HARD rows (SDDP feasibility cuts handle the dry "
            "states), each screened first over the case's hydrologies "
            "(perfect-operation water balance, rules_screen.json); "
            "battery_cost_eps / loss_thermal_cost default to 0.1 USD/MWh; "
            "plpminembh floors stay soft (soft_emin at EmbCostoH).  "
            "'legacy': the earlier soft floors priced at the water-value "
            "anchor (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--infeasible-rules",
        dest="infeasible_rules",
        choices=INFEASIBLE_RULES,
        default=conf.get("infeasible_rules", DEFAULT_INFEASIBLE_RULES),
        help=(
            "hard_first: a rule perfect operation misses in some "
            "hydrology.  'adjust' clips it to the deliverable level, hard, "
            "no penalty; 'split' keeps the hard row at that level and "
            "prices the remainder at --rule-split-cost (volume floors; "
            "hydro pmin, minimum flows and efin are adjusted) "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--rule-split-cost",
        dest="rule_split_cost",
        type=float,
        metavar="COST",
        default=conf_number(
            conf, "rule_split_cost", float(DEFAULT_RULE_SPLIT_COST), float, "plp2gtopt"
        ),
        help=(
            "tie-breaker on the undeliverable remainder under "
            "--infeasible-rules split, USD/hm3 (volume floors) "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--pmin-min-flow",
        dest="pmin_min_flow",
        choices=PMIN_MIN_FLOW_MODES,
        default=conf.get("pmin_min_flow", DEFAULT_PMIN_MIN_FLOW),
        help=(
            "hard_first: a hydro pmin that PLP uses to encode a minimum "
            "river flow (ecological or disguised minimum flow, "
            "rules_policy.PMIN_CLASSES: PALMUCHO, PANGUE, PILMAIQUEN, "
            "MACHICURA, ABANICO) becomes a hard minimum-flow user "
            "constraint on turbine + spill to the same downstream junction "
            "('on'), so spill counts where it reaches the river; 'off' "
            "keeps it a hard generator pmin.  Operating minimums stay pmin "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--soft-efin",
        dest="soft_efin",
        choices=SOFT_EFIN_MODES,
        default=conf.get("soft_efin", DEFAULT_SOFT_EFIN),
        help=(
            "hard_first: a reservoir end-of-horizon target (efin) is a "
            "soft row, its shortfall priced energy-equivalent at "
            "efin_cost = VOLL x energy factor (USD/hm3; VOLL = mean "
            "cheapest falla rung, energy factor = cascade production "
            "factor down to the next reservoir), as PLP's terminal "
            "target is a target, not a rule.  Only efin: plpmanem emin "
            "stays hard (plpminembh floors are always soft).  'off' keeps "
            "efin a hard, "
            "screened row (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--invernada-embalsar",
        dest="invernada_embalsar",
        choices=INVERNADA_EMBALSAR_MODES,
        default=conf.get("invernada_embalsar", DEFAULT_INVERNADA_EMBALSAR),
        help=(
            "hard_first, Maule 1947 art. 8 (La Invernada releases its "
            "natural inflow in a deficit season): 'priced' keeps PLP's "
            "storing slack (qhinv, invernada_embalsar) open, priced "
            "energy-equivalent (the Invernada boundary-cut water value "
            "when available, else VOLL x the central's energy factor, "
            "USD/(m3/s*h)); 'hard' closes it (fmax 0 except the "
            "undeliverable excess), which has no feasible point when the "
            "release capacity (turbine + seepage) is below the inflow "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--eco-flow-mode",
        dest="eco_flow_mode",
        choices=ECO_FLOW_MODES,
        default=conf.get("eco_flow_mode", DEFAULT_ECO_FLOW_MODE),
        help=(
            "plpmanqeco.dat ecological minimum flows (turbine + spill to "
            "the same downstream junction, per stage), default of every "
            "central (see --eco-flow-mode-for).  'cap' (default): "
            "min(QMin, same-stage natural inflow of the upstream centrals "
            "named in the file), hard; 'hard': QMin; 'soft': QMin with "
            "the shortfall priced at --eco-flow-fcost; 'volume': the cap "
            "further limited by the stage-start volume of an upstream "
            "reservoir (full QMin above --eco-flow-vol-threshold, linear "
            "to 0 at the minimum volume); 'reach': the cap further limited "
            "per stage by the water that can physically reach the central "
            "(turbine / waterway capacity of upstream reservoirs with "
            "plpmance outages, driest inflow of the rest); 'drop': ignore "
            "the file with a "
            "warning (the behaviour before internal #663) "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--eco-flow-mode-for",
        dest="eco_flow_mode_for",
        metavar="CENTRAL=MODE",
        action=ElementValueAction,
        value_choices=ECO_FLOW_MODES,
        default=conf.get("eco_flow_mode_for"),
        help=(
            "per-central --eco-flow-mode, CENTRAL=MODE, repeatable or "
            "comma-separated, globs allowed, e.g. "
            "--eco-flow-mode-for PALMUCHO=volume,B_LaMina=hard; the other "
            "centrals use --eco-flow-mode.  A name that matches no central "
            "of plpmanqeco.dat is an error"
        ),
    )
    parser.add_argument(
        "--eco-flow-vol-ref",
        dest="eco_flow_vol_ref",
        metavar="CENTRAL=RESERVOIR",
        action=ElementValueAction,
        default=conf.get("eco_flow_vol_ref"),
        help=(
            "volume mode: reference reservoir (a reservoir name) of a "
            "central, CENTRAL=RESERVOIR, repeatable or comma-separated, "
            "globs allowed, e.g. PANGUE=RALCO (default: the largest reservoir "
            "among the upstream centrals named in the file, else the "
            "nearest reservoir upstream)"
        ),
    )
    parser.add_argument(
        "--eco-flow-vol-threshold",
        dest="eco_flow_vol_threshold",
        metavar="FRACTION",
        type=float,
        default=conf.get("eco_flow_vol_threshold"),
        help=(
            "volume mode: fraction of the reference reservoir's usable "
            "volume below which the floor falls linearly to 0 at the "
            "minimum volume, default of every central (default: 0.2)"
        ),
    )
    parser.add_argument(
        "--eco-flow-vol-threshold-for",
        dest="eco_flow_vol_threshold_for",
        metavar="CENTRAL=FRACTION",
        action=ElementValueAction,
        value_type=float,
        default=conf.get("eco_flow_vol_threshold_for"),
        help=(
            "per-central --eco-flow-vol-threshold, CENTRAL=FRACTION, "
            "repeatable or comma-separated, globs allowed, e.g. PALMUCHO=0.3"
        ),
    )
    parser.add_argument(
        "--eco-flow-fcost",
        dest="eco_flow_fcost",
        type=float,
        metavar="COST",
        default=None,
        help=(
            "penalty on the ecological-flow shortfall, USD/(m3/s)/h "
            "(Waterway.fmin_fcost).  Used by --eco-flow-mode soft (default: "
            "the FlowRight fail cost of the case); given with 'cap' it makes "
            "the capped floor soft too"
        ),
    )
    parser.add_argument(
        "--battery-cost-eps",
        dest="battery_cost_eps",
        type=float,
        metavar="EPS",
        default=None,
        help=(
            "model_options.battery_cost_eps, USD/MWh on battery charge and "
            "discharge (default: 0.1 under --rules-mode hard_first, unset "
            "under legacy)"
        ),
    )
    add_legacy_profile_argument(
        parser,
        profiles=PLP_LEGACY_PROFILES,
        alias="--plp-legacy",
        alias_dest="plp_legacy",
    )
    parser.add_argument(
        "--cenpmax-form",
        dest="cenpmax_form",
        choices=("range", "point-slope"),
        default="range",
        help=(
            "how plpcenpmax.dat segment constants are read.  'range' "
            "(default) follows PLP's FPmaxvol: on [Vol_i, Vol_i+1) "
            "Pmax = Const_i + Pend_i * V (intercept form); each segment is "
            "converted to gtopt's point-slope production-factor form "
            "(value at its own breakpoint).  'point-slope' copies Const_i "
            "unchanged (pre-fix behaviour, which under-states Pmax and can "
            "give a 0 production factor, e.g. CANUTILLAR below 118.6 hm3). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--spill-destination",
        dest="spill_destination",
        choices=("sink", "downstream"),
        default="sink",
        help=(
            "where reservoir spill goes: 'sink' (default; the spilled water "
            "leaves the system at zero cost, so spill can never be used to "
            "feed a downstream plant past a capped outlet) or 'downstream' "
            "(legacy: route it to the PLP ser_ver junction, and VertMax>0 "
            "reservoirs keep their CVert-priced ``_ver`` arc). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--spill-downstream",
        dest="spill_downstream",
        metavar="NAMES",
        action=ElementListAction,
        default="",
        help=(
            "reservoirs (comma list, repeatable, globs) whose spill is routed "
            "to the PLP ser_ver junction (turbinable downstream) even under "
            "--spill-destination sink; matched case-insensitively, a CL_ "
            "prefix ignored.  Default: none -- spill leaves the generating "
            "chain, so the LP never spills below vmax for profit (owner rule "
            "2026-12-23).  --legacy-profile cen selects the pre-2026-12-23 "
            f"CEN head ponds {CEN_SPILL_DOWNSTREAM}."
        ),
    )
    parser.add_argument(
        "--spill-mode",
        dest="spill_mode",
        choices=("free", "overflow", "overflow_mip"),
        default="free",
        help=(
            "Reservoir.spill_mode written for every reservoir with a spill "
            "drain: 'free' (default; drain usable at any level), 'overflow' "
            "(uncontrolled overflow spillway at the crest, LP hull, no cost; "
            "the crest is plpvrebemb VolReb when listed, else emax) or "
            "'overflow_mip' (exact, one binary per block; monolithic only). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--spill-profile",
        dest="spill_profile",
        choices=("auto", "uniform", "free"),
        default=None,
        help=(
            "options.model_options.reservoir_spill_profile, the reservoir "
            "spill over the blocks of a stage: 'auto' (one flow per "
            "non-chronological stage in a reservoir with a volume state; "
            "free by block on chronological stages and in "
            "--daily-cycle-reservoirs), 'uniform' (one flow on every stage) "
            "or 'free'.  Unset: not written (the gtopt default, auto)"
        ),
    )
    parser.add_argument(
        "--typical-day-volume",
        dest="typical_day_volume",
        choices=("off", "auto", "last", "first_last", "none"),
        default="auto",
        help=(
            "Volume of the storages with a state variable inside a monthly "
            "stage, whose blocks are one typical day repeated over the "
            "month: 'off' = the blocks as one long sequence, as "
            "PLP (--legacy-profile cen); 'auto' (default) = the path of "
            "the typical day, volume limits on the first and the last day "
            "of a stage of up to 10 days (a PLP week), on the last day of a "
            "longer one, and on the stage ends only in a reservoir whose "
            "plant moves less than 1 %% of its useful volume in a day "
            "(El Toro, Laguna del Maule); 'last' = limits on the last day; "
            "'first_last' = limits on the first and the last day (a "
            "reservoir that starts full can get negative water values); "
            "'none' = limits on the stage start and end volumes only, as "
            "for blocks that are not chronological.  Writes "
            "Stage.period_hours = 24, model_options.periodic_storage and "
            "reservoir_periodic_bounds, or with 'auto' "
            "Reservoir.periodic_bounds with one name per stage"
        ),
    )
    parser.add_argument(
        "--typical-day-reservoir",
        dest="typical_day_reservoir",
        metavar="NAME=MODE",
        action="append",
        default=None,
        help=(
            "Reservoir.periodic_bounds of one reservoir: auto, last, "
            "first_last or none (repeatable; wins over --typical-day-volume, "
            "matched case-insensitively).  No effect with "
            "--typical-day-volume off or in --daily-cycle-reservoirs"
        ),
    )
    parser.add_argument(
        "--storage-cap-margin",
        dest="storage_cap_margin",
        type=float,
        default=None,
        metavar="HM3",
        help=(
            "options.model_options.storage_cap_margin [hm3], the margin over "
            "the volume cap of reservoirs and water rights inside a stage, so "
            "that a full storage has one water value.  Unset: 0.01 in cases "
            "with a Laja or Maule irrigation agreement, else not written "
            "(gtopt default 0); 0 = the exact caps, as PLP"
        ),
    )
    parser.add_argument(
        "--spillway-capacity",
        dest="spillway_capacity",
        choices=("source", "default", "none"),
        default="source",
        help=(
            "spillway_capacity written on every reservoir spill drain: "
            "'source' (default) = PLP VertMax when finite and > 0, else the "
            "cited table plp2gtopt/data/cl_spillway_capacity.csv, else the "
            "6000 m3/s filler (logged; not a legal or physical limit); "
            "'default' = that filler for every drain; "
            "'none' = only VertMax, else the C++ default (legacy). "
            "PLP's reservoir rebalse qrb has no upper bound (genpdreb.f). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--pehuenche-spill-route",
        dest="pehuenche_spill_route",
        choices=("direct", "plp"),
        default="direct",
        help=(
            "PEHUENCHE spill target: 'direct' (default) = the COLBUN junction "
            "(Melado -> Maule -> Colbun, owner decision 2026-12-06); 'plp' = "
            "PLP SerVer CMNTronco (can feed the Maule Norte canal plants). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--cipreses-outlet",
        dest="cipreses_outlet",
        choices=("river", "capped", "plp"),
        default="river",
        help=(
            "CIPRESES (Laguna La Invernada) non-turbine release: 'river' "
            "(default) = a cost-free controlled-release waterway to the "
            "river (PLP SerVer, B_C_Isla), capped at the sourced spillway "
            "capacity (CIPRESES 400 m3/s), and the drain becomes an overflow "
            "spillway (spills only when full); 'capped' = the same outlet "
            "capped at the cited capacity of "
            "plp2gtopt/data/cl_outlet_capacity.csv; 'plp' = the drain "
            "carries the release. (default: %(default)s)"
        ),
    )
    add_daily_cycle_argument(
        parser,
        "reservoirs that turbine their usable volume in less than one "
        "day: written with daily_cycle = true and no state between "
        "stages (no efin): every stage starts and ends with the PLP initial "
        "volume (eini).  Only when the stages are typical days "
        "(--typical-day-volume) or chronological; else they keep the volume "
        "state of PLP, with a large warning.  Their spill goes to their own "
        "river (PLP ser_ver) by overflow; 'none' keeps the volume state of every "
        "embalse, as PLP. (default: %(default)s)",
    )
    parser.add_argument(
        "--ralco-net-drawdown",
        dest="ralco_net_drawdown",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "emit the plpralco discharge limits with applies_to = "
            "net_drawdown (cap the stage-average net storage drawdown — "
            "turbine + spill net of inflows — as PLP's genpdralco.f, so "
            "spill cannot bypass the limit); --no-ralco-net-drawdown caps "
            "the turbine flow of each block only (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--flow-ramp",
        dest="flow_ramp",
        metavar="NAME:KEY=VAL,...",
        action="append",
        default=None,
        help=(
            "attach a hydro flow ramp (Turbine/Waterway flow_ramp) to the "
            "turbine (or waterway) NAME, e.g. "
            "'RALCO:ramp_up=40,ramp_down=25,daily_band=120'.  Keys: ramp_up, "
            "ramp_down [m3/s per h], daily_band, initial_flow [m3/s], soft, "
            "penalty [$/(m3/s h)], energy_factor [MW per m3/s].  Repeatable; "
            "applied on chronological stages only (default: none)"
        ),
    )
    parser.add_argument(
        "--disable-discharge-limit-for",
        dest="disable_discharge_limit_for",
        metavar="NAMES",
        action=ElementListAction,
        default=None,
        help=(
            "reservoir names (comma list, repeatable, globs) whose "
            "plpralco-derived "
            "ReservoirDischargeLimit constraint should NOT be emitted. "
            "Example: 'RALCO,RAPEL'. The discharge-limit row is currently a "
            "hard inequality with no slack; for cases where PLP relies on "
            "the soft `vrbp/vrbn` slacks on this row (which gtopt does not "
            "yet model) the gtopt LP can become spuriously infeasible at "
            "iter-0 of the SDDP cascade. Use this flag to skip the row for "
            "the offending reservoirs. (default: emit all)"
        ),
    )
    # ``--soft-min-flows`` is ON by default (uses the bundled
    # whitelist) because PLP-faithful runs need MACHICURA / PANGUE /
    # PILMAIQUEN / ABANICO / ANTUCO / PALMUCHO routed as FlowRight
    # discharge obligations to keep ``reservoir_efin >= eini`` rows
    # feasible at iter-0 of the SDDP cascade (same root cause as the
    # plp_case_2y aperture regression and the the full CEN PLP case (uninodal)
    # investigation).  Pass ``--no-soft-min-flows`` to opt out.
    #
    # The flag covers BOTH conversions:
    #   * generator pmin → FlowRight (whitelist-driven; flow = pmin/Rendi)
    #   * waterway fmin → FlowRight (auto-detected from
    #     ``Waterway/fmin.parquet``; flow = fmin in m³/s)
    # Both are minimum-flow obligations that, left as hard variable
    # bounds, can render an SDDP phase infeasible when the predecessor
    # trial leaves the upstream reservoir empty.  Routing them through
    # ``FlowRight.fail_cost`` slack converts the hard floor into a
    # priced soft constraint.
    #
    # The internal options key remains ``pmin_as_flowright`` for legacy
    # compatibility (config files, tests, programmatic callers).
    # ``--pmin-as-flowright`` / ``--no-pmin-as-flowright`` continue to
    # work as deprecated aliases of the new flag.
    _default_pmf = conf.get("soft_min_flows")
    if _default_pmf is None:
        _default_pmf = conf.get("pmin_as_flowright")  # legacy key fallback
    if _default_pmf is None:
        _default_pmf_value = ""  # use bundled CSV
    elif _default_pmf.lower() in ("false", "0", "no"):
        _default_pmf_value = None
    else:
        _default_pmf_value = _default_pmf
    pmf_group = parser.add_mutually_exclusive_group()
    pmf_group.add_argument(
        "--soft-min-flows",
        dest="pmin_as_flowright",
        metavar="PATH_OR_NAMES",
        nargs="?",
        const="",  # sentinel: flag passed without value -> use bundled CSV
        default=_default_pmf_value,
        help=(
            "Convert minimum-flow obligations into soft FlowRight "
            "rights.  Covers generator pmin (whitelist-driven; "
            "flow = pmin/Rendi) and waterway fmin (auto-detected from "
            "Waterway/fmin.parquet; flow = fmin m³/s).  The optional "
            "argument is either a CSV path (same schema as "
            "gtopt_expand/templates/pmin_as_flowright.csv) or a "
            "comma-separated list of central names; it filters the "
            "generator-pmin path only — the waterway-fmin path is "
            "all-or-nothing.  Without an argument, uses the bundled "
            "default whitelist (MACHICURA, PANGUE, PILMAIQUEN, ABANICO, "
            "ANTUCO, PALMUCHO).  ON by default; pass "
            "--no-soft-min-flows to disable both transforms."
        ),
    )
    pmf_group.add_argument(
        "--no-soft-min-flows",
        dest="pmin_as_flowright",
        action="store_const",
        const=None,
        help="disable the minimum-flow → FlowRight conversion.",
    )
    # Deprecated aliases — kept for backwards compatibility with existing
    # config files, scripts, and CI invocations.  Same semantics as the
    # ``--soft-min-flows`` form above (and the same internal options key
    # ``pmin_as_flowright``).
    pmf_group.add_argument(
        "--pmin-as-flowright",
        dest="pmin_as_flowright",
        metavar="PATH_OR_NAMES",
        nargs="?",
        const="",
        help="deprecated alias of --soft-min-flows.",
    )
    pmf_group.add_argument(
        "--no-pmin-as-flowright",
        dest="pmin_as_flowright",
        action="store_const",
        const=None,
        help="deprecated alias of --no-soft-min-flows.",
    )
    parser.add_argument(
        "--flow-right-fail-cost",
        dest="flow_right_fail_cost",
        type=float,
        metavar="COST",
        default=None,
        help=(
            "Override the FlowRight fail_cost in $/dam³ (PLP convention, "
            "the unit of plpmat.dat CCauFal).  When unset (default), the "
            "value is auto-resolved from plpmat.dat CCauFal.  Internally "
            "multiplied by FactTiempoH=3.6 (dam³ per m³/s·h) to convert to "
            "gtopt's $/(m³/s·h) per-block coefficient.  Use this flag to "
            "tune the FlowRight slack penalty empirically; e.g. CCauFal = "
            "7000 $/dam³ → 25200 $/(m³/s·h) internal."
        ),
    )


# ---------------------------------------------------------------------------
# 6. Reservoir / battery / variable-scale arguments
# ---------------------------------------------------------------------------


def add_reservoir_battery_arguments(
    parser: argparse.ArgumentParser, conf: dict[str, str]
) -> None:
    """Register reservoir-scale, battery-scale, variable-scales, soft-emin."""
    parser.add_argument(
        "--reservoir-scale-mode",
        dest="reservoir_scale_mode",
        choices=["plp", "auto"],
        default=conf.get("reservoir_scale_mode", "auto"),
        help=(
            "How to determine the reservoir energy_scale factor. "
            "'auto' (default): delegate to C++ auto_scale mode which computes "
            "energy_scale = pow(10, floor(log10(capacity))). "
            "'plp': compute from PLP FEscala field (= EmbFEsc / 1E6) "
            "and set explicit energy_scale per reservoir. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-fix",
        dest="seepage_fix",
        choices=["adjust", "raw"],
        default=conf.get("seepage_fix", "adjust"),
        help=(
            "Reservoir seepage segments (plpfilemb.dat) whose line is "
            "negative at their own start volume v0 (zero crossing above v0, "
            "'adjust' (default): move that segment's v0 up to "
            "its zero crossing, slope and constant kept, every other "
            "segment untouched (a WARNING per corrected segment). 'raw': "
            "PLP segments verbatim (--legacy-profile cen). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--pricing-nodes",
        dest="pricing_nodes",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "write the CEN pricing-node metadata (pure metadata, no LP "
            "effect): pricing_node_key (BARRA_TRANSF) on the buses the map "
            "names, pricing_node false on its auxiliary / fictitious / "
            "collector buses; every other bus stays a pricing node by "
            "default (default: enabled)"
        ),
    )
    parser.add_argument(
        "--pricing-node-map",
        dest="pricing_node_map",
        type=str,
        default=None,
        metavar="CSV",
        help=(
            "pricing-node map CSV (model_bus, pricing_node_key, status, "
            "...) instead of the bundled gtopt_shared/data/"
            "cen_pricing_nodes.csv"
        ),
    )
    parser.add_argument(
        "--coupler-mode",
        dest="coupler_mode",
        choices=["tie", "raw"],
        default=conf.get("coupler_mode", "tie"),
        help=(
            "Bus couplers and corridor aux-bus ties that PLP writes with a "
            "placeholder reactance (plpcnfli.dat X = 0.1 Ohm on the *_aux "
            "links): 'tie' (default) writes them as gtopt's explicit "
            "zero-impedance tie (reactance 0, lossless; ratings, uids and "
            "buses kept) — branches with |X|/V2 below gtopt's tie floor, or "
            "below 1/50 of their kV-class median with X/R < 3 "
            "(gtopt_shared.line_ties). 'raw': PLP values verbatim "
            "(--legacy-profile cen). (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-anchor",
        dest="seepage_anchor",
        choices=["floor", "emin"],
        default=conf.get("seepage_anchor", "floor"),
        help=(
            "Volume at which the first seepage segment is anchored at "
            "q = 0 (continuity with segment 2 kept): 'floor' (default) the "
            "LP's end-of-stage volume floor, emin under the "
            "strict_storage_emin = true that plp2gtopt writes (0 under "
            "--set model_options.strict_storage_emin=false), so the line "
            "is never negative where efin can go (no hidden volume floor); "
            "'emin': q(emin) = 0 (before 2026-12-06). "
            "--legacy-profile cen selects 'emin'. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-mode",
        dest="seepage_mode",
        choices=[
            "max_of_lines",
            "segment_at_start",
            "convex_hull",
            "exact_mip",
            "segment_at_start_hull",
        ],
        default=conf.get("seepage_mode"),
        help=(
            "model_options.seepage_mode for piecewise seepage. "
            "'convex_hull' (gtopt default): convex hull of the curve over "
            "the volume range (any curve shape, LP, SDDP-valid). "
            "'max_of_lines': q >= c_k + s_k*efin for every segment plus a "
            "chord cap. 'segment_at_start': PLP form, the segment selected "
            "at the start-of-stage volume (--legacy-profile cen). "
            "'exact_mip': the curve exactly, one binary per piece "
            "(monolithic only; never written by default). "
            "'segment_at_start_hull': PLP form on the first stage of each "
            "phase, convex_hull on the later stages of a phase. Unset: not "
            "written, gtopt's default (convex_hull) applies. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--production-factor-mode",
        dest="production_factor_mode",
        choices=["fixed", "iterative", "taylor", "stage_start"],
        default=conf.get("production_factor_mode"),
        help=(
            "model_options.production_factor_mode: volume the plpcenre.dat "
            "efficiency is evaluated at. 'iterative' (gtopt default): mean "
            "of the start and end volumes of the last solve. 'stage_start': "
            "PLP form, the volume the stage starts with (--legacy-profile "
            "cen). 'taylor': plane in the volume, with head value. 'fixed': "
            "the plant's constant efficiency. Unset: not written. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--cenpmax-check",
        dest="cenpmax_check",
        action=argparse.BooleanOptionalAction,
        default=conf_bool(conf, "cenpmax_check", False, "plp2gtopt"),
        help=(
            "optional diagnostic (off by default): compare each "
            "plpcenpmax.dat curve Pmax(V) with pf(V) * qmax (plpcenre "
            "production factor times PotMax / Rendi) and with the "
            "plpmance / base pmax per stage, at the curve breakpoints, "
            "emin, emax and the initial volume; writes "
            "<output>/cenpmax_check.csv and warns, at the end of the "
            "conversion, about every (central, stage) where Pmax(V) is "
            "the binding minimum (MW and %%)"
        ),
    )
    parser.add_argument(
        "--cenpmax-mode",
        dest="cenpmax_mode",
        choices=["off", "discharge_limit", "production_factor"],
        default=conf.get("cenpmax_mode", "off"),
        help=(
            "How plpcenpmax.dat volume-dependent Pmax(V) curves are used. "
            "'off' (default): ignored.  In PLP, plpcenpmax recovers both "
            "the pmax and the efficiency so that the pmax each plant sees "
            "is the one plpmance.dat defines; in gtopt the plant takes the "
            "plpmance / base pmax directly, so plpcenpmax is not needed.  "
            "'discharge_limit' "
            "(explicit only): turbine flow cap min(Pmax(V), pmax) / Rendi, one "
            "turbine ReservoirDischargeLimit per curve.  "
            "'production_factor' (legacy): the curve over PotMax / Rendi "
            "becomes the production factor, min-merged with plpcenre. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-auto-scope",
        dest="seepage_auto_scope",
        choices=["on", "off", "convex_hull"],
        default=conf.get("seepage_auto_scope", "on"),
        help=(
            "With --seepage-mode unset: 'on' (default) writes "
            "seepage_mode = segment_at_start scoped with "
            "seepage_mode_reservoirs to the reservoirs whose seepage curve "
            "is not convex (where max_of_lines would force seepage the PLP "
            "curve does not have); the others keep max_of_lines. 'off': "
            "max_of_lines everywhere (a WARNING per non-convex curve). "
            "'convex_hull': scope seepage_mode = convex_hull instead (chord "
            "below, curve above; fixed rows, so SDDP cuts stay valid; needs "
            "a gtopt with that mode). An explicit --seepage-mode and "
            "--legacy-profile cen win. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-hull-reservoirs",
        dest="seepage_hull_reservoirs",
        default=conf.get("seepage_hull_reservoirs", "CIPRESES"),
        help=(
            "Comma list of reservoirs whose seepage stays on gtopt's "
            "convex_hull form whatever --seepage-mode / --legacy-profile "
            "cen select ('none' = no exception, set by --legacy-profile "
            "cen).  CEN CIPRESES: the PLP segment frozen at the "
            "start-of-stage volume limits the volume to 19.75 hm3 when a "
            "stage starts below 13 hm3, unless the excess seepage can leave "
            "(--seepage-overflow). (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-overflow",
        dest="seepage_overflow",
        choices=["sink", "spill"],
        default=conf.get("seepage_overflow", "sink"),
        help=(
            "Seepage the receiving outlet cannot carry (the curve can force "
            "more than the outlet capacity, e.g. CIPRESES filtration above "
            "Ojos de Agua's 20.1 m3/s): 'sink' (default) adds a free drain "
            "on the seepage junction (the excess leaves the basin); 'spill' "
            "routes it, cost-free and with the same cap, to the reservoir's "
            "spill junction (CIPRESES: B_C_Isla), so it stays in the basin. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--seepage-orphan-target",
        dest="seepage_orphan_target",
        choices=["drain", "error"],
        default=conf.get("seepage_orphan_target", "drain"),
        help=(
            "plpfilemb.dat seepage whose receiving central has no gtopt "
            "junction (a central with no bus and no other hydro link; a "
            "run-of-river central with a bus gets its own junction): "
            "'drain' (default) routes it to a synthetic drain junction "
            "<reservoir>_filt_ocean with a WARNING (the water leaves the "
            "system, as at an ocean outlet); 'error' keeps the dangling "
            "waterway, which the output validator reports as CRITICAL. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--reservoir-energy-scale",
        dest="reservoir_energy_scale",
        metavar="NAME=SCALE",
        action=ElementValueAction,
        value_type=float,
        legacy_colon=True,
        default=None,
        help=(
            "Override reservoir energy scale for specific reservoirs: "
            "NAME=SCALE, repeatable or comma-separated, globs allowed "
            "(the old NAME:SCALE spelling is deprecated). "
            "Example: --reservoir-energy-scale RAPEL=500,COLBUN=15000. "
            "These explicit values override auto-calculated scales. "
            "Emitted as variable_scales entries in the options section. "
            "(default: not set — gtopt auto-scales from emax)"
        ),
    )
    parser.add_argument(
        "--auto-reservoir-energy-scale",
        dest="auto_reservoir_energy_scale",
        action=argparse.BooleanOptionalAction,
        default=False,
        help=(
            "Emit reservoir energy_scale as variable_scales entries computed "
            "from PLP FEscala / Escala fields. "
            "OFF by default — gtopt auto-scales reservoirs from emax. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--battery-energy-scale",
        dest="battery_energy_scale",
        metavar="NAME=SCALE",
        action=ElementValueAction,
        value_type=float,
        legacy_colon=True,
        default=None,
        help=(
            "Override battery energy scale for specific batteries: "
            "NAME=SCALE, repeatable or comma-separated, globs allowed "
            "(the old NAME:SCALE spelling is deprecated). "
            "Example: --battery-energy-scale BESS1=0.01,BESS2=100. "
            "These explicit values override auto-calculated scales. "
            "Emitted as variable_scales entries in the options section. "
            "(default: not set — gtopt auto-scales from emax)"
        ),
    )
    parser.add_argument(
        "--auto-battery-energy-scale",
        dest="auto_battery_energy_scale",
        action=argparse.BooleanOptionalAction,
        default=False,
        help=(
            "Emit battery energy_scale=0.01 as variable_scales entries. "
            "OFF by default — gtopt auto-scales from emax. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--clamp-battery-efficiency",
        dest="clamp_battery_efficiency",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "Clamp battery input_efficiency and output_efficiency values "
            "to a maximum of 1.0. Values above 1.0 are always warned about; "
            "this option controls whether they are also clamped in the output. "
            "Use --no-clamp-battery-efficiency to pass through raw values. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "-X",
        "--variable-scales-file",
        dest="variable_scales_file",
        type=Path,
        metavar="FILE",
        default=None,
        help=(
            "JSON file containing an array of VariableScale objects to merge "
            "into the variable_scales option. Each object must have: "
            "class_name, variable, uid, scale. "
            "File entries have LOWEST priority: auto-calculated and "
            "--reservoir-energy-scale/--battery-energy-scale values override them. "
            "(default: not set)"
        ),
    )
    parser.add_argument(
        "--variable-scales-template",
        action="store_true",
        default=False,
        help=(
            "print a JSON template of variable_scales entries computed from "
            "the PLP case (FEscala for reservoirs, 0.01 for batteries). "
            "The template includes _name and _fescala comment fields. "
            "Edit the output and pass it back via --variable-scales-file. "
            "Example workflow:\n"
            "  plp2gtopt -i plp_case --variable-scales-template > scales.json\n"
            "  # edit scales.json to adjust specific scales\n"
            "  plp2gtopt -i plp_case --variable-scales-file scales.json"
        ),
    )
    parser.add_argument(
        "--soft-emin-cost",
        dest="soft_emin_cost",
        type=float,
        metavar="COST",
        default=0.0,
        help=(
            "opt-in fallback penalty ($/dam³ like the file's EmbCostoH, "
            "written as $/hm³ × 1000; --vert-cost-cap is $/hm³) for "
            "plpminembh.dat soft minimum "
            "volume stages whose file cost is zero.  The file's own "
            "per-stage costs are always used when positive; a zero file "
            "cost means PLP's slack is free, so the stage is skipped "
            "unless this fallback is > 0; a negative value ignores "
            "plpminembh.dat (default: %(default)s — no penalty the "
            "source does not define)"
        ),
    )
    # ``--auto-water-fail-cost`` (default True since 2026-05-11): replace
    # the legacy vrebemb/CVert cascade and the ``2 × max(rebalse_cost)``
    # heuristic with a single principled formula derived from the case's
    # own demand-failure prices.  See ``plp2gtopt._water_value`` for the
    # formula and rationale.  When enabled, ``--vert-cost-cap`` becomes
    # obsolete (the new helper does not consult vrebemb cost); leave it
    # in place for backward compat but it has no effect on the
    # soft-storage / FlowRight pricing path.  Disable with
    # ``--no-auto-water-fail-cost`` to fall back to legacy paths.
    parser.add_argument(
        "--auto-water-fail-cost",
        dest="auto_water_fail_cost",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "auto-derive Reservoir.efin_cost / soft_emin_cost and "
            "FlowRight.fail_cost from the case's own demand-failure "
            "prices instead of vrebemb / CVert / hard-coded fallbacks.  "
            "When on, the anchor is max(falla.gcost) + 1 ($/MWh) so "
            "water obligations strictly dominate energy obligations in "
            "the LP objective.  Use --water-fail-cost to override the "
            "anchor by hand (e.g. 500 instead of the auto value).  Note: "
            "--vert-cost-cap becomes obsolete when this is on.  Pass "
            "--no-auto-water-fail-cost to disable. "
            "(default: %(default)s)"
        ),
    )
    # ``--water-fail-cost`` (manual override in $/MWh): when set, use
    # this value directly as the water-shortfall anchor and enable the
    # unified pricing pipeline (taking priority over
    # ``--auto-water-fail-cost``).  When ``None`` (default), the value
    # is auto-derived from ``max(falla.gcost) × (1 + losses) + 1`` if
    # ``--auto-water-fail-cost`` is on, else legacy paths are used.
    # Mirrors ``--demand-fail-cost``; intended for users who want
    # explicit control or to compare the auto-derived value against a
    # hand-tuned one.
    parser.add_argument(
        "--water-fail-cost",
        dest="water_fail_cost",
        type=float,
        metavar="$/MWh",
        default=None,
        help=(
            "manual override in $/MWh for the unified water-shortfall "
            "anchor.  When set, drives Reservoir.efin_cost / "
            "soft_emin_cost (path B) and FlowRight.fail_cost via "
            "lost_pf scaling.  Implicitly enables the new pipeline "
            "(takes priority over --auto-water-fail-cost). "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--embed-reservoir-constraints",
        dest="embed_reservoir_constraints",
        action=argparse.BooleanOptionalAction,
        default=False,
        help=(
            "embed seepage, discharge_limit, and production_factor arrays "
            "inside each reservoir definition instead of using system-level "
            "reservoir_seepage_array / reservoir_discharge_limit_array / "
            "reservoir_production_factor_array.  The embedded form requires "
            "expand_reservoir_constraints() at load time. "
            "(default: %(default)s)"
        ),
    )


# ---------------------------------------------------------------------------
# 6b. RoR-as-reservoirs equivalence arguments
# ---------------------------------------------------------------------------


def add_ror_arguments(parser: argparse.ArgumentParser, _conf: dict[str, str]) -> None:
    """Register ``--ror-as-reservoirs`` and ``--ror-as-reservoirs-file``.

    These options let a user promote selected ``pasada`` / ``serie`` PLP
    centrals to **daily-cycle reservoirs** (mirroring the ESS DCMod=2
    regulation-tank pattern).  The feature is strictly whitelist-gated:
    a central can only be promoted if its name appears in the CSV file
    passed via ``--ror-as-reservoirs-file`` (so we never invent a vmax).
    """
    parser.add_argument(
        "--ror-as-reservoirs",
        dest="ror_as_reservoirs",
        metavar="SELECTION",
        default=None,
        help=(
            "promote run-of-river (pasada/serie) centrals to daily-cycle "
            "reservoirs.  SELECTION is 'all', 'none', or a comma-separated "
            "list of central names (e.g. 'CentralA,CentralB').  Requires "
            "--ror-as-reservoirs-file; only centrals whose vmax is listed "
            "in that CSV are eligible.  (default: feature disabled)"
        ),
    )
    parser.add_argument(
        "--ror-as-reservoirs-file",
        dest="ror_as_reservoirs_file",
        type=Path,
        metavar="FILE",
        default=DEFAULT_ROR_RESERVOIRS_FILE,
        help=(
            "CSV file mapping central names to daily-cycle vmax [hm3]. "
            "Required columns: name, vmax_hm3.  Optional columns: "
            "enabled (true/false), comment.  Only centrals whose vmax "
            "is known should be listed here — this file is the sole "
            "source of truth for --ror-as-reservoirs.  See "
            "docs/templates/ror_equivalence.example.csv for the schema. "
            "(default: packaged template at gtopt_expand/templates/"
            "ror_equivalence.csv)"
        ),
    )
    parser.add_argument(
        "--ror-as-reservoirs-min-mwh",
        dest="ror_as_reservoirs_min_mwh",
        type=float,
        metavar="MWH",
        default=0.5,
        help=(
            "energy threshold of --ror-as-reservoirs: a pond is promoted "
            "only when its OWN energy E = vmax_hm3*1e6*pf/3600 >= MWH "
            "(pf = the whitelist production_factor, the definition gtopt "
            "uses).  The cascade energy (pf_chain = pf + the PLP efficiency "
            "of every generating serie central below it on the turbined "
            "path, up to the first embalse) is logged next to it, never "
            "used for the threshold.  (default: %(default)s)"
        ),
    )


# ---------------------------------------------------------------------------
# 7. Technology detection arguments
# ---------------------------------------------------------------------------


def add_tech_arguments(parser: argparse.ArgumentParser, _conf: dict[str, str]) -> None:
    """Register pasada-mode, tech-detect, tech-overrides, tech-list."""
    parser.add_argument(
        "--pasada-mode",
        dest="pasada_mode",
        choices=["auto", "hydro", "flow-turbine", "profile"],
        default="auto",
        help=(
            "how to model pasada (run-of-river) centrals: "
            "'auto' = per-central: solar/wind -> profile, hydro -> flow+turbine; "
            "'hydro' = full topology (junctions, waterways, turbines, flows); "
            "'flow-turbine' = all pasada as simplified flow + turbine; "
            "'profile' = all pasada as generator profiles. "
            "(default: %(default)s)"
        ),
    )
    # Backward compatibility aliases
    parser.add_argument(
        "--pasada-hydro",
        dest="pasada_mode",
        action="store_const",
        const="hydro",
        help=argparse.SUPPRESS,
    )
    parser.add_argument(
        "--no-pasada-hydro",
        dest="pasada_mode",
        action="store_const",
        const="profile",
        help=argparse.SUPPRESS,
    )
    parser.add_argument(
        "--tech-detect",
        dest="auto_detect_tech",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "auto-detect generator technology from central names. "
            "Refines PLP types (termica, pasada) into specific types "
            "(solar, wind, gas, coal, etc.) by scanning names for "
            "keywords (CEN suffix convention: ``_FV``→solar, "
            "``_EO``→wind, etc.).  Without this, many PLP renewables "
            "end up tagged ``type=thermal`` with HR=0 and no fuel, "
            "which breaks downstream emission attribution. "
            "(default: %(default)s — enabled by default since 2026-06)"
        ),
    )
    parser.add_argument(
        "--mance-split",
        dest="mance_split",
        choices=("off", "auto", "xlsm"),
        default="off",
        help=(
            "separate maintenance derates from plpmance.dat into "
            "Generator.outage_fraction (f = 1 - Pmax/Pnom) with pmax/pmin "
            "back at the nominal unit: 'auto' = heuristic on thermal "
            "centrals (stage-uniform Pmax < Pnom, entry/retirement zero "
            "runs excluded), 'xlsm' = same rule on the centrals listed in "
            "the PLP workbook's maintenance sheet (--mance-xlsm). Pair with "
            "model_options.outage_reserve_mode. (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--pmin-clamp",
        "--hydro-pmin",
        dest="pmin_clamp",
        choices=("clamp", "raw"),
        default="clamp",
        help=(
            "PLP Pmin is an always-on Generator.pmin (PLP has no unit "
            "commitment: hydro minimum downstream flow, thermal forced "
            "consumption).  'clamp' caps it per block at the available "
            "Pmax (plpmance maintenance, entry, retirement; Pmax 0 -> 0) "
            "for every central type and reports each clamped unit; 'raw' "
            "writes the PLP values unchanged. (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--thermal-pmin",
        dest="thermal_pmin",
        choices=("keep", "drop"),
        default="keep",
        help=(
            "Pmin of non-hydro (PLP 'termica') centrals: 'keep' writes it "
            "as PLP does (forced minimum, e.g. inflexible / take-or-pay "
            "gas); 'drop' (opt-in) omits the positive floor and reports "
            "each unit. Hydro Pmin is never dropped. (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--mance-xlsm",
        dest="mance_xlsm",
        metavar="FILE",
        type=Path,
        default=None,
        help=(
            "PLP input workbook (.xlsm) whose 'Mant.Mayor…' (or 'MantCEN') "
            "sheet lists the maintained centrals; used by --mance-split xlsm"
        ),
    )
    parser.add_argument(
        "--tech-overrides",
        dest="tech_overrides",
        metavar="NAME=TYPE|FILE",
        action="append",
        default=None,
        help=(
            "override generator technology types (repeatable): NAME=TYPE "
            "pairs, comma-separated, globs allowed (e.g. "
            "'SolarAlmeyda=solar,Canela=wind'; the old NAME:TYPE spelling "
            "is deprecated), or a path to a .json/.csv file with overrides. "
            "These take priority over auto-detection."
        ),
    )
    add_strict_names_argument(parser)
    parser.add_argument(
        "--tech-list",
        action="store_true",
        default=False,
        help="list known technology types and exit",
    )


# ---------------------------------------------------------------------------
# 8. General / miscellaneous arguments
# ---------------------------------------------------------------------------


def add_general_arguments(
    parser: argparse.ArgumentParser, conf: dict[str, str]
) -> None:
    """Register name, discount-rate, management-factor, logging, misc flags."""
    parser.add_argument(
        "-n",
        "--name",
        dest="name",
        metavar="NAME",
        default=None,
        help=(
            "name for the system in the output JSON "
            "(default: basename of the output JSON file)"
        ),
    )
    parser.add_argument(
        "--case-version",
        "--sys-version",  # deprecated alias — too easily confused with
        # the global --version flag (which prints the tool's version).
        dest="sys_version",
        metavar="VERSION",
        default="",
        help=(
            "version string for the planning case stored in the output JSON "
            "(--sys-version is kept as a deprecated alias) (default: empty)"
        ),
    )
    parser.add_argument(
        "-d",
        "--discount-rate",
        dest="discount_rate",
        type=float,
        metavar="RATE",
        default=conf_number(conf, "discount_rate", 0.0, float, "plp2gtopt"),
        help="annual discount rate, e.g. 0.10 for 10%% (default: %(default)s)",
    )
    parser.add_argument(
        "-m",
        "--management-factor",
        dest="management_factor",
        type=float,
        metavar="FACTOR",
        default=0.0,
        help=(
            "demand management fraction in [0, 1) — final demand is "
            "scaled by (1 - factor); 0.05 ≈ 5%% demand reduction.  The "
            "managed share becomes Demand.emin with emin_mode 'lman' (PLP's "
            "extra stage load) (default: %(default)s)"
        ),
    )
    add_log_level_argument(parser)
    parser.add_argument(
        "--log-file",
        "--log",  # backward-compat alias; the bare `--log` was confusing
        # because it sounded like `--log-level`.
        dest="log_file",
        metavar="FILE",
        default=None,
        help=(
            "write detailed DEBUG-level log to FILE; auto-redirects to "
            "<output_dir>/logs/conversion.log when omitted "
            "(--log is kept as a deprecated alias for --log-file)"
        ),
    )
    parser.add_argument(
        "--info",
        dest="show_info",
        action="store_true",
        default=False,
        help=(
            "display a summary of the PLP case (buses, generators, stages, "
            "available hydrology classes, simulation-to-hydrology mapping from "
            "plpidsim.dat, aperture structure from plpidap2.dat) and exit. "
            "Use this to discover which -y / -a values to pass. "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--validate",
        action="store_true",
        default=False,
        help=(
            "parse all PLP files and report element counts and any errors, "
            "without writing any output files; exits with code 0 if valid, "
            "1 if errors are found"
        ),
    )
    parser.add_argument(
        "--emin-step",
        dest="emin_step",
        choices=("stage_end", "every_block"),
        default="stage_end",
        help=(
            "how a plpmanem.dat minimum volume that steps UP between two "
            "stages enters Reservoir.emin: stage_end = only the last block "
            "of the new stage gets the higher minimum, the other blocks "
            "keep the previous one (PLP checks the minimum at the end of "
            "the stage); every_block = every block of the new stage "
            "(the converter before 2026-12-21).  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--expand-water-rights",
        dest="expand_water_rights",
        action=argparse.BooleanOptionalAction,
        default=False,
        help=(
            "run the gtopt_expand laja|maule Stage-2 transforms from "
            "plplajam.dat / plpmaulen.dat (opt-in).  When set, each "
            "agreement is written as a self-contained file pair next to "
            "planning.json: <tag>_water_rights.json (its FlowRight / "
            "VolumeRight elements, a system fragment the main JSON names "
            "in system.system_files) and <tag>.pampl (its rules); the "
            "main JSON keeps only the physical system.  "
            "Parser-side *_dat.json intermediates are NOT written to "
            "disk (never shipped).  Fully independent of --expand-lng "
            "and --ror-as-reservoirs; the latter is complementary "
            "because promoting MACHICURA lets the Maule agreement pick "
            "its richer embalse template variant.  A no-op when the PLP "
            "case has no plplajam.dat / plpmaulen.dat. (default: "
            "%(default)s)"
        ),
    )
    parser.add_argument(
        "--cascade-exclude-agreements",
        dest="cascade_exclude_agreements",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "with --method cascade / cascade-reduced and "
            "--expand-water-rights: give the uninodal cascade levels "
            "(use_single_bus, e.g. warm-up and uninodal; never the last "
            "level) an exclude_files list with the agreement file pairs "
            "the case emits (laja_water_rights.json, laja.pampl, "
            "maule_water_rights.json, maule.pampl), so they solve without "
            "the irrigation agreements; the network levels keep them.  "
            "--no-cascade-exclude-agreements keeps the agreements on every "
            "level.  (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--maule-agreements",
        dest="maule_agreements",
        metavar="FILE",
        default=None,
        help=(
            "JSON file with the Maule 2025 agreements that run alongside "
            "the 1947 Convenio + Res. 105 (the Colbun-Pehuenche-JVRM "
            "savings/return account, Volumen Pehuenche, deficit caps, "
            "Colbun 422.3 m target; the DOH-Enel upper-portion seasonal "
            "agreement).  Needs --expand-water-rights.  Off when not "
            "given.  Format: docs/irrigation/analysis/"
            "maule_savings_2025_design.md section 6"
        ),
    )
    parser.add_argument(
        "--maule-savings-agreement",
        dest="maule_savings_agreement",
        choices=("a2025", "off"),
        default=None,
        help=(
            "2025-2035 Acuerdo de Ahorro y Devolucion JVRM - Pehuenche - "
            "Colbun (savings account, return, s4.b deficit caps, Volumen "
            "Pehuenche): a2025 | off.  Unset: the irrigation_model item "
            "maule_savings decides (agreement: on, plp: off); "
            "--legacy-profile cen sets off.  An explicit value always "
            "wins.  With a2025 and no --maule-agreements file the "
            "built-in agreement data are used "
            "(gtopt_expand/templates/maule_agreements_2025.json)"
        ),
    )
    parser.add_argument(
        "--irrigation-couplings",
        dest="irrigation_couplings",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "enable the physical couplings of the irrigation agreements "
            "(partition/district anchors, ledger linkage, attribution "
            "cap, netted targets).  --no-irrigation-couplings reverts "
            "the Laja/Maule expansion to the legacy uncoupled shape; the "
            "granular enable_* keys in the canonical laja.json / "
            "maule.json give per-feature control"
        ),
    )
    parser.add_argument(
        "--pin-agreement-costs",
        dest="pin_agreement_costs",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "keep the Laja/Maule agreement costs at their PLP values "
            "(plplajam.dat / plpmaulen.dat: irrigation deficit and "
            "non-served costs, per-district factors).  "
            "--no-pin-agreement-costs lets the --auto-water-fail-cost "
            "resolver replace them with cascade-derived values "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--irrigation-model",
        dest="irrigation_model",
        choices=("agreement", "plp", "legacy"),
        default=conf.get("irrigation_model"),
        help=(
            "variant of every Laja / Maule agreement mechanism whose PLP "
            "form differs from the agreement text: 'agreement' (default, "
            "the form closest to the agreement texts) or 'plp' (alias "
            "'legacy': the PLP CEN65 form; --legacy-profile cen selects "
            "it).  Also read from [plp2gtopt] irrigation_model.  Per-item "
            "overrides: --irrigation-option.  Difference table: "
            "docs/irrigation-agreements.md section 10.6"
        ),
    )
    parser.add_argument(
        "--irrigation-sign-form",
        dest="irrigation_sign_form",
        choices=("balance_cost", "legacy"),
        default=conf.get("irrigation_sign_form"),
        help=(
            "sign form of the Laja / Maule agreement states and costs: "
            "'balance_cost' (every state a remaining balance with the sign "
            "of a reservoir, every objective term a cost: the Laja "
            "anticipado counter becomes the remaining allowance, unused "
            "rights are always forfeitable, the Maule irrigation rewards "
            "become shortfall costs whose constant is written to "
            "<artifact>_sign_form.json) or 'legacy' (the earlier form).  "
            "Unset: balance_cost when --method is a cascade, else legacy.  "
            "Also read from [plp2gtopt] irrigation_sign_form"
        ),
    )
    parser.add_argument(
        "--irrigation-option",
        dest="irrigation_option",
        action="append",
        metavar="ITEM=VALUE",
        type=_irrigation_option,
        default=_conf_irrigation_options(conf),
        help=(
            "override one irrigation-agreement item (repeatable); wins "
            "over --irrigation-model.  Also read from [plp2gtopt] "
            "irrigation_options = ITEM=VALUE[,ITEM=VALUE...].  Items: "
            + irrigation_help_text()
        ),
    )
    parser.add_argument(
        "--expand-lng",
        dest="expand_lng",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "run the gtopt_expand lng Stage-2 transform from "
            "plpcnfgnl.dat: the resulting LngTerminal entities are "
            "merged into planning.json.  Fully independent of "
            "--expand-water-rights and --ror-as-reservoirs.  A no-op "
            "when the PLP case has no plpcnfgnl.dat. (default: "
            "%(default)s)"
        ),
    )
    parser.add_argument(
        "--expand-ror",
        dest="expand_ror",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "also emit ror_promoted.json (the gtopt_expand ror audit "
            "artifact) listing every central promoted by "
            "--ror-as-reservoirs.  Independent of --expand-water-rights "
            "and --expand-lng, but complementary to the former: when "
            "MACHICURA is among the promoted RoRs, the Maule agreement "
            "picks its richer embalse template variant instead of the "
            "default pasada.  Has no effect when --ror-as-reservoirs "
            "is disabled. (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--pumped-storage",
        dest="pumped_storage_files",
        type=Path,
        action="append",
        metavar="FILE",
        default=None,
        help=(
            "run the ``gtopt_expand pumped_storage`` transform for each "
            "FILE: emit a reversible pumped-storage unit (Turbine + Pump "
            "between an upper and a lower reservoir).  May be repeated "
            "to expand several units in one run.  Each FILE is a "
            "canonical config JSON (name/vmin/vmax/PFs/pump_factor — "
            "see --pumped-storage-template).  ``vmin`` / ``vmax`` at 0 "
            "or absent fall back to the upper reservoir's ``emin`` / "
            "``emax`` in plpcnfce.dat.  The unit name defaults to the "
            "filename stem (e.g. ``hb_maule.json`` → ``hb_maule``).  "
            "Writes one ``{name}.json`` per unit and merges the "
            "entities into the planning JSON.  Requires each unit's "
            "``lower_reservoir`` to be a reservoir — real embalse or "
            "RoR-promoted via --ror-as-reservoirs. (default: disabled)"
        ),
    )
    parser.add_argument(
        "--pumped-storage-template",
        action="store_true",
        default=False,
        help=(
            "print a JSON template of pumped-storage parameters to "
            "stdout, populated with HB Maule reference values "
            "(pump.pdf §4).  Edit the output and pass it back via "
            "--pumped-storage.  Example workflow:\n"
            "  plp2gtopt --pumped-storage-template > hb_maule.json\n"
            "  # edit hb_maule.json to tune specific values\n"
            "  plp2gtopt -i plp_case --pumped-storage hb_maule.json"
        ),
    )
    parser.add_argument(
        "--check",
        dest="run_check",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "run post-conversion validation via gtopt_check_json: prints "
            "system statistics, a PLP-vs-gtopt element comparison, and "
            "basic consistency checks. Use --no-check to disable. "
            "(default: enabled)"
        ),
    )
    add_color_argument(parser)
    parser.add_argument(
        "--init-config",
        action="store_true",
        default=False,
        help="initialize [plp2gtopt] section in ~/.gtopt.conf with defaults",
    )
    add_version_argument(parser)
