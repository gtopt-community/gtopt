# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI entry point for gtopt_check_output."""

from __future__ import annotations

import argparse
import json
import logging
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import TextIO

from gtopt_config import get_version
from gtopt_shared import sealed_file as sf
from gtopt_shared.parallel import WORKERS_ENV, resolve_workers, workers_arg

from ._battery_simultaneity import DEFAULT_TOL as DEFAULT_BATTERY_SIMULTANEITY_TOL
from ._checks import Finding, OutputReport, run_all_checks
from ._loss_arbitrage import MIGRATION_NOTE, build_overrides
from ._negative_duals import (
    DEFAULT_NEG_DUAL_TOL,
    DEFAULT_NEG_DUAL_TOP_N,
    DEFAULT_NEG_DUAL_WARN_SHARE,
)
from . import _sealed
from ._reader import load_planning

log = logging.getLogger(__name__)

__version__ = get_version()

_DESCRIPTION = """\
Validate and analyze gtopt solver output.

Checks output completeness, load shedding, generation/demand balance,
line congestion ranking, LMP statistics, cost breakdown, transmission
losses, negative bus-dual (LMP) statistics, loss-arbitrage symptoms
(phantom circulation, loss inflation, idle-line loss), and more.

Examples:
  gtopt_check_output gtopt_case_2y             # auto-find results + JSON
  gtopt_check_output -r results/ -j plan.json  # explicit paths
  gtopt_check_output gtopt_case_2y --quiet      # minimal output
  gtopt_check_output case --decrypt-key-file operator.key
                                               # sealed outputs (in memory)
  gtopt_check_output case --emit-overrides eps.json  # loss_cost_eps snippet
  gtopt_check_output --numerics --case c --solver highs \\
      --work-dir w --baselines b.json [--gtopt bin --case-json c.json]
                                               # numerical-stability monitor
"""

_SEVERITY_COLORS = {
    "CRITICAL": "\033[91m",
    "WARNING": "\033[93m",
    "INFO": "\033[0m",
}
_RESET = "\033[0m"
_SEVERITY_RANK = {"INFO": 0, "WARNING": 1, "CRITICAL": 2}


def _print_finding(
    f: Finding, use_color: bool, quiet: bool, file: TextIO | None = None
) -> None:
    if quiet and f.severity == "INFO":
        return
    if use_color:
        color = _SEVERITY_COLORS.get(f.severity, "")
        tag = f"{color}[{f.severity:8s}]{_RESET}"
    else:
        tag = f"[{f.severity:8s}]"
    print(f"  {tag} {f.message}", file=file)


def summary_dict(report: OutputReport) -> dict:
    """JSON-serialisable summary of *report*: finding counts, the
    per-check status, and the ``negative_duals`` / ``loss_eps_exposure`` /
    ``battery_simultaneity`` indicators."""
    counts = {
        sev: sum(1 for f in report.findings if f.severity == sev)
        for sev in ("CRITICAL", "WARNING", "INFO")
    }
    checks: dict[str, str] = {}
    for f in report.findings:
        worst = checks.get(f.check, "INFO")
        if _SEVERITY_RANK[f.severity] > _SEVERITY_RANK[worst]:
            worst = f.severity
        checks[f.check] = worst
    out: dict = {"ok": report.ok, "counts": counts, "checks": checks}
    for key in (
        "negative_duals",
        "loss_eps_exposure",
        "battery_simultaneity",
        "sealed_outputs",
    ):
        if key in report.indicators:
            out[key] = report.indicators[key]
    return out


def write_summary_json(path: Path, report: OutputReport) -> None:
    """Write :func:`summary_dict` of *report* to *path*."""
    path.write_text(json.dumps(summary_dict(report), indent=2) + "\n", encoding="utf-8")


@dataclass
class Analysis:
    """One check_output run: the report and the sealed-output context."""

    report: OutputReport
    ctx: _sealed.SealedContext
    planning: dict = field(default_factory=dict)
    json_path: Path | None = None


def load_run_planning(
    candidates: list[Path], results_dir: Path, key: bytes | None
) -> tuple[dict, Path | None, str | None]:
    """First readable planning file of *candidates* (plaintext, or sealed
    and decrypted in memory with *key*): ``(planning, path, None)``, or
    ``({}, None, reason)`` when every one is missing or sealed without a
    usable key.  ``OSError`` / ``JSONDecodeError`` of a plaintext file
    propagate (a broken planning file is an error, not a skip)."""
    reason = None
    for path in candidates:
        if not (path.is_file() or path.with_name(path.name + ".gtseal").is_file()):
            continue
        try:
            if path.is_file() and not sf.is_sealed(path.read_bytes()[:8]):
                return load_planning(path), path, None
            return _sealed.load_planning_file(path, results_dir, key), path, None
        except sf.SealError as exc:
            reason = str(exc)
    return {}, None, reason


