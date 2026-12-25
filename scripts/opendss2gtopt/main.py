# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI entry-point for ``opendss2gtopt``."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from pathlib import Path

from gtopt_config import add_color_argument
from gtopt_shared.json_planning import write_planning
from gtopt_shared.check_options import parse_args_checked

from .buscoords import (
    apply_bus_positions,
    buscoords_files,
    check_crs,
    read_buscoords,
)
from .convert import NETWORK_MODELS, TIME_MODES, build_planning
from .csv_feeder import is_csv_feeder, read_csv_feeder, to_dss
from .dss_parser import DssParser, parse_dss
from .dss_values import DssValueError
from .network import SCALINGS, TIE_SWITCHES, Network, build_network
from .phase_split import IMPEDANCES, split_phases
from .reduce import reduce_series
from .vad_time import TIME_MODES as VAD_TIME_MODES
from .vad_time import DEFAULT_DAYS, expand_time, load_days_csv, year_levels
from .expansion import (
    DEFAULT_BESS_USD_KWH,
    DEFAULT_CONDUCTORS,
    LINE_CANDIDATE_MODES,
    STUDIES,
    add_hosting_candidates,
    add_vad_candidates,
    lp_build_fractions,
    parse_conductors,
    shortlist_candidates,
)

__version__ = "0.1.0"

_DESCRIPTION = """\
Convert an OpenDSS distribution circuit (.dss script) to a gtopt planning.

The script is parsed directly (Redirect/Compile, New/Edit, like=, ~
continuations, RPN values); no OpenDSS engine is needed.  The
phase-coordinate circuit is reduced to a balanced single-phase
equivalent: Line/LineCode/LineGeometry -> Line (positive-sequence ohm,
3/n scaled for n-phase laterals), Transformer -> Line type=transformer
(tap_ratio), RegControl -> optimised taps, Load -> Demand, Generator/
PVSystem -> Generator, Storage -> Battery, Capacitor -> Capacitor.
The per-phase data is written to <name>_phases.json for later use.
--phase-model per-phase writes one decoupled network per phase instead
(unbalanced low-voltage feeders, see opendss2gtopt.phase_split);
--phase-model coupled adds the mutual impedance between the phase
conductors (three-phase LinDistFlow, ldf_phase_model = coupled).

The input may also be a directory of CSV/xlsx tables in the IEEE
European LV Test Feeder layout (LineCodes, Lines, Loads, LoadShapes,
Source, Transformer): it is converted to an OpenDSS script first.

--network-model lindistflow writes the distribution fields (bus voltage
limits, reactive power, taps, capacitors) for gtopt's LinDistFlow
network model; the default 'dc' output is a plain DC OPF case.
"""

_EPILOG = """\
Examples:
  opendss2gtopt --info IEEE13Nodeckt.dss
  opendss2gtopt IEEE13Nodeckt.dss -o ieee13 --network-model lindistflow
  opendss2gtopt IEEE123Master.dss -o ieee123 --time-mode daily
  opendss2gtopt European_LV_CSV/ -o eulv --network-model lindistflow \
      --phase-model coupled
"""


