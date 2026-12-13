# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily`` command line: fetch, build, compare."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from datetime import date
from pathlib import Path

from gtopt_shared.cli_flags import (
    LegacyToggle,
    add_legacy_profile_argument,
    add_social_cost_arguments,
    add_spill_om_cost_argument,
    apply_legacy_profile,
)

from gtopt_daily.builder import METHODS, SDDP_LEVELS, BuildOptions, build_case
from gtopt_daily.calendar import LayoutOptions
from gtopt_daily.pcp_base import BASE_MODES, HYDRO_UNIT_MODES
from gtopt_daily.snowmelt import DEFAULT_SNOWMELT_APERTURES
from gtopt_daily.pcp_overlay import (
    VOLUME_FRAMES,
    load_volume_offsets,
    PHASE0_DEMAND_MODES,
    PHASE0_INFLOW_MODES,
    PHASE0_PMAX_MODES,
    OverlayOptions,
)

DEFAULT_ROOT = Path.home() / "data" / "fuentes" / "cen"

#: ``--legacy-profile`` toggle sets of ``gtopt-daily build``.  The default
#: is the clean model; the profile restores the operator's (PLP / CEN)
#: quirks.  ``snowmelt_apertures`` has no CLI flag of its own: keeping
#: PLP's repeated snowmelt apertures is reachable only through the profile.
DAILY_LEGACY_PROFILES: dict[str, tuple[LegacyToggle, ...]] = {
    "cen": (
        LegacyToggle(
            "snowmelt_apertures",
            "keep",
            "PLP snowmelt (FDesh) phases keep PLP's apertures "
            "(Phase.hydro_dependent: each scene's own hydrology repeated); "
            "default rebuild = stagewise-independent apertures",
        ),
    ),
}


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
    b.set_defaults(snowmelt_apertures=DEFAULT_SNOWMELT_APERTURES)
    add_legacy_profile_argument(
        b, profiles=DAILY_LEGACY_PROFILES, alias=None, alias_dest=None
    )
    b.add_argument("--phase0-pmax", choices=PHASE0_PMAX_MODES, default="pcp")
    b.add_argument("--no-commitments", action="store_true")
    b.add_argument("--no-initial-states", action="store_true")
    b.add_argument("--method", choices=METHODS, default="cascade")
    # Explicit flag > the base case's value > the converter default 0.1.
    add_spill_om_cost_argument(b, default=None)
    b.add_argument(
        "--lp-iterations",
        type=int,
        default=None,
        help="fixed max_iterations of every LP level (or the plain SDDP); "
        "default: none, the level stops on gtopt's convergence criteria and "
        "the base's sddp_options.max_iterations is dropped",
    )
    b.add_argument(
        "--mip-iterations",
        type=int,
        default=None,
        help="fixed max_iterations of the MIP level (L1); default: none, "
        "stop on gtopt's convergence criteria",
    )
    b.add_argument(
        "--sddp-levels",
        choices=SDDP_LEVELS,
        default="plp",
        help="LP cascade levels ahead of the week MIP level: 'plp' = "
        "plp2gtopt's default cascade (warmup 1 aperture, uninodal 4, "
        "transport 8, full_network all), 'single' = one L0_lp level (the "
        "old layout); default: %(default)s",
    )
    b.add_argument("--aliases", type=Path, help="JSON {class: {pcp name: plp name}}")
    b.add_argument(
        "--base",
        choices=BASE_MODES,
        default="plp",
        help="electrical base of every phase: plp (default; the PCP overlaid on "
        "phase 0) or pcp (the PCP network and fleet in every phase, the PLP "
        "hydro model, calendar and scenarios)",
    )
    b.add_argument(
        "--hydro-map",
        type=Path,
        help="plexos_hydro_map.csv (PCP unit -> plant) for --base pcp "
        "(default: the packaged table when present, else the _U<n> rule)",
    )
    b.add_argument(
        "--hydro-units",
        choices=HYDRO_UNIT_MODES,
        default="units",
        help="--base pcp: 'units' keeps the PCP hydro units (commitments, "
        "reserves, inertia, constraints) and splits each PLP turbine into one "
        "turbine per unit; 'absorb' merges the units into the PLP turbine "
        "generator (drops their commitments). Default: units",
    )
    b.add_argument(
        "--uc-grid",
        help="commitment grid of the PCP week, e.g. '1h:2d,2h:1d,cne:rest' "
        "(dispatch stays hourly; sets Stage.commitment_breaks per day). Grids: "
        "'<p>h' (p divides 24) or 'cne' = the CNE supply-tender blocks "
        "A 23-08 / B 08-18 / C 18-23 (Licitacion de Suministro bases 2023/01, "
        "2025/01, 2026/01, cne.cl), A split at midnight: breaks [0, 8, 18, 23]; "
        "'cne5' = A and B split in two (23-03, 03-08, 08-13, 13-18, 18-23): "
        "breaks [0, 3, 8, 13, 18, 23]. "
        "Default: one commitment per block",
    )
    b.add_argument(
        "--volume-frame",
        choices=VOLUME_FRAMES,
        default="auto",
        help="PCP -> base reservoir eini: auto (useful-band bases take eini_total "
        "- the --volume-offsets floor), plexos-band (offset = PCP emin, "
        "comparison only) or total (PCP volume as is)",
    )
    b.add_argument(
        "--volume-offsets",
        type=Path,
        help="CSV reservoir,vmin_total[,source]: total volume [base units] at the "
        "floor of each useful-band reservoir (operator / Infotecnica data)",
    )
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
    add_social_cost_arguments(b, price_flag="--emission-price", emissions_mode=False)

    r = sub.add_parser(
        "run",
        help="run a built case through run_gtopt --stage all|sddp|mip",
        description=(
            "Thin wrapper of run_gtopt: 'all' runs the coupled SDDP + week MIP "
            "case, 'sddp' only the LP levels (cuts to results_sddp/), 'mip' "
            "only the PCP week MIP with those cuts as boundary (results_mip/). "
            "Arguments after a '--' go to run_gtopt unchanged "
            "(e.g. -- --plain -- --solver cplex)."
        ),
    )
    r.add_argument("case", type=Path, help="case directory or planning JSON")
    r.add_argument("--stage", choices=("all", "sddp", "mip"), default="all")
    r.add_argument("--cuts-from", type=Path, help="--stage mip: sddp stage output")
    r.add_argument("--level", help="--stage mip: cuts of this cascade level")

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
    apply_legacy_profile(
        args, DAILY_LEGACY_PROFILES, alias_dest=None, alias_flag=None, argv=[]
    )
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
            volume_frame=args.volume_frame,
            volume_offsets=load_volume_offsets(args.volume_offsets),
        ),
        method=args.method,
        snowmelt_apertures=args.snowmelt_apertures,
        legacy_profile=args.legacy_profile,
        lp_iterations=args.lp_iterations,
        mip_iterations=args.mip_iterations,
        sddp_levels=args.sddp_levels,
        name=args.name,
        aliases_file=args.aliases,
        base=args.base,
        hydro_map_file=args.hydro_map,
        uc_grid=args.uc_grid,
        hydro_units=args.hydro_units,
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
        spill_om_cost=args.spill_om_cost,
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
    if opts.method == "cascade":
        print(
            f"run: gtopt-daily run {args.output_dir} --stage all  "
            "(or --stage sddp, then --stage mip)"
        )
    return 0


