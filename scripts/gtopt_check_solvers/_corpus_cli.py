# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_check_solvers --corpus``: run the small-case solver corpus.

See ``docs/solver-corpus.md`` for the corpus layout and the
meta.json schema.
"""

from __future__ import annotations

import argparse
import os
import shutil
from pathlib import Path

from gtopt_check_json._terminal import console, print_section

from ._corpus import (
    AUTO_SOLVER,
    GPU_SOLVERS,
    NATIVE_CLI_NAMES,
    CorpusError,
    RunConfig,
    RunResult,
    default_solver,
    default_work_root,
    gpu_present,
    gtopt_has_solve_mps,
    load_corpus,
    native_version,
    run_corpus,
)
from ._corpus_report import (
    exit_code,
    format_details,
    format_matrix,
    summary,
    to_json,
    write_json,
)
from ._solver_tests import SolverListing

#: Corpus location relative to the checkout root.
CORPUS_RELPATH = Path("test") / "fixtures" / "solver_corpus"

#: Exit code for usage / setup errors (bad corpus, unknown solver).
EXIT_USAGE = 2


def add_corpus_arguments(parser: argparse.ArgumentParser) -> None:
    """Register the ``--corpus`` options on *parser*."""
    grp = parser.add_argument_group(
        "solver corpus",
        "Solve the small-case solver corpus (test/fixtures/solver_corpus) "
        "and print a case x solver matrix.  --solver all = every "
        "available solver, auto = gtopt's default; without --solver: "
        "$GTOPT_TEST_SOLVERS, else $GTOPT_SOLVER, else auto.",
    )
    grp.add_argument(
        "--corpus",
        nargs="?",
        const="",
        default=None,
        metavar="DIR",
        help="run the corpus (default DIR: <checkout>/test/fixtures/solver_corpus)",
    )
    grp.add_argument(
        "--case",
        action="append",
        default=None,
        dest="cases",
        metavar="ID",
        help="corpus case id to run (repeatable; default: all)",
    )
    grp.add_argument(
        "--json-out",
        default=None,
        metavar="PATH",
        help="also write the results as JSON to PATH",
    )
    grp.add_argument(
        "--native",
        action="store_true",
        default=False,
        help=(
            "also solve MPS entries with the solvers' own CLIs (highs, "
            "cplex, cuopt_cli; looked up on PATH or given by --native-cli), "
            "next to the default gtopt --solve-mps run"
        ),
    )
    grp.add_argument(
        "--native-cli",
        action="append",
        default=[],
        metavar="SOLVER=PATH",
        help="native CLI of a solver, e.g. highs=~/opt/highs-1.16.1/bin/highs",
    )
    grp.add_argument(
        "--stall-seconds",
        type=float,
        default=None,
        metavar="S",
        help="flag runs longer than S seconds as stalled (default: per case)",
    )
    grp.add_argument(
        "--kill-after",
        type=float,
        default=None,
        metavar="S",
        help=(
            "administrative cap: kill a run after S seconds (outcome "
            "'stall').  Off by default: solves are never timed out; "
            "known-hang cases are skipped unless this is given"
        ),
    )
    grp.add_argument(
        "--work-dir",
        default=None,
        metavar="DIR",
        help="where runs write their outputs (default: a new dir in $TMPDIR)",
    )
    grp.add_argument(
        "--keep-work",
        action="store_true",
        default=False,
        help="keep the work dir even when every run passes",
    )
    grp.add_argument(
        "--no-strict-xpass",
        action="store_true",
        default=False,
        help="an unexpected pass (XPASS) does not fail the run",
    )


def find_checkout_root(start: Path | None = None) -> Path | None:
    """The checkout root above *start* (the one holding the corpus)."""
    here = (start or Path(__file__)).resolve()
    for parent in [here, *here.parents]:
        if (parent / CORPUS_RELPATH).is_dir():
            return parent
    return None


def requested_solvers(cli: list[str] | None) -> list[str]:
    """--solver values, else $GTOPT_TEST_SOLVERS, else $GTOPT_SOLVER, else auto."""
    if cli:
        names = cli
    elif os.environ.get("GTOPT_TEST_SOLVERS", "").strip():
        names = os.environ["GTOPT_TEST_SOLVERS"].split(",")
    elif os.environ.get("GTOPT_SOLVER", "").strip():
        names = [os.environ["GTOPT_SOLVER"]]
    else:
        names = [AUTO_SOLVER]
    out: list[str] = []
    for name in names:
        name = name.strip()
        if name and name not in out:
            out.append(name)
    return out


def resolve_solvers(
    names: list[str], listing: SolverListing, *, has_gpu: bool
) -> tuple[list[str], list[str]]:
    """(solvers to run, unavailable explicit names).

    ``all`` expands to every available solver, ``auto`` to gtopt's
    default (:func:`default_solver`).  A GPU
    solver on a host without a GPU is kept (its runs are skipped with a
    reason) instead of being an error.
    """
    out: list[str] = []
    missing: list[str] = []
    for name in names:
        if name == "all":
            out += [s for s in listing.solvers if s not in out]
        elif name == AUTO_SOLVER:
            default = default_solver(listing.solvers)
            if not default:
                missing.append(name)
            elif default not in out:
                out.append(default)
        elif name in listing.solvers:
            if name not in out:
                out.append(name)
        elif name in GPU_SOLVERS and not has_gpu:
            out.append(name)
        else:
            missing.append(name)
    return out, missing


def native_clis(specs: list[str], solvers: list[str]) -> dict[str, str]:
    """SOLVER=PATH specs, then PATH lookups for the remaining solvers."""
    clis: dict[str, str] = {}
    for spec in specs:
        name, sep, path = spec.partition("=")
        if not sep or not name or not path:
            raise CorpusError(f"--native-cli expects SOLVER=PATH, got '{spec}'")
        clis[name] = str(Path(path).expanduser())
    for solver in solvers:
        if solver in clis or solver not in NATIVE_CLI_NAMES:
            continue
        found = shutil.which(NATIVE_CLI_NAMES[solver])
        if found:
            clis[solver] = found
    return clis


def _print_progress(result: RunResult) -> None:
    console().print(
        f"  {result.verdict:<5} {result.case} / {result.solver} "
        f"({result.path}) {result.outcome} {result.wall_s:.1f}s",
        markup=False,
        highlight=False,
        soft_wrap=True,
    )


def run_corpus_cli(
    args: argparse.Namespace, gtopt_bin: str, listing: SolverListing
) -> int:
    """Run the corpus as configured by *args*; return the exit code."""
    con = console()
    root = find_checkout_root()
    corpus_dir = Path(args.corpus) if args.corpus else None
    if corpus_dir is None:
        if root is None:
            con.print("[err]Error:[/err] no checkout found; pass --corpus DIR")
            return EXIT_USAGE
        corpus_dir = root / CORPUS_RELPATH
    if root is None:
        root = find_checkout_root(corpus_dir)
    try:
        entries = load_corpus(corpus_dir, root, args.cases)
    except CorpusError as exc:
        con.print(f"[err]Error:[/err] {exc}", markup=True)
        return EXIT_USAGE

    has_gpu = gpu_present()
    solvers, missing = resolve_solvers(
        requested_solvers(args.solvers), listing, has_gpu=has_gpu
    )
    if missing:
        con.print(
            f"[err]Error:[/err] solver(s) not available: {', '.join(missing)} "
            f"(available: {', '.join(listing.solvers) or 'none'})"
        )
        for line in listing.problems:
            con.print(f"    {line}", style="dim", markup=False, highlight=False)
        return EXIT_USAGE

    try:
        clis = native_clis(args.native_cli, solvers) if args.native else {}
    except CorpusError as exc:
        con.print(f"[err]Error:[/err] {exc}")
        return EXIT_USAGE

    work_root = Path(args.work_dir) if args.work_dir else default_work_root()
    cfg = RunConfig(
        gtopt_bin=gtopt_bin,
        work_root=work_root,
        kill_after=args.kill_after,
        stall_seconds=args.stall_seconds,
        native_clis=clis,
        versions=dict(listing.versions),
        native_versions={s: native_version(s, c) for s, c in clis.items()},
        solve_mps=gtopt_has_solve_mps(gtopt_bin),
    )
    print_section("gtopt_check_solvers — solver corpus")
    con.print(f"  corpus : {corpus_dir} ({len(entries)} cases)", markup=False)
    con.print(f"  solvers: {', '.join(solvers)}", markup=False)
    con.print(f"  work   : {work_root}", markup=False)
    if not cfg.solve_mps and any(e.kind == "mps" for e in entries):
        con.print(
            "  note   : this gtopt has no --solve-mps; MPS cases run only "
            "with --native",
            markup=False,
        )
    for solver, cli in clis.items():
        ver = cfg.native_versions.get(solver) or "?"
        con.print(f"  native : {solver} {ver} = {cli}", markup=False)
    results = run_corpus(
        entries,
        solvers,
        cfg,
        native=args.native,
        has_gpu=has_gpu,
        progress=_print_progress,
    )
    con.print()
    con.print(format_matrix(results), markup=False, highlight=False, soft_wrap=True)
    details = format_details(results)
    if details:
        con.print()
        con.print(details, markup=False, highlight=False, soft_wrap=True)
    counts = summary(results)
    con.print()
    con.print(
        "  " + ", ".join(f"{k} {v}" for k, v in counts.items()),
        markup=False,
    )
    if args.json_out:
        write_json(
            Path(args.json_out),
            to_json(
                results,
                gtopt_bin=gtopt_bin,
                versions=cfg.versions,
                corpus_dir=corpus_dir,
            ),
        )
    code = exit_code(results, strict_xpass=not args.no_strict_xpass)
    if code == 0 and not args.keep_work and not args.work_dir:
        shutil.rmtree(work_root, ignore_errors=True)
    else:
        con.print(f"  outputs kept in {work_root}", markup=False)
    return code
