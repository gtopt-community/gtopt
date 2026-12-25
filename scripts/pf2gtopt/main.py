#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI entry-point for ``pf2gtopt``.

Mirrors :mod:`psse2gtopt.main`.  A DGS export holds the network, the
load-flow operating point and the dynamic models, but no economic data,
so the economic flags are uniform knobs (``--gcost``, ``--xnet-cost``,
``--demand-fail-cost``).  ``--legacy-profile powerfactory`` reproduces
the PowerFactory load-flow case (fixed dispatch, vector-group shifts,
dead islands kept); the default is the clean gtopt DC OPF.
"""

from __future__ import annotations

import argparse
import logging
import sys
from collections.abc import Sequence
from pathlib import Path

from gtopt_config import add_color_argument
from gtopt_shared.dyn_schema import UNMODELED_POLICIES
from gtopt_shared.cli_flags import LegacyToggle, apply_legacy_profile
from gtopt_shared.cli_signals import (
    install_termination_handlers,
    signal_handler as _signal_handler,  # noqa: F401  re-export for tests
)
from gtopt_shared.sanity_report import add_sanity_report_argument
from gtopt_shared.source_versions import add_source_version_argument
from gtopt_shared.check_options import parse_args_checked

from . import __version__
from .dgs_reader import SOURCE_FORMAT
from .loads import LOAD_MODES
from .pf2gtopt import convert_pf_case, display_pf_info, validate_pf_case

_DESCRIPTION = """\
Convert a DIgSILENT PowerFactory DGS export to a gtopt case.

PowerFactory .pfd projects are encrypted: export the study case to DGS
(ASCII, versions 5.0 / 6.0 / 7.0; File > Export > DGS Format, or the
ComDgsexp command) and convert the .dgs file.  The output directory
holds the single-snapshot planning JSON (buses, lines, 2/3-winding
transformers, generators, loads, shunts, external grids; node-breaker
topology collapsed through closed couplers), the dynamic side-car
<name>.dyn.json (synchronous machines and standard IEEE / PSS(R)E
controllers keyed by gtopt uid), the diagram side-car <name>.diagram.json
(diagram pages, symbols and connectors keyed by gtopt uid, GPS
coordinates) and the pf2gtopt_* mapping reports.
"""

_EPILOG = """\
Examples:
  pf2gtopt --info case.dgs                     Summary of the export
  pf2gtopt --validate case.dgs                 Light sanity check
  pf2gtopt case.dgs -o gtopt_case              Convert (DC OPF, clean default)
  pf2gtopt case.dgs --legacy-profile powerfactory --ac-check report
                                               Replicate the PF load flow
