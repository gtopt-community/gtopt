# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily`` command line: fetch, build, compare."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from datetime import date
from pathlib import Path

from gtopt_shared.cli_flags import add_social_cost_arguments

from gtopt_daily.builder import METHODS, BuildOptions, build_case
from gtopt_daily.calendar import LayoutOptions
from gtopt_daily.pcp_overlay import (
    PHASE0_DEMAND_MODES,
    PHASE0_INFLOW_MODES,
    PHASE0_PMAX_MODES,
    OverlayOptions,
)

DEFAULT_ROOT = Path.home() / "data" / "fuentes" / "cen"


def _day(text: str) -> date:
    try:
        return date.fromisoformat(text)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(f"not a YYYY-MM-DD date: {text!r}") from exc


def build_parser() -> argparse.ArgumentParser:
    """The argument parser (exposed for docs and tests)."""
    p = argparse.ArgumentParser(
        prog="gtopt-daily",
        description=(
            "One consistent short-term (hourly UC week) / medium-term "
            "(stochastic weeks + months) gtopt case per day from the CEN "
            "PLP + PCP inputs."
        ),
    )
    p.add_argument("-l", "--log-level", default="INFO")
    sub = p.add_subparsers(dest="cmd", required=True)

    f = sub.add_parser("fetch", help="download day D's PLP + PCP inputs")
    f.add_argument("--date", type=_day, required=True, help="programme day D")
    f.add_argument("--root", type=Path, default=DEFAULT_ROOT, help="data root")
    f.add_argument(
        "--pcp-from",
        type=Path,
        nargs="+",
        help="import local PCP bundle files (DATOS/RES) instead of the portal",
    )
    f.add_argument("--plp-month", help="force the public monthly PLP (YYYYMM)")
    f.add_argument(
        "--no-portal", action="store_true", help="skip the key-protected portal"
    )

    b = sub.add_parser("build", help="build the consistent daily case")
    b.add_argument("--date", type=_day, required=True, help="programme day D")
    b.add_argument("--plp-case", type=Path, required=True, help="plp2gtopt output dir")
    b.add_argument(
        "--pcp-case",
        type=Path,
        help="plexos2gtopt --horizon-mode hourly --horizon-days 7 output dir",
    )
    b.add_argument("-o", "--output-dir", type=Path, required=True)
    b.add_argument("-n", "--name", help="case name (default daily_<D>)")
    b.add_argument("--force", action="store_true", help="overwrite the output dir")
    b.add_argument(
        "--layout",
        choices=["splice", "legacy"],
        default="splice",
        help="splice (default): phase 1 = week 2 + bridge to the month end, "
        "then PLP months; legacy: one phase per week, a bridge phase",
    )
    b.add_argument(
        "--week2-blocks",
        choices=["typical_day", "chunks", "hourly"],
        default="typical_day",
        help="splice week-2 blocks: 24 hour-of-day blocks (default), "
        "--week-blocks chunks, or 168 hourly blocks",
    )
    b.add_argument("--phase0-days", type=int, default=7)
    b.add_argument("--stochastic-weeks", type=int, default=2, help="legacy layout")
    b.add_argument("--week-blocks", type=int, default=24)
    b.add_argument("--min-bridge-days", type=int, default=7, help="legacy layout")
    b.add_argument(
        "--horizon-months",
        type=int,
        help="months after D (default: to the base end, keeping its boundary FCF)",
    )
    b.add_argument("--chronological-weeks", action="store_true")
    b.add_argument("--phase0-demand", choices=PHASE0_DEMAND_MODES, default="pcp-shape")
    b.add_argument("--phase0-inflows", choices=PHASE0_INFLOW_MODES, default="plp")
    b.add_argument("--phase0-pmax", choices=PHASE0_PMAX_MODES, default="pcp")
    b.add_argument("--no-commitments", action="store_true")
    b.add_argument("--no-initial-states", action="store_true")
    b.add_argument("--method", choices=METHODS, default="cascade")
    b.add_argument("--lp-iterations", type=int, default=30)
    b.add_argument("--mip-iterations", type=int, default=3)
    b.add_argument("--aliases", type=Path, help="JSON {class: {pcp name: plp name}}")
    b.add_argument(
        "--no-emissions",
        action="store_true",
        help="no emission sources (default: accounting from the PCP fuels)",
    )
    b.add_argument(
        "--emission-price",
        type=float,
        metavar="USD_PER_TCO2E",
        help=(
            "carbon price on the global_ghg zone (Chile social price: 35); "
            "also the price of --carbon-price-schedule constant"
        ),
    )
    b.add_argument(
        "--phase0-cycle-close",
        choices=["week", "none", "le", "equal"],
        default="week",
        help="Battery.cycle_close on the PCP-week stages: week "
        "(default) = one cyclic week (none on days 1-6, efin <= eini at the "
        "end of day 7); none / le on every day; equal = gtopt's daily close",
    )
    b.add_argument(
        "--battery-no-loss-when-unchargeable",
        action="store_true",
        help="zero the standing loss of a battery in stages where it cannot "
        "charge (stop-gap for the infeasible daily close; default: report only)",
    )
    add_social_cost_arguments(b)

    c = sub.add_parser("compare", help="consistent model vs operator chain")
    c.add_argument("--daily-case", type=Path, required=True)
    c.add_argument("--daily-results", type=Path, required=True)
    c.add_argument("--pcp-case", type=Path, required=True)
    c.add_argument("--pcp-results", type=Path, required=True)
    c.add_argument(
        "--pcp-solution",
        type=Path,
        help="published PCP solution .accdb (RES bundle) for the PLEXOS end volumes",
    )
    c.add_argument("-o", "--output", type=Path, help="write the JSON report here")
    return p


