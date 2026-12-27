# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Pre-flight and post-flight check registry for run_gtopt.

Each check is a named function registered via ``@register_check``.
Checks can be individually enabled/disabled from the CLI or config.

Pre-flight checks run before gtopt:
  - ``json_syntax``   : validate JSON syntax
  - ``input_files``   : verify input files exist and are readable
  - ``output_dir``    : verify output directory is writable
  - ``check_json``    : run gtopt_check_json (--info + validation)

Post-flight checks run after gtopt:
  - ``check_output``  : run gtopt_check_output analysis
  - ``check_lp``      : analyse error LP files on failure

With ``workers`` > 1 the checks of a phase run concurrently on a THREAD
pool (they are I/O, subprocess waits and pyarrow scans; check_output
starts its own pools inside); every check writes its console output into
a buffer, and the orchestrator logs / prints the results in registration
order once all are done, so the report and the final-validation block
are the same as with ``workers = 1`` (the serial path).
"""

from __future__ import annotations

import io
import json
import logging
import os
import subprocess
import sys
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, TextIO

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.gtopt_binary import find_gtopt_tool
from gtopt_shared.json_contracts import array_types
from gtopt_shared.parallel import Task, run_ordered
from gtopt_shared.json_input import load_json

from ._process import stop_message
from ._paths import options_block

log = logging.getLogger(__name__)


# ---------------------------------------------------------------------------
# Check registry
# ---------------------------------------------------------------------------


@dataclass
class CheckResult:
    """Result of a single check."""

    name: str
    passed: bool
    errors: list[str] = field(default_factory=list)
    warnings: list[str] = field(default_factory=list)
    #: Machine-readable status rows (e.g. ``negative_duals``) for a
    #: final-validation summary table.
    summary: dict = field(default_factory=dict)
    #: Console text a check wrote into a buffer (parallel runs), printed
    #: by the orchestrator in check order.
    output: str = ""


_CheckFunc = Callable[..., CheckResult]
_PRE_CHECKS: dict[str, _CheckFunc] = {}
_POST_CHECKS: dict[str, _CheckFunc] = {}


def register_pre_check(name: str):
    """Decorator to register a pre-flight check."""

    def decorator(func):
        _PRE_CHECKS[name] = func
        return func

    return decorator


def register_post_check(name: str):
    """Decorator to register a post-flight check."""

    def decorator(func):
        _POST_CHECKS[name] = func
        return func

    return decorator


def available_checks() -> dict[str, list[str]]:
    """Return available check names by phase."""
    return {
        "pre": sorted(_PRE_CHECKS.keys()),
        "post": sorted(_POST_CHECKS.keys()),
    }


# ---------------------------------------------------------------------------
# Pre-flight checks
# ---------------------------------------------------------------------------

_NON_FILE_FIELDS = frozenset(
    {
        "uid",
        "name",
        "active",
        "bus",
        "bus_a",
        "bus_b",
        "type",
        "generator",
        "flow",
        "junction",
        "junction_a",
        "junction_b",
        "spill_junction",
        "drain_junction",
        "mloss_junction",
        "source_junction",
        "load_junction",
        "waterway",
        "reservoir",
        "turbine",
        "demand",
        "description",
        "version",
        "capacity",
        "conversion_rate",
        "production_factor",
        "efficiency",
        "embalse",
        "source_scenario",
        "probability_factor",
        "energy_scale_mode",
        "loss_allocation_mode",
    }
)


@register_pre_check("json_syntax")
def check_json_syntax(json_path: Path, **_kwargs) -> CheckResult:
    """Validate JSON syntax of a planning file."""
    result = CheckResult(name="json_syntax", passed=True)

    if not json_path.is_file():
        result.passed = False
        result.errors.append(f"JSON file does not exist: {json_path}")
        return result

    try:
        with open(json_path, encoding="utf-8") as f:
            content = f.read()
    except OSError as exc:
        result.passed = False
        result.errors.append(f"cannot read {json_path}: {exc}")
        return result

    if not content.strip():
        result.passed = False
        result.errors.append(f"JSON file is empty: {json_path}")
        return result

    try:
        data = json.loads(content)
    except json.JSONDecodeError as exc:
        result.passed = False
        result.errors.append(
            f"JSON syntax error in {json_path}: "
            f"line {exc.lineno}, column {exc.colno}: {exc.msg}"
        )
        return result

    if not isinstance(data, dict):
        result.passed = False
        result.errors.append(f"JSON root must be an object, got {type(data).__name__}")
        return result

    for key in ("system", "simulation"):
        if key not in data:
            result.warnings.append(f"JSON missing '{key}' section")

    return result


@register_pre_check("input_files")
def check_input_files(json_path: Path, **_kwargs) -> CheckResult:
    """Validate that all input files referenced by the planning JSON exist."""
    result = CheckResult(name="input_files", passed=True)

    try:
        data = load_case_planning(json_path)
    except FileNotFoundError as exc:
        # a missing system_files fragment: the case is incomplete
        result.passed = False
        result.errors.append(str(exc))
        return result
    except (OSError, json.JSONDecodeError) as exc:
        result.warnings.append(f"cannot load JSON for file check: {exc}")
        return result

    opts = options_block(data)
    input_dir = Path(opts.get("input_directory", "input"))
    if not input_dir.is_absolute():
        input_dir = json_path.parent / input_dir

    if not input_dir.is_dir():
        result.warnings.append(f"input_directory does not exist: {input_dir}")
        return result

    if not os.access(input_dir, os.R_OK):
        result.warnings.append(f"input_directory is not readable: {input_dir}")
        return result

    # Collect file references
    system = data.get("system", {})
    # Every System array, keyed to its input directory (the C++ contract
    # type name == the element's ClassName, e.g. LngTerminal/<field>.parquet).
    class_map = array_types("System")

    checked: set[tuple[str, str]] = set()
    input_format = opts.get("input_format", "parquet")

    for array_key, class_name in class_map.items():
        elements = system.get(array_key, [])
        if not isinstance(elements, list):
            continue
        for elem in elements:
            if not isinstance(elem, dict):
                continue
            for field_name, value in elem.items():
                if field_name in _NON_FILE_FIELDS:
                    continue
                if not isinstance(value, str) or not value:
                    continue

                # A string field is a file-backed FieldSched reference ONLY
                # when it names a file: either an explicit ``dir@stem`` or
                # the FieldSched default where the value equals the field
                # name (``"pmax": "pmax"`` → Generator/pmax.parquet).  A
                # value that differs from the field name and has no ``@`` is
                # an ENUM (e.g. ``cogen_mode: "dispatched"``,
                # ``purpose: "environmental"``) or an ELEMENT REFERENCE
                # (e.g. ``source_generator: "BAT_X"``,
                # ``bypass_junction: "X_ocean"``) — NOT a file.  Treating
                # those as files produced spurious "missing input file"
                # warnings (e.g. ``Generator/dispatched.parquet``).
                if "@" in value:
                    parts = value.split("@", 1)
                    dir_name, fname = parts[0], parts[1]
                    # ``Class@field#<uid>`` reads <Class>/<field> rows of
                    # element <uid>; the suffix is not part of the file.
                    stem, sep, uid = fname.rpartition("#")
                    if sep and uid.isdigit():
                        fname = stem
                elif value == field_name:
                    dir_name, fname = class_name, value
                else:
                    continue

                key = (dir_name, fname)
                if key in checked:
                    continue
                checked.add(key)

                class_dir = input_dir / dir_name
                candidates = [
                    class_dir / f"{fname}.{ext}"
                    for ext in (
                        "parquet",
                        "parquet.gz",
                        "parquet.zst",
                        "csv",
                        "csv.gz",
                        "csv.zst",
                    )
                ]
                # A missing class directory is the worst case of a missing
                # file, not a reason to skip the check.
                if not any(c.is_file() for c in candidates):
                    where = (
                        class_dir
                        if class_dir.is_dir()
                        else (f"{class_dir}: directory does not exist")
                    )
                    result.warnings.append(
                        f"missing input file: {dir_name}/{fname}"
                        f".{input_format} (in {where})"
                    )

    if not result.warnings:
        log.info(
            "input file check: %d reference(s) verified in %s",
            len(checked),
            input_dir,
        )
    return result


@register_pre_check("output_dir")
def check_output_directory(json_path: Path, **_kwargs) -> CheckResult:
    """Validate that the output directory is writable."""
    result = CheckResult(name="output_dir", passed=True)

    try:
        data = load_json(json_path)
    except (OSError, json.JSONDecodeError):
        return result

    opts = options_block(data)
    output_dir = Path(opts.get("output_directory", "output"))
    if not output_dir.is_absolute():
        output_dir = json_path.parent / output_dir

    if output_dir.is_dir():
        if not os.access(output_dir, os.W_OK):
            result.passed = False
            result.errors.append(f"output_directory not writable: {output_dir}")
    else:
        parent = output_dir.parent
        if parent.is_dir():
            if not os.access(parent, os.W_OK):
                result.passed = False
                result.errors.append(
                    f"cannot create output_directory: parent {parent} not writable"
                )
        else:
            result.passed = False
            result.errors.append(
                f"cannot create output_directory: parent {parent} does not exist"
            )

    return result


@register_pre_check("check_json")
def check_json_tool(json_path: Path, **_kwargs) -> CheckResult:
    """Run gtopt_check_json --info and full validation."""
    result = CheckResult(name="check_json", passed=True)

    check_bin = find_gtopt_tool("gtopt_check_json")
    if not check_bin:
        log.debug("gtopt_check_json not in this install, skipping")
        return result

    # --info (display stats) — capture output, only show on debug
    cmd_info = [check_bin, "--info", str(json_path)]
    log.info("running: %s", " ".join(cmd_info))
    info_run = subprocess.run(  # noqa: S603 - argument list, no shell
        cmd_info,
        capture_output=True,
        text=True,
        check=False,
    )
    if info_run.stdout:
        for line in info_run.stdout.rstrip().splitlines():
            log.debug("  %s", line)

    # Full validation (quiet mode — only report warnings/errors)
    cmd_check = [check_bin, "--quiet", str(json_path)]
    log.info("running: %s", " ".join(cmd_check))
    check_run = subprocess.run(  # noqa: S603 - argument list, no shell
        cmd_check,
        capture_output=True,
        text=True,
        check=False,
    )
    if check_run.returncode != 0:
        result.warnings.append(
            f"gtopt_check_json found issues (exit code {check_run.returncode})"
        )
        # Show validation output as warnings
        for line in (check_run.stdout + check_run.stderr).rstrip().splitlines():
            stripped = line.strip()
            if stripped:
                result.warnings.append(stripped)

    return result


# ---------------------------------------------------------------------------
# Post-flight checks
# ---------------------------------------------------------------------------


#: JSON summary the ``check_output`` post-check writes next to the results.
CHECK_OUTPUT_SUMMARY = "check_output_summary.json"

#: Status-line prefixes shown by ``check_output`` even when INFO.
_STATUS_PREFIXES = ("negative duals: ", "negative price cause", "fictitious losses: ")


@register_post_check("check_output")
def post_check_output(  # pylint: disable=too-many-arguments,too-many-locals
    results_dir: Path,
    json_path: Path,
    gtopt_rc: int = 0,
    decrypt_key_file: str | None = None,
    workers: int = 1,
    stdout: TextIO | None = None,
    output_checks: str = "cheap",
    level_results: dict | None = None,
    **_kwargs,
) -> CheckResult:
    """Run gtopt_check_output on the results of EVERY run, at EVERY level.

    Also after a non-zero gtopt exit, as long as output was written.
    ``decrypt_key_file`` (the FILE the user gave gtopt, never the key)
    lets check_output decrypt sealed outputs in memory; without it (or
    when the key file is unusable) the checks that need a sealed file are
    reported SKIPPED and the rest still run.
    The final output (``results_dir``; for a cascade the last level) is
    checked and printed as before; every intermediate cascade level dir
    (``<results>/<level>/`` with a ``level_summary.json``) not already in
    ``level_results`` (the levels the :class:`._levelwatch.LevelWatcher`
    checked while gtopt ran) is checked too.  Each level's report goes to
    ``<results>/checks/<level>.json``, the compact per-level summary to
    ``<results>/checks/summary.json`` and ``summary["levels"]``.
    ``output_checks`` is the tier: ``cheap`` (default), ``full`` (adds
    the negative-price pockets / impacts) or ``off`` (nothing runs).
    The negative-dual status (with its causes) lands in
    ``summary["negative_duals"]`` and in ``<results>/check_output_summary.json``;
    a failure of the analysis itself is logged at WARNING with the
    exception text and recorded in ``warnings`` -- never swallowed.
    ``workers`` is check_output's ``--workers``; ``stdout`` (default
    ``sys.stdout``) receives the printed findings.
    """
    result = CheckResult(name="check_output", passed=True)
    if output_checks == "off":
        log.warning("--output-checks off: no output check runs")
        return result

    sealed_json = json_path.with_name(json_path.name + ".gtseal")
    if not results_dir.is_dir() or not (json_path.is_file() or sealed_json.is_file()):
        missing = results_dir if not results_dir.is_dir() else json_path
        level = logging.INFO if gtopt_rc != 0 else logging.WARNING
        log.log(level, "check_output: nothing to check (%s not found)", missing)
        return result
    stopped = stop_message(gtopt_rc)
    if stopped is not None:
        log.info(
            "check_output: gtopt %s (exit %d); checking the output it wrote",
            stopped,
            gtopt_rc,
        )
    elif gtopt_rc != 0:
        log.warning(
            "check_output: gtopt exited with %d; checking the output it wrote",
            gtopt_rc,
        )

    try:
        from gtopt_check_output._levels import (  # noqa: PLC0415
            compact_line,
            discover_levels,
            write_levels_summary,
        )
        from gtopt_check_output._sealed import KeyFileError  # noqa: PLC0415
        from gtopt_check_output.main import (  # noqa: PLC0415
            _print_finding,
            check_level,
            mode_kwargs,
            write_summary,
        )

        candidates = [json_path]
        # workers = 1 / no buffer: the exact serial calls of old.
        extra: dict = {"workers": workers} if workers > 1 else {}
        extra.update(mode_kwargs(output_checks))
        out_kw: dict = {"file": stdout} if stdout is not None else {}
        done = dict(level_results or {})
        key_file = decrypt_key_file

        levels = discover_levels(results_dir)
        # A non-cascade run keeps its one report, check_output_summary.json.
        write_levels = len(levels) > 1

        def _check(level):
            nonlocal key_file
            kw: dict[str, Any] = {**extra, "write": write_levels}
            try:
                return check_level(
                    results_dir, level, candidates, key_file=key_file, **kw
                )
            except KeyFileError as exc:
                log.warning("check_output: decrypt key not used: %s", exc)
                result.warnings.append(f"check_output: decrypt key not used: {exc}")
                key_file = None
                return check_level(results_dir, level, candidates, key_file=None, **kw)

        entries = []
        final_res = None
        for lvl in levels:
            res = done.get(lvl.name) if not lvl.final else None
            if res is None:
                res = _check(lvl)
            entries.append(res.entry)
            if lvl.final:
                final_res = res
        if final_res is None or final_res.analysis is None:
            error = final_res.entry.get("error") if final_res else "no final output"
            raise RuntimeError(error)
        analysis = final_res.analysis
        report = analysis.report
        use_color = sys.stdout.isatty()
        for finding in report.findings:
            # The negative-dual OK/WARN status line (and its A/B split) is
            # part of the final validation and is shown even when INFO.
            is_status = finding.message.startswith(_STATUS_PREFIXES)
            if finding.severity != "INFO" or is_status:
                _print_finding(finding, use_color, quiet=False, **out_kw)
        neg = report.indicators.get("negative_duals")
        if neg is not None:
            result.summary["negative_duals"] = neg
            if neg.get("status") == "WARN":
                result.warnings.append(neg["message"])
        exposure = report.indicators.get("loss_thermal_cost_exposure")
        if exposure is not None:
            result.summary["loss_thermal_cost_exposure"] = exposure
        losses = report.indicators.get("fictitious_losses")
        if losses is not None:
            result.summary["fictitious_losses"] = losses
            if losses["status"] == "WARN":
                result.warnings.append(losses["message"])
        if not report.ok:
            result.warnings.append("output analysis found issues")
        summary_path = write_summary(results_dir / CHECK_OUTPUT_SUMMARY, analysis)
        result.summary["summary_json"] = str(summary_path)
        if write_levels:
            levels_path = write_levels_summary(results_dir, entries)
            result.summary["levels"] = [compact_line(e) for e in entries]
            result.summary["levels_json"] = str(levels_path)
            for entry in entries:
                if entry.get("error"):
                    result.warnings.append(
                        f"check_output [{entry['name']}] failed: {entry['error']}"
                    )
    except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
        log.warning("check_output failed: %s: %s", type(exc).__name__, exc)
        result.warnings.append(f"check_output failed: {type(exc).__name__}: {exc}")

    return result


def final_summary_lines(results: list[CheckResult]) -> list[str]:
    """The run's final-validation block: the negative-dual status with its
    causes, the fictitious losses and the JSON summary path (empty when
    check_output did not run)."""
    from gtopt_check_output._negative_dual_attribution import (  # noqa: PLC0415
        format_attribution_lines,
    )
    from gtopt_check_output._price_split import (  # noqa: PLC0415
        format_split_lines,
    )

    lines: list[str] = []
    for res in results:
        if res.name != "check_output":
            continue
        neg = res.summary.get("negative_duals")
        if neg is not None:
            lines.append(neg.get("message", "negative duals: n/a"))
            lines.extend(
                f"  {line}"
                for line in format_split_lines(neg.get("price_split") or {})
                or format_attribution_lines(neg.get("attribution") or {})
            )
        losses = res.summary.get("fictitious_losses") or {}
        if losses.get("status") == "WARN":
            lines.append(losses["message"])
        lines.extend(w for w in res.warnings if w.startswith("check_output failed"))
        if "summary_json" in res.summary:
            lines.append(f"summary: {res.summary['summary_json']}")
        if res.summary.get("levels"):
            lines.append("output checks per level:")
            lines.extend(f"  {line}" for line in res.summary["levels"])
            lines.append(f"levels: {res.summary['levels_json']}")
    return lines


@register_post_check("check_lp")
def post_check_lp(
    results_dir: Path,
    gtopt_rc: int = 0,
    stdout: TextIO | None = None,
    **_kwargs,
) -> CheckResult:
    """Analyse error LP files when gtopt fails (report to *stdout*)."""
    from ._runner import find_error_lp_files, run_check_lp  # noqa: PLC0415

    result = CheckResult(name="check_lp", passed=True)

    if gtopt_rc == 0:
        return result

    log_dirs = [
        results_dir / "logs",
        results_dir.parent / "output" / "logs",
        results_dir.parent / "logs",
    ]
    for log_dir in log_dirs:
        error_lps = find_error_lp_files(log_dir)
        if error_lps:
            if stdout is not None:
                run_check_lp(error_lps, file=stdout)
            else:
                run_check_lp(error_lps)
            result.warnings.append(f"{len(error_lps)} error LP file(s) found")
            break

    return result


# ---------------------------------------------------------------------------
# Orchestrators
# ---------------------------------------------------------------------------


def _report_pre(name: str, result: CheckResult, strict: bool) -> bool:
    """Log one pre-check result; False when it fails the pre-flight."""
    for err in result.errors:
        log.error("  CRITICAL: %s", err)
    for warn in result.warnings:
        log.warning("  WARNING: %s", warn)
    if not result.passed:
        return False
    if strict and result.warnings:
        return False
    if not result.errors and not result.warnings:
        log.debug("  %s: OK", name)
    return True


def run_preflight_checks(
    json_path: Path,
    strict: bool = False,
    enabled: set[str] | None = None,
    workers: int = 1,
) -> bool:
    """Run enabled pre-flight checks.

    Args:
        json_path: Path to the planning JSON file.
        strict: If True, abort on any warning.
        enabled: Set of check names to run.  None = all.
        workers: > 1 runs the checks concurrently (threads); their
            results are logged in registration order afterwards.

    Returns:
        True if all checks passed.
    """
    if workers > 1:
        names = [n for n in _PRE_CHECKS if enabled is None or n in enabled]
        results = run_ordered(
            [Task(n, _PRE_CHECKS[n], (json_path,)) for n in names], workers, "thread"
        )
        ok = True
        for name, result in zip(names, results):
            log.debug("=== Pre-check: %s ===", name)
            ok = _report_pre(name, result, strict) and ok
        return ok
    ok = True
    for name, func in _PRE_CHECKS.items():
        if enabled is not None and name not in enabled:
            continue
        log.debug("=== Pre-check: %s ===", name)
        result = func(json_path)
        for err in result.errors:
            log.error("  CRITICAL: %s", err)
        for warn in result.warnings:
            log.warning("  WARNING: %s", warn)
        if not result.passed:
            ok = False
        elif strict and result.warnings:
            ok = False
        elif not result.errors and not result.warnings:
            log.debug("  %s: OK", name)
    return ok


def _post_task(
    name: str, func: _CheckFunc, kwargs: dict, buffered: bool
) -> CheckResult:
    """One post-check; an exception becomes a failed result (logged)."""
    buf = io.StringIO() if buffered else None
    try:
        res = func(**kwargs, **({"stdout": buf} if buf is not None else {}))
    except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
        log.warning("post-check %s failed: %s: %s", name, type(exc).__name__, exc)
        res = CheckResult(
            name=name,
            passed=False,
            warnings=[f"{name} failed: {type(exc).__name__}: {exc}"],
        )
    if buf is not None:
        res.output = buf.getvalue()
    return res


def run_postflight_checks(
    results_dir: Path,
    json_path: Path,
    gtopt_rc: int = 0,
    enabled: set[str] | None = None,
    decrypt_key_file: str | None = None,
    workers: int = 1,
    output_checks: str = "cheap",
    level_results: dict | None = None,
) -> list[CheckResult]:
    """Run enabled post-flight checks and return their results.

    Args:
        results_dir: Path to the results directory.
        json_path: Path to the planning JSON file.
        gtopt_rc: gtopt exit code (0=success).
        enabled: Set of check names to run.  None = all.

    A check that raises is logged at WARNING (with the exception text)
    and reported as a failed result; the remaining checks still run.
    ``workers`` > 1 runs the checks concurrently (threads, console output
    buffered and printed in registration order) and is passed on to
    check_output.  ``output_checks`` (tier) and ``level_results`` (levels
    already checked while gtopt ran) go to check_output.
    """
    if workers > 1:
        names = [n for n in _POST_CHECKS if enabled is None or n in enabled]
        kwargs = {
            "results_dir": results_dir,
            "json_path": json_path,
            "gtopt_rc": gtopt_rc,
            "decrypt_key_file": decrypt_key_file,
            "workers": workers,
            "output_checks": output_checks,
            "level_results": level_results,
        }
        tasks = [Task(n, _post_task, (n, _POST_CHECKS[n], kwargs, True)) for n in names]
        out: list[CheckResult] = run_ordered(tasks, workers, "thread")
        for res in out:
            if res.output:
                sys.stdout.write(res.output)
        sys.stdout.flush()
        return out
    results: list[CheckResult] = []
    for name, func in _POST_CHECKS.items():
        if enabled is not None and name not in enabled:
            continue
        try:
            res = func(
                results_dir=results_dir,
                json_path=json_path,
                gtopt_rc=gtopt_rc,
                decrypt_key_file=decrypt_key_file,
                output_checks=output_checks,
                level_results=level_results,
            )
        except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
            log.warning("post-check %s failed: %s: %s", name, type(exc).__name__, exc)
            res = CheckResult(
                name=name,
                passed=False,
                warnings=[f"{name} failed: {type(exc).__name__}: {exc}"],
            )
        results.append(res)
    return results