def make_parser() -> argparse.ArgumentParser:
    """Build the argparse parser for ``opendss2gtopt``."""
    parser = argparse.ArgumentParser(
        prog="opendss2gtopt",
        description=_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=_EPILOG,
    )
    parser.add_argument(
        "positional_input",
        nargs="?",
        type=Path,
        default=None,
        help="OpenDSS master .dss script or CSV feeder directory (alternative to -i)",
    )
    parser.add_argument(
        "-i",
        "--input",
        type=Path,
        default=None,
        help="OpenDSS master .dss script or CSV feeder directory",
    )
    parser.add_argument(
        "-o",
        "--output-dir",
        type=Path,
        default=None,
        help="output directory (default: the circuit name)",
    )
    parser.add_argument(
        "--name", default=None, help="planning name (default: the circuit name)"
    )
    parser.add_argument(
        "--network-model",
        choices=NETWORK_MODELS,
        default="dc",
        help="gtopt network model to target (default: dc)",
    )
    parser.add_argument(
        "--scaling",
        choices=SCALINGS,
        default="phase-count",
        help="n-phase branch impedance scaling (default: "
        "phase-count = 3/n x Z1; pos-seq = Z1)",
    )
    parser.add_argument(
        "--phase-model",
        choices=("balanced", "per-phase", "coupled"),
        default="balanced",
        help="balanced (default): positive-sequence equivalent; per-phase: "
        "one decoupled network per phase below the source voltage "
        "(single-phase loads on their phase); coupled: per-phase plus the "
        "mutual impedance of the line codes (three-phase LinDistFlow, "
        "ldf_phase_model = coupled)",
    )
    parser.add_argument(
        "--phase-impedance",
        choices=IMPEDANCES,
        default="self",
        help="per-phase branch impedance: self (default; (2 Z1 + Z0)/3 for "
        "sequence data) or pos-seq (Z1)",
    )
    parser.add_argument(
        "--time-mode",
        choices=TIME_MODES,
        default="snapshot",
        help="snapshot (1 block, nominal loads) or daily "
        "(24 hourly blocks from the 'daily' LoadShapes)",
    )
    parser.add_argument(
        "--no-line-charging",
        action="store_true",
        help="drop line shunt capacitance (Bus shunt_q)",
    )
    parser.add_argument(
        "--tie-switches",
        choices=TIE_SWITCHES,
        default="drop",
        help="normally-open lines (enabled=no or `Open Line.X`): drop them "
        "(default), keep them as switchable ties (lindistflow), or convert "
        "them closed (in service; they may close loops)",
    )
    parser.add_argument(
        "--ldf-loop-rows",
        choices=("off", "auto"),
        default=None,
        help="lindistflow: write model_options.ldf_loop_rows (loop/KVL rows "
        "on meshed parts); unset leaves gtopt's default (off)",
    )
    parser.add_argument(
        "--loss-segments",
        type=int,
        default=None,
        metavar="N",
        help="piecewise segments of the quadratic line losses (gtopt "
        "loss_segments: in total over the signed range under "
        "tangent_signed_flow, K = 8 (4 per direction); PER DIRECTION under "
        "piecewise / bidirectional / adaptive) "
        "(default: 16 with lindistflow, gtopt's default otherwise)",
    )
    parser.add_argument(
        "--reduce-series",
        action="store_true",
        help="merge series line sections through buses with nothing attached "
        "(exact series impedance; fewer LinDistFlow buses)",
    )
    parser.add_argument(
        "--no-source-impedance",
        action="store_true",
        help="put the slack directly on the source bus",
    )
    parser.add_argument(
        "--fixed-taps",
        action="store_true",
        help="keep regulator taps fixed (no tap variables)",
    )
    parser.add_argument(
        "--line-rating",
        choices=("norm", "emerg", "none"),
        default="norm",
        help="branch flow limit: normamps (default), emergamps or none",
    )
    parser.add_argument(
        "--import-cost",
        type=float,
        default=50.0,
        help="substation energy price [$/MWh] (default: 50)",
    )
    parser.add_argument(
        "--export-sink",
        action="store_true",
        help="let surplus DER export through the substation: add the "
        "source_export sink Demand at the slack bus (default: off, the "
        "feeder only imports; implied by --export-cap > 0 / --export-price)",
    )
    parser.add_argument(
        "--export-cap",
        type=float,
        default=None,
        metavar="MW",
        help="substation reverse-flow (export) cap [MW]; 0 = no export "
        "(default with --export-sink: the feeder-head rating / envelope)",
    )
    parser.add_argument(
        "--export-price",
        type=float,
        default=None,
        metavar="USD_MWH",
        help="value of exported energy [$/MWh] (the export sink's sink_price); "
        "0 = worthless surplus (curtailed), < 0 = a reverse-flow penalty "
        "(default: --import-cost)",
    )
    parser.add_argument(
        "--der-cost",
        type=float,
        default=0.0,
        help="generator / PV energy cost [$/MWh] (default: 0)",
    )
    parser.add_argument(
        "--demand-fail-cost",
        type=float,
        default=None,
        help="unserved-energy penalty [$/MWh]; unset: gtopt's default (1000)",
    )
    parser.add_argument(
        "--vmin",
        type=float,
        default=None,
        help="bus voltage lower limit [pu] (default: the "
        "circuit's normvminpu, else 0.95)",
    )
    parser.add_argument(
        "--vmax",
        type=float,
        default=None,
        help="bus voltage upper limit [pu] (default: the "
        "circuit's normvmaxpu, else 1.05)",
    )
    study = parser.add_argument_group(
        "expansion studies (imply --network-model lindistflow --time-mode daily)"
    )
    study.add_argument(
        "--study",
        choices=STUDIES,
        default="none",
        help="vad = Chilean VAD sizing core (parallel circuits, substation "
        "upgrade, BESS non-wires alternative at public CNE costs); hosting "
        "= PV hosting capacity (default: none)",
    )
    study.add_argument(
        "--growth",
        type=float,
        default=1.5,
        help="vad: demand growth factor of the dimensioning year (default: 1.5)",
    )
    study.add_argument(
        "--mip",
        action="store_true",
        help="integer expansion modules (binary circuits / BESS / PV modules)",
    )
    study.add_argument(
        "--bess-usd-kwh",
        type=float,
        default=DEFAULT_BESS_USD_KWH,
        help="vad: BESS overnight cost [USD/kWh] (assumption; default: "
        f"{DEFAULT_BESS_USD_KWH:g})",
    )
    study.add_argument(
        "--line-candidates",
        choices=LINE_CANDIDATE_MODES,
        default="parallel",
        help="vad: line-section candidates as a parallel circuit or as a "
        "heavier conductor that replaces the section (default: parallel)",
    )
    study.add_argument(
        "--conductors",
        default=None,
        metavar="R:Z:C[,...]",
        help="vad, --line-candidates replace: conductor alternatives per "
        "section as rating:impedance:cost factors, e.g. '2:0.5:1,3:0.33:1.6' "
        "(mutually exclusive per section; default: one, 2:0.5:1)",
    )
    study.add_argument(
        "--regulators",
        type=int,
        default=0,
        metavar="K",
        help="vad: line-regulator candidates on K sections of the path to the "
        "feeder end (default: 0)",
    )
    study.add_argument(
        "--discrete-taps",
        action="store_true",
        help="vad: regulator candidates with 33 discrete tap positions",
    )
    study.add_argument(
        "--capacitors",
        type=int,
        default=0,
        metavar="K",
        help="vad: switched capacitor-bank candidates at the K buses farthest "
        "from the source (default: 0)",
    )
    study.add_argument(
        "--serve-all-demand",
        action="store_true",
        help="vad: hard demand (Demand.forced): the plan serves the whole "
        "load instead of shedding at CFLD; infeasible if the candidates "
        "cannot hold the voltage band",
    )
    study.add_argument(
        "--shortlist-from",
        default=None,
        metavar="DIR",
        help="LP pre-screening: keep only the candidates the LP solution in DIR "
        "builds to at least --shortlist-threshold (plus line candidates within "
        "--shortlist-hops sections of them), e.g. before the MIP",
    )
    study.add_argument(
        "--shortlist-threshold",
        type=float,
        default=0.05,
        help="pre-screening: minimum LP build fraction kept (default: 0.05)",
    )
    study.add_argument(
        "--shortlist-hops",
        type=int,
        default=1,
        help="pre-screening: line-candidate neighbourhood in sections (default: 1)",
    )
    study.add_argument(
        "--shortlist-keep-reactive",
        action="store_true",
        help="pre-screening: keep every capacitor and regulator candidate "
        "whatever its LP fraction (the LP relaxation can hold the voltage "
        "band without them)",
    )
    study.add_argument(
        "--vad-time",
        choices=VAD_TIME_MODES,
        default="peak",
        help="vad: peak day (USD/day, default), typical days of the "
        "dimensioning year (USD/yr) or multiyear (one stage per year and "
        "typical day, discounted)",
    )
    study.add_argument(
        "--years", type=int, default=4, help="vad multiyear: horizon years"
    )
    study.add_argument(
        "--growth-rate",
        type=float,
        default=None,
        help="vad multiyear: yearly demand growth (default: growth^(1/years)-1)",
    )
    study.add_argument(
        "--typical-days",
        type=Path,
        default=None,
        help="vad: CSV name,weight,load,flatten,pv of the typical days",
    )
    study.add_argument(
        "--hosting-buses",
        default=None,
        help="hosting: comma-separated PV candidate buses (default: feeder end)",
    )
    parser.add_argument(
        "--buscoords-crs",
        default="none",
        metavar="CRS",
        help="reference system of the BusCoords file, to write the buses' "
        "WGS84 lat/lon (map metadata, not read by the LP): none (default; "
        "IEEE feeders use an abstract plane), lonlat, latlon or "
        "utm:<zone><N|S>",
    )
    parser.add_argument(
        "--buscoords",
        type=Path,
        default=None,
        metavar="FILE",
        help="bus coordinate file (default: the script's BusCoords command)",
    )
    parser.add_argument(
        "--info", action="store_true", help="print a summary of the circuit and exit"
    )
    parser.add_argument(
        "-l",
        "--log-level",
        default="INFO",
        choices=("DEBUG", "INFO", "WARNING", "ERROR", "CRITICAL"),
        help="logging level (default: INFO)",
    )
    add_color_argument(parser)
    parser.add_argument(
        "-V", "--version", action="version", version=f"%(prog)s {__version__}"
    )
    return parser


