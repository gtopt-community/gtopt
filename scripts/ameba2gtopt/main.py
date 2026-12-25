# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of ``ameba2gtopt``.

    ameba2gtopt convert <ameba_input_dir> -o <case_dir> \\
        --years 2020,2025,2030 --months 1,4,7,10 --hours-per-block 4
    ameba2gtopt compare <case_dir> --reference <ameba_output_dir>
"""

from __future__ import annotations

import argparse
import logging
import math
import sys
from collections.abc import Sequence
from pathlib import Path

from ameba2gtopt.compare import compare_case, format_report
from ameba2gtopt.convert import (
    SDDP_CONVERGENCE_TOL,
    SDDP_MAX_ITERATIONS,
    ConvertOptions,
    convert,
)
from ameba2gtopt.reader import read_package
from ameba2gtopt.writer import write_case
from gtopt_shared.arg_types import finite_float, int_at_least
from gtopt_shared.check_options import parse_args_checked
from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_legacy_profile_argument,
    apply_legacy_profile,
)

logger = logging.getLogger("ameba2gtopt")

#: ``--legacy-profile ameba``: replicate AMEBA's own accounting.
LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "ameba": (
        LegacyToggle(
            dest="year_weighting",
            value="ameba",
            note="modeled years once each, discounted as consecutive years",
            flags=("--year-weighting",),
        ),
        LegacyToggle(
            dest="non_physical_inflow",
            value=True,
            note="penalised artificial dam inflow (AMEBA non_physical_inflow)",
            flags=("--non-physical-inflow",),
        ),
        LegacyToggle(
            dest="irrigation_cost_scale",
            value=100.0,
            note="irrigation shortfall priced at 100 x voli (served first)",
            flags=("--irrigation-cost-scale",),
        ),
        LegacyToggle(
            dest="demand_loss_allowance",
            value=0.03,
            note="every load served as demand / 0.97",
            flags=("--demand-loss-allowance",),
        ),
        LegacyToggle(
            dest="secondary_reserve_vre",
            value=(0.1, 0.2),
            note="secondary reserve rsreq + 0.1 x PV + 0.2 x wind generation",
            flags=("--secondary-reserve-vre",),
        ),
    ),
}


def _vre_pair(text: str) -> tuple[float, float]:
    try:
        pv, wind = (float(v) for v in text.split(","))
    except ValueError as exc:
        raise argparse.ArgumentTypeError(
            f"expected PV,WIND fractions, got {text!r}"
        ) from exc
    if not all(math.isfinite(v) and v >= 0.0 for v in (pv, wind)):
        raise argparse.ArgumentTypeError(
            f"PV,WIND fractions must be finite and >= 0, got {text!r}"
        )
    return (pv, wind)


def _validate(args: argparse.Namespace) -> str | None:
    """``--check-options``: the range checks the conversion runs, without
    reading the package (types already rejected NaN / inf and bounds)."""
    if getattr(args, "func", None) is not _cmd_convert:
        return None
    if 24 % args.hours_per_block:
        return f"--hours-per-block must divide 24, got {args.hours_per_block}"
    bad = [m for m in args.months or () if not 1 <= m <= 12]
    if bad:
        return f"--months must be in 1..12, got {bad}"
    if not args.demand_loss_allowance < 1.0:
        return (
            "--demand-loss-allowance must be in [0, 1), got "
            f"{args.demand_loss_allowance}"
        )
    return None


def _resolve(args: argparse.Namespace, argv: Sequence[str] | None) -> None:
    """Apply the ``--legacy-profile`` toggles of ``convert`` right after
    parsing, so ``--check-options`` shows them (idempotent:
    :func:`_cmd_convert` gets the recorded list)."""
    if getattr(args, "func", None) is _cmd_convert:
        apply_legacy_profile(
            args, LEGACY_PROFILES, alias_dest=None, alias_flag=None, argv=argv
        )


def _int_list(text: str) -> list[int]:
    try:
        return [int(v) for v in text.split(",") if v.strip()]
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"not a list of integers: {text!r}") from exc


def _cmd_convert(args: argparse.Namespace, argv: Sequence[str] | None) -> int:
    toggles = apply_legacy_profile(
        args, LEGACY_PROFILES, alias_dest=None, alias_flag=None, argv=argv
    )
    pkg = read_package(args.input, args.prefix)
    out_dir = Path(args.output)
    name = args.name or out_dir.resolve().name
    opts = ConvertOptions(
        name=name,
        years=args.years,
        months=args.months,
        hours_per_block=args.hours_per_block,
        scenario=args.scenario,
        year_weighting=args.year_weighting,
        last_year_span=args.last_year_span,
        discount_rate=args.discount_rate,
        network=args.network,
        line_losses=args.line_losses,
        candidate_kvl=args.candidate_kvl,
        reserves=not args.no_reserves,
        penetration_limits=not args.no_penetration_limits,
        non_physical_inflow=args.non_physical_inflow,
        load_projection=args.load_projection,
        demand_loss_allowance=args.demand_loss_allowance,
        irrigation_cost_scale=args.irrigation_cost_scale,
        thermal_commitment=args.thermal_commitment,
        secondary_reserve_vre=args.secondary_reserve_vre,
        min_unit_mw=args.min_unit_mw,
        scale_objective=args.scale_objective,
        phases=args.phases,
        sddp_max_iterations=args.sddp_max_iterations,
        sddp_convergence_tol=args.sddp_convergence_tol,
    )
    result = convert(pkg, opts)
    if toggles:
        # logged, not written: the gtopt planning schema has no free-text
        # member and rejects unknown ones
        logger.info("--legacy-profile %s: %s", args.legacy_profile, ", ".join(toggles))
    path = write_case(result, out_dir, name)
    for msg in result.warnings[:20]:
        logger.debug("%s", msg)
    if result.warnings:
        logger.info("%d conversion warnings", len(result.warnings))
    print(path)
    return 0


def _cmd_compare(args: argparse.Namespace, _argv: Sequence[str] | None) -> int:
    blocks = None
    if args.ameba_input:
        blocks = read_package(args.ameba_input, args.prefix).time_config().blocks
    tables = compare_case(
        Path(args.case_dir),
        Path(args.reference) if args.reference else None,
        output_dir=Path(args.output_dir) if args.output_dir else None,
        blocks=blocks,
    )
    print(format_report(tables))
    if args.csv_dir:
        out = Path(args.csv_dir)
        out.mkdir(parents=True, exist_ok=True)
        for key, frame in tables.items():
            frame.to_csv(out / f"{key}.csv")
    return 0


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    p = argparse.ArgumentParser(prog="ameba2gtopt", description=__doc__)
    p.add_argument("-v", "--verbose", action="store_true", help="debug logging")
    sub = p.add_subparsers(dest="command", required=True)

    c = sub.add_parser("convert", help="AMEBA input package -> gtopt case")
    c.add_argument("input", help="AMEBA input directory (<case>_<Class>.csv ...)")
    c.add_argument("-o", "--output", required=True, help="case directory")
    c.add_argument("--name", help="case name (default: the directory name)")
    c.add_argument("--prefix", help="AMEBA case prefix (default: from *_System.csv)")
    c.add_argument(
        "--years", type=_int_list, help="modeled years to keep (default: all)"
    )
    c.add_argument(
        "--months",
        type=_int_list,
        help="representative months; each stands for the months up to the "
        "next one (default: all 12)",
    )
    c.add_argument(
        "--hours-per-block",
        type=int_at_least(1),
        default=1,
        help="hours of the representative day merged per block (divides 24)",
    )
    c.add_argument("--scenario", help="row of the scenario tuples (default: first)")
    c.add_argument(
        "--year-weighting",
        choices=("fill", "modeled", "ameba"),
        default="fill",
        help="fill: a modeled year also stands for the gap years up to the "
        "next one (default); modeled: only the modeled year counts; ameba: "
        "modeled years once each, discounted as consecutive years "
        "(AMEBA's accounting)",
    )
    c.add_argument(
        "--last-year-span",
        type=int_at_least(1),
        default=1,
        help="years the last modeled year stands for (default 1)",
    )
    c.add_argument(
        "--discount-rate",
        type=finite_float(-1.0, exclusive_minimum=True),
        help="annual discount rate (default: System.interest_rate)",
    )
    c.add_argument(
        "--network",
        choices=("transport", "kvl"),
        default="transport",
        help="transport: flow limits only (default; the published AMEBA run "
        "has no voltage law, and 27 of its 40 existing branches carry a "
        "placeholder x = 0.2 p.u.); kvl: DC power flow with the reactances",
    )
    c.add_argument(
        "--line-losses",
        choices=("data", "none"),
        default="none",
        help="none: lossless (default; the published run reports zero "
        "losses); data: resistive losses where AMEBA flags them",
    )
    c.add_argument(
        "--candidate-kvl",
        choices=("transport", "disjunctive"),
        default="transport",
        help="candidate lines: transport links (default) or disjunctive KVL",
    )
    c.add_argument("--no-reserves", action="store_true", help="drop reserve zones")
    c.add_argument(
        "--no-penetration-limits",
        action="store_true",
        help="drop the yearly PV / wind build caps",
    )
    c.add_argument(
        "--non-physical-inflow",
        action="store_true",
        default=False,
        help="add AMEBA's penalised artificial dam inflow",
    )
    c.add_argument(
        "--load-projection",
        action="store_true",
        default=False,
        help="multiply loads by their LoadProjection factor series (the "
        "published run does not)",
    )
    c.add_argument(
        "--thermal-commitment",
        choices=("none", "relaxed", "mip"),
        default="none",
        help="thermal minimum stable output pmin x derating: none (pure LP, "
        "default), relaxed (LP relaxation) or mip; flex = "
        "stage_block_scenario units commit per stage",
    )
    c.add_argument(
        "--irrigation-cost-scale",
        type=finite_float(minimum=0.0),
        default=1.0,
        help="multiply Irrigation.voli by this (published run: irrigation "
        "served before any water value, --legacy-profile ameba sets 100)",
    )
    c.add_argument(
        "--demand-loss-allowance",
        type=finite_float(minimum=0.0),
        default=0.0,
        help="serve every load as demand / (1 - X) (published run: 0.03)",
    )
    c.add_argument(
        "--secondary-reserve-vre",
        type=_vre_pair,
        default=None,
        metavar="PV,WIND",
        help="secondary reserve requirement rsreq + PV x PV generation + "
        "WIND x wind generation (published run: 0.1,0.2)",
    )
    c.add_argument(
        "--min-unit-mw",
        type=finite_float(minimum=0.0),
        default=0.0,
        help="drop existing units whose largest pmax is at most this [MW]",
    )
    c.add_argument(
        "--scale-objective",
        type=finite_float(0.0, exclusive_minimum=True),
        default=1000.0,
        help="objective scaling (default: %(default)s)",
    )
    c.add_argument(
        "--phases",
        choices=("none", "year"),
        default="none",
        help="none (default): one monolithic LP; year: method sddp with one "
        "phase per modeled year (built capacity and reservoir volumes are "
        "the SDDP state between years)",
    )
    c.add_argument(
        "--sddp-max-iterations",
        type=int_at_least(1),
        default=SDDP_MAX_ITERATIONS,
        help="sddp_options.max_iterations of --phases year (default: %(default)s)",
    )
    c.add_argument(
        "--sddp-convergence-tol",
        type=finite_float(0.0, exclusive_minimum=True),
        default=SDDP_CONVERGENCE_TOL,
        help="sddp_options.convergence_tol of --phases year (default: %(default)s)",
    )
    add_legacy_profile_argument(
        c, profiles=LEGACY_PROFILES, alias=None, alias_dest=None
    )
    c.set_defaults(func=_cmd_convert)

    k = sub.add_parser("compare", help="gtopt results vs AMEBA results")
    k.add_argument("case_dir", help="case directory written by convert")
    k.add_argument(
        "--output-dir", help="gtopt output directory (default: <case>/output)"
    )
    k.add_argument(
        "--reference",
        help="AMEBA output directory (investment CSVs, di_system, "
        "di_marginal_cost; .csv or .zip)",
    )
    k.add_argument(
        "--ameba-input",
        help="AMEBA input directory (block durations for the energy and price tables)",
    )
    k.add_argument("--prefix", help="AMEBA case prefix of --ameba-input")
    k.add_argument("--csv-dir", help="also write the tables as CSV here")
    k.set_defaults(func=_cmd_compare)
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(
        build_parser(),
        argv,
        resolve=lambda a: _resolve(a, argv),
        validate=_validate,
    )
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(name)s: %(message)s",
    )
    try:
        return int(args.func(args, argv))
    except (ValueError, FileNotFoundError, KeyError) as exc:
        logger.error("%s", exc)
        return 2


if __name__ == "__main__":
    sys.exit(main())
