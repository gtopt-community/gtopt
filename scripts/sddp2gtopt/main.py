#!/usr/bin/env python3
"""CLI entry-point for ``sddp2gtopt``.

Mirrors :mod:`plp2gtopt.main` where it makes sense, dropping
PLP-specific flags (``--plp-legacy``, ``--pmin-as-flowright``,
``--reservoir-energy-scale``, …). v0 wires only ``--info`` and
``--validate``; the conversion path is stubbed in
:func:`sddp2gtopt.sddp2gtopt.convert_sddp_case` and will land in P1.
"""

from __future__ import annotations

import argparse
import logging
import sys
from pathlib import Path

from gtopt_config import add_color_argument
from gtopt_shared.case_csv import add_compress_csv_argument
from gtopt_shared.case_csv import configure as configure_compress_csv
from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_demand_tier_segments_argument,
    add_legacy_profile_argument,
    add_spill_om_cost_argument,
    apply_legacy_profile,
)
from gtopt_shared.cli_signals import (
    install_termination_handlers,
)
from gtopt_shared.line_ties import COUPLER_MODES, DEFAULT_COUPLER_MODE
from gtopt_shared.cli_signals import (
    signal_handler as _signal_handler,  # noqa: F401  re-export for back-compat / tests
)
from gtopt_shared.operator import add_operator_argument, select_operator
from gtopt_shared.results_writer import (
    RESULTS_AUTO,
    add_results_arguments,
    load_planning,
    report_import,
    results_output_dir,
)
from gtopt_shared.sanity_report import add_sanity_report_argument
from gtopt_shared.source_versions import add_source_version_argument
from gtopt_shared.check_options import parse_args_checked

from .info_display import display_sddp_info
from .sddp_case_writer import APERTURE_ORDERS, DEFAULT_APERTURE_ORDER
from .sddp2gtopt import _resolve_output_paths, convert_sddp_case, validate_sddp_case
from .source_version import SOURCE_FORMAT

#: ``--legacy-profile`` toggle sets.  The default (no profile) is the clean
#: gtopt formulation: reservoir spillways to the sink, spilled water free.
#: ``coes`` replicates the COES PSR SDDP model (PSR conventions): no
#: separate spillway (every spill inside the total outflow, Methodology
#: Manual eq. 4.5) and every spill path priced at the ``sddp.dat`` spill
#: penalty.
SDDP_LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "coes": (
        LegacyToggle(
            "spillway",
            False,
            "no separate spillway: every spill counts in the total outflow",
            ("--spillway", "--no-spillway"),
        ),
        LegacyToggle(
            "spill_cost",
            "psr",
            "spill waterways and drains priced at the sddp.dat spill penalty",
            ("--spill-cost",),
        ),
    ),
}

__version__ = "0.1.0"


_DESCRIPTION = """\
Convert a PSR SDDP / NCP case directory to gtopt JSON format.

Auto-detects two input front-ends: the typed ``psrclasses.json``
snapshot the SDDP GUI writes, OR the raw fixed-format ``.dat`` collection
real PSR SDDP / NCP deployments ship (``sddp.dat`` + ``sistem``/
``ccombu``/``ctermi``/``chidro``/``cpde`` files; e.g. the Guatemalan AMM
cases).  The ``.dat`` path carries real fuel/thermal costs, so the
converted dispatch follows the PSR merit order.

``--info`` displays a case summary, ``--validate`` runs a light sanity
check, and ``-i / --input-dir`` + ``-o / --output-dir`` invoke the full
conversion (single-bus 1-scenario planning; richer network / reservoir
topology is on the roadmap — see DESIGN.md).
"""

_EPILOG = """\
Examples:
  sddp2gtopt --info  case0            Show a summary of the case
  sddp2gtopt --validate case0         Light schema sanity check
  sddp2gtopt -i case0 -o gtopt_case0  Convert to gtopt JSON
"""


# ``_signal_handler`` is re-exported from gtopt_shared.cli_signals at the
# top of this module (see the import block).  Existing test scaffolding
# that imports ``sddp2gtopt.main._signal_handler`` continues to work.