def run_analysis(
    results_dir: Path,
    json_paths: Path | list[Path],
    *,
    key_file: str | Path | None = None,
    **check_kwargs: object,
) -> Analysis:
    """Load the key (``key_file`` or ``$GTOPT_DECRYPT_KEY_FILE``) and the
    planning, detect confidential mode, and run every check under the
    sealed-output context.  Raises :class:`._sealed.KeyFileError` when
    the key file is unusable or is not a recipient of the sealed
    outputs; the message never holds key material."""
    candidates = [json_paths] if isinstance(json_paths, Path) else list(json_paths)
    path_name = _sealed.key_file_from(key_file)
    key = _sealed.load_key(path_name) if path_name else None
    if key is not None:
        mismatch = _sealed.check_key_matches(results_dir, key)
        if mismatch:
            raise _sealed.KeyFileError(mismatch)
    planning, json_path, why = load_run_planning(candidates, results_dir, key)
    ctx = _sealed.SealedContext(
        results_dir=results_dir,
        key=key,
        info=_sealed.detect_confidential(results_dir, planning),
    )
    with _sealed.using(ctx):
        report = run_all_checks(results_dir, planning, **check_kwargs)  # type: ignore[arg-type]
    if why is not None:
        report.findings.insert(
            0,
            Finding(
                _sealed.CHECK_ID,
                "WARNING",
                f"SKIPPED planning-based checks: planning file unreadable ({why})",
            ),
        )
    return Analysis(report=report, ctx=ctx, planning=planning, json_path=json_path)


def redacted_summary(report: OutputReport, reason: str) -> dict:
    """Counts and per-check status only (no indicator values)."""
    full = summary_dict(report)
    return {
        "ok": full["ok"],
        "counts": full["counts"],
        "checks": full["checks"],
        "redacted": reason,
    }


def write_summary(
    path: Path, analysis: Analysis, search_dirs: list[Path] | None = None
) -> Path:
    """Write the JSON summary of *analysis*; returns the file written.

    With ``encrypt_outputs`` and data decrypted with the key, the summary
    is sealed (``<path>.gtseal``, role ``output:<name>``) to the
    recipients of the run's sealed outputs -- the operator key and the
    ``integrity_options.seal_recipients`` files, matched to the key ids
    of a sealed output header.  When a recipient cannot be resolved, a
    REDACTED plaintext summary (counts and per-check status only) is
    written instead.  Otherwise the summary is plaintext (in confidential
    mode it holds no value read from a sealed file: those checks are
    redacted)."""
    ctx = analysis.ctx
    report = analysis.report
    key = ctx.key
    if key is None or not (ctx.info.encrypt_outputs and ctx.decrypted):
        write_summary_json(path, report)
        return path
    dirs = list(search_dirs or [])
    if analysis.json_path is not None:
        dirs.append(analysis.json_path.parent)
    dirs += [path.parent, Path.cwd()]
    recips = _sealed.summary_recipients(
        ctx.results_dir or path.parent, key, analysis.planning, dirs
    )
    if recips:
        role = _sealed.output_role(path, ctx.results_dir or path.parent)
        return _sealed.write_sealed_json(
            path, _sealed.to_json_text(summary_dict(report)), role, recips
        )
    log.warning(
        "check_output: the recipients of the sealed outputs cannot all be "
        "resolved; writing a redacted summary"
    )
    path.write_text(
        _sealed.to_json_text(
            redacted_summary(report, "encrypt_outputs: recipients unresolved")
        ),
        encoding="utf-8",
    )
    return path