def case_json(case: Path) -> Path:
    """The planning JSON of a built case directory (or *case* itself)."""
    if case.is_file():
        return case
    report = case / "daily_build_report.json"
    if report.is_file():
        name = json.loads(report.read_text(encoding="utf-8")).get("case_json")
        if name and (case / Path(name).name).is_file():
            return case / Path(name).name
    found = sorted(
        j
        for j in case.glob("*.json")
        if ".stage_" not in j.name
        and j.name != "daily_build_report.json"
        and not j.name.endswith("_sanitized.json")
    )
    if len(found) != 1:
        raise FileNotFoundError(f"{case}: expected one planning JSON, found {found}")
    return found[0]


def run_stage_argv(args: argparse.Namespace) -> list[str]:
    """The run_gtopt argv of ``gtopt-daily run``."""
    argv = [str(case_json(args.case)), "--stage", args.stage]
    if args.cuts_from is not None:
        argv += ["--cuts-from", str(args.cuts_from)]
    if args.level:
        argv += ["--level", args.level]
    return argv + list(getattr(args, "run_gtopt_args", None) or [])


def _cmd_run(args: argparse.Namespace) -> int:
    from run_gtopt.main import main as run_main  # pylint: disable=import-outside-toplevel

    try:
        run_main(run_stage_argv(args))
    except SystemExit as exc:
        return exc.code if isinstance(exc.code, int) else (0 if exc.code is None else 1)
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
    argv = sys.argv[1:] if argv is None else list(argv)
    rest: list[str] = []
    if "--" in argv and "run" in argv[: argv.index("--")]:
        # ``gtopt-daily run CASE ... -- <run_gtopt args>``
        cut = argv.index("--")
        argv, rest = argv[:cut], argv[cut + 1 :]
    args = build_parser().parse_args(argv)
    args.run_gtopt_args = rest
    logging.basicConfig(
        level=getattr(logging, str(args.log_level).upper(), logging.INFO),
        format="%(levelname)s %(name)s: %(message)s",
    )
    handlers = {
        "fetch": _cmd_fetch,
        "build": _cmd_build,
        "run": _cmd_run,
        "compare": _cmd_compare,
    }
    try:
        return handlers[args.cmd](args)
    except (ValueError, FileNotFoundError, FileExistsError) as exc:
        print(f"gtopt-daily: error: {exc}", file=sys.stderr)
        return 2
