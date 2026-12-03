#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Large integration test: the 36-node T&D expansion of Muñoz-Delgado 2021.

Builds the full case (420 operating conditions) with
``opendss2gtopt.bench_itdep`` (input data downloaded into the user cache
on first use, SHA-256 checked), solves it with gtopt and checks it
against the published optimum of [Muñoz-Delgado et al., IEEE TSG 12(5),
2021, doi:10.1109/TSG.2021.3071385]:

* the solve is optimal;
* the total annual cost is within ``--rel-tol`` of Table II
  (103.258 M$ without DG, 95.534 M$ with DG);
* the investment items of Table II (generation and network, transmission
  and distribution) are within ``--item-tol`` M$;
* the transmission circuits built are those of Fig. 1;
* with DG, the DG sizes the paper quotes (nodes 54, 55 and 511 below
  their 5 MVA bound) are reproduced.

The split of production and load shedding between transmission and
distribution is degenerate (equal costs on both sides) and not checked.

The solver is CPLEX when gtopt has it, else HiGHS (``--solver`` forces
one).  Exit 0 = pass, 1 = check failed, 2 = run / input error.
"""

from __future__ import annotations

import argparse
import csv
import json
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path
from typing import Any

_SCRIPTS = Path(__file__).resolve().parent.parent / "scripts"
if str(_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(_SCRIPTS))

from opendss2gtopt import bench_itdep  # pylint: disable=wrong-import-position

VARIANTS = ("no_dg", "dg")
#: Transmission corridors built in Fig. 1 of the paper.
PAPER_CIRCUITS = {
    "no_dg": {(1, 5), (2, 3), (2, 6), (3, 5), (4, 6)},
    "dg": {(2, 6), (3, 5), (4, 6)},
}
#: DG sizes (MVA) the paper quotes below the 5 MVA bound.
PAPER_DG = {"w54": 3.0, "w55": 2.9, "w511": 4.2}
INVESTMENT_ITEMS = ("generation_investment", "network_investment")


def available_solvers(gtopt: Path) -> set[str]:
    """Solver names listed by ``gtopt --solvers``."""
    proc = subprocess.run(
        [str(gtopt), "--solvers"], capture_output=True, text=True, check=False
    )
    solvers: set[str] = set()
    listing = False
    for line in proc.stdout.splitlines():
        if line.startswith("Available LP solvers"):
            listing = True
            continue
        if listing:
            if not line.startswith(" ") or not line.strip():
                break
            solvers.add(line.strip())
    return solvers


def pick_solver(gtopt: Path, forced: str | None) -> str:
    """CPLEX when available, else HiGHS (or *forced*)."""
    if forced:
        return forced
    solvers = available_solvers(gtopt)
    for name in ("cplex", "highs"):
        if name in solvers:
            return name
    raise ValueError(f"neither cplex nor highs in gtopt --solvers: {solvers}")


def _status(out: Path) -> str:
    with (out / "solution.csv").open(newline="") as fh:
        rows = list(csv.DictReader(fh))
    return rows[0]["status_name"] if rows else "missing"


def built_circuits(built: list[str]) -> set[tuple[int, int]]:
    """Transmission corridors of the built candidates ``t{a}_{b}_c{k}``."""
    out: set[tuple[int, int]] = set()
    for name in built:
        if name.startswith("t") and "_c" in name:
            a, b = name[1:].split("_c")[0].split("_")
            out.add((int(a), int(b)))
    return out


def built_sizes(built: list[str]) -> dict[str, float]:
    """``{generator: MVA}`` from the ``name=xMVA`` entries."""
    return {
        name: float(size.removesuffix("MVA"))
        for name, size in (b.split("=") for b in built if "=" in b)
    }


@dataclass(frozen=True)
class Tolerances:
    """Pass bounds: total (relative), Table II items (M$), DG sizes (MVA)."""

    rel: float = 1e-4
    item: float = 0.005
    dg: float = 0.1


def _check_items(variant: str, summ: dict[str, Any], tol: float) -> list[str]:
    paper = bench_itdep.PAPER_TABLE_II[variant]
    errors: list[str] = []
    for item in INVESTMENT_ITEMS:
        for lvl, side in enumerate(("T", "D")):
            got, exp = summ["table"][item][lvl], paper[item][lvl]
            if abs(got - exp) > tol:
                errors.append(
                    f"{variant}: {item} {side} {got:.3f} vs paper {exp:.3f} M$"
                )
    return errors


def _check_plan(variant: str, built: list[str], tol: float) -> list[str]:
    errors: list[str] = []
    circuits = built_circuits(built)
    if circuits != PAPER_CIRCUITS[variant]:
        errors.append(
            f"{variant}: circuits {sorted(circuits)} vs paper "
            f"{sorted(PAPER_CIRCUITS[variant])}"
        )
    if variant == "dg":
        sizes = built_sizes(built)
        for gen, exp in PAPER_DG.items():
            got = sizes.get(gen, 0.0)
            if abs(got - exp) > tol:
                errors.append(f"dg: {gen} {got:.1f} vs paper {exp:.1f} MVA")
    return errors


def check(
    variant: str, status: str, summ: dict[str, Any], tol: Tolerances
) -> list[str]:
    """Failures of one solved variant against the paper."""
    errors: list[str] = []
    if status != "optimal":
        errors.append(f"{variant}: status {status}")
    ref = bench_itdep.PAPER_TOTAL[variant]
    total = summ["total"]
    if abs(total - ref) > tol.rel * ref:
        errors.append(
            f"{variant}: total {total:.4f} M$ vs paper {ref:.3f} "
            f"({(total - ref) / ref:+.2e} > {tol.rel:g})"
        )
    errors += _check_items(variant, summ, tol.item)
    errors += _check_plan(variant, summ["built"], tol.dg)
    return errors


def run_variant(args: argparse.Namespace, variant: str, solver: str) -> list[str]:
    """Build, solve and check one variant."""
    dg = variant == "dg"
    case = bench_itdep.build(bench_itdep.parse(bench_itdep.fetch(args.data)), dg=dg)
    case_path = args.work_dir / f"itdep36_{variant}.json"
    case_path.write_text(json.dumps(case, indent=1), encoding="utf-8")
    out = args.work_dir / f"output_{variant}"
    cmd = [
        str(args.gtopt),
        str(case_path),
        "-d",
        str(out),
        "--solver",
        solver,
        "--set",
        f"solver_options.mip_gap={args.mip_gap}",
        "--set",
        f"solver_options.threads={args.threads}",
    ]
    print("+", " ".join(cmd), flush=True)
    subprocess.run(cmd, check=True, cwd=args.work_dir)
    summ = bench_itdep.summarize(case, out)
    print(
        f"{variant}: total {summ['total']:.4f} M$ "
        f"(paper {bench_itdep.PAPER_TOTAL[variant]:.3f}); "
        f"built: {', '.join(summ['built'])}",
        flush=True,
    )
    tol = Tolerances(rel=args.rel_tol, item=args.item_tol, dg=args.dg_tol)
    return check(variant, _status(out), summ, tol)


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--gtopt", required=True, type=Path)
    ap.add_argument("--work-dir", required=True, type=Path)
    ap.add_argument("--data", type=Path, help="folder of the 36-node workbook")
    ap.add_argument("--solver", default=None, help="default: cplex, else highs")
    ap.add_argument("--variant", choices=(*VARIANTS, "both"), default="both")
    ap.add_argument("--threads", type=int, default=4)
    ap.add_argument("--mip-gap", type=float, default=1e-5)
    ap.add_argument("--rel-tol", type=float, default=1e-4)
    ap.add_argument("--item-tol", type=float, default=0.005)
    ap.add_argument("--dg-tol", type=float, default=0.1)
    args = ap.parse_args(argv)

    args.work_dir.mkdir(parents=True, exist_ok=True)
    variants = VARIANTS if args.variant == "both" else (args.variant,)
    errors: list[str] = []
    try:
        solver = pick_solver(args.gtopt, args.solver)
        for variant in variants:
            errors += run_variant(args, variant, solver)
    except (OSError, subprocess.CalledProcessError, ValueError, KeyError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2
    for err in errors:
        print(f"FAIL: {err}")
    if not errors:
        print(f"PASS: itdep36 {', '.join(variants)} reproduce the paper ({solver})")
    return 1 if errors else 0


if __name__ == "__main__":
    sys.exit(main())
