# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line: ``python -m mpdist2gtopt``.

Write the gtopt planning of a benchmark::

    mpdist2gtopt build case33bw -o case33bw.json

Solve it with gtopt (``$GTOPT_BIN``) and score the configuration with the
exact AC power flow, next to the published optimum::

    mpdist2gtopt run case33bw --solver highs --work DIR [--json score.json]

Exact AC losses of a configuration (open branch numbers)::

    mpdist2gtopt ac case33bw --open 7,9,14,32,37

The MATPOWER files are downloaded from the pinned MATPOWER release into
``--cache`` (default ``~/.cache/gtopt/matpower``).
"""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from gtopt_shared.check_options import parse_args_checked

from .acflow import radial_power_flow
from .build import BuildOptions, build_planning
from .cases import BENCHMARKS, Benchmark, add_ties
from .matpower import MpCase, load_case
from .run import find_gtopt, read_solution, run_gtopt, score, score_json

DEFAULT_CACHE = Path.home() / ".cache" / "gtopt" / "matpower"


def load_benchmark(name: str, cache: Path) -> tuple[Benchmark, MpCase]:
    """The benchmark and its feeder (with any extra ties appended)."""
    bench = BENCHMARKS[name]
    case = load_case(bench.matpower, cache)
    case.name = bench.name
    return bench, add_ties(case, bench.extra_ties)


def _build_options(ns: argparse.Namespace) -> BuildOptions:
    return BuildOptions(
        loss_segments=ns.loss_segments,
        q_loss_segments=ns.q_loss_segments,
        switchable=ns.switchable,
        rating_mva=ns.rating_mva,
        vmin_pu=ns.vmin,
        radiality_form=ns.radiality_form,
        big_m=ns.big_m,
        ac_check=ns.ac_check,
        threads=ns.threads,
    )


def _parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="mpdist2gtopt",
        description="MATPOWER distribution reconfiguration benchmarks -> "
        "gtopt LinDistFlow MIP, solved and scored with an exact AC flow",
    )
    ap.add_argument(
        "--cache",
        type=Path,
        default=DEFAULT_CACHE,
        help="download cache of the MATPOWER cases (default: %(default)s)",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)
    names = sorted(BENCHMARKS)

    def model_args(p: argparse.ArgumentParser) -> None:
        p.add_argument("benchmark", choices=names)
        p.add_argument(
            "--loss-segments",
            type=int,
            default=32,
            help="segments of the piecewise P-loss model (default: %(default)s)",
        )
        p.add_argument(
            "--q-loss-segments",
            type=int,
            default=32,
            help="segments of the Q-loss model, ldf_q_loss_segments (default: %(default)s)",
        )
        p.add_argument(
            "--switchable",
            choices=("all", "ties"),
            default="all",
            help="every branch switchable, or only the ties (default: %(default)s)",
        )
        p.add_argument(
            "--rating-mva",
            type=float,
            default=None,
            help="branch rating (default: 1.1 x total apparent load)",
        )
        p.add_argument("--vmin", type=float, default=None, help="override vmin_pu")
        p.add_argument(
            "--radiality-form",
            choices=("scf", "st_scf", "mcf_st"),
            default="scf",
            help="model_options.ldf_radiality_form (default: %(default)s)",
        )
        p.add_argument(
            "--big-m",
            choices=("bounds", "circuit"),
            default="bounds",
            help="model_options.ldf_big_m (default: %(default)s)",
        )
        p.add_argument(
            "--ac-check",
            choices=("off", "report"),
            default="report",
            help="model_options.ldf_ac_check (default: %(default)s)",
        )
        p.add_argument("--threads", type=int, default=6, help="solver threads")

    bp = sub.add_parser("build", help="write the gtopt planning JSON")
    model_args(bp)
    bp.add_argument("-o", "--output", type=Path, required=True, help="planning JSON")

    rp = sub.add_parser("run", help="build, solve with gtopt, score")
    model_args(rp)
    rp.add_argument(
        "--solver",
        default="highs",
        help="LP / MIP solver plugin (default: %(default)s)",
    )
    rp.add_argument(
        "--work",
        type=Path,
        required=True,
        help="work directory (case.json, out/)",
    )
    rp.add_argument("--json", type=Path, help="write the score here")
    rp.add_argument(
        "--no-solve",
        action="store_true",
        help="score the existing <work>/out instead of solving again",
    )

    acp = sub.add_parser("ac", help="exact AC losses of a configuration")
    acp.add_argument("benchmark", choices=names)
    acp.add_argument(
        "--open",
        default="",
        help="comma separated open branches (default: the normally open ties)",
    )
    return ap


def main(argv: list[str] | None = None) -> int:
    """Entry point."""
    ns = parse_args_checked(_parser(), argv)
    bench, case = load_benchmark(ns.benchmark, ns.cache)
    if ns.cmd == "ac":
        opened = (
            [int(tok) for tok in ns.open.split(",") if tok.strip()]
            if ns.open
            else case.tie_indices()
        )
        res = radial_power_flow(case, opened)
        print(
            f"{bench.name}: open {opened}: loss {res.loss_kw:.3f} kW, "
            f"Vmin {res.vmin:.4f} p.u. at bus {res.vmin_bus}"
        )
        return 0
    planning = build_planning(case, _build_options(ns))
    if ns.cmd == "build":
        ns.output.write_text(json.dumps(planning, indent=1), encoding="utf-8")
        print(f"wrote {ns.output}")
        return 0
    if ns.no_solve:  # rescore an earlier run of the same work dir
        planning = json.loads((ns.work / "case.json").read_text(encoding="utf-8"))
        out, wall = ns.work / "out", 0.0
    else:
        out, wall = run_gtopt(find_gtopt(), planning, ns.work, ns.solver)
    switchable = {
        ln["uid"] for ln in planning["system"]["line_array"] if ln.get("switchable")
    }
    sol = read_solution(case, out, wall, switchable)
    result = score(bench, case, sol, ns.solver)
    text = score_json(result)
    if ns.json:
        ns.json.write_text(text, encoding="utf-8")
    print(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