def make_parser() -> argparse.ArgumentParser:
    """Build the argparse parser for ``sddp2gtopt``."""
    parser = argparse.ArgumentParser(
        prog="sddp2gtopt",
        description=_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=_EPILOG,
    )
    parser.add_argument(
        "positional_input",
        nargs="?",
        type=Path,
        default=None,
        help="SDDP case directory (alternative to -i)",
    )
    parser.add_argument(
        "-i",
        "--input-dir",
        type=Path,
        default=None,
        help="SDDP case directory containing psrclasses.json",
    )
    parser.add_argument(
        "-o",
        "--output-dir",
        type=Path,
        default=None,
        help="output directory for the GTOpt planning JSON",
    )
    parser.add_argument(
        "--hydro-cost",
        type=float,
        default=0.0,
        help="uniform hydro opportunity cost [$/MWh] (water-value stand-in; "
        "default 0 = free hydro). Set near the PSR system marginal to match LMPs.",
    )
    parser.add_argument(
        "--import-limit",
        type=float,
        default=None,
        help="cap [MW] on aggregate interconnection import (Mexico/import-fuel "
        "generators) — the physical tie limit (GUA↔MEX ≈ 200); stops the $0 "
        "import fuels flooding the dispatch (.dat path only).",
    )
    parser.add_argument(
        "--blocks-per-stage",
        type=int,
        default=0,
        help="hourly blocks grouped into each GTOpt stage on the multi-bus .dat "
        "path.  Default 0 = single stage: a one-week NCP dispatch is "
        "deterministic and solves monolithic (like the plexos cases).  A "
        "positive divisor of the horizon (e.g. 24 = daily) splits it into ≥ 2 "
        "stages so the case runs SDDP / cascade — for genuine multi-week "
        "horizons.",
    )
    parser.add_argument(
        "--num-scenarios",
        type=int,
        default=None,
        help="SDDP block studies: keep only the first N historical inflow "
        "series as scenarios (default: all NUMERO DE SERIES); with "
        "--inflow-mode historical, replay N consecutive historical years, "
        "even more than NUMERO DE SERIES.",
    )
    parser.add_argument(
        "--network",
        choices=("auto", "on", "off"),
        default="auto",
        help="SDDP block studies: 'auto' follows sddp.dat REPRESENTACION DE "
        "LA RED (0 = uninodal: one bus, no lines); 'on' keeps the dbus/dcirc "
        "network regardless (former behaviour); 'off' always collapses it "
        "(default: auto).",
    )
    parser.add_argument(
        "--inflow-mode",
        choices=("auto", "psr", "historical"),
        default="auto",
        help="SDDP block studies: 'historical' replays NUMERO DE SERIES "
        "historical years of hinflw.dat (cyclic record, missing -99 months "
        "= station monthly mean) whatever CAUDALES says; 'psr' replays "
        "only for CAUDALES 2 and builds 1 scenario otherwise (former "
        "behaviour); 'auto' = historical for CAUDALES 1 (synthetic PAR(p), "
        "not generated by gtopt), else psr (default: auto).",
    )
    parser.add_argument(
        "--sum-circuits",
        choices=("on", "off"),
        default="on",
        help="SDDP block studies, network runs: model the csumcirc/msumcirc "
        "sum-of-circuit-flow limits (transmission cuts between areas) as "
        "range user constraints; 'off' drops them (former behaviour) "
        "(default: on).",
    )
    parser.add_argument(
        "--open-circuits",
        choices=("on", "off"),
        default="on",
        help="SDDP block studies: an mcirc record with the 99999.99999 R/X "
        "sentinel switches the circuit out, so it is inactive while open "
        "('on'); 'off' keeps it as a line with the base reactance and a 1 MW "
        "rating (former behaviour) (default: on).",
    )
    parser.add_argument(
        "--irrigation-mode",
        choices=("hard", "soft"),
        default="hard",
        help="SDDP block studies: irrigation (riegme) and minimum total outflow "
        "(mntome) as binding rules with no slack, after a deliverability screen "
        "that caps each stage at the water that can reach the plant (natural "
        "inflow incl. upstream turbined/spilled water and storage), the cuts "
        "listed in the conversion notes ('hard'); 'soft' prices their "
        "violation (the .dat penalty, else the PSR priority-irrigation default "
        "1.1 x deficit cost x downstream production coefficients), for "
        "comparison (default: hard).",
    )
    parser.add_argument(
        "--qmin",
        choices=("soft", "hard", "off"),
        default="soft",
        help="Minimum turbined flow (chidro QMin, PSR 'caudal turbinable "
        "minimo' / min_turbine) as a floor on the turbine flow, capped at the "
        "turbine capacity and the generator's available power.  'soft' (PSR "
        "semantics, SDDP Manual sec. 3.3.3) prices its violation (the .dat "
        "penalty, else 1.1 x deficit cost x accumulated production factor) "
        "whatever --irrigation-mode is, and keeps it out of the hard "
        "deliverability screen; 'hard' imposes it as a binding rule after the "
        "cascade-aware deliverability screen; 'off' ignores QMin "
        "(default: soft).",
    )
    parser.add_argument(
        "--inflow-history-from",
        default=None,
        metavar="CASE_DIR",
        help="SDDP block studies: take the inflow history from the hinflw.dat "
        "of another PSR case of the same system (e.g. the long monthly UPME "
        "base), stations matched by PSR code (checked against the chidro "
        "plant names; unmapped stations are warned and keep their own mean "
        "shape).  Scenarios = historical years (--num-scenarios N, default "
        "all, ending the year before ANO COND. INIC. HIDRO).  In a weekly "
        "study each month is split into weeks with the station's weekly shape "
        "from the study's own hinflw_w.dat, scaled to the historical month.",
    )
    parser.add_argument(
        "--additional-years",
        default="auto",
        metavar="auto|N",
        help="SDDP block studies: buffer years appended to the horizon so the "
        "stored water keeps a value at the end of the study; each repeats the "
        "last study year (durations, demand, plant/line data, profiles; the "
        "inflow series run on into the next historical years) and its stages "
        "are named '<label>-buffer' so reports can "
        "drop them.  'auto' = NUMERO DE ANOS ADICIONAL of sddp.dat, N >= 0 "
        "overrides it, 0 = none (default: auto).",
    )
    parser.add_argument(
        "--water-values-from",
        default=None,
        metavar="XLSX",
        help="SDDP block studies: XM long-term SDDP results workbook (sheet "
        "'VALOR MARGINAL AGUA', optional 'Evo Embalses') whose per-reservoir "
        "water values become a single boundary cut on the reservoir end "
        "volumes (FutureCost boundary_cuts.csv), linearised at XM's mean "
        "end volume of the month.  Read with openpyxl data_only, macros never "
        "run (default: none, no boundary cut).",
    )
    parser.add_argument(
        "--water-values-month",
        default=None,
        metavar="YYYY-MM",
        help="month of --water-values-from to use (default: the month in "
        "which the converted horizon ends, buffer years included).",
    )
    parser.add_argument(
        "--water-values-units",
        choices=("usd_mwh", "kusd_hm3"),
        default="usd_mwh",
        help="units of the --water-values-from values: 'usd_mwh' = "
        "energy-equivalent water value, converted to USD/hm3 with each "
        "reservoir's cumulative downstream production factor x 1e6/3600 "
        "MWh/hm3 per MW/(m3/s) (XM's 'kUSD/hm3' label notwithstanding, the "
        "values are the same for every head and track the marginal cost); "
        "'kusd_hm3' takes the label literally, x 1000 (default: usd_mwh).",
    )
    parser.add_argument(
        "--unbused-plants",
        choices=("nearest", "system", "drop"),
        default="nearest",
        help="SDDP block studies: plants that dbus does not connect to a bus "
        "(UPME expansion candidates).  Uninodal: nearest/system put them on "
        "the system bus.  Network: 'nearest' maps each through "
        "--bus-map-case, then --bus-map-file, then the system main bus "
        "(WARNING); 'system' = system main bus for all; 'drop' = former "
        "behaviour.  Every placement is listed (default: nearest).",
    )
    parser.add_argument(
        "--bus-map-case",
        default=None,
        help="SDDP block studies, network: another PSR case (e.g. the XM "
        "operating base) whose dbus gives the bus of a plant of the same "
        "name (--unbused-plants nearest).",
    )
    parser.add_argument(
        "--bus-map-file",
        default=None,
        help="SDDP block studies, network: CSV 'plant,bus' (bus name, or "
        "'area:<AREA NAME>' = main bus of that darea area) for plants "
        "missing from dbus (--unbused-plants nearest).",
    )
    parser.add_argument(
        "--bus-load-factors",
        choices=("cumulative", "snapshot"),
        default="cumulative",
        help="SDDP block studies, dbf bus load factors: 'cumulative' = dated "
        "records modify only the buses they list (PSR semantics); "
        "'snapshot' = only the latest dated block is used (former "
        "behaviour) (default: cumulative).",
    )
    parser.add_argument(
        "--hydro-first-year",
        type=int,
        default=None,
        help="SDDP block studies, historical inflow mode: first historical "
        "year replayed (default: the latest N usable years before the "
        "initial hydrological condition).",
    )
    parser.add_argument(
        "--method",
        choices=("sddp", "monolithic", "cascade"),
        default="sddp",
        help="SDDP block studies: gtopt planning method written to the JSON "
        "(default: sddp; one phase per stage, one scene per scenario).",
    )
    parser.add_argument(
        "--coupler-mode",
        choices=COUPLER_MODES,
        default=DEFAULT_COUPLER_MODE,
        help="block studies: bus couplers / bus sections with a placeholder "
        "reactance (|X|/V2 below gtopt's tie floor, or below 1/50 of their "
        "kV-class median with X/R < 3): 'tie' (default) writes them as gtopt's "
        "explicit zero-impedance tie (reactance 0, lossless; ratings kept), "
        "'raw' keeps the source reactance (gtopt_shared.line_ties).",
    )
    # ``--deficit-segments`` (default ``first``): sddp.dat "Costo Deficit"
    # curve → one demand priced at the first segment, or (``all``) one
    # ``<demand>_deficit<k>`` sibling per segment.  Same split as
    # plp2gtopt's ``--falla-segments`` (gtopt_shared/demand_tiers.py).
    add_demand_tier_segments_argument(parser, dialect="sddp")
    parser.add_argument(
        "--legacy-auto-penalty",
        action="store_true",
        help="SDDP block studies: old handling of PSR automatic penalties "
        "(Penal: -1): drop the vminme minimum-volume rows and keep mntome "
        "minimum outflows hard.  Default: price them at the PSR automatic "
        "penalty, 1.1 x deficit cost x sum of downstream production factors.",
    )
    parser.add_argument(
        "--max-outflow",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="SDDP block studies: model mxtome (maximum total outflow = "
        "turbined + spilled) as a soft cap priced at its Penal (default: on; "
        "--no-max-outflow skips it).",
    )
    parser.add_argument(
        "--spillway",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="SDDP block studies: give every reservoir an uncapped overflow "
        "waterway vt_<plant>, separate from the controlled release, so the "
        "mntome/mxtome total-outflow limits bind only turbined + gated "
        "spill (default: on; --no-spillway = PSR eq. 4.5, every spill "
        "inside the total outflow).",
    )
    parser.add_argument(
        "--spill-destination",
        choices=("sink", "downstream"),
        default="sink",
        help="SDDP block studies: where the spillway water goes: 'sink' "
        "(default) leaves the system, never usable downstream; 'downstream' "
        "to the plant's VAA (PSR spill target), for comparison.  Applies to "
        "reservoirs; ponds (--spill-pond-below) always keep the river.",
    )
    parser.add_argument(
        "--spill-pond-below",
        type=float,
        default=5.0,
        metavar="HM3",
        help="SDDP block studies: plants whose usable storage VMax - VMin [hm3] "
        "is below this "
        "are run-of-river intake ponds: their spill stays the river (to the "
        "VAA plant) and they get no spillway; larger ones are reservoirs "
        "whose spill follows --spill-destination (default: 5).",
    )
    parser.add_argument(
        "--spillway-capacity",
        choices=("source", "default", "none"),
        default="source",
        help="SDDP block studies: spillway vt_ capacity (fmax): 'source' = the "
        "published capacity of the dam (sddp2gtopt/data/*_spillway_capacity.csv, "
        "cited) else --spillway-default-capacity; 'default' = the default for "
        "every reservoir; 'none' = uncapped (default: source).",
    )
    parser.add_argument(
        "--spillway-default-capacity",
        type=float,
        default=6000.0,
        metavar="M3S",
        help="SDDP block studies: spillway capacity [m3/s] of a reservoir with "
        "no published value (default: 6000, Chile's legal reference; flagged "
        "in the log).",
    )
    parser.add_argument(
        "--spill-cost",
        choices=("none", "psr"),
        default="none",
        help="SDDP block studies: price of spilled water (spillways, PSR "
        "spill waterways, junction drains): 'none' (default) = free; 'psr' "
        "= the sddp.dat spill penalty, for comparison.",
    )
    parser.add_argument(
        "--aperture-order",
        choices=APERTURE_ORDERS,
        default=DEFAULT_APERTURE_ORDER,
        help="SDDP block studies: order of each phase's backward apertures "
        "(Phase.apertures): 'wettest' (default) = by the stage's inflow "
        "energy, wettest first, as plp2gtopt does, so num_apertures = N keeps "
        "the N wettest hydrologies; 'stratified' = dry-to-wet spread (median "
        "first); 'uid' = no per-phase list (scenario order).",
    )
    # Reservoir-gate spill O&M tie-break (model_options.spill_om_cost),
    # added on top of any --spill-cost psr price.
    add_spill_om_cost_argument(parser)
    add_legacy_profile_argument(
        parser,
        profiles=SDDP_LEGACY_PROFILES,
        alias=None,
        alias_dest=None,
    )
    parser.add_argument(
        "-l",
        "--log-level",
        default="INFO",
        choices=("DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"),
        help="logging level (default: INFO)",
    )
    parser.add_argument(
        "--info",
        dest="show_info",
        action="store_true",
        help="show a summary of the case and exit",
    )
    parser.add_argument(
        "--validate",
        action="store_true",
        help="run schema sanity checks and exit (0 = ok)",
    )
    add_color_argument(parser)
    parser.add_argument(
        "-V",
        "--version",
        action="version",
        version=f"%(prog)s {__version__}",
    )
    add_source_version_argument(parser, SOURCE_FORMAT)
    add_operator_argument(parser)
    add_sanity_report_argument(parser)
    add_results_arguments(
        parser,
        source="SDDP",
        what="the directory of the PSR graf CSV files gerter.csv, gerhid.csv, "
        "gergnd.csv, gerbat.csv, cmgbus.csv, demxba.csv, defbus.csv, cirflw.csv, "
        "qturbi.csv, qverti.csv, volfin.csv, valagu.csv",
        auto="the input directory",
    )
    return parser