"""

#: ``--legacy-profile`` replicas of the PowerFactory study case.
LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "powerfactory": (
        LegacyToggle(
            "dispatch",
            "fixed",
            "every unit but the reference machine at its load-flow dispatch, "
            "no thermal ratings",
            ("--dispatch",),
        ),
        LegacyToggle(
            "vector_group_shift",
            True,
            "transformer vector-group phase shifts (n x 30 deg)",
            ("--vector-group-shift",),
        ),
        LegacyToggle(
            "keep_dead_islands",
            True,
            "keep de-energised islands",
            ("--keep-dead-islands",),
        ),
        LegacyToggle(
            "ac_q_limits",
            False,
            "AC check without PV->PQ switching",
            ("--no-ac-q-limits",),
        ),
    ),
}

#: ``apply_legacy_profile`` needs an alias destination; pf2gtopt has no
#: deprecated alias flag, so this destination is never set by the user.
_ALIAS_DEST = "pf_legacy_alias"


def make_parser() -> argparse.ArgumentParser:
    """Build the argparse parser for ``pf2gtopt``."""
    parser = argparse.ArgumentParser(
        prog="pf2gtopt",
        description=_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=_EPILOG,
    )
    parser.add_argument(
        "positional_input",
        nargs="?",
        type=Path,
        default=None,
        help="DGS file (.dgs, optionally compressed) or a directory holding one",
    )
    parser.add_argument(
        "-i",
        "--input",
        dest="input",
        type=Path,
        default=None,
        help="DGS file or directory (alternative to the positional)",
    )
    parser.add_argument(
        "--dgs",
        default=None,
        help="when the input is a directory, substring selecting one .dgs",
    )
    parser.add_argument(
        "-o",
        "--output-dir",
        type=Path,
        default=None,
        help="output directory (default: gtopt_<stem> next to the input)",
    )
    parser.add_argument(
        "--name", default=None, help="planning name (default: the .dgs file stem)"
    )
    parser.add_argument(
        "--gcost",
        type=float,
        default=10.0,
        help="uniform generation cost [$/MWh] (default: 10)",
    )
    parser.add_argument(
        "--xnet-cost",
        type=float,
        default=None,
        help="external-grid cost [$/MWh] (default: --gcost)",
    )
    parser.add_argument(
        "--xnet-pmax",
        type=float,
        default=99999.0,
        help="external-grid capacity [MW] when none is given (default: 99999)",
    )
    parser.add_argument(
        "--demand-fail-cost",
        type=float,
        default=None,
        help="unserved-energy penalty [$/MWh]; unset: gtopt's default (1000)",
    )
    parser.add_argument(
        "--scale-objective",
        type=float,
        default=1000.0,
        help="objective scaling divisor (default: 1000)",
    )
    parser.add_argument(
        "--single-bus", action="store_true", help="copper-plate planning (no lines)"
    )
    parser.add_argument(
        "--dispatch",
        choices=("opf", "fixed"),
        default="opf",
        help="opf: units free within [pmin, pmax] (default); fixed: every "
        "unit but the reference machine pinned at its load-flow dispatch, "
        "thermal ratings omitted (validation of the operating point)",
    )
    parser.add_argument(
        "--reference-unit",
        dest="reference_units",
        action="append",
        default=None,
        metavar="NAME",
        help="reference (slack) machine by name or DGS ID; repeatable "
        "(default: the PowerFactory flags, else the largest unit per island)",
    )
    parser.add_argument(
        "--vector-group-shift",
        action="store_true",
        default=False,
        help="apply the transformer vector-group phase shifts (n x 30 deg)",
    )
    parser.add_argument(
        "--keep-dead-islands",
        action="store_true",
        default=False,
        help="keep islands without any source (default: dropped, reported)",
    )
    parser.add_argument(
        "--missing-impedance",
        choices=("skip", "tie"),
        default="skip",
        help="lines without impedance data: skip (default, reported) or "
        "tie (zero-impedance connection)",
    )
    parser.add_argument(
        "--declare-impedance-units",
        action=argparse.BooleanOptionalAction,
        default=False,
        help="write model_options.line_impedance_units = ohm_kv (the lines' "
        "impedance convention, read by gtopt's coherence checks).  Default "
        "off until the gtopt parser accepts the key",
    )
    parser.add_argument(
        "--rating-pf",
        type=float,
        default=1.0,
        help="line MW limit tmax = rating-pf x the MVA rating, which is "
        "written as smax (default 1: the MW limit equals the MVA rating)",
    )
    parser.add_argument(
        "--line-data",
        metavar="CSV",
        default=None,
        help="per-km data for lines the export has no impedance for "
        "(columns: name = ElmLne name or ID, r_ohm_km, x_ohm_km, b_us_km, "
        "optional i_ka, source = citation; `python -m pf2gtopt.line_data` "
        "proposes rows from Infotécnica).  Each line taken is reported "
        "(line_data repair, approximation count); wins over "
        "--missing-impedance",
    )
    parser.add_argument(
        "--frequency",
        type=float,
        default=None,
        help="nominal frequency [Hz] (default: from the DGS, else 50)",
    )
    parser.add_argument(
        "--line-losses-mode",
        default=None,
        help="gtopt line_losses_mode (default: none, i.e. a lossless DC OPF)",
    )
    parser.add_argument(
        "--ac-check",
        choices=("off", "report"),
        default=None,
        help="write model_options.ac_check (report: Newton AC load flow "
        "after the DC solve)",
    )
    parser.add_argument(
        "--no-pq-fixed-q",
        dest="pq_fixed_q",
        action="store_false",
        default=True,
        help="units that hold no voltage keep their reactive range instead "
        "of their load-flow Q (default: qmin = qmax = q0)",
    )
    parser.add_argument(
        "--no-ac-q-limits",
        dest="ac_q_limits",
        action="store_const",
        const=False,
        default=None,
        help="AC check without reactive limits (no PV->PQ switching)",
    )
    parser.add_argument(
        "--dsl-limit-order",
        choices=("low-up",),
        default=None,
        help="DSL controllers exported without parameterNames whose block "
        "has limiting parameters: accept the order sParams, lower limits, "
        "upper limits (undocumented; default: report them unmapped)",
    )
    parser.add_argument(
        "--no-dynamics",
        action="store_true",
        help="do not write the <name>.dyn.json dynamic side-car",
    )
    parser.add_argument(
        "--machine-data",
        metavar="CSV",
        default=None,
        help="machine parameters where the DGS has none (columns: name = "
        "ElmSym name, source = citation, then side-car names h, xdp, td0p, "
        "...; optional model).  Every value taken is flagged in the side-car "
        "provenance (fallback_params / fallback_source)",
    )
    parser.add_argument(
        "--machine-data-mode",
        choices=("fill", "override"),
        default="fill",
        help="fill: only parameters the DGS lacks (default); override: the "
        "machine-data values win",
    )
    parser.add_argument(
        "--unmodeled-generator",
        choices=UNMODELED_POLICIES,
        default="constant_power",
        help="side-car options.unmodeled_generator: how gtopt-stability "
        "treats a unit without a machine model (default constant_power; "
        "error stops the simulation)",
    )
    parser.add_argument(
        "--fix-suspect-units",
        action="store_true",
        help="apply the proposed unit conversion of suspect machine data "
        "(an implausible ra that reads as ohms is converted to p.u. at the "
        "machine's kV and MVA).  Default off: suspect values are only "
        "flagged (provenance note, report, pf2gtopt_stab_repairs.csv kind "
        "suspect_unit), never changed",
    )
    parser.add_argument(
        "--oltc-adjust",
        action="store_true",
        help="move the automatic on-load tap changers (DGS ntrcn = 1) one "
        "step at a time, around an AC load flow, until each controlled bus "
        "(t2ldc / t3ldc) is in its band [usp_low, usp_up] or the tap is at "
        "its limit, as PowerFactory's load flow does; the planning and "
        "<name>.net.json get the moved taps, pf2gtopt_oltc.csv lists them.  "
        "Default off: the exported tap positions",
    )
    parser.add_argument(
        "--load-models",
        choices=LOAD_MODES,
        default="dgs",
        help="static load models of the side-car, one per demand of "
        "<name>.net.json: dgs (default) maps each load's TypLod (P, Q "
        "voltage exponents) to exp_load / zip_load, a load without TypLod "
        "gets a typical ZIP (P constant current, Q constant impedance), "
        "flagged in provenance; off writes none (gtopt-stability then uses "
        "constant impedance)",
    )
    parser.add_argument(
        "--stab-island",
        choices=("main", "all"),
        default="main",
        help="network repair, applied to the planning AND <name>.net.json "
        "(one network for both): keep the energised island with the most "
        "buses (main, default: gtopt-stability simulates one synchronous "
        "island with one slack) or every island (all); one reference per "
        "island; every dropped element and demoted reference is reported "
        "(pf2gtopt_stab_repairs.csv, side-car network_repair_array, planning "
        "description)",
    )
    parser.add_argument(
        "--stab-z-min",
        type=float,
        default=1e-4,
        metavar="PU",
        help="network repair (planning and <name>.net.json): branches with "
        "|z| below PU (100 MVA base) get x = PU (default 1e-4, the PSS/E zero-impedance "
        "threshold; 0 disables: zero-impedance branches then fail the load "
        "flow); each one reported",
    )
    parser.add_argument(
        "--stab-z-min-tap",
        type=float,
        default=1e-3,
        metavar="PU",
        help="as --stab-z-min for branches with a ratio or phase shift "
        "(default 1e-3: a ratio across a 1e-4 p.u. leg stalls Newton)",
    )
    parser.add_argument(
        "--no-diagram",
        action="store_true",
        help="do not write the <name>.diagram.json graphics side-car",
    )
    parser.add_argument(
        "--legacy-profile",
        dest="legacy_profile",
        choices=tuple(LEGACY_PROFILES),
        default=None,
        help="replicate the PowerFactory study case: "
        + "; ".join(
            f"{t.spelling()}: {t.note}" for t in LEGACY_PROFILES["powerfactory"]
        )
        + ".  Default: the clean gtopt DC OPF.  Explicit flags win.",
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
        help="show a summary of the export and exit",
    )
    parser.add_argument(
        "--validate", action="store_true", help="run sanity checks and exit (0 = ok)"
    )
    add_color_argument(parser)
    parser.add_argument(
        "-V", "--version", action="version", version=f"%(prog)s {__version__}"
    )
    add_source_version_argument(parser, SOURCE_FORMAT)
    add_sanity_report_argument(parser)
    return parser


def _resolve_input(args: argparse.Namespace) -> Path | None:
    """``-i`` over the positional argument; ``None`` if neither is set."""
    return args.input if args.input is not None else args.positional_input


def build_options(args: argparse.Namespace) -> dict[str, object]:
    """The option dict of the façade functions."""
    return {
        "input": _resolve_input(args),
        "dgs": args.dgs,
        "output_dir": args.output_dir,
        "name": args.name,
        "gcost": args.gcost,
        "xnet_cost": args.xnet_cost,
        "xnet_pmax": args.xnet_pmax,
        "demand_fail_cost": args.demand_fail_cost,
        "scale_objective": args.scale_objective,
        "single_bus": args.single_bus,
        "dispatch": args.dispatch,
        "reference_units": args.reference_units,
        "vector_group_shift": args.vector_group_shift,
        "keep_dead_islands": args.keep_dead_islands,
        "missing_impedance": args.missing_impedance,
        "line_data": args.line_data,
        "rating_pf": args.rating_pf,
        "declare_impedance_units": args.declare_impedance_units,
        "frequency": args.frequency,
        "line_losses_mode": args.line_losses_mode,
        "ac_check": args.ac_check,
        "ac_q_limits": args.ac_q_limits,
        "pq_fixed_q": args.pq_fixed_q,
        "no_dynamics": args.no_dynamics,
        "no_diagram": args.no_diagram,
        "dsl_limit_order": args.dsl_limit_order,
        "machine_data": args.machine_data,
        "machine_data_mode": args.machine_data_mode,
        "unmodeled_generator": args.unmodeled_generator,
        "fix_suspect_units": args.fix_suspect_units,
        "oltc_adjust": args.oltc_adjust,
        "load_models": args.load_models,
        "stab_island": args.stab_island,
        "stab_z_min": args.stab_z_min,
        "stab_z_min_tap": args.stab_z_min_tap,
        "sanity_report": args.sanity_report,
        "source_version": args.source_version,
    }


def main(argv: Sequence[str] | None = None) -> None:
    """Parse arguments and dispatch to the right action."""
    install_termination_handlers()
    parser = make_parser()
    args = parse_args_checked(parser, argv)
    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(message)s",
    )
    if _resolve_input(args) is None:
        parser.error("input is required: pass it positionally or via -i")
    apply_legacy_profile(
        args,
        LEGACY_PROFILES,
        alias_dest=_ALIAS_DEST,
        alias_flag="--legacy-profile",
        argv=list(argv) if argv is not None else None,
    )
    options = build_options(args)
    try:
        if args.show_info:
            display_pf_info(options)
            return
        if args.validate:
            sys.exit(0 if validate_pf_case(options) else 1)
        convert_pf_case(options)
    except (FileNotFoundError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(1)


if __name__ == "__main__":
    main()
