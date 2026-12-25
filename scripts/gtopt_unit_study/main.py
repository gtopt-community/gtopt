# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_unit_study`` — add a unit to a solved base and report its market.

Subcommands::

    derive  BASE.json -o DIR  (--kind K --bus B --capacity MW | --candidates CSV)
    run     BASE.json -w WORKDIR [--base-results OUT] (unit | --candidates CSV)
    stats   CASE.json RUN_OUT --unit NAME [--base-results OUT] -o REPORT_DIR

``run`` solves the base (unless ``--base-results``), derives the case,
runs SDDP cold (the reference; ``--hot`` adds a run hot-started from
the base cuts, as a comparison only: base cuts are not valid bounds once
capacity is added) and writes ``unit_study.xlsx`` + ``unit_study.md``
(+ charts) per unit.
"""

from __future__ import annotations

import argparse
import logging
import sys
from pathlib import Path

from gtopt_shared.gtopt_binary import require_gtopt_binary, resolve_gtopt_arg
from gtopt_shared.derive_case import (
    UNIT_KINDS,
    DeriveCaseError,
    UnitSpec,
    derive_case,
    read_candidates_csv,
)
from gtopt_shared.check_options import parse_args_checked

from .convergence import read_run
from .economics import Economics
from .stats import UnitStatsError
from .workflow import (
    RunConfig,
    StudyOptions,
    WorkflowError,
    report_study,
    run_base,
    run_study,
)

log = logging.getLogger(__name__)


def _add_unit_args(p: argparse.ArgumentParser) -> None:
    g = p.add_argument_group("new unit")
    g.add_argument("--kind", choices=UNIT_KINDS, help="unit technology")
    g.add_argument("--bus", help="bus uid or name")
    g.add_argument("--capacity", type=float, help="power [MW]")
    g.add_argument("--energy", type=float, help="BESS energy [MWh]")
    g.add_argument("--name", help="unit name (default NEW_<KIND>_<bus>_<MW>MW)")
    g.add_argument("--gcost", type=float, default=0.0, help="variable cost [$/MWh]")
    g.add_argument("--efficiency", type=float, default=0.95, help="BESS one-way")
    g.add_argument("--profile-from", help="donor generator (uid or name)")
    g.add_argument("--cf", type=float, help="constant capacity factor placeholder")
    g.add_argument(
        "--candidates",
        type=Path,
        help="CSV of candidates (bus, power_mw, energy_mwh, type, ...); "
        "one study per row",
    )
    g.add_argument(
        "--duration-h",
        type=float,
        help="BESS hours when a candidate row has no energy",
    )
    e = p.add_argument_group("economics")
    e.add_argument("--capex", type=float, default=0.0, help="overnight $/MW")
    e.add_argument("--energy-capex", type=float, default=0.0, help="$/MWh (BESS)")
    e.add_argument("--fixed-om", type=float, default=0.0, help="$/MW-year")
    e.add_argument("--life", type=float, default=25.0, help="economic life [y]")
    e.add_argument("--wacc", type=float, default=0.07, help="discount rate")


def _specs(args: argparse.Namespace) -> list[UnitSpec]:
    econ = {
        "capex": args.capex,
        "energy_capex": args.energy_capex,
        "fixed_om": args.fixed_om,
        "life": args.life,
        "wacc": args.wacc,
    }
    if args.candidates is not None:
        defaults: dict[str, object] = dict(econ)
        if args.kind:
            defaults["kind"] = args.kind
        if args.duration_h is not None:
            defaults["duration_h"] = args.duration_h
        return read_candidates_csv(args.candidates, defaults)
    if args.kind is None or args.bus is None or args.capacity is None:
        raise DeriveCaseError("give --kind, --bus and --capacity (or --candidates)")
    bus: int | str = int(args.bus) if str(args.bus).isdigit() else args.bus
    return [
        UnitSpec(
            kind=args.kind,
            bus=bus,
            capacity=args.capacity,
            energy=args.energy,
            name=args.name,
            gcost=args.gcost,
            efficiency=args.efficiency,
            profile_from=args.profile_from,
            cf=args.cf,
            **econ,
        )
    ]


def _run_cfg(args: argparse.Namespace) -> RunConfig:
    extra: list[str] = []
    for kv in args.set or []:
        extra += ["--set", kv]
    return RunConfig(
        gtopt=(
            (resolve_gtopt_arg(args.gtopt) or "gtopt")
            if args.dry_run
            else require_gtopt_binary(args.gtopt)
        ),
        solver=args.solver,
        extra=extra + list(args.gtopt_arg or []),
        dry_run=args.dry_run,
    )


def build_parser() -> argparse.ArgumentParser:
    """CLI parser."""
    ap = argparse.ArgumentParser(
        prog="gtopt_unit_study",
        description="Add a unit to a solved gtopt base case, re-solve SDDP "
        "(cold; --hot also hot-starts from the base cuts for comparison) and "
        "report the unit's market statistics.",
    )
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument("-v", "--verbose", action="store_true", help="INFO logs")
    sub = ap.add_subparsers(dest="cmd", required=True)

    d = sub.add_parser(
        "derive", parents=[common], help="write the derived case(s) only"
    )
    d.add_argument("base_json", type=Path)
    d.add_argument("-o", "--out", type=Path, required=True, help="output dir")
    _add_unit_args(d)

    r = sub.add_parser(
        "run", parents=[common], help="base -> derive -> cold [+ hot] SDDP -> report"
    )
    r.add_argument("base_json", type=Path)
    r.add_argument("-w", "--workdir", type=Path, required=True)
    r.add_argument(
        "--base-results", type=Path, help="solved base output dir (skip base run)"
    )
    r.add_argument(
        "--gtopt",
        default=None,
        help="gtopt binary (default: $GTOPT_BIN, else this install's gtopt)",
    )
    r.add_argument("--solver", help="LP solver plugin (cplex, highs, ...)")
    r.add_argument("--set", action="append", help="gtopt --set key=value")
    r.add_argument(
        "--gtopt-arg", action="append", help="extra raw gtopt argument (repeat)"
    )
    r.add_argument(
        "--hot-mode",
        choices=("keep", "append", "replace"),
        default="keep",
        help="cut_recovery_mode of the hot run (default keep: base cuts file "
        "untouched)",
    )
    r.add_argument(
        "--hot",
        action="store_true",
        help="also run SDDP hot-started from the base cuts (comparison only: "
        "with added capacity the base cuts overestimate the future cost, "
        "LB > UB and prices are biased up)",
    )
    r.add_argument(
        "--no-cold", action="store_true", help="skip the cold run (needs --hot)"
    )
    r.add_argument(
        "--stats-from",
        choices=("hot", "cold"),
        default=None,
        help="run that feeds the statistics (default cold; hot with --no-cold)",
    )
    r.add_argument("--tol", type=float, default=1e-3, help="gap tolerance")
    r.add_argument("--dry-run", action="store_true", help="print commands only")
    _add_unit_args(r)

    s = sub.add_parser(
        "stats", parents=[common], help="report of an already solved unit run"
    )
    s.add_argument("case_json", type=Path, help="derived case JSON")
    s.add_argument("run_out", type=Path, help="output dir of the run")
    s.add_argument("--unit", required=True, help="unit name")
    s.add_argument("--base-results", type=Path, help="base output dir (impact)")
    s.add_argument("-o", "--out", type=Path, required=True, help="report dir")
    s.add_argument("--tol", type=float, default=1e-3)
    s.add_argument("--capex", type=float, default=0.0)
    s.add_argument("--energy-capex", type=float, default=0.0)
    s.add_argument("--fixed-om", type=float, default=0.0)
    s.add_argument("--life", type=float, default=25.0)
    s.add_argument("--wacc", type=float, default=0.07)
    return ap


def _cmd_derive(args: argparse.Namespace) -> int:
    specs = _specs(args)
    for spec in specs:
        out = (
            args.out
            if len(specs) == 1
            else args.out / (spec.name or spec.default_name())
        )
        info = derive_case(args.base_json, spec, out)
        print(
            f"{info.spec.name}: {info.json_path} (bus {info.bus_name}, uid {info.uid}; "
            f"profile: {info.profile_source})"
        )
    return 0


def _cmd_run(args: argparse.Namespace) -> int:
    cfg = _run_cfg(args)
    specs = _specs(args)
    base_wall = None
    base_out = args.base_results
    if base_out is None:
        base_out, base_wall = run_base(args.base_json, args.workdir, cfg)
    opts = StudyOptions(
        hot_mode=args.hot_mode,
        run_cold=not args.no_cold,
        run_hot=args.hot,
        stats_from=args.stats_from or ("hot" if args.no_cold else "cold"),
        tol=args.tol,
    )
    for spec in specs:
        out = run_study(
            args.base_json, Path(base_out), spec, args.workdir, cfg, opts, base_wall
        )
        for kind, path in out.items():
            print(f"{spec.name}: {kind} {path}")
    return 0


def _cmd_stats(args: argparse.Namespace) -> int:
    runs = []
    if args.base_results is not None:
        runs.append(read_run(args.base_results, "base", args.tol))
    runs.append(read_run(args.run_out, args.run_out.name, args.tol))
    opts = StudyOptions(
        tol=args.tol,
        economics=Economics(
            capex=args.capex,
            energy_capex=args.energy_capex,
            fixed_om=args.fixed_om,
            life=args.life,
            wacc=args.wacc,
        ),
    )
    out = report_study(
        args.case_json, args.base_results, args.run_out, args.unit, runs, opts, args.out
    )
    for kind, path in out.items():
        print(f"{kind}: {path}")
    return 0


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s %(name)s: %(message)s",
    )
    handlers = {"derive": _cmd_derive, "run": _cmd_run, "stats": _cmd_stats}
    try:
        return handlers[args.cmd](args)
    except (DeriveCaseError, UnitStatsError, WorkflowError, FileNotFoundError) as exc:
        print(f"gtopt_unit_study: error: {exc}", file=sys.stderr)
        return 2
