"""Command line of the LNG economics cases.

``python -m gtopt_lng_econ write cases/``   write every cell directory
``python -m gtopt_lng_econ list``           cells, groups, reference status
``python -m gtopt_lng_econ table``          the price-formation table
``python -m gtopt_lng_econ recovery``       chain cost recovery by regime
``python -m gtopt_lng_econ degeneracy``     timing-degeneracy probe
``python -m gtopt_lng_econ check CELL OUT`` compare a gtopt output dir
``python -m gtopt_lng_econ marginal``       case | CMg | LMEF | λ table
``python -m gtopt_lng_econ marginal --cell C --outdir OUT``
                                          LMEF of a gtopt run vs scipy
``python -m gtopt_lng_econ goldens cases/`` e2e goldens (GTOPT_BIN, HiGHS)
``python -m gtopt_lng_econ cmake``          the add_e2e_case lines
"""

from __future__ import annotations

import argparse
import json
import shutil
import sys
from pathlib import Path

from gtopt_lng_econ.cells import all_cells, cell
from gtopt_lng_econ.checks import degeneracy, violations
from gtopt_lng_econ.lp_ref import dual_intervals, solve
from gtopt_lng_econ.marginal import (
    fill_dual,
    finite_difference,
    mismatches,
    readme_lines,
    summary_table,
)
from gtopt_lng_econ.model import to_planning
from gtopt_lng_econ.outputs import STREAMS, MissingOutputError, read_result
from gtopt_lng_econ.runner import compare, run_gtopt
from gtopt_lng_econ.writer import price_table, recovery_table, write_cell
from gtopt_shared import output_reader
from gtopt_shared.check_options import parse_args_checked


def _cmd_write(args: argparse.Namespace) -> int:
    for c in all_cells():
        if args.only and c.name not in args.only:
            continue
        print(write_cell(c, Path(args.cases_dir)))
    return 0


def _cmd_list(_: argparse.Namespace) -> int:
    for c in all_cells():
        res = solve(c.case)
        obj = f"{res.objective:,.2f} USD" if res.status == "optimal" else ""
        print(f"{c.group:22s} {c.name:34s} {res.status:10s} {obj}")
    return 0


def _cmd_table(_: argparse.Namespace) -> int:
    sys.stdout.write(price_table(all_cells()))
    return 0


def _cmd_recovery(_: argparse.Namespace) -> int:
    sys.stdout.write(recovery_table(all_cells()))
    return 0


def _cmd_degeneracy(_: argparse.Namespace) -> int:
    for c in all_cells():
        cases = {"": c.case, **{f"_{k}": v for k, v in c.variants.items()}}
        for suffix, case in cases.items():
            probe = degeneracy(case)
            if not probe:
                continue
            spread = max(v for k, v in probe.items() if k != "objective_gap")
            flag = "DEGENERATE" if spread > 1.0 else "unique"
            print(f"{c.name + suffix:44s} {flag:10s} max Δvolume {spread:10.1f} m³")
    return 0


def _cmd_check(args: argparse.Namespace) -> int:
    c = cell(args.cell)
    if args.planning:
        planning = json.loads(Path(args.planning).read_text(encoding="utf-8"))
    else:
        planning = to_planning(c.case)
    try:
        got = read_result(Path(args.outdir), planning, require=c.compare)
    except MissingOutputError as exc:
        print(f"FAIL: {exc}")
        return 1
    cmp = compare(solve(c.case), got, c.compare, intervals=dual_intervals(c.case))
    bad = violations(c.case, got) if got.status == "optimal" else []
    for line in cmp.mismatches + bad:
        print(line)
    print("OK" if cmp.ok and not bad else "FAIL")
    return 0 if cmp.ok and not bad else 1


