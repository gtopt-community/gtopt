# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The gtopt MCP tools as plain Python (no MCP types here).

Every tool is a thin wrapper over existing gtopt code:

=====================  ====================================================
tool                   wraps
=====================  ====================================================
``gtopt_info``         :func:`gtopt_shared.gtopt_binary.find_gtopt_binary`,
                       :func:`gtopt_check_solvers._solver_tests.list_available_solvers`
``list_cases``         :func:`run_gtopt._paths.find_planning_json` rules,
                       the ``catalog.json`` of a gtopt-cases checkout
``validate_case``      :func:`gtopt_check_json._checks.run_all_checks`,
                       :func:`gtopt_shared.sanity_report.build_sanity_report`,
                       ``gtopt --lp-only`` parsed with
                       :func:`gtopt_check_json._engine_validate._parse_log_lines`
``run_case`` / jobs    :class:`run_gtopt._process.SolverProcess`,
                       :func:`run_gtopt._runner.check_solution`
``summarize_results``  :func:`gtopt_results_summary.summary.summarize_output_dict`,
                       :func:`gtopt_pricing_uplift._data.load_series`
``export_excel``       :func:`gtopt_timeseries_export.exporter.export_from_dict`
``unit_economics``     :func:`gtopt_cost_recovery.recovery.compute_recovery`
``diff_cases``         :mod:`gtopt_mcp._diff`
``derive_case``        :mod:`gtopt_mcp._patch` + ``validate_case``
``fetch_examples``     ``git clone`` of the public gtopt-cases repository
=====================  ====================================================

