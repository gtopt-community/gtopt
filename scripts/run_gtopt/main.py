# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Main entry point for run_gtopt — smart gtopt wrapper."""

from __future__ import annotations

import argparse
import json
import logging
import os
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import Callable

from gtopt_config import get_version
from gtopt_shared.parallel import (
    apply_cpu_quota,
    detected_cores,
    resolve_workers,
    workers_arg,
)
from gtopt_shared.status import STATUS_FILE, read_status
from gtopt_shared.json_input import load_json, logical_json_path, resolve_json_path
from gtopt_shared.gtopt_binary import (
    find_gtopt_binary,
    find_plexos2gtopt,
    find_plp2gtopt,
    not_found_hint,
)
from gtopt_shared.arg_types import int_at_least
from gtopt_shared.check_options import parse_args_checked

from ._attach import (
    list_runs,
    print_run_list,
    resolve_target,
    run_attach_loop,
)
from ._stop import stop_run
from ._checks import (
    available_checks,
    final_summary_lines,
    run_postflight_checks,
    run_preflight_checks,
)
from ._detect import (
    CaseType,
    detect_case_type,
    infer_gtopt_dir,
    infer_plexos_gtopt_dir,
    plexos_stem,
)
from ._environment import detect_compression_codec, detect_cpu_count
from ._export import EXPORT_PROVENANCE, export_provenance
from ._levelwatch import LevelWatcher
from ._outcome import NOT_CONVERGED, STOPPED, classify
from ._paths import options_block, remove_stale_run_files, resolve_output_dir
from ._runner import (
    report_solution,
    run_gtopt,
    run_plexos2gtopt,
    run_plp2gtopt,
)
from ._postproc import (
    CMG_LEVELS,
    MARKET_PRESETS,
    PRICING_MODES,
    MarketPreset,
    gtopt_market_args,
    market_table,
    parse_postproc,
    print_report,
    resolve_market,
    run_final_postproc,
)
from ._sanitize import (
    certified_overrides,
    is_certified_case,
    sanitize_json,
    sanitized_path_for,
)
from ._signing import (
    ResealError,
    RunSigner,
    reseal_run,
    verify_run,
    withdraw_certificate,
)
from ._stage import (
    CUT_SHARING,
    MIP_BOUNDARY_MODES,
    MIP_CUT_FILTERS,
    MIP_SOLVER_OPTIONS,
    STAGE_REPORT,
    STAGES,
    StageError,
    StageOptions,
    StageRun,
    finish_stage,
    prepare_stage,
)
from ._tui import UI_MODES, is_interactive, set_ui_mode

__version__ = get_version()

log = logging.getLogger(__name__)


_DESCRIPTION = """\
Smart wrapper for the gtopt solver.

Detects PLP and gtopt case directories, runs conversions when needed,
and passes appropriate runtime options to the solver.

Checks (see --list-checks; --no-check skips all but check_output):
  json_syntax    JSON syntax validation               (pre, default on)
  input_files    input file existence and readability (pre, default on)
  output_dir     output directory writability         (pre, default on)
  check_json     gtopt_check_json --info + full validation
                                                      (pre, opt-in: slow;
                                    --enable-check check_json)
  check_lp       analyse error LP files with gtopt_check_lp  (post, on)
  check_output   validate the solver output                  (post, ALWAYS:
                 after every run, also a failed one with output; only
                 --disable-check check_output or --skip-all-checks stop it)

Examples:
  run_gtopt plp_case_2y            # PLP case: convert + solve
  run_gtopt gtopt_case_2y          # gtopt case: solve directly
  run_gtopt gtopt_case_2y.json     # explicit JSON file: pass to gtopt
  run_gtopt                        # auto-detect from CWD
"""

_EPILOG = """\
Passing options to gtopt:
  Everything after a bare "--" goes to the gtopt binary unchanged:
    run_gtopt case -- --solver highs
    run_gtopt case -- --set sddp_options.max_iterations=20
    run_gtopt case -- --set use_single_bus=true --stats
  See "gtopt --help" for the solver's own options.

Watching a run:
  run_gtopt --list           live gtopt runs (from the run registry)
  run_gtopt --attach [PID]   this dashboard on an already-running gtopt
  gtopt_monitor --status-file <output>/solver_status.json
                             charts of the same status file (matplotlib;
                             --no-gui prints one line per poll)

Interrupting a run (each Ctrl-C, SIGTERM or SIGHUP to run_gtopt is
forwarded to gtopt as one SIGTERM; nothing is timed out before the 3rd):
  1st Ctrl-C   graceful stop: SDDP finishes/abandons the pass, saves cuts
               and writes the outputs; a MIP writes its incumbent
  2nd Ctrl-C   fast stop: skip optional outputs (simulation pass, solution
               files); cuts and status are still saved
  3rd Ctrl-C   immediate exit; SIGKILL follows 10 s later if gtopt is
               still running, or at once on a 4th Ctrl-C
  Ctrl-Z       suspend gtopt (and the dashboard); fg / bg resumes both
  SIGUSR1      (to run_gtopt) forwarded: gtopt saves a checkpoint (cuts +
               status) and keeps running; SIGUSR2: one status log line
  In the dashboard, 's' = graceful stop at the next SDDP iteration (stop
  request file) and 'q' = one stop request like Ctrl-C (asks y/N once the
  run is older than a minute).

Exit status:
  0        gtopt succeeded (also after an 's' stop-request-file stop; the
           final banner says whether the run converged)
  1        gtopt: non-optimal solution or CLI error
  2        gtopt: input error; run_gtopt: usage error, missing gtopt /
           converter binary, failed pre-flight checks or JSON sanitizing
  3        gtopt: internal error (unexpected exception, solver crash)
  N        a converter's (plp2gtopt / plexos2gtopt) non-zero exit code
  4        gtopt stopped on request, outputs complete (not a crash); also
           with --fail-on-not-converged: gtopt exited 0 but the SDDP run
           did not converge (iteration limit or graceful stop)
  5        gtopt stopped on request, outputs incomplete (fast stop)
  6        gtopt exited immediately on request (3rd stop request)
  127      the gtopt binary could not be started
  128+N    gtopt was killed by signal N (134 SIGABRT, 137 SIGKILL / out
           of memory, 139 SIGSEGV, 143 SIGTERM); a Ctrl-C before gtopt
           starts (pre-flight, conversion) exits 130
"""


_LOG_LEVELS = ["DEBUG", "INFO", "WARNING", "ERROR"]


def _signal_handler(sig, _frame):
    signame = signal.strsignal(sig)
    print(f"\nCaught signal {signame}. Exiting...", file=sys.stderr)
    sys.exit(128 + sig)