def _cmd_marginal(args: argparse.Namespace) -> int:
    """Summary table, or one cell's LMEF from a gtopt run vs scipy."""
    if args.cell is None:
        sys.stdout.write(summary_table([(c.name, c.case) for c in all_cells()]))
        return 0
    c = cell(args.cell)
    base = solve(c.case)
    m = finite_difference(c.case, base)
    got = base
    if args.outdir:
        planning = to_planning(c.case)
        got = read_result(Path(args.outdir), planning)
    m = fill_dual(c.case, got, m) if m.status == "optimal" else m
    print("\n".join(readme_lines(c.case, m)))
    bad = mismatches(m, args.tol)
    for line in bad:
        print(line)
    print("OK" if not bad else "FAIL")
    return 0 if not bad else 1


#: Extra golden streams per compared Result field (besides its own).
GOLDEN_EXTRA: dict[str, tuple[str, ...]] = {
    "gen": ("LngTerminal/energy_sol",),
}


def _cmd_goldens(args: argparse.Namespace) -> int:
    """Run gtopt (HiGHS) on every e2e cell and keep the compared CSVs."""
    rc = 0
    for c in all_cells():
        if not c.e2e or (args.only and c.name not in args.only):
            continue
        planning = to_planning(c.case)
        work = Path(args.workdir) / c.name
        out = run_gtopt(planning, work, args.solver)
        got = read_result(out, planning, fields=c.compare)
        cmp = compare(solve(c.case), got, c.compare, intervals=dual_intervals(c.case))
        if not cmp.ok:
            print(f"{c.name}: gtopt ≠ reference: {cmp.mismatches[:5]}")
            rc = 1
            continue
        dest = Path(args.cases_dir) / c.name / "output"
        dest.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(out / "solution.csv", dest / "solution.csv")
        for key in c.compare:
            for stem in (STREAMS[key].stem, *GOLDEN_EXTRA.get(key, ())):
                ref = output_reader.find_stream(out, stem)
                for src in ref.paths if ref is not None else ():
                    rel = src.relative_to(out)
                    (dest / rel).parent.mkdir(parents=True, exist_ok=True)
                    shutil.copyfile(src, dest / rel)
        print(f"{c.name}: goldens in {dest}")
    return rc


def _cmd_cmake(_: argparse.Namespace) -> int:
    """The add_e2e_case lines of the e2e cells."""
    for c in all_cells():
        if c.e2e:
            print(f"add_e2e_case({c.name} {c.name}.json)")
    return 0


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    parser = argparse.ArgumentParser(prog="gtopt_lng_econ", description=__doc__)
    sub = parser.add_subparsers(dest="cmd", required=True)
    w = sub.add_parser("write", help="write the case directories")
    w.add_argument("cases_dir")
    w.add_argument("--only", nargs="*", default=None)
    w.set_defaults(func=_cmd_write)
    sub.add_parser("list", help="list the cells").set_defaults(func=_cmd_list)
    sub.add_parser("table", help="price table").set_defaults(func=_cmd_table)
    sub.add_parser("recovery", help="chain cost recovery").set_defaults(
        func=_cmd_recovery
    )
    sub.add_parser("degeneracy", help="degeneracy probe").set_defaults(
        func=_cmd_degeneracy
    )
    k = sub.add_parser("check", help="check a gtopt output directory")
    k.add_argument("cell")
    k.add_argument("outdir")
    k.add_argument("--planning", default=None)
    k.set_defaults(func=_cmd_check)
    mg = sub.add_parser("marginal", help="CMg / LMEF / λ (scipy, gtopt)")
    mg.add_argument("--cell", default=None)
    mg.add_argument("--outdir", default=None, help="gtopt output dir")
    mg.add_argument("--tol", type=float, default=1.0e-3, help="tCO2e/MWh")
    mg.set_defaults(func=_cmd_marginal)
    g = sub.add_parser("goldens", help="e2e goldens from gtopt (GTOPT_BIN)")
    g.add_argument("cases_dir")
    g.add_argument("--workdir", default="lng_econ_runs")
    g.add_argument("--solver", default="highs")
    g.add_argument("--only", nargs="*", default=None)
    g.set_defaults(func=_cmd_goldens)
    sub.add_parser("cmake", help="add_e2e_case lines").set_defaults(func=_cmd_cmake)
    args = parse_args_checked(parser, argv)
    return int(args.func(args))


if __name__ == "__main__":
    raise SystemExit(main())