def _import_results(args: argparse.Namespace, input_dir: Path) -> int:
    """``--results``: import PSR result files next to the converted case."""
    from .results_import import import_sddp_results  # noqa: PLC0415

    src = input_dir if args.results == RESULTS_AUTO else Path(args.results)
    out_dir, case_json, _name = _resolve_output_paths(
        input_dir, args.output_dir, None, None
    )
    out = results_output_dir(out_dir, "sddp", args.results_output)
    try:
        res = import_sddp_results(src, load_planning(case_json), out, out_dir)
    except (FileNotFoundError, ValueError) as exc:
        print(f"error: --results: {exc}", file=sys.stderr)
        return 1
    report_import(res, out)
    return 0


def _resolve_input_dir(args: argparse.Namespace) -> Path | None:
    """Pick ``-i`` over the positional argument; ``None`` if neither set."""
    if args.input_dir is not None:
        return Path(args.input_dir)
    if args.positional_input is not None:
        return Path(args.positional_input)
    return None


def main(argv: list[str] | None = None) -> None:
    """Parse arguments and dispatch to the right action."""
    install_termination_handlers()

    parser = make_parser()
    add_compress_csv_argument(parser)
    args = parse_args_checked(parser, argv)
    configure_compress_csv(args)
    apply_legacy_profile(
        args,
        SDDP_LEGACY_PROFILES,
        alias_dest=None,
        alias_flag=None,
        argv=argv,
    )

    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(message)s",
    )

    input_dir = _resolve_input_dir(args)
    if input_dir is None:
        parser.error("input directory is required: pass it positionally or via -i")
    select_operator(args.operator, "sddp", input_dir, args)

    options = {
        "input_dir": input_dir,
        "output_dir": args.output_dir,
        "hydro_cost": args.hydro_cost,
        "import_limit": args.import_limit,
        "blocks_per_stage": args.blocks_per_stage,
        "num_scenarios": args.num_scenarios,
        "method": args.method,
        "deficit_segments": args.deficit_segments,
        "coupler_mode": args.coupler_mode,
        "legacy_auto_penalty": args.legacy_auto_penalty,
        "max_outflow": args.max_outflow,
        "spillway": args.spillway,
        "spill_destination": args.spill_destination,
        "spill_cost": args.spill_cost,
        "spill_om_cost": getattr(args, "spill_om_cost", None),
        "aperture_order": args.aperture_order,
        "spill_pond_below": args.spill_pond_below,
        "spillway_capacity": args.spillway_capacity,
        "spillway_default_capacity": args.spillway_default_capacity,
        "network": args.network,
        "inflow_mode": args.inflow_mode,
        "hydro_first_year": args.hydro_first_year,
        "bus_load_factors": args.bus_load_factors,
        "sum_circuits": args.sum_circuits,
        "unbused_plants": args.unbused_plants,
        "bus_map_case": args.bus_map_case,
        "bus_map_file": args.bus_map_file,
        "open_circuits": args.open_circuits,
        "irrigation_mode": args.irrigation_mode,
        "qmin": args.qmin,
        "additional_years": args.additional_years,
        "inflow_history_from": args.inflow_history_from,
        "water_values_from": args.water_values_from,
        "water_values_month": args.water_values_month,
        "water_values_units": args.water_values_units,
        "sanity_report": args.sanity_report,
        "source_version": args.source_version,
    }

    if args.show_info:
        try:
            display_sddp_info(options)
        except (FileNotFoundError, ValueError) as exc:
            print(f"error: {exc}", file=sys.stderr)
            sys.exit(1)
        return

    if args.validate:
        sys.exit(0 if validate_sddp_case(options) else 1)

    if getattr(args, "results_only", False):
        if getattr(args, "results", None) is None:
            parser.error("--results-only needs --results")
        if _import_results(args, input_dir):
            sys.exit(1)
        return

    # Default action: convert. v0 raises NotImplementedError loudly;
    # P1 will return a CRITICAL-finding count instead.
    try:
        critical = convert_sddp_case(options) or 0
    except NotImplementedError as exc:
        print(f"sddp2gtopt: {exc}", file=sys.stderr)
        sys.exit(2)
    except (FileNotFoundError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(1)

    if critical > 0:
        print(
            f"error: conversion completed with {critical} CRITICAL "
            "finding(s) — fix the underlying issue before using the output.",
            file=sys.stderr,
        )
        sys.exit(1)

    if getattr(args, "results", None) is not None and _import_results(args, input_dir):
        sys.exit(1)


if __name__ == "__main__":
    main()