Errors the caller can fix raise :class:`~gtopt_mcp._policy.PolicyError`
(a ``ValueError``); the MCP layer turns them into tool errors.
"""

from __future__ import annotations

import importlib
import json
import math
import os
import re
import shutil
import subprocess
import tempfile
import time
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, cast

from gtopt_mcp import __version__
from gtopt_mcp._diff import diff_plannings
from gtopt_mcp._jobs import JobManager
from gtopt_mcp._models import (
    CaseEntry,
    CaseList,
    DeriveResult,
    DiffResult,
    EngineCheck,
    ExportResult,
    FetchResult,
    InfoResult,
    Issue,
    JobList,
    JobLog,
    JobStatus,
    SummaryResult,
    UnitEconomics,
    ValidationResult,
)
from gtopt_mcp._patch import apply_edits
from gtopt_mcp._policy import Policy, PolicyError
from gtopt_shared.case_files import FragmentError, merge_system_files
from gtopt_shared.json_input import (
    is_json_name,
    json_files_in,
    logical_json_path,
    open_json_binary,
    resolve_json_path,
)

#: Public example-case repository fetched by ``fetch_examples`` (fixed:
#: the tool takes no URL) and the release tag it is pinned to.
EXAMPLES_URL = "https://github.com/gtopt-community/gtopt-cases.git"
EXAMPLES_REF = "v1.0.0"
#: Directory name of a fetched checkout inside a root.
EXAMPLES_DIRNAME = "gtopt-cases"

#: Seconds allowed for ``gtopt --version`` / ``--solvers`` (admin probes,
#: never a solve).
PROBE_TIMEOUT = 30.0
#: Most cases ``list_cases`` returns.
MAX_CASES = 500
#: Bytes sniffed from a JSON file to tell a planning from other JSON.
_SNIFF_BYTES = 256 * 1024
#: Top-level case sub-directories never copied by ``derive_case``.
_RESULT_DIR = re.compile(r"^(output|results|logs)(_.*)?$")
_SKIP_DIRS = frozenset({".git", "__pycache__", "node_modules", ".venv", "venv"})
#: ``--set`` keys run_case refuses: the server owns every path option.
_PATH_OPTION = re.compile(r"(directory|_dir$|file|path)", re.IGNORECASE)
_OPTION_KEY = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*(\.[A-Za-z0-9_]+)*$")
_SOLVER = re.compile(r"^[a-z][a-z0-9_]*$")
_ELEMENT = re.compile(r"^(?P<type>[A-Z][A-Za-z]+) '(?P<name>[^']*)'")
_WORD = re.compile(r"[a-z][a-z0-9_]*")

_REPO = Path(__file__).resolve().parents[2]


def repo_examples_dir() -> Path | None:
    """The bundled ``cases/`` of a source checkout, when this runs from one."""
    cases = _REPO / "cases"
    return cases if (cases / "README.md").is_file() else None


def repo_docs_dir() -> Path | None:
    """The ``docs/`` of a source checkout, when this runs from one."""
    docs = _REPO / "docs"
    return docs if (docs / "planning-options.md").is_file() else None


# ---------------------------------------------------------------------------
# small helpers
# ---------------------------------------------------------------------------


def _locate(message: str) -> tuple[str | None, str | None, str | None]:
    """(element type, element name, field) named by a finding message."""
    match = _ELEMENT.match(message)
    if match is None:
        return None, None, None
    from gtopt_shared.json_contracts import contract_fields  # noqa: PLC0415

    fields = set(contract_fields(match["type"])) - {"uid", "name", "type"}
    for word in _WORD.findall(message[match.end() :]):
        if word in fields:
            return match["type"], match["name"], word
    return match["type"], match["name"], None


def _issue(
    source: str,
    check: str,
    severity: str,
    message: str,
    *,
    action: str | None = None,
    details: dict[str, Any] | None = None,
    element: str | None = None,
    element_type: str | None = None,
    field_name: str | None = None,
) -> Issue:
    etype, ename, efield = _locate(message)
    return {
        "source": source,
        "check": check,
        "severity": severity,
        "element_type": element_type or etype,
        "element": element or ename,
        "field": field_name or efield,
        "message": message,
        "action": action or None,
        "details": details,
    }


def _sniff_planning(path: Path, max_bytes: int) -> bool:
    """Whether *path* looks like a gtopt planning JSON (cheap prefix read)."""
    try:
        if path.stat().st_size > max_bytes:
            return False
        with open_json_binary(path) as fh:
            head = fh.read(_SNIFF_BYTES)
    except Exception:  # pylint: disable=broad-exception-caught  # OSError, zstd
        return False
    return b'"system"' in head or b'"simulation"' in head


def _num(value: Any) -> float | None:
    try:
        out = float(value)
    except (TypeError, ValueError):
        return None
    return None if math.isnan(out) else out


def _add_unit(
    planning: dict[str, Any], case_dir: Path, raw: Mapping[str, Any]
) -> tuple[dict[str, Any], dict[str, Any]]:
    """Add one new unit with :func:`gtopt_shared.derive_case.add_unit`.

    Thin adapter: the unit model (kinds solar / wind / thermal / gas /
    bess, donor profiles, economics) lives in ``gtopt_shared.derive_case``.
    """
    try:
        dc = importlib.import_module("gtopt_shared.derive_case")
    except ImportError as exc:
        raise PolicyError(
            "add_unit needs gtopt_shared.derive_case, which this install lacks"
        ) from exc
    try:
        spec = dc.spec_from_dict(dict(raw))
        out, info = dc.add_unit(planning, case_dir, spec)
    except (TypeError, ValueError) as exc:
        raise PolicyError(f"add_unit: {exc}") from exc
    return out, {
        "name": info.spec.name,
        "kind": info.spec.kind,
        "uid": info.uid,
        "bus_uid": info.bus_uid,
        "bus_name": info.bus_name,
        "element": info.element,
        "profile_source": info.profile_source,
    }


def _skipped(reason: str) -> EngineCheck:
    return {
        "ran": False,
        "reason": reason,
        "returncode": None,
        "ok": None,
        "errors": [],
    }


@dataclass
class _Case:
    json: Path
    dir: Path
    planning: dict[str, Any]


@dataclass
class GtoptTools:
    """All tools, bound to one :class:`Policy` and one job queue."""

    policy: Policy
    gtopt_bin: str | None = None
    docs_dir: Path | None = None
    jobs: JobManager = field(init=False)

    def __post_init__(self) -> None:
        self.jobs = JobManager(self.policy.max_jobs)

    # -- binary -------------------------------------------------------------

    def binary(self) -> tuple[str | None, str | None]:
        """(gtopt path, where it came from)."""
        if self.gtopt_bin:
            return self.gtopt_bin, "--gtopt-bin"
        from gtopt_shared.gtopt_binary import (  # noqa: PLC0415
            _standard_build_paths as standard_build_paths,
            find_gtopt_binary,
            path_lookup_allowed,
        )

        found = find_gtopt_binary()
        if found is None:
            return None, None
        env_bin = os.environ.get("GTOPT_BIN")
        if env_bin and found == env_bin:
            return found, "GTOPT_BIN"
        if found in {str(p) for p in standard_build_paths()}:
            return found, "build directory"
        if path_lookup_allowed() and found == shutil.which("gtopt"):
            return found, "PATH"
        return found, "this install"

    def _require_binary(self) -> str:
        found, _ = self.binary()
        if found is None:
            raise PolicyError(
                "gtopt binary not found: set GTOPT_BIN or start gtopt-mcp "
                "with --gtopt-bin (a gtopt on PATH is not used unless "
                "GTOPT_ALLOW_PATH_TOOLS=1)"
            )
        return found

    @staticmethod
    def _env(binary: str) -> dict[str, str]:
        from run_gtopt._runner import _build_ld_library_path  # noqa: PLC0415

        env = os.environ.copy()
        env["LD_LIBRARY_PATH"] = _build_ld_library_path(binary)
        return env

    # -- gtopt_info -----------------------------------------------------------

    def gtopt_info(self) -> InfoResult:
        """Version of gtopt, its solver plugins and this server's policy."""
        binary, source = self.binary()
        version: str | None = None
        solvers: list[str] = []
        if binary is not None:
            from gtopt_check_solvers._solver_tests import (  # noqa: PLC0415
                list_available_solvers,
            )

            try:
                proc = subprocess.run(  # noqa: S603 - argument list, no shell
                    [binary, "--version"],
                    capture_output=True,
                    text=True,
                    errors="replace",
                    timeout=PROBE_TIMEOUT,
                    check=False,
                )
                lines = proc.stdout.strip().splitlines()
                version = lines[0] if lines else None
            except (OSError, subprocess.TimeoutExpired):
                version = None
            try:
                solvers = list_available_solvers(binary, timeout=PROBE_TIMEOUT)
            except OSError:
                solvers = []
        return {
            "gtopt_mcp_version": __version__,
            "gtopt_binary": binary,
            "gtopt_binary_source": source,
            "gtopt_version": version,
            "solvers": solvers,
            "roots": [str(r) for r in self.policy.roots],
            "example_roots": [str(r) for r in self.policy.example_roots],
            "allow_run": self.policy.allow_run,
            "allow_network": self.policy.allow_network,
            "max_jobs": self.policy.max_jobs,
            "running_jobs": self.jobs.running(),
        }

    # -- cases ----------------------------------------------------------------

    def _planning_json(self, directory: Path) -> Path | None:
        """The planning JSON of a case directory (``run_gtopt`` rules)."""
        # Each name also matches its .json.gz / .json.zst variant.
        canonical = resolve_json_path(directory / f"{directory.name}.json")
        cap = self.policy.max_json_bytes
        if canonical.is_file() and _sniff_planning(canonical, cap):
            return canonical
        for cand in json_files_in(directory):
            logical = logical_json_path(cand)
            if logical.stem.endswith("_sanitized") or logical.name == "planning.json":
                continue
            if cand.is_file() and _sniff_planning(cand, cap):
                return cand
        return None

    def _load_case(self, path: str, *, write: bool = False) -> _Case:
        """Resolve a case (directory or JSON), check it and parse it."""
        real = self.policy.resolve(path, write=write)
        if real.is_dir():
            found = self._planning_json(real)
            if found is None:
                raise PolicyError(f"{path!r}: no planning JSON in this directory")
            case_json, case_dir = found, real
        elif is_json_name(real.name.lower()):
            case_json, case_dir = real, real.parent
        else:
            raise PolicyError(
                f"{path!r}: expected a case directory or a .json "
                "(.json.gz, .json.zst) file"
            )
        planning = self.policy.read_json(case_json, what="planning JSON")
        if not isinstance(planning, dict):
            raise PolicyError(f"{case_json.name}: a planning JSON must be an object")
        if (planning.get("system") or {}).get("system_files"):
            # the case as gtopt reads it: its system_files fragments merged,
            # each read through the policy
            try:
                planning = merge_system_files(
                    planning,
                    case_json,
                    lambda p: self.policy.read_json(
                        self.policy.resolve(str(p)), what="system fragment"
                    ),
                )
            except FragmentError as exc:
                raise PolicyError(str(exc)) from exc
        self.policy.check_planning_paths(planning, case_dir)
        return _Case(case_json, case_dir, planning)

    def _scan_local(self, top: Path, max_depth: int, out: list[CaseEntry]) -> bool:
        """Append the cases below *top*; True when the list was truncated."""
        for dirpath, dirnames, _files in os.walk(top, followlinks=False):
            here = Path(dirpath)
            depth = len(here.relative_to(top).parts)
            dirnames[:] = (
                sorted(
                    d
                    for d in dirnames
                    if d not in _SKIP_DIRS
                    and not d.startswith(".")
                    and not _RESULT_DIR.match(d)
                )
                if depth < max_depth
                else []
            )
            case_json = self._planning_json(here)
            if case_json is None:
                continue
            if len(out) >= MAX_CASES:
                return True
            out.append(
                {
                    "name": here.name,
                    "path": str(here),
                    "json": str(case_json),
                    "has_output": any(
                        (here / d).is_dir() for d in ("output", "results")
                    ),
                    "source": "local",
                }
            )
        return False

    def _catalog(self, checkout: Path, out: list[CaseEntry]) -> bool:
        catalog = self.policy.read_json(checkout / "catalog.json", what="catalog.json")
        for entry in catalog.get("cases", []) if isinstance(catalog, dict) else []:
            if not isinstance(entry, dict) or "path" not in entry:
                continue
            if len(out) >= MAX_CASES:
                return True
            case_dir = checkout / str(entry["path"])
            built = case_dir / "case"
            case_json = self._planning_json(built) if built.is_dir() else None
            out.append(
                {
                    "name": str(entry.get("id", entry["path"])),
                    "path": str(case_dir),
                    "json": str(case_json) if case_json else None,
                    "has_output": False,
                    "source": "gtopt-cases",
                    "details": {
                        k: entry[k]
                        for k in ("country", "application", "method", "status", "date")
                        if k in entry
                    },
                }
            )
        return False

    def list_cases(
        self, root: str | None = None, source: str = "local", max_depth: int = 4
    ) -> CaseList:
        """Case directories under a root, or the example cases."""
        notes: list[str] = []
        cases: list[CaseEntry] = []
        searched: list[str] = []
        depth = max(0, min(int(max_depth), 8))
        truncated = False
        if source == "local":
            top = self.policy.resolve(root) if root else self.policy.default_root()
            if not top.is_dir():
                raise PolicyError(f"{root!r} is not a directory")
            searched.append(str(top))
            truncated = self._scan_local(top, depth, cases)
        elif source == "examples":
            for ex in self.policy.example_roots:
                searched.append(str(ex))
                truncated = truncated or self._scan_local(ex, depth, cases)
            for wr in self.policy.roots:
                checkout = wr / EXAMPLES_DIRNAME
                if (checkout / "catalog.json").is_file():
                    searched.append(str(checkout))
                    truncated = truncated or self._catalog(checkout, cases)
            if not searched:
                notes.append(
                    "no example cases here: fetch the public collection with "
                    "fetch_examples (needs --allow-network and --allow-run)"
                )
            notes.append(
                "example cases are read-only: copy one with derive_case before "
                "running or editing it"
            )
        else:
            raise PolicyError(f"source must be 'local' or 'examples', not {source!r}")
        if truncated:
            notes.append(f"list truncated at {MAX_CASES} cases")
        return {
            "source": source,
            "searched": searched,
            "cases": cases,
            "truncated": truncated,
            "notes": notes,
        }

    # -- validate_case ---------------------------------------------------------

    def _engine_check(self, case: _Case) -> tuple[EngineCheck, str]:
        """``gtopt --lp-only`` on the case (C++ validators, no solve) + its log."""
        if not self.policy.allow_run:
            return _skipped("the gtopt --lp-only step needs --allow-run"), ""
        binary, _ = self.binary()
        if binary is None:
            return _skipped("gtopt binary not found"), ""
        from run_gtopt._process import is_error_line  # noqa: PLC0415

        with tempfile.TemporaryDirectory(prefix="gtopt_mcp_lp_") as tmp:
            cmd = [
                binary,
                case.json.name,
                "--lp-only",
                "--set",
                f"output_directory={tmp}",
                "--set",
                f"log_directory={tmp}",
                # The engine may read the allowed roots only, and write only
                # its temporary directory.
                "--sandbox-root",
                tmp,
            ]
            for root in self.policy.read_roots:
                cmd += ["--sandbox-read-root", str(root)]
            # No timeout: building the LP of a big case is compute (owner rule).
            proc = subprocess.run(  # noqa: S603 - argument list, no shell
                cmd,
                cwd=case.dir,
                env=self._env(binary),
                capture_output=True,
                text=True,
                errors="replace",
                check=False,
            )
            text = proc.stdout + "\n" + proc.stderr
            for log in sorted(Path(tmp).glob("gtopt_*.log")):
                text += "\n" + self.policy.read_text(log)
        errors = [line.strip() for line in text.splitlines() if is_error_line(line)]
        result: EngineCheck = {
            "ran": True,
            "reason": None,
            "returncode": proc.returncode,
            "ok": proc.returncode == 0,
            "errors": list(dict.fromkeys(errors))[:100],
        }
        return result, text

    def _validate(self, case: _Case, engine: bool) -> ValidationResult:
        from gtopt_check_json._checks import run_all_checks  # noqa: PLC0415
        from gtopt_check_json._config import CHECK_DEFAULTS  # noqa: PLC0415
        from gtopt_check_json._engine_validate import _parse_log_lines  # noqa: PLC0415
        from gtopt_shared.sanity_report import build_sanity_report  # noqa: PLC0415

        self.policy.check_tree(case.dir, what="case directory")
        enabled = set(CHECK_DEFAULTS) - {"engine_validate", "ai_system_analysis"}
        issues: list[Issue] = []
        for finding in run_all_checks(
            case.planning,
            enabled_checks=enabled,
            base_dir=str(case.dir),
            json_paths=[str(case.json)],
        ):
            issues.append(
                _issue(
                    "check_json",
                    finding.check_id,
                    finding.severity.name,
                    finding.message,
                    action=finding.action,
                )
            )
        report = build_sanity_report(
            case.planning, case.dir, case=logical_json_path(case.json).stem
        )
        for category, fnd in report.flagged.items():
            for off in fnd.offenders:
                details = {k: v for k, v in off.items() if k != "score"}
                issues.append(
                    _issue(
                        "sanity",
                        category,
                        "WARNING",
                        fnd.message,
                        details=details,
                        element=str(off["name"]) if "name" in off else None,
                        element_type=str(off["kind"]) if "kind" in off else None,
                        field_name=str(off["field"]) if "field" in off else None,
                    )
                )
        eng = _skipped("skipped (engine=false)")
        if engine:
            eng, log = self._engine_check(case)
            for finding in _parse_log_lines(log):
                issues.append(
                    _issue(
                        "engine",
                        "validation",
                        finding.severity.name,
                        finding.message,
                    )
                )
        counts = {"CRITICAL": 0, "WARNING": 0, "NOTE": 0}
        for issue in issues:
            counts[issue["severity"]] = counts.get(issue["severity"], 0) + 1
        ok = counts["CRITICAL"] == 0 and eng["ok"] is not False
        return {
            "case_json": str(case.json),
            "ok": ok,
            "counts": counts,
            "issues": issues,
            "engine": eng,
        }

    def validate_case(self, path: str, engine: bool = True) -> ValidationResult:
        """Static checks, sanity report and (with --allow-run) gtopt --lp-only."""
        return self._validate(self._load_case(path), engine)

    # -- jobs -------------------------------------------------------------------

    def run_case(
        self,
        path: str,
        output_dir: str | None = None,
        solver: str | None = None,
        options: Mapping[str, Any] | None = None,
    ) -> JobStatus:
        """Start gtopt on a case in the background; return the job."""
        self.policy.require_run("run_case")
        case = self._load_case(path, write=True)
        self.policy.check_tree(case.dir, what="case directory")
        binary = self._require_binary()
        if output_dir:
            out = self.policy.resolve(output_dir, write=True, must_exist=False)
        else:
            out = case.dir / "results"
        if any(out == root for root in self.policy.roots):
            raise PolicyError("output_dir can not be a root itself")
        cmd = [binary, case.json.name, "--set", f"output_directory={out}"]
        if solver:
            if not _SOLVER.match(solver):
                raise PolicyError(f"invalid solver name {solver!r}")
            cmd += ["--solver", solver]
        for key, value in (options or {}).items():
            cmd += ["--set", self._set_arg(key, value)]
        job = self.jobs.submit(case.json, out, cmd, self._env(binary))
        return self._status(job.job_id)

    @staticmethod
    def _set_arg(key: str, value: Any) -> str:
        if not isinstance(key, str) or not _OPTION_KEY.match(key):
            raise PolicyError(f"invalid option key {key!r}")
        if _PATH_OPTION.search(key):
            raise PolicyError(
                f"option {key!r} sets a path: paths are chosen by the server "
                "(use output_dir)"
            )
        if isinstance(value, bool):
            text = "true" if value else "false"
        elif isinstance(value, (int, float, str)):
            text = str(value)
        else:
            raise PolicyError(f"option {key!r}: value must be a scalar")
        if any(c in text for c in "\x00\n\r"):
            raise PolicyError(f"option {key!r}: value holds control characters")
        return f"{key}={text}"

    def _status(self, job_id: str) -> JobStatus:
        from run_gtopt._runner import check_solution  # noqa: PLC0415

        job = self.jobs.get(job_id)
        status = cast(JobStatus, job.summary())
        solution: dict[str, Any] = {}
        if job.state in ("finished", "failed") and job.started is not None:
            solution = check_solution(job.output_dir, since=job.started - 1.0)
        status["solution"] = solution
        return status

    def job_status(self, job_id: str) -> JobStatus:
        """State of a job, plus the solution status once it ended."""
        return self._status(job_id)

    def job_log(self, job_id: str, tail: int = 50) -> JobLog:
        """Last lines gtopt printed for a job."""
        job = self.jobs.get(job_id)
        return {
            "job_id": job.job_id,
            "state": job.state,
            "log_path": str(job.log_path) if job.log_path else None,
            "lines": job.tail(tail),
        }

    def cancel_job(self, job_id: str) -> JobStatus:
        """Stop a queued or running job."""
        self.policy.require_run("cancel_job")
        self.jobs.cancel(job_id)
        return self._status(job_id)

    def list_jobs(self) -> JobList:
        """All jobs of this server session."""
        return {
            "max_jobs": self.policy.max_jobs,
            "jobs": [self._status(j.job_id) for j in self.jobs.jobs()],
        }

    # -- results ----------------------------------------------------------------

    def _output_dir(self, output_dir: str) -> Path:
        out = self.policy.resolve(output_dir)
        if not out.is_dir():
            raise PolicyError(f"{output_dir!r} is not a directory")
        self.policy.check_tree(out, what="output directory")
        return out

    def _run_planning(self, out: Path) -> dict[str, Any]:
        """The planning of the run written in *out* (empty when not found)."""
        planning: Any = None
        written = out / "planning.json"
        try:
            if written.is_file():
                planning = self.policy.read_json(written)
            else:
                case_json = self._planning_json(out.parent)
                if case_json is not None:
                    planning = self.policy.read_json(case_json)
        except PolicyError:
            planning = None
        return planning if isinstance(planning, dict) else {}

    @staticmethod
    def _names(planning: dict[str, Any]) -> dict[str, dict[int, str]]:
        """``{class: {uid: name}}`` of a planning."""
        names: dict[str, dict[int, str]] = {}
        system = planning.get("system", {})
        from gtopt_shared.json_contracts import array_types  # noqa: PLC0415

        for key, cls in array_types("System").items():
            for elem in system.get(key, []) or []:
                if isinstance(elem, dict) and "uid" in elem:
                    uid = _num(elem["uid"])
                    if uid is not None:
                        names.setdefault(cls, {})[int(uid)] = str(elem.get("name", ""))
        return names

    def summarize_results(self, output_dir: str, top: int = 20) -> SummaryResult:
        """KPIs of a solved case: objective, costs, LMPs, dispatch, investments."""
        from gtopt_pricing_uplift._data import (  # noqa: PLC0415
            Case,
            expected_stage_values,
            load_series,
            load_stage_series,
            scenario_weights,
            scene_weights,
        )
        from gtopt_results_summary.summary import (  # noqa: PLC0415
            _read_output_dir,
            summarize_output_dict,
        )

        out = self._output_dir(output_dir)
        results = _read_output_dir(out)
        tables = sorted(results.get("outputs", {}))
        kpi = summarize_output_dict(results)
        planning = self._run_planning(out)
        names = self._names(planning)
        notes: list[str] = []
        top = max(1, min(int(top), 1000))

        dispatch: list[dict[str, Any]] = []
        gen = load_series(out, "Generator/generation_sol") if tables else None
        if gen:
            per_uid: dict[int, float] = {}
            for (_sc, _st, _bl, uid), value in gen.items():
                per_uid[uid] = per_uid.get(uid, 0.0) + value
            ranked = sorted(per_uid.items(), key=lambda kv: -abs(kv[1]))
            for uid, total in ranked[:top]:
                dispatch.append(
                    {
                        "uid": uid,
                        "name": names.get("Generator", {}).get(uid),
                        "total": total,
                    }
                )
            if len(ranked) > top:
                notes.append(f"dispatch: top {top} of {len(ranked)} generators")
            notes.append(
                "dispatch totals sum generation_sol over every (scenario, stage, "
                "block) cell, unweighted"
            )

        # every scene of an SDDP run builds its own capacity: expected MW
        case = Case(planning, out, scenario_weight=scenario_weights(planning))
        scenes = scene_weights(case)
        investments: list[dict[str, Any]] = []
        for key in tables:
            cls, _, stem = key.rpartition("/")
            if stem != "capainst_sol" or not cls:
                continue
            installed = expected_stage_values(load_stage_series(out, key, case), scenes)
            last: dict[int, tuple[int, float]] = {}
            for (st, uid), value in installed.items():
                if uid not in last or st >= last[uid][0]:
                    last[uid] = (st, value)
            for uid, (stage, value) in sorted(last.items()):
                investments.append(
                    {
                        "class": cls,
                        "uid": uid,
                        "name": names.get(cls, {}).get(uid),
                        "last_stage": stage,
                        "installed": value,
                    }
                )

        if investments and scenes:
            notes.append(
                "installed capacities are probability-weighted means over the scenes"
            )
        elif investments and not planning:
            notes.append(
                "no planning found: with several scenes, installed capacities "
                "are those of one scene"
            )

        emissions: dict[str, Any] = {}
        for key in tables:
            cls, _, stem = key.rpartition("/")
            if cls.startswith("Emission") and stem.endswith("_sol"):
                series = load_series(out, key) or {}
                emissions[key] = {"total": sum(series.values()), "cells": len(series)}
        if emissions:
            notes.append("emission totals are unweighted sums over all cells")
        return {
            "output_dir": str(out),
            "kpi": kpi,
            "dispatch": dispatch,
            "investments": investments,
            "emissions": emissions,
            "tables": tables,
            "notes": notes,
        }

    def export_excel(
        self,
        output_dir: str,
        out_path: str,
        tables: Sequence[str] | None = None,
        overwrite: bool = False,
    ) -> ExportResult:
        """Write the results (all or some tables) to one .xlsx workbook."""
        from gtopt_results_summary.summary import _read_output_dir  # noqa: PLC0415
        from gtopt_timeseries_export.exporter import export_from_dict  # noqa: PLC0415

        self.policy.require_run("export_excel")
        out = self._output_dir(output_dir)
        dest = self.policy.resolve(out_path, write=True, must_exist=False)
        if dest.suffix.lower() != ".xlsx":
            raise PolicyError("out_path must end in .xlsx")
        if dest.exists() and not overwrite:
            raise PolicyError(f"{out_path!r} exists (pass overwrite=true)")
        results = _read_output_dir(out)
        outputs = results.get("outputs", {})
        if tables:
            missing = sorted(set(tables) - set(outputs))
            if missing:
                raise PolicyError(
                    f"unknown tables {missing}; available: {sorted(outputs)}"
                )
            results["outputs"] = {k: v for k, v in outputs.items() if k in tables}
        written = export_from_dict(results, dest)
        return {
            "path": str(written),
            "tables": sorted(results["outputs"]),
            "bytes": written.stat().st_size,
        }

    def unit_economics(
        self,
        output_dir: str,
        unit: str,
        planning: str | None = None,
        per_year: bool = False,
    ) -> UnitEconomics:
        """Revenue, capture price and cost recovery of one unit."""
        from gtopt_cost_recovery.recovery import compute_recovery  # noqa: PLC0415

        out = self._output_dir(output_dir)
        if planning:
            plan_path = self._load_case(planning).json
        elif (out / "planning.json").is_file():
            plan_path = out / "planning.json"
            self.policy.check_planning_paths(self.policy.read_json(plan_path), out)
        else:
            found = self._planning_json(out.parent)
            if found is None:
                raise PolicyError(
                    "no planning found: pass planning=<case json> (gtopt writes "
                    "planning.json into the output directory of recent runs)"
                )
            plan_path = self._load_case(str(found)).json
        try:
            report = compute_recovery(
                out, planning=plan_path, per_year=per_year, include_existing=True
            )
        except FileNotFoundError as exc:
            raise PolicyError(str(exc)) from exc
        projects = report.projects + report.existing
        match = [p for p in projects if p.name == unit or str(p.uid) == unit]
        if not match:
            raise PolicyError(
                f"unit {unit!r} not found; known: {sorted(p.name for p in projects)}"
            )
        proj = match[0]
        capture = self._capture(plan_path, out, proj.kind, proj.uid)
        assumptions = [
            "prices are the bus balance duals (LMPs) from Bus/balance_dual",
            "money is weighted by scenario probability x stage discount factor "
            "x block duration [h]",
            "revenue = sum of LMP x output x weight at the unit's bus; opex uses "
            "srmc_sol when written, else gcost",
            "capex is the LP annuity charge of the new capacity "
            "(annual_capcost, or overnight_capcost x CRF(wacc, life))",
            f"pricing_mode = {report.pricing_mode}",
            (
                f"amounts scaled to one year (x{report.scale:.4g})"
                if per_year
                else "amounts cover the whole horizon"
            ),
            "existing (non-expandable) units have no capex: profit = margin",
        ]
        if report.risk_adjusted:
            assumptions.append("risk-averse run: risk-adjusted scenario weights")
        return {
            "output_dir": str(out),
            "unit": proj.to_dict(),
            **capture,  # type: ignore[typeddict-item]
            "assumptions": assumptions,
        }

    @staticmethod
    def _capture(plan_path: Path, out: Path, kind: str, uid: int) -> dict[str, Any]:
        """Energy, capture price and mean LMP of a generator (same weights)."""
        from gtopt_cost_recovery.recovery import (  # noqa: PLC0415
            _social_rate,
            _stage_table,
            apply_risk_weights,
        )
        from gtopt_pricing_uplift._data import (  # noqa: PLC0415
            load_case,
            load_series,
            resolve_ref,
        )
        from gtopt_shared.risk_measure import (  # noqa: PLC0415
            read_risk_measure_csv,
            rescale_duals,
        )

        empty: dict[str, Any] = {
            "bus": None,
            "energy_mwh": None,
            "capture_price": None,
            "mean_lmp": None,
            "capture_ratio": None,
        }
        if kind != "Generator":
            return empty
        case = load_case(plan_path)
        system = case.planning.get("system", {})
        gens = system.get("generator_array", []) or []
        gen = next((g for g in gens if _num(g.get("uid")) == uid), None)
        if gen is None:
            return empty
        bus_uid = resolve_ref(gen.get("bus"), system.get("bus_array", []) or [])
        if bus_uid is None:
            return empty
        stages = _stage_table(case.planning, _social_rate(case.planning))
        # as compute_recovery: physical prices, risk-adjusted probabilities
        dual_scale = apply_risk_weights(case, read_risk_measure_csv(out))
        prices = rescale_duals(load_series(out, "Bus/balance_dual") or {}, dual_scale)
        output = load_series(out, "Generator/generation_sol") or {}
        energy = money = weight = lam_w = 0.0
        for periods in case.periods.values():
            for p in periods:
                w = (
                    p.duration
                    * case.scenario_weight.get(p.scenario, 1.0)
                    * stages.get(p.stage, (0, 0.0, 1.0))[2]
                )
                lam = prices.get((p.scenario, p.stage, p.block, bus_uid), 0.0)
                q = output.get((p.scenario, p.stage, p.block, uid), 0.0)
                energy += q * w
                money += lam * q * w
                weight += w
                lam_w += lam * w
        mean = lam_w / weight if weight > 0 else None
        capture = money / energy if abs(energy) > 1e-12 else None
        ratio = capture / mean if capture is not None and mean else None
        return {
            "bus": case.bus_name.get(bus_uid, str(bus_uid)),
            "energy_mwh": energy,
            "capture_price": capture,
            "mean_lmp": mean,
            "capture_ratio": ratio,
        }

    # -- cases: diff / derive / fetch --------------------------------------------

    def diff_cases(self, a: str, b: str, max_changes: int = 200) -> DiffResult:
        """Structural difference of two cases' planning JSON."""
        ca, cb = self._load_case(a), self._load_case(b)
        diff = diff_plannings(
            ca.planning, cb.planning, limit=max(1, min(int(max_changes), 5000))
        )
        return cast(DiffResult, {"a": str(ca.json), "b": str(cb.json), **diff})

    def derive_case(
        self,
        base: str,
        dest: str,
        changes: Sequence[Mapping[str, Any]] | None = None,
        validate: bool = True,
        add_unit: Mapping[str, Any] | None = None,
    ) -> DeriveResult:
        """Copy a case to *dest*, apply *changes* (and *add_unit*), validate it."""
        self.policy.require_run("derive_case")
        src = self._load_case(base)
        target = self.policy.resolve(dest, write=True, must_exist=False)
        if target.exists():
            raise PolicyError(f"{dest!r} already exists: pick a new directory")
        if target.is_relative_to(src.dir):
            raise PolicyError("dest can not be inside the base case")
        planning = apply_edits(src.planning, list(changes or []))
        unit: dict[str, Any] | None = None
        if add_unit:
            planning, unit = _add_unit(planning, src.dir, add_unit)
        self.policy.check_planning_paths(planning, target)
        size = self.policy.check_tree(src.dir, what="base case")

        def ignore(directory: str, names: list[str]) -> list[str]:
            if Path(directory) == src.dir:
                return [n for n in names if _RESULT_DIR.match(n) or n in _SKIP_DIRS]
            return [n for n in names if n in _SKIP_DIRS]

        shutil.copytree(src.dir, target, symlinks=False, ignore=ignore)
        try:
            # The derived planning is written plain: drop the copied
            # compressed original so x.json is the only variant.
            case_json = target / logical_json_path(src.json).name
            if case_json.name != src.json.name:
                (target / src.json.name).unlink(missing_ok=True)
            case_json.write_text(
                json.dumps(planning, indent=2) + "\n", encoding="utf-8"
            )
            provenance = {
                "derived_from": str(src.json),
                "edits": list(changes or []),
                "added_unit": unit,
                "date": time.strftime("%Y-%m-%dT%H:%M:%S%z"),
                "tool": f"gtopt-mcp {__version__}",
            }
            # JSON is valid YAML; a .yml name keeps the file out of *.json globs.
            (target / "provenance.yml").write_text(
                json.dumps(provenance, indent=2) + "\n", encoding="utf-8"
            )
            validation = (
                self._validate(_Case(case_json, target, planning), True)
                if validate
                else None
            )
        except Exception:
            shutil.rmtree(target, ignore_errors=True)
            raise
        return {
            "path": str(target),
            "case_json": str(case_json),
            "edits_applied": len(changes or []),
            "copied_bytes": size,
            "unit": unit,
            "validation": validation,
        }

    def fetch_examples(self, dest: str = EXAMPLES_DIRNAME) -> FetchResult:
        """Clone the public gtopt-cases repository (pinned tag) into a root."""
        self.policy.require_network("fetch_examples")
        self.policy.require_run("fetch_examples")
        target = self.policy.resolve(dest, write=True, must_exist=False)
        if target.exists():
            raise PolicyError(f"{dest!r} already exists")
        git = shutil.which("git")
        if git is None:
            raise PolicyError("git is not installed")
        env = os.environ.copy()
        env["GIT_TERMINAL_PROMPT"] = "0"
        proc = subprocess.run(  # noqa: S603 - argument list, fixed URL, no shell
            [
                git,
                "clone",
                "--quiet",
                "--depth",
                "1",
                "--branch",
                EXAMPLES_REF,
                "--",
                EXAMPLES_URL,
                str(target),
            ],
            capture_output=True,
            text=True,
            errors="replace",
            env=env,
            check=False,
        )
        if proc.returncode != 0:
            shutil.rmtree(target, ignore_errors=True)
            raise PolicyError(f"git clone failed: {proc.stderr.strip()[-500:]}")
        return {"path": str(target), "url": EXAMPLES_URL, "ref": EXAMPLES_REF}