def summary(net: Network) -> str:
    """One-screen summary of the equivalent network."""
    kinds: dict[str, int] = {}
    for br in net.branches:
        kinds[br.kind] = kinds.get(br.kind, 0) + 1
    kvs = sorted({b.kv for b in net.buses.values()})
    lines = [
        f"circuit      : {net.name}",
        f"source       : {net.source_bus} {net.source_kv:g} kV, {net.source_pu:g} pu",
        f"buses        : {len(net.buses)} (kV bases {', '.join(f'{v:g}' for v in kvs)})",
        "branches     : " + ", ".join(f"{k} {v}" for k, v in sorted(kinds.items())),
        f"regulators   : {sum(1 for b in net.branches if b.regulator)}",
        f"loads        : {len(net.loads)}  "
        f"P={sum(x.p_mw for x in net.loads):.4g} MW  "
        f"Q={sum(x.q_mvar for x in net.loads):.4g} MVAr",
        f"generators   : {len(net.generators)}",
        f"storage      : {len(net.storages)}",
        f"capacitors   : {len(net.capacitors)}",
        f"loadshapes   : {len(net.loadshapes)}",
    ]
    lines += [f"warning      : {w}" for w in net.warnings]
    return "\n".join(lines)


def _limits(args: argparse.Namespace, options: dict[str, str]) -> tuple[float, float]:
    vmin = (
        args.vmin if args.vmin is not None else float(options.get("normvminpu", 0.95))
    )
    vmax = (
        args.vmax if args.vmax is not None else float(options.get("normvmaxpu", 1.05))
    )
    return vmin, vmax