def _cmd_fetch(args: argparse.Namespace) -> int:
    from gtopt_daily.fetch import fetch_day  # pylint: disable=import-outside-toplevel

    res = fetch_day(
        args.date,
        args.root,
        pcp_from=args.pcp_from,
        plp_month=args.plp_month,
        use_portal=not args.no_portal,
    )
    for r in res.records:
        print(f"{r.path}  {r.bytes / 1e6:.1f} MB  {r.sha256[:12]}")
    for prob in res.problems:
        print(f"PROBLEM: {prob}", file=sys.stderr)
    return 0 if res.records else 1


def _cmd_build(args: argparse.Namespace) -> int:
    opts = BuildOptions(
        layout=LayoutOptions(
            mode=args.layout,
            week2_blocks=args.week2_blocks,
            phase0_days=args.phase0_days,
            stochastic_weeks=args.stochastic_weeks,
            week_blocks=args.week_blocks,
            min_bridge_days=args.min_bridge_days,
            horizon_months=args.horizon_months,
            chronological_weeks=args.chronological_weeks,
        ),
        overlay=OverlayOptions(
            demand=args.phase0_demand,
            inflows=args.phase0_inflows,
            pmax=args.phase0_pmax,
            commitments=not args.no_commitments,
            initial_states=not args.no_initial_states,
        ),
        method=args.method,
        lp_iterations=args.lp_iterations,
        mip_iterations=args.mip_iterations,
        name=args.name,
        aliases_file=args.aliases,
        force=args.force,
        emissions=not args.no_emissions,
        emission_price=args.emission_price,
        battery_no_loss_unchargeable=args.battery_no_loss_when_unchargeable,
        phase0_cycle_close=args.phase0_cycle_close,
        carbon_price_schedule=args.carbon_price_schedule,
        pollutant_prices=args.pollutant_prices,
        local_pollutants=args.local_pollutants,
        commune_map=args.commune_map,
        social_costs_file=args.social_costs_file,
        price_start_year=args.price_start_year,
    )
    report = build_case(args.plp_case, args.output_dir, args.date, args.pcp_case, opts)
    for row in report["layout"]:
        print(
            f"phase {row['phase']:2d} {row['kind']:7s} {row['start'][:10]} -> "
            f"{row['end'][:10]}  stages={row['stages']} blocks={row['blocks']}"
        )
    for name, nm in report.get("overlay", {}).get("name_maps", {}).items():
        print(f"map {name:14s} {nm['matched']}/{nm['source']} ({nm['coverage']:.1%})")
    for note in report["notes"]:
        print(f"note: {note}")
    print(f"report: {args.output_dir / 'daily_build_report.json'}")
    return 0


def _cmd_compare(args: argparse.Namespace) -> int:
    from gtopt_daily.compare import (  # pylint: disable=import-outside-toplevel
        compare,
        published_end_volumes,
    )

    pub = published_end_volumes(args.pcp_solution) if args.pcp_solution else None
    rep = compare(
        args.daily_case, args.daily_results, args.pcp_case, args.pcp_results, pub
    )
    text = json.dumps(rep, indent=1, default=str)
    if args.output:
        args.output.write_text(text, encoding="utf-8")
    print(text)
    return 0


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    args = build_parser().parse_args(argv)
    logging.basicConfig(
        level=getattr(logging, str(args.log_level).upper(), logging.INFO),
        format="%(levelname)s %(name)s: %(message)s",
    )
    handlers = {"fetch": _cmd_fetch, "build": _cmd_build, "compare": _cmd_compare}
    try:
        return handlers[args.cmd](args)
    except (ValueError, FileNotFoundError, FileExistsError) as exc:
        print(f"gtopt-daily: error: {exc}", file=sys.stderr)
        return 2