def make_parser() -> argparse.ArgumentParser:
    """Build and return the argument parser."""
    parser = argparse.ArgumentParser(
        prog="run_gtopt",
        description=_DESCRIPTION,
        epilog=_EPILOG,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "case",
        nargs="?",
        default=None,
        metavar="CASE",
        help=(
            "PLP directory, gtopt directory, or JSON file. "
            "When omitted, auto-detects from the current directory."
        ),
    )
    parser.add_argument(
        "-t",
        "--threads",
        type=int_at_least(0),
        default=None,
        metavar="N",
        help=(
            "solver thread count, written to solver_options.threads in the "
            "sanitized JSON (default: the CPU count; plain gtopt would use "
            "the solver's own default)"
        ),
    )
    parser.add_argument(
        "--solver",
        default=None,
        metavar="NAME",
        help=(
            "LP solver plugin, forwarded as gtopt --solver NAME (cplex, "
            "highs, mindopt, cbc, clp, ...; default: $GTOPT_SOLVER or "
            "gtopt's auto-detection; see 'gtopt --solvers')"
        ),
    )
    parser.add_argument(
        "--kappa-mode",
        choices=("off", "estimate", "exact"),
        default=None,
        help=(
            "basis condition number (kappa) after each solve, forwarded as "
            "gtopt --set solver_options.kappa_mode=MODE.  Use 'exact' for "
            "verification / study runs (costly on large cases); default: "
            "$GTOPT_KAPPA_MODE or gtopt's compiled default (off in release "
            "builds)"
        ),
    )
    parser.add_argument(
        "-C",
        "--compression",
        default=None,
        metavar="CODEC",
        help=(
            "override the output compression codec (Parquet: zstd, snappy, "
            "lz4, gzip, none; CSV: zstd, gzip, none).  Default: leave the "
            "case's output_compression / gtopt's own default (zstd)"
        ),
    )
    parser.add_argument(
        "--convert-dir",
        "-o",
        "--output-dir",
        dest="output_dir",
        type=Path,
        default=None,
        metavar="DIR",
        help=(
            "where PLP / PLEXOS conversion writes the gtopt case "
            "(default: gtopt_NAME next to plp_NAME).  Not gtopt's solve "
            "output directory: use -- --set output_directory=DIR for that.  "
            "-o / --output-dir are kept as aliases"
        ),
    )
    parser.add_argument(
        "--plp-args",
        default=None,
        metavar="ARGS",
        help=(
            "extra arguments to pass to plp2gtopt "
            "(quote the whole string, e.g. '--plp-args \"-y 1 -s 5\"')"
        ),
    )
    parser.add_argument(
        "--plexos-args",
        default=None,
        metavar="ARGS",
        help=(
            "extra arguments to pass to plexos2gtopt "
            "(quote the whole string, e.g. "
            "'--plexos-args \"--pampl-uc-mode soft\"')"
        ),
    )
    parser.add_argument(
        "--check",
        action=argparse.BooleanOptionalAction,
        default=True,
        help=(
            "run the pre-/post-flight checks: JSON syntax, input files, "
            "output directory, error-LP analysis (default: enabled; the "
            "slow gtopt_check_json validation is opt-in via --enable-check "
            "check_json).  --no-check skips them all EXCEPT the output "
            "validation (check_output), which runs after every gtopt run"
        ),
    )
    parser.add_argument(
        "--skip-all-checks",
        action="store_true",
        default=False,
        help=(
            "the old --no-check: skip every check, the output validation "
            "(check_output, negative-dual report) included; logs a warning"
        ),
    )
    parser.add_argument(
        "--strict",
        action="store_true",
        default=False,
        help="abort on any warning during pre-flight checks",
    )
    parser.add_argument(
        "--check-workers",
        type=workers_arg,
        default=None,
        metavar="N",
        help=(
            "workers of the pre-/post-flight checks (independent checks run "
            "concurrently; passed to check_output as --workers); 1 = the "
            "serial path.  Default: auto = $GTOPT_CHECK_WORKERS, else the "
            "cores given to gtopt (--threads, -- --threads / --set "
            "solver_options.threads=N, -- --cpu-quota PCT, a -- --cpu-factor "
            "below 1), else every core gtopt detects"
        ),
    )
    parser.add_argument(
        "--output-checks",
        choices=OUTPUT_CHECK_MODES,
        default=DEFAULT_OUTPUT_CHECKS,
        help=(
            "output checks at EVERY cascade level and on the final output: "
            "cheap (default: negative LMPs with their attribution, "
            "unserved demand, loss / bidirectional-flow symptoms, battery "
            "simultaneity, hydro generation and spill at a negative price, "
            "seepage, LB/UB/gap per level; a cascade also gets --set "
            "cascade_options.write_level_outputs=true unless the case or "
            "the gtopt args set it), full (adds the negative-price "
            "pockets, forced injections and the loss above the physical "
            "curve; also --write-out sol,dual,rc,extras:Line unless "
            "write_out is set) or off.  Reports: <out>/checks/<level>.json "
            "and <out>/checks/summary.json"
        ),
    )
    all_checks = available_checks()
    all_names = sorted(set(all_checks["pre"]) | set(all_checks["post"]))
    parser.add_argument(
        "--enable-check",
        action="append",
        default=None,
        metavar="NAME",
        help=(
            "run only the named check(s) (may repeat; replaces the default "
            f"set). Available: {', '.join(all_names)}; see --list-checks"
        ),
    )
    parser.add_argument(
        "--disable-check",
        action="append",
        default=None,
        metavar="NAME",
        help=(
            "disable a specific check (may repeat); --disable-check "
            "check_output is the only way, besides --skip-all-checks, to "
            "turn the output validation off (logs a warning)"
        ),
    )
    parser.add_argument(
        "--list-checks",
        action="store_true",
        default=False,
        help="list available checks and exit",
    )
    # ── Attach / discovery (no subprocess; observer-mode TUI) ──
    # The C++ solver writes ``$XDG_CACHE_HOME/gtopt/runs/<pid>`` on its
    # first status flush.  These flags let users see which runs are
    # live and attach the same Rich TUI without launching gtopt.
    parser.add_argument(
        "--list",
        dest="list_runs",
        action="store_true",
        default=False,
        help=(
            "list live gtopt runs (PID, case, status, gap, elapsed) and exit. "
            "Reads $XDG_CACHE_HOME/gtopt/runs/."
        ),
    )
    parser.add_argument(
        "--attach",
        nargs="?",
        const="",
        default=None,
        metavar="PID|PATH",
        help=(
            "attach the dashboard to an already-running gtopt instance. "
            "Argument is a PID from --list, or a path to the case directory "
            "/ output directory / solver_status.json; without one, attaches "
            "to the only live run (or lists them when there are several). "
            "The TUI runs in "
            "observer mode: 'q' detaches without killing the solver, 's' "
            "still requests a graceful stop."
        ),
    )
    parser.add_argument(
        "--stop",
        default=None,
        metavar="PID|PATH",
        help=(
            "stop a running gtopt gracefully and wait for it to end: write "
            "<output>/sddp_stop_request.json (atomic, mode 0600, the only "
            "form gtopt trusts by default) and poll solver_status.json "
            "until it reports a terminal status.  PID from --list, or the "
            "case / output directory.  SDDP / cascade stop after the "
            "current iteration with their cuts saved; monolithic keeps the "
            "incumbent.  Use this instead of kill."
        ),
    )
    parser.add_argument(
        "--stop-wait",
        type=float,
        default=None,
        metavar="SECONDS",
        help=(
            "with --stop: wait at most SECONDS for the terminal status "
            "(exit 3 when it does not come); 0 = write the request and "
            "return.  Default: wait until the run ends."
        ),
    )
    parser.add_argument(
        "--convert-only",
        action="store_true",
        default=False,
        help="convert PLP case but do not run gtopt",
    )
    parser.add_argument(
        "--export-json",
        type=Path,
        default=None,
        metavar="FILE",
        help=(
            "write the sanitized planning JSON to FILE and keep it. "
            "The sanitized JSON includes all runtime fixes "
            "(compression codec, threads, directory overrides)."
        ),
    )
    parser.add_argument(
        "--export-provenance",
        choices=EXPORT_PROVENANCE,
        default="derived",
        help=(
            "for --export-json of a certified case: 'derived' (default) "
            "writes FILE's .derived.json, which carries the case "
            "certification when only run-environment members changed and "
            "marks the copy uncertified otherwise (check it with "
            "'gtopt-case verify FILE'); 'none' writes the plain copy only"
        ),
    )
    parser.add_argument(
        "--dry-run",
        action="store_true",
        default=False,
        help="print commands without executing",
    )
    parser.add_argument(
        "--log-level",
        default="INFO",
        choices=_LOG_LEVELS,
        metavar="LEVEL",
        help="logging verbosity: DEBUG, INFO, WARNING, ERROR (default: %(default)s)",
    )
    # Deprecated: gtopt's own -l means --lp-file, so run_gtopt's -l was a
    # trap.  Still accepted (with a warning) for existing scripts.
    parser.add_argument(
        "-l",
        dest="log_level_short",
        default=None,
        choices=_LOG_LEVELS,
        metavar="LEVEL",
        help=argparse.SUPPRESS,
    )
    parser.add_argument(
        "-V",
        "--version",
        action="version",
        version=f"%(prog)s {__version__}",
    )
    parser.add_argument(
        "--no-color",
        action="store_true",
        default=False,
        help=(
            "disable coloured output (also honoured: the NO_COLOR "
            "environment variable, TERM=dumb, and non-terminal output)"
        ),
    )
    parser.add_argument(
        "--fail-on-not-converged",
        action="store_true",
        default=False,
        help=(
            f"exit {EXIT_NOT_CONVERGED} when gtopt succeeds but the SDDP run "
            "did not converge (iteration limit or graceful stop); by default "
            "that is exit 0 and only the banner says so"
        ),
    )
    parser.add_argument(
        "--ascii",
        action="store_true",
        default=False,
        help=(
            "draw the dashboard with ASCII characters only (automatic when "
            "the locale is not UTF-8; also GTOPT_TUI_ASCII=1)"
        ),
    )
    parser.add_argument(
        "--ui",
        choices=UI_MODES,
        default="auto",
        help=(
            "display mode: 'tui' = live dashboard, 'plain' = line-oriented "
            "log output (for emacs, CI, script(1), pipes), 'auto' = "
            "dashboard when stdout is a terminal and TERM is not 'dumb' "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--sign-run",
        action="store_true",
        help=(
            "sign the run certificate gtopt_output.cert.json with a fresh "
            "per-run key and verify it after the run (proves the outputs "
            "are unchanged since the run; see docs/design/integrity.md "
            "section 7)"
        ),
    )
    parser.add_argument(
        "--sign-key",
        metavar="PATH",
        default=None,
        help=(
            "sign the run certificate with this long-term minisign key "
            "(`gtopt-case keygen`; mode 0600) instead of a per-run key"
        ),
    )
    parser.add_argument(
        "--verify-binary",
        action="store_true",
        help=(
            "before the run, check the gtopt binary and its solver plugins "
            "against the install manifest (<prefix>/share/gtopt/"
            "install-manifest.json); a mismatch stops with exit 2.  Also on "
            "with GTOPT_SECURITY_CHECKS=full"
        ),
    )
    # ── Market price convention + final-output analyses (_postproc) ──
    parser.add_argument(
        "--market",
        "--price-convention",
        dest="market",
        default=None,
        metavar="NAME",
        help=(
            "market price convention preset: "
            + ", ".join(MARKET_PRESETS)
            + " (aliases chile, peru, bolivia).  Passes gtopt "
            "--price-convention NAME (pjm / nyiso: fast-start pricing; the "
            "others: fixed) and sets how the CMg is reported (cl: with the "
            "marginal unit, so --postproc adds 'marginal').  Explicit "
            "--pricing-mode / --cmg-level / --postproc win.  See "
            "--list-markets and docs/market-price-conventions.md"
        ),
    )
    parser.add_argument(
        "--pricing-mode",
        choices=PRICING_MODES,
        default=None,
        help=(
            "post-MIP pricing method, forwarded as gtopt --pricing-mode "
            "(overrides the --market preset)"
        ),
    )
    parser.add_argument(
        "--cmg-level",
        choices=CMG_LEVELS,
        default=None,
        help=(
            "time aggregation of the reported CMg: block (default) or "
            "stage (hour-weighted mean of the blocks)"
        ),
    )
    parser.add_argument(
        "--postproc",
        default=None,
        metavar="LIST",
        help=(
            "analyses of the final output into <out>/postproc/: comma list "
            "of cmg, emissions (cheap, default), marginal (marginal units "
            "per bus and block + marginal emissions; opt-in, default with "
            "--market cl), all, none"
        ),
    )
    parser.add_argument(
        "--no-postproc",
        dest="postproc",
        action="store_const",
        const="none",
        help="same as --postproc none",
    )
    parser.add_argument(
        "--list-markets",
        action="store_true",
        default=False,
        help="list the market presets and exit",
    )
    parser.add_argument(
        "--no-tui",
        "--plain",
        dest="ui",
        action="store_const",
        const="plain",
        help="same as --ui plain",
    )
    _add_stage_arguments(parser)
    return parser


def _add_stage_arguments(parser: argparse.ArgumentParser) -> None:
    """``--stage`` and its flags (staged SDDP -> MIP runs, ``_stage.py``)."""
    g = parser.add_argument_group(
        "staged SDDP -> MIP runs",
        "Split a sddp / cascade case whose first phase is a MIP into an LP "
        "SDDP stage and a first-phase MIP stage that loads the saved cuts "
        "as its boundary.  See docs/scripts-guide.md (run_gtopt, --stage).",
    )
    g.add_argument(
        "--stage",
        choices=STAGES,
        default="all",
        help=(
            "'all' = the case as written, SDDP and MIP in one run (default); "
            "'sddp' = only the LP levels, writes the cuts and "
            "stage_manifest.json / stage_report.md to results_sddp/; "
            "'mip' = only the first phase as a monolithic MIP with the "
            "sddp stage's cuts as boundary, output in results_mip/"
        ),
    )
    g.add_argument(
        "--cuts-from",
        metavar="DIR",
        type=Path,
        default=None,
        help=(
            "--stage mip: output directory of the sddp stage (default: "
            "results_sddp next to the planning JSON)"
        ),
    )
    g.add_argument(
        "--level",
        metavar="NAME",
        default=None,
        help="--stage mip: use the cuts of this cascade level (default: the last)",
    )
    g.add_argument(
        "--force",
        action="store_true",
        help=(
            "--stage mip: use the cuts even when the guard fails (cut file "
            "changed, cuts of another case, no stage manifest)"
        ),
    )
    g.add_argument(
        "--allow-resumed-cuts",
        action="store_true",
        help=(
            "--stage mip: accept cuts of a hot-started / resumed sddp stage "
            "run with sddp_options.hot_start_cuts_persist = false (its cut "
            "file misses the loaded cuts)"
        ),
    )
    g.add_argument(
        "--deterministic",
        action="store_true",
        help=(
            "deterministic parallel solves "
            "(solver_options.deterministic_parallel = true; CPLEX)"
        ),
    )
    g.add_argument(
        "--mip-keep-efin",
        action="store_true",
        help=(
            "--stage mip: keep the elements' efin / efin_cost (default: "
            "dropped, they target the end of the full horizon)"
        ),
    )
    g.add_argument(
        "--mip-solver-options",
        choices=MIP_SOLVER_OPTIONS,
        default="sddp",
        help=(
            "--stage mip: 'sddp' = the coupled run's SDDP forward-pass "
            "solver options (forward_solver_options, LP algorithm barrier "
            "when unset), so the prices of a degenerate week match the "
            "coupled run; 'case' = the case's solver_options as a "
            "monolithic run reads them (default: %(default)s)"
        ),
    )
    g.add_argument(
        "--mip-cut-sharing",
        choices=CUT_SHARING,
        default="per_scene",
        help=(
            "--stage mip: FutureCost.sharing of the boundary cuts "
            "(default: %(default)s, each scene its own cuts as in the SDDP)"
        ),
    )
    g.add_argument(
        "--mip-boundary-mode",
        choices=MIP_BOUNDARY_MODES,
        default="combined",
        help=(
            "--stage mip: FutureCost.mode of the imported boundary cuts.  "
            "Default %(default)s: every scene's cuts on one alpha (their max), "
            "right when all scenes share the backward apertures (the cuts "
            "then approximate ONE end-of-week future cost function); "
            "'phi_expectation' = one phi per source scene (multicut), "
            "'average' = one averaged cut per complete iteration, 'case' = "
            "the mode of the case's own FutureCost"
        ),
    )
    g.add_argument(
        "--mip-cut-filter",
        choices=MIP_CUT_FILTERS,
        default="dominated",
        help=(
            "--stage mip: FutureCost.cut_filter of the imported boundary cuts "
            "(default %(default)s: drop the cuts dominated on the state box, "
            "exact LP test); 'none' keeps every cut, 'case' = the case's own "
            "value"
        ),
    )


#: Checks that only run with --enable-check (check_json is slow: it
#: invokes gtopt_check_json).
DEFAULT_DISABLED_CHECKS = frozenset({"check_json"})

_CHECK_DESCRIPTIONS = {
    "json_syntax": "JSON syntax validation",
    "input_files": "input file existence and readability",
    "output_dir": "output directory writability",
    "check_json": "gtopt_check_json --info + full validation (slow)",
    "check_lp": "analyse error LP files with gtopt_check_lp",
    "check_output": "validate the solver output",
}


def print_check_table() -> None:
    """``--list-checks``: one row per check with stage and default."""
    checks = available_checks()
    rows = [
        (name, stage, "off" if name in DEFAULT_DISABLED_CHECKS else "on")
        for stage in ("pre", "post")
        for name in checks[stage]
    ]
    width = max([len("CHECK")] + [len(name) for name, _, _ in rows])
    print(f"{'CHECK':<{width}}  STAGE  DEFAULT  DESCRIPTION")
    for name, stage, default in rows:
        desc = _CHECK_DESCRIPTIONS.get(name, "")
        print(f"{name:<{width}}  {stage:<5}  {default:<7}  {desc}".rstrip())
    print(
        "\npre = before gtopt, post = after it.  --enable-check NAME runs "
        "only the named checks\n(check_output always runs too); "
        "--disable-check NAME skips one; --no-check skips\nall but "
        "check_output; --skip-all-checks skips every check."
    )


#: Exit code for --fail-on-not-converged (gtopt itself never returns 4).
EXIT_NOT_CONVERGED = 4

#: File mtimes come from the kernel's coarse clock, which can lag
#: ``time.time()`` by a few milliseconds: a status file written right after
#: the run started may carry an mtime slightly *before* ``since``.  Only a
#: file older than this slack counts as stale.
_STALE_MTIME_SLACK_S = 1.0


def convergence_exit_code(rc: int, output_dir: Path | None, since: float) -> int:
    """*rc*, or :data:`EXIT_NOT_CONVERGED` when gtopt exited 0 but this
    run's ``solver_status.json`` says SDDP stopped without converging."""
    if rc != 0 or output_dir is None:
        return rc
    # None: no status, unreadable, or a stale file from an earlier run
    # (older than the start minus the coarse-mtime slack).
    status = read_status(output_dir / STATUS_FILE, since=since - _STALE_MTIME_SLACK_S)
    if status is None:
        return rc
    kind = classify(0, status).kind
    if kind in (NOT_CONVERGED, STOPPED):
        print(
            f"run_gtopt: exit {EXIT_NOT_CONVERGED}: SDDP did not converge "
            "(--fail-on-not-converged)",
            file=sys.stderr,
        )
        return EXIT_NOT_CONVERGED
    return rc


def _verify_binary(args: argparse.Namespace, gtopt_bin: str) -> None:
    """``--verify-binary``: the install manifest check; exits 2 on failure.

    Also runs when ``GTOPT_SECURITY_CHECKS=full``; then a gtopt without a
    manifest (a build tree) is only logged.
    """
    requested = bool(getattr(args, "verify_binary", False))
    full = os.environ.get("GTOPT_SECURITY_CHECKS", "").strip().lower() == "full"
    if not requested and not full:
        return
    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_fingerprint._case import CredentialError

    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_fingerprint._install import (
        install_verdict,
        unresolved_libraries,
        verify_install,
    )

    try:
        report = verify_install(gtopt_bin, binary=gtopt_bin)
    except CredentialError as exc:
        if requested:
            print(f"error: --verify-binary: {exc}", file=sys.stderr)
            sys.exit(2)
        log.info("install manifest check skipped: %s", exc)
        return
    if not report.integrity_ok:
        print(
            f"error: {gtopt_bin} does not match its install manifest {report.path}:",
            file=sys.stderr,
        )
        for problem in report.problems:
            print(f"  - {problem}", file=sys.stderr)
        if report.sig.broken:
            print(f"  - {report.sig.problem}", file=sys.stderr)
        print("  reinstall gtopt (cmake --install) and retry", file=sys.stderr)
        sys.exit(2)
    # The shared libraries must resolve in the environment gtopt gets: a
    # missing one aborts the loader before gtopt can say anything.
    binary = report.prefix / report.binary
    plugins = [report.prefix / n for n in report.subjects if n != report.binary]
    missing = unresolved_libraries([binary, *plugins])
    if str(binary) in missing:
        print(
            f"error: {binary} cannot start: shared libraries not found: "
            + ", ".join(missing[str(binary)]),
            file=sys.stderr,
        )
        print(
            "  install them, or add their directory to LD_LIBRARY_PATH "
            "(e.g. a user-level Arrow in ~/.local/lib)",
            file=sys.stderr,
        )
        sys.exit(2)
    for plugin, libs in sorted(missing.items()):
        log.warning(
            "solver plugin %s will not load: shared libraries not found: %s",
            plugin,
            ", ".join(libs),
        )
    log.info("%s", install_verdict(report))


def _signed_run(
    args: argparse.Namespace,
    output_dir: Path | None,
    launch: Callable[[list[str]], int],
    after_run: Callable[[int], bool] | None = None,
) -> int:
    """Run gtopt (``launch(extra_args)``), signed when asked.

    ``after_run(rc)`` runs every run_gtopt step that writes into the
    output directory (post-flight checks, ``--postproc``); it returns
    False when such a step failed and left the output incomplete.

    ``--sign-run`` / ``--sign-key``: the certificate is turned on and
    signed; ``after_run`` runs while the key still exists, then the
    certificate is re-sealed over every file written after gtopt sealed
    it (:func:`reseal_run`), the per-run key removed and the certificate
    verified; a failed verification of a successful run exits 1.  An
    incomplete output never keeps a certificate: it is withdrawn
    (``*.incomplete``) and the run exits 1.
    """
    signer = RunSigner(
        sign_run=bool(getattr(args, "sign_run", False)),
        sign_key=getattr(args, "sign_key", None),
    )
    if not signer.active:
        rc = launch([])
        if after_run is not None:
            after_run(rc)
        return rc
    try:
        with signer:
            rc = launch(signer.gtopt_args())
            complete = after_run(rc) if after_run is not None else True
            if output_dir is not None:
                if not complete:
                    withdraw_certificate(
                        output_dir, "a run_gtopt post-processing step failed"
                    )
                    return 1
                key = signer.key_path
                if key is not None:
                    try:
                        reseal_run(output_dir, key)
                    except ResealError as exc:
                        withdraw_certificate(output_dir, str(exc))
                        return 1
    except ValueError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if rc == 0 and output_dir is not None:
        ok, _ = verify_run(output_dir)
        if not ok:
            return 1
    return rc


def _split_extra_args(raw: str | None) -> list[str]:
    """Split a quoted argument string into a list."""
    if not raw:
        return []
    import shlex  # noqa: PLC0415

    return shlex.split(raw)


def output_check_set(args: argparse.Namespace, enabled: set[str]) -> set[str]:
    """The post-flight checks to run.

    ``--no-check`` keeps only ``check_output``; ``check_output`` is added
    to any ``--enable-check`` set; only ``--disable-check check_output``
    or ``--skip-all-checks`` drop it, with a warning.
    """
    if args.skip_all_checks:
        log.warning(
            "--skip-all-checks: check_output disabled -- negative duals and "
            "other output issues will NOT be reported"
        )
        return set()
    post = set(enabled) & set(available_checks()["post"]) if args.check else set()
    if "check_output" in (args.disable_check or []):
        log.warning(
            "--disable-check check_output: the output validation is off -- "
            "negative duals and other output issues will NOT be reported"
        )
        post.discard("check_output")
    else:
        post.add("check_output")
    return post


#: Output-check tiers (same names as gtopt_check_output's).
OUTPUT_CHECK_MODES = ("cheap", "full", "off")
DEFAULT_OUTPUT_CHECKS = "cheap"
#: gtopt args that make a cascade write every level into its own dir.
LEVEL_OUTPUT_ARGS = ["--set", "cascade_options.write_level_outputs=true"]
#: gtopt args of the ``full`` tier: the per-line loss stream as well.
FULL_WRITE_OUT_ARGS = ["--write-out", "sol,dual,rc,extras:Line"]


def _is_cascade(options: dict, gtopt_extra: list[str]) -> bool:
    """The run is a cascade (case ``options.method`` or the gtopt args)."""
    method = str(options.get("method") or "")
    for i, arg in enumerate(gtopt_extra):
        if arg in ("--method", "-m") and i + 1 < len(gtopt_extra):
            method = gtopt_extra[i + 1]
        elif arg.startswith("--method="):
            method = arg.split("=", 1)[1]
        elif arg.startswith("method="):
            method = arg.split("=", 1)[1]
    return method == "cascade"


def output_check_extra_args(
    mode: str, gtopt_extra: list[str], planning: dict | None
) -> list[str]:
    """gtopt args the output checks of tier *mode* need, never overriding
    what the case or the user set: a cascade writes every level
    (``cascade_options.write_level_outputs``), and ``full`` also writes
    ``Line/loss_sol`` (``extras:Line``)."""
    if mode == "off":
        return []
    options = options_block(planning)
    keys = _set_keys(gtopt_extra)
    extra: list[str] = []
    cascade = options.get("cascade_options", {}) or {}
    if (
        _is_cascade(options, gtopt_extra)
        and "write_level_outputs" not in cascade
        and "cascade_options.write_level_outputs" not in keys
    ):
        extra += LEVEL_OUTPUT_ARGS
    if (
        mode == "full"
        and options.get("write_out") is None
        and _last_value(gtopt_extra, ("--write-out",)) is None
        and "write_out" not in keys
    ):
        extra += FULL_WRITE_OUT_ARGS
    return extra


def _set_keys(gtopt_extra: list[str]) -> set[str]:
    """The option keys given to gtopt with ``--set KEY=VALUE`` (also
    ``--set=KEY=VALUE``), an optional leading ``options.`` dropped.

    The keys are parsed, not searched for as substrings of the joined
    arguments: a path such as ``/data/write_out_tests/`` named neither."""
    keys: set[str] = set()
    for i, arg in enumerate(gtopt_extra):
        if arg == "--set" and i + 1 < len(gtopt_extra):
            item = gtopt_extra[i + 1]
        elif arg.startswith("--set="):
            item = arg.split("=", 1)[1]
        else:
            continue
        key = item.split("=", 1)[0].strip()
        keys.add(key.removeprefix("options."))
    return keys


def _planning_or_empty(path: Path) -> dict:
    """The planning JSON at *path* (``{}`` when it is not a readable
    plaintext JSON file, e.g. a directory or a sealed case)."""
    if not path.is_file():
        return {}
    try:
        data = load_json(path)
    except (OSError, ValueError):
        return {}
    return data if isinstance(data, dict) else {}


def make_level_watcher(
    args: argparse.Namespace,
    output_dir: Path,
    candidates: list[Path],
    post_enabled: set[str],
    gtopt_extra: list[str],
) -> LevelWatcher | None:
    """The :class:`LevelWatcher` of the run (``None`` when the output
    checks are off or check_output is disabled).  *candidates* list the
    case JSON first: a ``planning.json`` in the output directory during
    the run may be a previous run's."""
    mode = getattr(args, "output_checks", DEFAULT_OUTPUT_CHECKS)
    if mode == "off" or "check_output" not in post_enabled:
        return None
    return LevelWatcher(
        output_dir,
        candidates,
        mode=mode,
        key_file=decrypt_key_file_of(gtopt_extra),
        workers=check_workers(args, gtopt_extra),
    )


def decrypt_key_file_of(gtopt_extra: list[str]) -> str | None:
    """The operator key FILE given to gtopt (``--decrypt-key-file F`` /
    ``--decrypt-key-file=F`` after ``--``), else
    ``$GTOPT_DECRYPT_KEY_FILE``; the path only, the file is never read
    here.  A relative path is made absolute against the current
    directory, as gtopt resolves it."""
    value: str | None = None
    for i, arg in enumerate(gtopt_extra):
        if arg == "--decrypt-key-file" and i + 1 < len(gtopt_extra):
            value = gtopt_extra[i + 1]
        elif arg.startswith("--decrypt-key-file="):
            value = arg.split("=", 1)[1]
    if not value:
        value = os.environ.get("GTOPT_DECRYPT_KEY_FILE", "").strip() or None
    if value is None:
        return None
    return str(Path(value).expanduser().absolute())


def _last_value(extra: list[str], flags: tuple[str, ...]) -> str | None:
    """Value of the last ``FLAG V`` / ``FLAG=V`` of *flags* in *extra*."""
    value: str | None = None
    for i, arg in enumerate(extra):
        for flag in flags:
            if arg == flag and i + 1 < len(extra):
                value = extra[i + 1]
            elif arg.startswith(flag + "=") and flag.startswith("--"):
                value = arg.split("=", 1)[1]
    return value


def gtopt_core_count(threads: int | None, gtopt_extra: list[str]) -> int | None:
    """The cores the user gave gtopt, or ``None`` when none was given.

    * a thread count -- run_gtopt ``--threads N``, or after ``--``
      ``--threads N`` / ``-t N`` / ``--set solver_options.threads=N``
      (N >= 1; the last one wins) -- is used as is;
    * else gtopt's ``--cpu-quota PCT`` and a ``--cpu-factor F`` below 1
      shrink the detected cores the way gtopt shrinks its work pool
      (``ceil(cores x PCT/100)``, then ``round(F x cores)``); a factor
      >= 1 is an over-commit of the same cores and changes nothing."""
    count: int | None = threads if threads is not None and threads >= 1 else None
    for i, arg in enumerate(gtopt_extra):
        text = None
        if arg in ("--threads", "-t") and i + 1 < len(gtopt_extra):
            text = gtopt_extra[i + 1]
        elif arg.startswith("--threads="):
            text = arg.split("=", 1)[1]
        elif arg.startswith("solver_options.threads=") and i > 0:
            if gtopt_extra[i - 1] == "--set":
                text = arg.split("=", 1)[1]
        if text is not None and text.strip().isdigit() and int(text) >= 1:
            count = int(text)
    if count is not None:
        return count
    quota = _last_value(gtopt_extra, ("--cpu-quota",))
    factor = _last_value(gtopt_extra, ("--cpu-factor",))
    if quota is None and factor is None:
        return None
    cores = detected_cores()
    try:
        cores = apply_cpu_quota(cores, float(quota) if quota else None)
        if factor is not None and 0.0 < float(factor) < 1.0:
            cores = max(1, round(float(factor) * cores))
    except ValueError:
        return None
    return cores


def check_workers(args: argparse.Namespace, gtopt_extra: list[str]) -> int:
    """Workers of the checks: ``--check-workers``, else
    ``$GTOPT_CHECK_WORKERS``, else :func:`gtopt_core_count`, else every
    core gtopt detects.  The checks run after gtopt has exited, so they
    use the same cores gtopt did."""
    return resolve_workers(
        getattr(args, "check_workers", None),
        default=gtopt_core_count(getattr(args, "threads", None), gtopt_extra),
    )


def run_post_checks(
    results_dir: Path,
    planning_json: Path,
    rc: int,
    enabled: set[str],
    decrypt_key_file: str | None = None,
    workers: int = 1,
    output_checks: str = DEFAULT_OUTPUT_CHECKS,
    watcher: LevelWatcher | None = None,
) -> None:
    """Run the post-flight checks and print the final-validation block.

    ``decrypt_key_file`` (the key FILE path given to gtopt) is forwarded
    to check_output so it can read sealed outputs; it may be ``None``."""
    if not enabled:
        return
    results = run_postflight_checks(
        results_dir,
        planning_json,
        gtopt_rc=rc,
        enabled=enabled,
        decrypt_key_file=decrypt_key_file,
        workers=workers,
        output_checks=output_checks,
        level_results=watcher.results() if watcher is not None else None,
    )
    lines = final_summary_lines(results or [])
    if lines:
        print("\n== run_gtopt final validation ==")
        for line in lines:
            print(f"  {line}")


def run_summary(
    gtopt_bin: str,
    case_name: str,
    threads: int | None,
    output_dir: Path,
    gtopt_extra: list[str],
) -> str:
    """The one pre-run line: binary, solver, threads, case, output dir."""
    solver = os.environ.get("GTOPT_SOLVER") or "auto"
    for i, arg in enumerate(gtopt_extra):
        if arg == "--solver" and i + 1 < len(gtopt_extra):
            solver = gtopt_extra[i + 1]
        elif arg.startswith("--solver="):
            solver = arg.split("=", 1)[1]
    return (
        f"gtopt {gtopt_bin} | solver {solver} | {threads} threads | "
        f"case {case_name} | output {output_dir}"
    )


def _sanitize_preview(
    json_file: Path, compression: str | None, threads: int | None
) -> tuple[Path | None, list[str]]:
    """What a real run would change in the planning JSON.

    Runs the sanitizer into a throw-away file and returns the path the
    real run would hand to gtopt (``None`` = the case itself, unchanged)
    and one ``key: old -> new`` line per changed option.
    """
    import tempfile  # noqa: PLC0415

    with tempfile.TemporaryDirectory() as tmp:
        preview = Path(tmp) / logical_json_path(json_file).name
        out = sanitize_json(
            json_file, compression=compression, threads=threads, export_path=preview
        )
        if out is None or out == json_file:
            return None, []
        before = options_block(load_json(json_file))
        after = options_block(json.loads(preview.read_text(encoding="utf-8")))

    changes: list[str] = []

    def _diff(prefix: str, old: dict, new: dict) -> None:
        for key in sorted(set(old) | set(new)):
            o, n = old.get(key), new.get(key)
            if isinstance(o, dict) or isinstance(n, dict):
                _diff(f"{prefix}{key}.", o or {}, n or {})
            elif o != n:
                changes.append(f"{prefix}{key}: {o!r} -> {n!r}")

    _diff("options.", before, after)
    return sanitized_path_for(json_file), changes


def _print_dry_run(
    gtopt_bin: str,
    json_file: Path,
    gtopt_dir: Path,
    compression: str | None,
    threads: int | None,
    gtopt_extra: list[str],
) -> None:
    """Print the exact gtopt argv a real run would execute.

    Threads and compression are never gtopt flags here: a real run bakes
    them (and the absolute input/output directories) into a sanitized
    copy of the planning JSON, whose changes are listed first.
    """
    import shlex  # noqa: PLC0415

    target: Path = gtopt_dir
    if json_file.is_file():
        sanitized, changes = _sanitize_preview(json_file, compression, threads)
        for change in changes:
            print(f"[dry-run] sanitize {change}")
        if sanitized is not None:
            target = sanitized
    argv = [gtopt_bin, str(target), *gtopt_extra]
    print(f"[dry-run] {shlex.join(argv)}")


def final_postproc(
    args: argparse.Namespace,
    results_dir: Path,
    planning_json: Path,
    rc: int,
) -> bool:
    """The analyses of the final output (``--postproc``); skipped when
    gtopt failed (no final output to analyse).  Returns False when an
    analysis failed (its ``postproc/`` output is incomplete)."""
    preset: MarketPreset = args.market_preset
    analyses: set[str] = args.postproc_set
    if not analyses:
        return True
    if rc != 0:
        log.info("final analyses skipped: gtopt exited %d", rc)
        return True
    report = run_final_postproc(
        results_dir,
        planning_json,
        analyses=analyses,
        preset=preset,
        pricing_mode=args.pricing_mode,
        cmg_level=args.cmg_level,
    )
    print_report(report, results_dir)
    return report is None or report.complete


def _stage_solver(args: argparse.Namespace, gtopt_extra: list[str]) -> str | None:
    """The solver named on the command line or in GTOPT_SOLVER, if any."""
    named = _last_value(gtopt_extra, ("--solver",))
    return named or args.solver or os.environ.get("GTOPT_SOLVER") or None


def _prepare_stage_run(
    args: argparse.Namespace, json_file: Path, gtopt_extra: list[str]
) -> StageRun | None:
    """Prepare ``--stage sddp|mip`` (None for ``all``); exit 2 on errors."""
    if args.stage == "all":
        for flag, value in (
            ("--cuts-from", args.cuts_from),
            ("--level", args.level),
        ):
            if value is not None:
                log.warning("%s is ignored without --stage mip", flag)
        return None
    if not json_file.is_file():
        print(f"error: --stage {args.stage}: {json_file} not found", file=sys.stderr)
        sys.exit(2)
    if is_certified_case(json_file):
        print(
            f"error: --stage {args.stage} rewrites the planning JSON; a "
            "certified case runs only with --stage all",
            file=sys.stderr,
        )
        sys.exit(2)
    if args.stage == "sddp" and (args.cuts_from or args.level):
        log.warning("--cuts-from / --level are ignored with --stage sddp")
    so = StageOptions(
        stage=args.stage,
        cuts_from=args.cuts_from,
        level=args.level,
        force=args.force,
        allow_resumed_cuts=args.allow_resumed_cuts,
        deterministic=args.deterministic,
        mip_keep_efin=args.mip_keep_efin,
        mip_cut_sharing=args.mip_cut_sharing,
        mip_boundary_mode=args.mip_boundary_mode,
        mip_cut_filter=args.mip_cut_filter,
        mip_solver_options=args.mip_solver_options,
        solver=_stage_solver(args, gtopt_extra),
    )
    try:
        run = prepare_stage(json_file, so, gtopt_extra)
    except StageError as exc:
        print(f"error: --stage {args.stage}: {exc}", file=sys.stderr)
        sys.exit(2)
    for note in run.notes:
        log.warning("stage %s: %s", run.stage, note)
    log.info("stage %s: planning JSON %s", run.stage, run.staged_json)
    return run


def _finish_stage_run(run: StageRun, results: Path, rc: int) -> None:
    """Write the stage manifest and report (``--stage sddp|mip``)."""
    finish_stage(run, results, rc)
    log.info("stage %s: %s", run.stage, results / STAGE_REPORT)


def _resolve_effective(args: argparse.Namespace, gtopt_extra: list[str]) -> None:
    """Record what the run hands gtopt, so ``--check-options`` shows it:
    the arguments after ``--`` (``gtopt_args``) and the solver gtopt will
    use (``effective_solver``: a ``--solver`` after ``--``, else
    ``--solver``, else ``$GTOPT_SOLVER``, else ``auto``)."""
    args.gtopt_args = list(gtopt_extra)
    args.effective_solver = _stage_solver(args, gtopt_extra) or "auto"


#: Seconds ``gtopt --check-options`` may take to validate the arguments
#: after ``--`` (no case is read; it is a parse).
GTOPT_CHECK_TIMEOUT_S = 60


def _gtopt_check(gtopt_bin: str, extra: list[str]) -> tuple[int, str]:
    """``gtopt --check-options EXTRA``: (rc, last stderr line)."""
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            [gtopt_bin, "--check-options", *extra],
            capture_output=True,
            text=True,
            timeout=GTOPT_CHECK_TIMEOUT_S,
            check=False,
            stdin=subprocess.DEVNULL,
        )
    except (OSError, subprocess.TimeoutExpired) as exc:
        return -1, str(exc)
    lines = [ln for ln in proc.stderr.strip().splitlines() if ln.strip()]
    return proc.returncode, (lines[-1] if lines else f"rc {proc.returncode}")