def run(args: argparse.Namespace) -> int:
    """Execute the conversion for parsed *args*; return the exit code."""
    src = args.input or args.positional_input
    if src is None:
        print(
            "error: input is required: pass it positionally or via -i", file=sys.stderr
        )
        return 2
    try:
        if is_csv_feeder(Path(src)):
            circuit = DssParser().parse_text(to_dss(read_csv_feeder(Path(src))))
        else:
            circuit = parse_dss(src)
        net = build_network(
            circuit,
            scaling=args.scaling,
            line_charging=not args.no_line_charging,
            tie_switches=args.tie_switches,
        )
        if args.phase_model in ("per-phase", "coupled"):
            net = split_phases(
                net,
                impedance=args.phase_impedance,
                coupled=args.phase_model == "coupled",
            )
    except (FileNotFoundError, ValueError, DssValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    if args.info:
        print(summary(net))
        return 0
    if args.line_rating != "norm":
        for br in net.branches:
            br.rating_mva = br.emerg_mva if args.line_rating == "emerg" else None
    if args.reduce_series and args.phase_model == "coupled":
        print(
            "error: --reduce-series does not keep the mutual coupling of "
            "--phase-model coupled",
            file=sys.stderr,
        )
        return 2
    if args.reduce_series:
        logging.getLogger(__name__).info(
            "series reduction removed %d buses", reduce_series(net)
        )
    vmin, vmax = _limits(args, circuit.options)
    name = args.name or net.name
    if args.study != "none":
        args.network_model = "lindistflow"
        args.time_mode = "daily"
    sink = _export_sink(args)
    planning = build_planning(
        net,
        name=name,
        network_model=args.network_model,
        time_mode=args.time_mode,
        import_cost=args.import_cost,
        der_cost=args.der_cost,
        export_cap=args.export_cap,
        export_price=args.export_price if sink else None,
        export_sink=sink,
        demand_fail_cost=args.demand_fail_cost,
        vmin=vmin,
        vmax=vmax,
        optimize_taps=not args.fixed_taps,
        source_impedance=not args.no_source_impedance,
        loss_segments=args.loss_segments,
        ldf_loop_rows=args.ldf_loop_rows,
    )
    try:
        _place_buses(planning, circuit, net, args)
    except (FileNotFoundError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    if args.study == "vad":
        multi = args.vad_time == "multiyear"
        add_vad_candidates(
            planning,
            net,
            growth=1.0 if multi else args.growth,
            integer=args.mip,
            bess_usd_kwh=args.bess_usd_kwh,
            line_candidates=args.line_candidates,
            conductors=(
                parse_conductors(args.conductors)
                if args.conductors
                else DEFAULT_CONDUCTORS
            ),
            regulators=args.regulators,
            discrete_taps=args.discrete_taps,
            capacitors=args.capacitors,
            serve_all=args.serve_all_demand,
        )
        if args.vad_time != "peak":
            days = (
                load_days_csv(args.typical_days) if args.typical_days else DEFAULT_DAYS
            )
            levels = (
                year_levels(args.years, args.growth, args.growth_rate)
                if multi
                else [1.0]
            )
            expand_time(planning, days, levels=levels)
    elif args.study == "hosting":
        add_hosting_candidates(
            planning,
            buses=args.hosting_buses.split(",") if args.hosting_buses else None,
            integer=args.mip,
        )
    if args.study != "none" and args.shortlist_from:
        dropped = shortlist_candidates(
            planning,
            lp_build_fractions(planning, args.shortlist_from),
            threshold=args.shortlist_threshold,
            hops=args.shortlist_hops,
            keep_reactive=args.shortlist_keep_reactive,
        )
        logging.getLogger(__name__).info(
            "pre-screening dropped %d candidates", len(dropped)
        )
    out_dir = args.output_dir or Path(name)
    out_dir.mkdir(parents=True, exist_ok=True)
    out = out_dir / f"{name}.json"
    write_planning(planning, out)
    net.phase_data["branches"] = [
        {
            "name": b.name,
            "kind": b.kind,
            "bus_a": b.bus_a,
            "bus_b": b.bus_b,
            "nphases": b.nphases,
            "members": b.members,
        }
        for b in net.branches
    ]
    (out_dir / f"{name}_phases.json").write_text(
        json.dumps(net.phase_data, indent=1, default=str) + "\n", encoding="utf-8"
    )
    logging.getLogger(__name__).info("wrote %s", out)
    return 0


def _place_buses(
    planning: dict, circuit: object, net: Network, args: argparse.Namespace
) -> None:
    """Bus ``lat`` / ``lon`` from the BusCoords file (``--buscoords-crs``)."""
    if check_crs(args.buscoords_crs) == "none":
        return
    files = (
        [args.buscoords]
        if args.buscoords is not None
        else buscoords_files(
            getattr(circuit, "commands", []), getattr(circuit, "files", [])
        )
    )
    if not files:
        raise ValueError("--buscoords-crs needs a BusCoords command or --buscoords")
    coords: dict[str, tuple[float, float]] = {}
    for f in files:
        coords.update(read_buscoords(f))
    src = str(net.source_bus).lower()
    placed = apply_bus_positions(
        planning, coords, args.buscoords_crs, aliases={f"{src}_src": src}
    )
    logging.getLogger(__name__).info(
        "placed %d of %d buses", placed, len(planning["system"]["bus_array"])
    )


def _export_sink(args: argparse.Namespace) -> bool:
    """``--export-sink``, implied by ``--export-cap`` > 0 / ``--export-price``."""
    if args.export_cap is not None and args.export_cap <= 0.0:
        return False
    return bool(
        args.export_sink or args.export_cap is not None or args.export_price is not None
    )


def main(argv: list[str] | None = None) -> None:
    """Parse arguments and run."""
    args = parse_args_checked(make_parser(), argv)
    logging.basicConfig(
        level=getattr(logging, args.log_level), format="%(levelname)s %(message)s"
    )
    sys.exit(run(args))


if __name__ == "__main__":
    main()