def make_parser() -> argparse.ArgumentParser:
    """Build the argument parser."""
    parser = argparse.ArgumentParser(
        prog="gtopt_check_output",
        description=_DESCRIPTION,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    parser.add_argument(
        "case_dir",
        nargs="?",
        type=Path,
        default=None,
        metavar="CASE_DIR",
        help=(
            "gtopt case directory (auto-discovers JSON and results). "
            "When omitted, uses the current directory."
        ),
    )
    parser.add_argument(
        "-r",
        "--results-dir",
        type=Path,
        default=None,
        metavar="DIR",
        help="explicit path to the results directory",
    )
    parser.add_argument(
        "-j",
        "--json-file",
        type=Path,
        default=None,
        metavar="FILE",
        help=(
            "explicit path to the planning file (planning.json). "
            "By default, uses results/planning.json (saved by GTOpt) "
            "or case_dir/case_name.json"
        ),
    )
    parser.add_argument(
        "--no-color",
        action="store_true",
        default=False,
        help="disable colored output",
    )
    parser.add_argument(
        "-q",
        "--quiet",
        action="store_true",
        default=False,
        help="only show warnings and critical findings",
    )
    parser.add_argument(
        "-l",
        "--log-level",
        default="WARNING",
        choices=["DEBUG", "INFO", "WARNING", "ERROR"],
        metavar="LEVEL",
        help="logging verbosity (default: %(default)s)",
    )
    parser.add_argument(
        "--emit-overrides",
        nargs="?",
        const="-",
        default=None,
        metavar="FILE",
        help=(
            "emit a loss_cost_eps override JSON snippet for the lines "
            "flagged by the loss-arbitrage check, sized from the worst "
            "bus-dual pair-sum (ceil(|pi_a+pi_b|/2 x 1.3)).  Writes to "
            "FILE, or stdout when FILE is omitted.  NOTE: the sink "
            "migrates — merge, re-solve, and re-run until clean"
        ),
    )
    parser.add_argument(
        "--loss-tol",
        type=float,
        default=1e-3,
        metavar="TOL",
        help=(
            "loss-arbitrage detection tolerance in MW per block (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--circulation-factor",
        type=float,
        default=3.0,
        metavar="K",
        help=(
            "phantom-circulation trigger: flow_p + flow_n > K x |net flow| "
            "(default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--neg-dual-tol",
        type=float,
        default=DEFAULT_NEG_DUAL_TOL,
        metavar="TOL",
        help=(
            "a bus dual counts as negative when below -TOL $/MWh (default: %(default)g)"
        ),
    )
    warn = parser.add_mutually_exclusive_group()
    warn.add_argument(
        "--neg-dual-warn-share",
        type=float,
        default=None,
        metavar="SHARE",
        help=(
            "WARN when more than SHARE (a fraction) of the bus-hours have a "
            "negative dual; 0 = any negative bus-hour warns (default: "
            f"{DEFAULT_NEG_DUAL_WARN_SHARE:g}; 0.01 restores the old 1 %% "
            "threshold)"
        ),
    )
    warn.add_argument(
        "--neg-dual-warn-pct",
        type=float,
        default=None,
        metavar="PCT",
        help="the same threshold as a percentage (PCT = 100 x SHARE)",
    )
    parser.add_argument(
        "--neg-dual-top",
        type=int,
        default=DEFAULT_NEG_DUAL_TOP_N,
        metavar="N",
        help=(
            "buses and scenario/stage groups listed in the negative-dual "
            "report (default: %(default)s)"
        ),
    )
    parser.add_argument(
        "--no-neg-dual-stats",
        dest="neg_dual_stats",
        action="store_false",
        default=True,
        help=(
            "legacy behaviour: only the bare negative-LMP count in "
            "lmp_stats, no negative_duals report"
        ),
    )
    parser.add_argument(
        "--no-neg-dual-attribution",
        dest="neg_dual_attribution",
        action="store_false",
        default=True,
        help=(
            "skip the A (KVL angular coupling) / B (other: must-run, "
            "storage, reserve, user constraint, loss) split of the "
            "negative bus duals"
        ),
    )
    parser.add_argument(
        "--no-loss-eps-exposure",
        dest="loss_eps_exposure",
        action="store_false",
        default=True,
        help=(
            "skip the residual loss_cost_eps exposure check (negative-LMP "
            "cells with eps < 1/2|lambda_a+lambda_b|)"
        ),
    )
    parser.add_argument(
        "--no-battery-simultaneity",
        dest="battery_simultaneity",
        action="store_false",
        default=True,
        help=(
            "skip the battery simultaneous charge/discharge check "
            "(min(p_c, p_d) > tol per block, burned MWh, bus price)"
        ),
    )
    parser.add_argument(
        "--battery-simultaneity-tol",
        type=float,
        default=DEFAULT_BATTERY_SIMULTANEITY_TOL,
        metavar="MW",
        help=(
            "min(p_c, p_d) above which a battery block counts as "
            "simultaneous (default: %(default)s MW)"
        ),
    )
    parser.add_argument(
        "--summary-json",
        type=Path,
        default=None,
        metavar="FILE",
        help=(
            "write a JSON summary (finding counts, negative_duals, "
            "loss_eps_exposure and battery_simultaneity indicators) to FILE"
        ),
    )
    parser.add_argument(
        "--decrypt-key-file",
        type=Path,
        default=None,
        metavar="FILE",
        help=(
            "operator secret key FILE (0600, owner-only, no symlink) of a "
            "confidential-market run: sealed outputs (*.gtseal) are "
            "decrypted in memory only.  Default: $GTOPT_DECRYPT_KEY_FILE.  "
            "Without a key, checks that need a sealed file are reported "
            "SKIPPED"
        ),
    )
    parser.add_argument(
        "--workers",
        type=workers_arg,
        default=None,
        metavar="N",
        help=(
            "run the independent checks (threads) and the (scene, phase) "
            "partitions of the streaming checks (processes; threads with a "
            "decrypt key) "
            "on N workers; 1 = the serial path.  Output is identical for "
            f"every N.  Default: auto = ${WORKERS_ENV}, else every core "
            "gtopt would use (physical cores in the CPU affinity mask)"
        ),
    )
    parser.add_argument(
        "--config",
        type=Path,
        default=None,
        metavar="FILE",
        help="path to .gtopt.conf (default: ~/.gtopt.conf)",
    )
    parser.add_argument(
        "--init-config",
        action="store_true",
        default=False,
        help="initialize [gtopt_check_output] section in .gtopt.conf",
    )
    parser.add_argument(
        "-V",
        "--version",
        action="version",
        version=f"%(prog)s {__version__}",
    )
    return parser


def neg_dual_warn_share(args: argparse.Namespace) -> float:
    """``--neg-dual-warn-share`` / ``--neg-dual-warn-pct`` as a share."""
    if args.neg_dual_warn_share is not None:
        return float(args.neg_dual_warn_share)
    if args.neg_dual_warn_pct is not None:
        return float(args.neg_dual_warn_pct) / 100.0
    return DEFAULT_NEG_DUAL_WARN_SHARE


def _resolve_paths(
    args: argparse.Namespace,
) -> tuple[Path, Path]:
    """Resolve results_dir and json_path from arguments."""
    case_dir = args.case_dir or Path.cwd()

    # Results directory
    if args.results_dir:
        results_dir = args.results_dir
    else:
        results_dir = case_dir / "results"
        if not results_dir.is_dir():
            results_dir = case_dir / "output"

    # JSON file — prefer planning.json saved by gtopt in the results dir,
    # then fall back to the case-level JSON (dir/dir.json).
    if args.json_file:
        json_path = args.json_file
    else:
        # 1. planning.json inside results (written by gtopt after a successful solve)
        json_path = results_dir / "planning.json"
        if not (
            json_path.is_file() or (results_dir / "planning.json.gtseal").is_file()
        ):
            # 2. case_dir/case_name.json (the original input)
            json_path = case_dir / f"{case_dir.name}.json"
        if not json_path.is_file():
            # 3. any .json in the case dir
            for candidate in case_dir.glob("*.json"):
                json_path = candidate
                break

    return results_dir, json_path


def _init_config(config_path: Path) -> None:
    """Initialize the [gtopt_check_output] section in .gtopt.conf."""
    from gtopt_config import save_section  # noqa: PLC0415

    defaults = {
        "check_load_shedding": "true",
        "check_congestion": "true",
        "check_lmp_stats": "true",
        "check_cost_breakdown": "true",
        "congestion_top_n": "10",
    }
    save_section(config_path, "gtopt_check_output", defaults)
    print(f"Initialized [gtopt_check_output] in {config_path}")


def main(argv: list[str] | None = None) -> None:
    """Parse arguments and run output checks."""
    raw = sys.argv[1:] if argv is None else argv
    if "--numerics" in raw:
        # Numerical-stability monitor: its own argument set (see _numerics).
        from ._numerics import main as numerics_main  # noqa: PLC0415

        sys.exit(numerics_main([a for a in raw if a != "--numerics"]))

    parser = make_parser()
    args = parser.parse_args(argv)

    logging.basicConfig(
        level=getattr(logging, args.log_level),
        format="%(asctime)s %(levelname)s %(message)s",
    )

    # Config initialization
    if args.init_config:
        from gtopt_config import DEFAULT_CONFIG_PATH  # noqa: PLC0415

        config_path = args.config or DEFAULT_CONFIG_PATH
        _init_config(config_path)
        return

    use_color = not args.no_color and sys.stdout.isatty()

    results_dir, json_path = _resolve_paths(args)

    if not results_dir.is_dir():
        print(f"error: results directory not found: {results_dir}", file=sys.stderr)
        sys.exit(2)

    sealed_json = json_path.with_name(json_path.name + ".gtseal")
    if not (json_path.is_file() or sealed_json.is_file()):
        print(f"error: planning JSON not found: {json_path}", file=sys.stderr)
        sys.exit(2)
    candidates = [json_path]
    case_json = _case_json(args)
    if case_json is not None and case_json != json_path:
        candidates.append(case_json)

    # Run checks
    if not args.quiet:
        print()
        print("=" * 60)
        print("  gtopt_check_output — Output Analysis")
        print("=" * 60)
        print(f"  Results : {results_dir}")
        print(f"  JSON    : {json_path}")
        print()

    try:
        analysis = run_analysis(
            results_dir,
            candidates,
            key_file=args.decrypt_key_file,
            **_check_kwargs(args),
        )
    except _sealed.KeyFileError as exc:
        print(f"error: {exc}", file=sys.stderr)
        sys.exit(2)
    except (OSError, json.JSONDecodeError) as exc:
        print(f"error: cannot load {json_path}: {exc}", file=sys.stderr)
        sys.exit(2)
    report = analysis.report
    _report_findings(report, args, use_color)
    _emit_overrides(report, args)

    # Summary
    n_critical = sum(1 for f in report.findings if f.severity == "CRITICAL")
    n_warning = sum(1 for f in report.findings if f.severity == "WARNING")
    n_info = sum(1 for f in report.findings if f.severity == "INFO")

    if args.summary_json is not None:
        written = write_summary(args.summary_json, analysis)
        if written != args.summary_json:
            print(f"summary sealed to {written}", file=sys.stderr)

    if not args.quiet:
        print()
        summary = (
            f"  Summary: {n_critical} critical, {n_warning} warnings, {n_info} info"
        )
        if use_color:
            if n_critical > 0:
                summary = f"\033[91m{summary}{_RESET}"
            elif n_warning > 0:
                summary = f"\033[93m{summary}{_RESET}"
            else:
                summary = f"\033[92m{summary}{_RESET}"
        print(summary)
        print()

    sys.exit(1 if n_critical > 0 else 0)


def _case_json(args: argparse.Namespace) -> Path | None:
    """The case-level planning JSON (``<case>/<case>.json``), if any."""
    if args.json_file or args.case_dir is None:
        return None
    path = args.case_dir / f"{args.case_dir.name}.json"
    return path if path.is_file() else None


def _check_kwargs(args: argparse.Namespace) -> dict[str, object]:
    return {
        "loss_arbitrage_tol": args.loss_tol,
        "circulation_factor": args.circulation_factor,
        "negative_dual_stats": args.neg_dual_stats,
        "neg_dual_tol": args.neg_dual_tol,
        "neg_dual_warn_share": neg_dual_warn_share(args),
        "neg_dual_top_n": args.neg_dual_top,
        "neg_dual_attribution": args.neg_dual_attribution,
        "loss_eps_exposure": args.loss_eps_exposure,
        "battery_simultaneity": args.battery_simultaneity,
        "battery_simultaneity_tol": args.battery_simultaneity_tol,
        "workers": resolve_workers(getattr(args, "workers", None)),
    }


def _report_findings(
    report: OutputReport, args: argparse.Namespace, use_color: bool
) -> None:
    """Print the findings grouped by check."""
    checks_seen: list[str] = []
    for f in report.findings:
        if f.check not in checks_seen:
            checks_seen.append(f.check)

    for check_id in checks_seen:
        group = [f for f in report.findings if f.check == check_id]
        if args.quiet and all(f.severity == "INFO" for f in group):
            continue
        if not args.quiet:
            print(f"  --- {check_id} ---")
        for f in group:
            _print_finding(f, use_color, args.quiet)


def _emit_overrides(report: OutputReport, args: argparse.Namespace) -> None:
    """loss_cost_eps override snippet (loss-arbitrage counter-measure)."""
    if args.emit_overrides is None:
        return
    la_report = report.indicators.get("loss_arbitrage")
    overrides = (
        build_overrides(la_report) if la_report is not None else {"line_array": []}
    )
    text = json.dumps(overrides, indent=2)
    if args.emit_overrides == "-":
        print(text)
    else:
        Path(args.emit_overrides).write_text(text + "\n", encoding="utf-8")
        print(
            f"wrote {len(overrides['line_array'])} loss_cost_eps "
            f"override(s) to {args.emit_overrides}",
            file=sys.stderr,
        )
    if overrides["line_array"]:
        print(f"note: {MIGRATION_NOTE}", file=sys.stderr)


if __name__ == "__main__":
    main()