def _validate_gtopt_args(gtopt_extra: list[str]) -> str | None:
    """``--check-options``: the arguments after ``--`` are gtopt's, so
    gtopt validates them (``gtopt --check-options ARGS``; no case is
    read).  A failure counts only when gtopt passes the same check
    without them: a gtopt without ``--check-options`` (older than 1.5)
    or one that cannot check without a case leaves them unchecked, with
    a warning, instead of refusing every argument."""
    if not gtopt_extra:
        return None
    gtopt_bin = find_gtopt_binary()
    if gtopt_bin is None:
        log.warning("no gtopt binary: the arguments after -- are not validated")
        return None
    rc, reason = _gtopt_check(gtopt_bin, gtopt_extra)
    if rc == 0:
        return None
    base_rc, base_reason = _gtopt_check(gtopt_bin, [])
    if base_rc != 0:
        log.warning(
            "%s --check-options fails without arguments (%s): the arguments "
            "after -- are not validated",
            gtopt_bin,
            base_reason,
        )
        return None
    return f"gtopt arguments after --: {reason}"


def main(argv: list[str] | None = None) -> None:
    """Parse arguments and orchestrate the run."""
    signal.signal(signal.SIGINT, _signal_handler)
    signal.signal(signal.SIGTERM, _signal_handler)

    parser = make_parser()

    # Split on '--' to separate run_gtopt args from gtopt passthrough args
    if argv is None:
        argv = sys.argv[1:]

    gtopt_extra: list[str] = []
    if "--" in argv:
        sep = argv.index("--")
        gtopt_extra = argv[sep + 1 :]
        argv = argv[:sep]

    args = parse_args_checked(
        parser,
        argv,
        resolve=lambda a: _resolve_effective(a, gtopt_extra),
        validate=lambda a: _validate_gtopt_args(a.gtopt_args),
    )
    if args.log_level_short is not None:
        print(
            "run_gtopt: warning: -l is deprecated (gtopt's -l means "
            "--lp-file); use --log-level",
            file=sys.stderr,
        )
        args.log_level = args.log_level_short
    if args.solver and not any(
        a == "--solver" or a.startswith("--solver=") for a in gtopt_extra
    ):
        gtopt_extra = ["--solver", args.solver, *gtopt_extra]
    if args.kappa_mode is not None:
        gtopt_extra = [
            *gtopt_extra,
            "--set",
            f"solver_options.kappa_mode={args.kappa_mode}",
        ]
    if args.deterministic and args.stage == "all":
        # --stage sddp / mip write it into the staged planning JSON
        gtopt_extra = [
            *gtopt_extra,
            "--set",
            "solver_options.deterministic_parallel=true",
        ]

    if args.list_markets:
        print(market_table())
        return
    try:
        args.market_preset = resolve_market(args.market)
        args.postproc_set = parse_postproc(args.postproc, args.market_preset)
    except ValueError as exc:
        parser.error(str(exc))
    gtopt_extra = [
        *gtopt_extra,
        *gtopt_market_args(args.market_preset, args.pricing_mode, gtopt_extra),
    ]

    # ── Display: colour and dashboard selection ──
    # Rich (and every Console created by the checks / report) honours
    # NO_COLOR, so --no-color simply sets it for this process tree.
    if args.no_color:
        os.environ["NO_COLOR"] = "1"
    if args.ascii:
        os.environ["GTOPT_TUI_ASCII"] = "1"
    set_ui_mode(args.ui)

    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(message)s",
    )

    # When running interactively the Rich TUI takes over the terminal;
    # suppress pre-TUI INFO chatter so the dashboard appears cleanly.
    if is_interactive() and args.log_level == "INFO":
        for handler in logging.root.handlers:
            handler.setLevel(logging.WARNING)

    # ── List checks ──
    if args.list_checks:
        print_check_table()
        return

    # ── List live gtopt runs (no subprocess) ──
    if args.list_runs:
        print_run_list(list_runs())
        return

    # ── Graceful stop of a running gtopt (no subprocess) ──
    if args.stop is not None:
        sys.exit(stop_run(args.stop, wait=args.stop_wait))

    # ── Attach to a running gtopt (no subprocess) ──
    # Observer mode: the same Rich TUI, but no gtopt is launched.
    # 'q' detaches without killing; 's' still writes the stop file.
    if args.attach == "":
        live = list_runs()
        if len(live) != 1:
            print_run_list(live)
            if live:
                print(
                    "error: several live gtopt runs; pass one: run_gtopt --attach PID",
                    file=sys.stderr,
                )
            sys.exit(2)
        sys.exit(run_attach_loop(live[0]))
    if args.attach is not None:
        info = resolve_target(args.attach)
        if info is None:
            print(
                f"error: could not resolve --attach target '{args.attach}'.\n"
                "  Try a numeric PID from `run_gtopt --list`, or a path "
                "to the case directory.",
                file=sys.stderr,
            )
            sys.exit(2)
        sys.exit(run_attach_loop(info))

    # ── Build enabled check set ──
    enabled_checks: set[str] | None = None
    if args.enable_check:
        enabled_checks = set(args.enable_check)
    else:
        all_names = set(available_checks()["pre"]) | set(available_checks()["post"])
        enabled_checks = all_names - DEFAULT_DISABLED_CHECKS
    if args.disable_check:
        for name in args.disable_check:
            enabled_checks.discard(name)
    post_enabled = output_check_set(args, enabled_checks)

    # ── Environment detection ──
    threads = args.threads if args.threads is not None else detect_cpu_count()
    compression = (
        detect_compression_codec(args.compression) if args.compression else None
    )
    log.debug(
        "environment: %d CPUs, compression=%s",
        threads,
        compression or "(case/gtopt default)",
    )

    # ── Determine case directory ──
    case_path = Path(args.case) if args.case else Path.cwd()
    case_type = detect_case_type(case_path)

    if args.case is None and case_type == CaseType.PASSTHROUGH:
        print(
            "error: no case directory given and current directory is not "
            "a recognized PLP, gtopt or PLEXOS case.\n"
            "Usage: run_gtopt [CASE] [options]\n"
            "Run 'run_gtopt -h' for help.",
            file=sys.stderr,
        )
        sys.exit(2)

    log.debug("case: %s (type: %s)", case_path, case_type.value)

    # Planning-JSON basename inside ``gtopt_dir``.  PLP/gtopt cases name it
    # after the directory; PLEXOS names it after the bundle stem (set below).
    json_name: str | None = None

    # ── PLP case: convert first ──
    gtopt_dir = case_path
    if case_type == CaseType.PLP:
        gtopt_dir = args.output_dir or infer_gtopt_dir(case_path)
        log.info("PLP case detected, converting to %s", gtopt_dir)

        plp2gtopt_bin = find_plp2gtopt()
        if not plp2gtopt_bin:
            print(
                "error: " + not_found_hint("plp2gtopt") + ". "
                "Install with: pip install -e ./scripts",
                file=sys.stderr,
            )
            sys.exit(2)

        plp_extra = _split_extra_args(args.plp_args)
        if args.dry_run:
            cmd = [plp2gtopt_bin, str(case_path), "-o", str(gtopt_dir)]
            if plp_extra:
                cmd.extend(plp_extra)
            print(f"[dry-run] {' '.join(cmd)}")
        else:
            rc = run_plp2gtopt(plp2gtopt_bin, case_path, gtopt_dir, plp_extra)
            if rc != 0:
                sys.exit(rc)

        if args.convert_only:
            log.info("conversion complete (--convert-only), skipping solve")
            return

    # ── PLEXOS bundle: convert first (mirrors the PLP flow) ──
    if case_type == CaseType.PLEXOS:
        gtopt_dir = args.output_dir or infer_plexos_gtopt_dir(case_path)
        # plexos2gtopt names the JSON after the bundle stem, not the output
        # dir (e.g. gtopt_PLEXOS20260422/PLEXOS20260422.json).
        json_name = f"{plexos_stem(case_path)}.json"
        log.info("PLEXOS bundle detected, converting to %s", gtopt_dir)

        plexos2gtopt_bin = find_plexos2gtopt()
        if not plexos2gtopt_bin:
            print(
                "error: " + not_found_hint("plexos2gtopt") + ". "
                "Install with: pip install -e ./scripts",
                file=sys.stderr,
            )
            sys.exit(2)

        plexos_extra = _split_extra_args(args.plexos_args)
        if args.dry_run:
            cmd = [plexos2gtopt_bin, str(case_path), "-o", str(gtopt_dir)]
            if plexos_extra:
                cmd.extend(plexos_extra)
            print(f"[dry-run] {' '.join(cmd)}")
        else:
            rc = run_plexos2gtopt(plexos2gtopt_bin, case_path, gtopt_dir, plexos_extra)
            if rc != 0:
                sys.exit(rc)

        if args.convert_only:
            log.info("conversion complete (--convert-only), skipping solve")
            return

    # ── Passthrough: not a directory, forward as-is ──
    if case_type == CaseType.PASSTHROUGH:
        gtopt_bin = find_gtopt_binary()
        if not gtopt_bin:
            print(
                "error: gtopt binary not found.\n"
                "  Set GTOPT_BIN=/path/to/gtopt (a gtopt on PATH is not used\n"
                "  unless GTOPT_ALLOW_PATH_TOOLS=1).\n"
                "  Build from source: bash tools/setup_sandbox.sh --build\n"
                "  Or download: python tools/get_gtopt_binary.py",
                file=sys.stderr,
            )
            sys.exit(2)
        _verify_binary(args, gtopt_bin)
        direct_stage = _prepare_stage_run(args, case_path, gtopt_extra)
        if direct_stage is not None:
            case_path = direct_stage.staged_json
            gtopt_extra = [*direct_stage.gtopt_args, *gtopt_extra]
        if args.dry_run:
            all_args = [str(case_path)] + gtopt_extra
            print(f"[dry-run] {gtopt_bin} {' '.join(all_args)}")
            return
        direct_output_dir = resolve_output_dir(case_path, gtopt_extra)
        direct_started_at = time.time()
        direct_bin: str = gtopt_bin
        direct_extra = gtopt_extra + output_check_extra_args(
            args.output_checks, gtopt_extra, _planning_or_empty(case_path)
        )
        direct_watcher = make_level_watcher(
            args,
            direct_output_dir,
            [case_path, direct_output_dir / "planning.json"],
            post_enabled,
            gtopt_extra,
        )

        def direct_after_run(rc: int) -> bool:
            # Everything run_gtopt writes into the output directory runs
            # before the certificate is re-sealed and verified.
            if direct_stage is not None:
                _finish_stage_run(direct_stage, direct_output_dir, rc)
            direct_planning = direct_output_dir / "planning.json"
            if not direct_planning.is_file():
                direct_planning = case_path
            run_post_checks(
                direct_output_dir,
                direct_planning,
                rc,
                post_enabled,
                decrypt_key_file=decrypt_key_file_of(gtopt_extra),
                workers=check_workers(args, gtopt_extra),
                output_checks=args.output_checks,
                watcher=direct_watcher,
            )
            return final_postproc(args, direct_output_dir, direct_planning, rc)

        rc = _signed_run(
            args,
            direct_output_dir,
            lambda extra: run_gtopt(
                direct_bin,
                case_path,
                threads,
                compression,
                direct_extra + extra,
                output_dir=direct_output_dir,
                watcher=direct_watcher,
            ),
            direct_after_run,
        )
        if args.fail_on_not_converged:
            rc = convergence_exit_code(rc, direct_output_dir, direct_started_at)
        sys.exit(rc)

    # ── Locate the planning JSON ──
    json_file = gtopt_dir / (json_name or f"{gtopt_dir.name}.json")
    # A case stored as <name>.json.gz / .json.zst (the plain file wins).
    json_file = resolve_json_path(json_file)

    # ── Staged run: write the stage's planning JSON next to the case ──
    stage_run = _prepare_stage_run(args, json_file, gtopt_extra)
    if stage_run is not None:
        json_file = stage_run.staged_json
        gtopt_extra = [*stage_run.gtopt_args, *gtopt_extra]

    # ── Pre-flight checks ──
    if (
        args.check
        and not args.skip_all_checks
        and json_file.is_file()
        and not args.dry_run
    ):
        ok = run_preflight_checks(
            json_file,
            strict=args.strict,
            enabled=enabled_checks,
            workers=check_workers(args, gtopt_extra),
        )
        if not ok:
            log.error("pre-flight checks failed, aborting")
            sys.exit(2)

    # ── Sanitize JSON (compression, threads, directories) ──
    # A certified case (gtopt_case.cred.json) reaches gtopt byte for
    # byte; the run-environment settings travel as --set overrides.
    sanitized_path: Path | None = None
    certified_sets: list[str] = []
    if (
        json_file.is_file()
        and not args.dry_run
        and not args.export_json
        and is_certified_case(json_file)
    ):
        sets = certified_overrides(json_file, compression=compression, threads=threads)
        if sets is None:
            log.error("failed to process planning JSON")
            sys.exit(2)
        certified_sets = sets
        sanitized_path = json_file
        log.info("certified case: passing the certified planning JSON unchanged")
    elif json_file.is_file() and not args.dry_run:
        sanitized_path = sanitize_json(
            json_file,
            compression=compression,
            threads=threads,
            export_path=args.export_json,
        )
        if sanitized_path is None:
            log.error("failed to process planning JSON")
            sys.exit(2)
        if args.export_json and args.export_provenance == "derived":
            export_provenance(
                json_file, args.export_json, compression=compression, threads=threads
            )

    # ── Find gtopt binary ──
    gtopt_bin = find_gtopt_binary()
    if not gtopt_bin:
        print("error: gtopt binary not found", file=sys.stderr)
        sys.exit(2)
    _verify_binary(args, gtopt_bin)

    # ── Build the gtopt target ──
    # If we produced a sanitized JSON, pass it directly instead of the dir
    is_sanitized = sanitized_path is not None and sanitized_path != json_file
    gtopt_target: Path = (
        sanitized_path if is_sanitized and sanitized_path else gtopt_dir
    )
    if stage_run is not None and not is_sanitized:
        gtopt_target = json_file

    if args.dry_run:
        _print_dry_run(
            gtopt_bin, json_file, gtopt_dir, compression, threads, gtopt_extra
        )
        if args.postproc_set:
            print(
                "[dry-run] final analyses: "
                + ",".join(sorted(args.postproc_set))
                + f" (market {args.market_preset.name}) -> <output>/postproc"
            )
        return

    # ── Where gtopt will write (same precedence as gtopt itself) ──
    # gtopt receives the case directory unless a sanitized JSON copy (a
    # sibling of ``json_file``) is passed; a directory gets the
    # ``results`` default, a planning JSON the ``output`` one.
    output_dir = resolve_output_dir(
        json_file if is_sanitized or stage_run is not None else gtopt_dir,
        gtopt_extra,
    )
    log.debug("output directory: %s", output_dir)

    # ── Drop per-run files a previous run left behind ──
    # Only solver_status.json and a stale sddp_stop_request.json are
    # removed (each one logged); results, cuts and logs are never touched,
    # so a previous run stays available to --recover / hot-start.
    remove_stale_run_files(output_dir)

    log.info(
        "%s",
        run_summary(
            gtopt_bin,
            logical_json_path(json_file).stem
            if json_file.is_file()
            else gtopt_dir.name,
            threads,
            output_dir,
            gtopt_extra,
        ),
    )
    run_started_at = time.time()
    check_extra = output_check_extra_args(
        args.output_checks, gtopt_extra, _planning_or_empty(json_file)
    )
    watcher = make_level_watcher(
        args,
        output_dir,
        [json_file, output_dir / "planning.json"],
        post_enabled,
        gtopt_extra,
    )

    def after_run(rc: int) -> bool:
        # Everything run_gtopt writes into the output directory runs
        # before the certificate is re-sealed and verified (_signed_run).
        if stage_run is not None:
            _finish_stage_run(stage_run, output_dir, rc)
        # ── Post-run report ──
        results_dir = output_dir
        planning_json_for_report = results_dir / "planning.json"
        if not planning_json_for_report.is_file():
            planning_json_for_report = json_file
        report_solution(
            results_dir, gtopt_dir, planning_json_for_report, since=run_started_at
        )

        # ── Post-flight checks (error LPs, output analysis) ──
        # check_output runs after EVERY run (monolithic, SDDP, cascade; also
        # a failed one that wrote output), even with --no-check.
        planning_json = results_dir / "planning.json"
        if not planning_json.is_file():
            planning_json = json_file
        run_post_checks(
            results_dir,
            planning_json,
            rc,
            post_enabled,
            decrypt_key_file=decrypt_key_file_of(gtopt_extra),
            workers=check_workers(args, gtopt_extra),
            output_checks=args.output_checks,
            watcher=watcher,
        )
        return final_postproc(args, results_dir, planning_json, rc)

    rc = _signed_run(
        args,
        output_dir,
        lambda extra: run_gtopt(
            gtopt_bin,
            gtopt_target,
            threads,
            compression,
            certified_sets + gtopt_extra + check_extra + extra,
            output_dir=output_dir,
            case_name=logical_json_path(json_file).stem
            if json_file.is_file()
            else gtopt_dir.name,
            watcher=watcher,
        ),
        after_run,
    )

    # ── Clean up sanitized JSON (unless exported) ──
    if is_sanitized and sanitized_path and not args.export_json:
        try:
            sanitized_path.unlink()
        except OSError:
            pass

    if args.fail_on_not_converged:
        rc = convergence_exit_code(rc, output_dir, run_started_at)
    sys.exit(rc)


if __name__ == "__main__":
    main()
