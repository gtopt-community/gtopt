# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Small-case solver corpus: load entries, solve them, classify the outcome.

The corpus lives in ``test/fixtures/solver_corpus/<id>/``.  Each entry has a
``meta.json`` (schema in ``docs/solver-corpus.md``) and either a
gtopt planning JSON or an MPS file.  Both are solved **through gtopt**, so
the solver plugin is what is tested: a JSON case as a normal run, an MPS
file with ``gtopt --solve-mps``.  With ``--native`` an MPS file is also
solved by the solver's own command-line tool (``highs``, ``cplex``,
``cuopt_cli``), which separates solver bugs from plugin bugs.

Each (entry, solver) run gets an *outcome* -- what happened -- and a
*verdict* against the entry's expectations:

=========== =========================================================
outcome     meaning
=========== =========================================================
ok          expected status and, when optimal, objective within tol
wrong_obj   optimal, but the objective is outside the tolerance
slow_interrupt the run took longer than ``max_latency_seconds`` to stop
            after the SIGTERM of an ``interrupt`` case (killed when it
            ignores the signal for ``--kill-after`` s, default 600 s)
wrong_bound right objective, but the reported dual bound is above the
            reference optimum (an invalid bound; native MIP logs only)
infeasible  reported infeasible where the expected status differs
unbounded   reported unbounded / dual infeasible
not_optimal stopped without a proof (limit, unknown status)
error       the run ended with an error exit and no usable solution
crash       killed by a signal (SIGSEGV, SIGABRT, ...)
stall       killed by the opt-in ``--kill-after`` administrative cap
skip        not run (solver unavailable, no GPU, LP-only solver, ...)
=========== =========================================================

Verdicts: ``PASS`` (ok), ``FAIL`` (unexpected bad outcome), ``XFAIL`` (the
outcome a ``known_failures`` record predicts), ``XPASS`` (ok although a
known failure is recorded: the bug looks fixed) and ``SKIP``.

There is no timeout on a solve: a run longer than ``stall_seconds`` only
gets the ``stalled`` flag.  Entries whose known failure is a hang are not
run unless ``--kill-after`` is given.  The paths of meta.json
(``problem``, ``problem_ref``, ``external.path``) must stay inside their
directory: absolute paths and ``..`` are rejected.
"""

from __future__ import annotations

import csv
import gzip
import hashlib
import json
import logging
import lzma
import math
import os
import re
import shutil
import signal
import subprocess
import tempfile
import time
from dataclasses import asdict, dataclass, field
from pathlib import Path, PurePosixPath
from typing import Any

import zstandard

log = logging.getLogger(__name__)

#: meta.json schema version understood by this runner.
META_SCHEMA = 1

#: Solvers without MIP support: a MIP entry is skipped for them.
LP_ONLY_SOLVERS = frozenset({"clp"})

#: Solvers that need a GPU.
GPU_SOLVERS = frozenset({"cuopt"})

#: Pseudo solver: gtopt's default, the first available of
#: :data:`DEFAULT_PRIORITY` (gtopt's own auto-detection order).
AUTO_SOLVER = "auto"

#: gtopt's solver priority (``--solver`` help: cplex > highs > mindopt >
#: cbc > clp; gurobi, scip and cuopt are opt-in).
DEFAULT_PRIORITY = ("cplex", "highs", "mindopt", "cbc", "clp")

#: Default ``stall_seconds`` when meta.json gives none.
DEFAULT_STALL_SECONDS = 60.0

OUTCOMES = (
    "ok",
    "wrong_obj",
    "wrong_bound",
    "slow_interrupt",
    "infeasible",
    "unbounded",
    "not_optimal",
    "error",
    "crash",
    "stall",
    "skip",
)
STATUSES = ("optimal", "infeasible", "unbounded", "not_optimal")
VERDICTS = ("PASS", "FAIL", "XFAIL", "XPASS", "SKIP")

_MAX_DETAIL = 400


class CorpusError(ValueError):
    """A corpus entry (meta.json) is malformed."""


# ---------------------------------------------------------------------------
# Entries
# ---------------------------------------------------------------------------


@dataclass
class KnownFailure:
    """A recorded, not yet fixed, failure of one solver on one entry."""

    solver: str
    #: Outcomes the bug produces (one of them is enough for XFAIL): an
    #: invalid bound may show as ``wrong_obj`` or only as ``wrong_bound``.
    outcomes: list[str]
    versions: list[str] = field(default_factory=list)
    issue: str = ""
    note: str = ""
    #: The run never ends: skipped unless ``--kill-after`` is given.
    hang: bool = False
    #: Only for this path ("gtopt" or "native"); empty = both.
    path: str = ""

    def matches_version(self, version: str) -> bool:
        """True when *version* is covered (no ``versions`` = every one)."""
        if not self.versions:
            return True
        return any(version.startswith(v) for v in self.versions)


@dataclass
class CorpusEntry:  # pylint: disable=too-many-instance-attributes
    """One corpus case, as described by its ``meta.json``."""

    id: str
    directory: Path
    problem_class: str
    kind: str
    problem: Path | None
    expected_status: str
    objective: float | None
    rel_tol: float
    abs_tol: float
    origin: str = ""
    symptom: str = ""
    issues: list[str] = field(default_factory=list)
    args: list[str] = field(default_factory=list)
    solver_args: dict[str, list[str]] = field(default_factory=dict)
    solver_env: dict[str, dict[str, str]] = field(default_factory=dict)
    native_args: dict[str, list[str]] = field(default_factory=dict)
    unsupported: list[str] = field(default_factory=list)
    known_failures: list[KnownFailure] = field(default_factory=list)
    stall_seconds: float = DEFAULT_STALL_SECONDS
    #: Interrupt check: SIGTERM after this many seconds (None: no check).
    interrupt_after: float | None = None
    #: Interrupt check: the run must exit within this many seconds.
    max_interrupt_latency: float = 0.0
    #: Why the problem file is missing (external case not checked out).
    missing: str = ""

    def known_failure(
        self, solver: str, version: str, path: str
    ) -> KnownFailure | None:
        """The known failure that applies to *solver* / *version* / *path*."""
        for kf in self.known_failures:
            if kf.solver != solver or (kf.path and kf.path != path):
                continue
            if kf.matches_version(version):
                return kf
        return None


def _require(meta: dict[str, Any], key: str, where: str) -> Any:
    if key not in meta:
        raise CorpusError(f"{where}: missing key '{key}'")
    return meta[key]


def _str_list(value: Any, where: str) -> list[str]:
    if not isinstance(value, list) or not all(isinstance(v, str) for v in value):
        raise CorpusError(f"{where}: expected a list of strings")
    return list(value)


def file_sha256(path: Path) -> str:
    """Hex SHA-256 of *path*."""
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _confined(base: Path, rel: str, where: str) -> Path:
    """``base / rel``, refusing a *rel* that leaves *base*.

    meta.json paths are relative to their directory: an absolute path or
    a ``..`` component would let a corpus entry run (and hash) any file.
    """
    pure = PurePosixPath(rel)
    if not rel or pure.is_absolute() or Path(rel).is_absolute() or ".." in pure.parts:
        raise CorpusError(
            f"{where}: {rel!r} must be a relative path inside its directory "
            "(no absolute path, no '..')"
        )
    return base / rel


def _resolve_problem(
    meta: dict[str, Any], entry_dir: Path, repo_root: Path | None, where: str
) -> tuple[Path | None, str]:
    """Return (problem path, reason it is missing)."""
    if "problem" in meta:
        path = _confined(entry_dir, str(meta["problem"]), f"{where}.problem")
        return (path, "") if path.is_file() else (None, f"{path} not found")
    if "problem_ref" in meta:
        if repo_root is None:
            return None, "problem_ref needs the checkout root"
        path = _confined(repo_root, str(meta["problem_ref"]), f"{where}.problem_ref")
        return (path, "") if path.is_file() else (None, f"{path} not found")
    if "external" in meta:
        rel = str(_require(meta["external"], "path", f"{where}.external"))
        _confined(Path("."), rel, f"{where}.external.path")
        cases_dir = os.environ.get("GTOPT_CASES_DIR", "")
        if not cases_dir:
            return None, f"external case {rel}: GTOPT_CASES_DIR not set"
        path = _confined(Path(cases_dir), rel, f"{where}.external.path")
        if not path.is_file():
            top = Path(cases_dir) / Path(rel).parts[0]
            if len(Path(rel).parts) > 1 and not top.is_dir():
                # The public case repository has no misc/solver_corpus/:
                # a skip, never a failure.
                return None, (
                    f"external case {rel}: {top} not in this case checkout "
                    "(GTOPT_CASES_DIR without the large solver-corpus files)"
                )
            return None, f"external case {path} not found"
        want = str(meta["external"].get("sha256", ""))
        if want and file_sha256(path) != want:
            return None, f"external case {path}: sha256 differs from meta.json"
        return path, ""
    raise CorpusError(f"{where}: one of problem / problem_ref / external is required")


def _parse_known_failures(raw: Any, where: str) -> list[KnownFailure]:
    if not isinstance(raw, list):
        raise CorpusError(f"{where}.known_failures: expected a list")
    out: list[KnownFailure] = []
    for i, item in enumerate(raw):
        w = f"{where}.known_failures[{i}]"
        if not isinstance(item, dict):
            raise CorpusError(f"{w}: expected an object")
        raw_outcome = _require(item, "outcome", w)
        outcomes = (
            [raw_outcome]
            if isinstance(raw_outcome, str)
            else _str_list(raw_outcome, f"{w}.outcome")
        )
        for outcome in outcomes:
            if outcome not in OUTCOMES or outcome in ("ok", "skip"):
                raise CorpusError(f"{w}: invalid outcome '{outcome}'")
        path = str(item.get("path", ""))
        if path not in ("", "gtopt", "native"):
            raise CorpusError(f"{w}: path must be 'gtopt' or 'native'")
        out.append(
            KnownFailure(
                solver=str(_require(item, "solver", w)),
                outcomes=outcomes,
                versions=_str_list(item.get("versions", []), f"{w}.versions"),
                issue=str(item.get("issue", "")),
                note=str(item.get("note", "")),
                hang=bool(item.get("hang", False)),
                path=path,
            )
        )
    return out


def load_entry(entry_dir: Path, repo_root: Path | None = None) -> CorpusEntry:
    """Parse ``<entry_dir>/meta.json``; raise :class:`CorpusError` if bad."""
    meta_path = entry_dir / "meta.json"
    where = str(meta_path)
    try:
        meta = json.loads(meta_path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError) as exc:
        raise CorpusError(f"{where}: {exc}") from exc
    if not isinstance(meta, dict):
        raise CorpusError(f"{where}: top level must be an object")
    if meta.get("schema") != META_SCHEMA:
        raise CorpusError(f"{where}: schema must be {META_SCHEMA}")
    entry_id = str(_require(meta, "id", where))
    if entry_id != entry_dir.name:
        raise CorpusError(f"{where}: id '{entry_id}' != directory name")
    problem_class = str(_require(meta, "class", where))
    if problem_class not in ("LP", "MIP"):
        raise CorpusError(f"{where}: class must be LP or MIP")
    kind = str(meta.get("kind", "gtopt"))
    if kind not in ("gtopt", "mps"):
        raise CorpusError(f"{where}: kind must be gtopt or mps")
    ref = _require(meta, "reference", where)
    status = str(ref.get("status", "optimal"))
    if status not in STATUSES:
        raise CorpusError(f"{where}: reference.status '{status}' invalid")
    objective = ref.get("objective")
    if status == "optimal" and not isinstance(objective, (int, float)):
        raise CorpusError(f"{where}: reference.objective required when optimal")
    problem, missing = _resolve_problem(meta, entry_dir, repo_root, where)
    interrupt = meta.get("interrupt")
    if interrupt is not None and (kind != "gtopt" or not isinstance(interrupt, dict)):
        raise CorpusError(f"{where}: interrupt needs a gtopt case and an object")
    return CorpusEntry(
        id=entry_id,
        directory=entry_dir,
        problem_class=problem_class,
        kind=kind,
        problem=problem,
        expected_status=status,
        objective=float(objective) if objective is not None else None,
        rel_tol=float(ref.get("rel_tol", 1e-6)),
        abs_tol=float(ref.get("abs_tol", 1e-6)),
        origin=str(meta.get("origin", "")),
        symptom=str(meta.get("symptom", "")),
        issues=_str_list(meta.get("issues", []), f"{where}.issues"),
        args=_str_list(meta.get("args", []), f"{where}.args"),
        solver_args={
            k: _str_list(v, f"{where}.solver_args.{k}")
            for k, v in meta.get("solver_args", {}).items()
        },
        solver_env={
            k: {str(a): str(b) for a, b in v.items()}
            for k, v in meta.get("solver_env", {}).items()
        },
        native_args={
            k: _str_list(v, f"{where}.native_args.{k}")
            for k, v in meta.get("native_args", {}).items()
        },
        unsupported=_str_list(meta.get("unsupported", []), f"{where}.unsupported"),
        known_failures=_parse_known_failures(meta.get("known_failures", []), where),
        stall_seconds=float(meta.get("stall_seconds", DEFAULT_STALL_SECONDS)),
        interrupt_after=(
            float(_require(interrupt, "after_seconds", f"{where}.interrupt"))
            if interrupt is not None
            else None
        ),
        max_interrupt_latency=(
            float(_require(interrupt, "max_latency_seconds", f"{where}.interrupt"))
            if interrupt is not None
            else 0.0
        ),
        missing=missing,
    )


def load_corpus(
    corpus_dir: Path,
    repo_root: Path | None = None,
    only: list[str] | None = None,
) -> list[CorpusEntry]:
    """Load every ``<corpus_dir>/*/meta.json`` (sorted by id)."""
    entries: list[CorpusEntry] = []
    for meta in sorted(corpus_dir.glob("*/meta.json")):
        if only and meta.parent.name not in only:
            continue
        entries.append(load_entry(meta.parent, repo_root))
    if only:
        unknown = sorted(set(only) - {e.id for e in entries})
        if unknown:
            raise CorpusError(f"unknown corpus case(s): {', '.join(unknown)}")
    return entries


# ---------------------------------------------------------------------------
# Results
# ---------------------------------------------------------------------------


@dataclass
class RunResult:  # pylint: disable=too-many-instance-attributes
    """One (entry, solver) run."""

    case: str
    solver: str
    path: str
    outcome: str
    verdict: str = ""
    status: str = ""
    objective: float | None = None
    expected: float | None = None
    rel_err: float | None = None
    solver_version: str = ""
    wall_s: float = 0.0
    stalled: bool = False
    returncode: int | None = None
    detail: str = ""
    known_issue: str = ""
    work_dir: str = ""

    def to_json(self) -> dict[str, Any]:
        """JSON-friendly dict (NaN / inf objectives become None)."""
        out = asdict(self)
        for key in ("objective", "expected", "rel_err"):
            val = out[key]
            if isinstance(val, float) and not math.isfinite(val):
                out[key] = None
        return out


def objective_error(objective: float, expected: float) -> float:
    """Relative error |a - b| / max(1, |b|)."""
    return abs(objective - expected) / max(1.0, abs(expected))


def objective_ok(entry: CorpusEntry, objective: float | None) -> bool:
    """True when *objective* is within the entry's tolerance."""
    if objective is None or entry.objective is None:
        return False
    if not math.isfinite(objective):
        return False
    diff = abs(objective - entry.objective)
    return diff <= entry.abs_tol + entry.rel_tol * abs(entry.objective)


def bound_invalid(entry: CorpusEntry, bound: float | None) -> bool:
    """True when a MIP dual *bound* exceeds the reference optimum.

    Every problem of the corpus minimizes, so a valid dual bound is at
    most the optimum (within the entry's tolerance).
    """
    if bound is None or entry.objective is None or not math.isfinite(bound):
        return False
    tol = entry.abs_tol + entry.rel_tol * abs(entry.objective)
    return bound > entry.objective + tol


def classify(entry: CorpusEntry, status: str, objective: float | None) -> str:
    """Outcome of a run that ended with *status* (no crash, no kill)."""
    if status != entry.expected_status:
        if status in ("infeasible", "unbounded", "not_optimal"):
            return status
        # optimal where infeasible was expected: the objective is meaningless
        return "wrong_obj" if status == "optimal" else "error"
    if status != "optimal":
        return "ok"
    return "ok" if objective_ok(entry, objective) else "wrong_obj"


def apply_verdict(
    result: RunResult, entry: CorpusEntry, *, stall_hits_known: bool = True
) -> RunResult:
    """Set ``verdict`` / ``known_issue`` of *result* from the entry's records."""
    if result.outcome == "skip":
        result.verdict = "SKIP"
        return result
    kf = entry.known_failure(result.solver, result.solver_version, result.path)
    if kf is None:
        result.verdict = "PASS" if result.outcome == "ok" else "FAIL"
        return result
    result.known_issue = kf.issue
    hit = result.outcome in kf.outcomes or (
        stall_hits_known and "stall" in kf.outcomes and result.stalled
    )
    if hit:
        result.verdict = "XFAIL"
    elif result.outcome == "ok":
        result.verdict = "XPASS"
    else:
        result.verdict = "FAIL"
    return result


# ---------------------------------------------------------------------------
# Process execution (no timeout unless an explicit administrative cap)
# ---------------------------------------------------------------------------


@dataclass
class ProcRun:
    """What a child process did."""

    returncode: int | None
    stdout: str
    stderr: str
    wall_s: float
    killed: bool = False
    #: Seconds from the interrupt signal to the exit (None: not sent).
    interrupt_latency: float | None = None


#: Seconds an interrupted run gets after its SIGTERM when no ``--kill-after``
#: is given: a run that ignores the signal must not hang the corpus.
DEFAULT_INTERRUPT_KILL_AFTER = 600.0


def _wait_or_kill(proc: subprocess.Popen[bytes], kill_after: float | None) -> bool:
    """Wait for *proc*; SIGKILL its group after *kill_after* s.  Killed?"""
    try:
        proc.wait(timeout=kill_after)
    except subprocess.TimeoutExpired:
        os.killpg(proc.pid, signal.SIGKILL)
        proc.wait()
        return True
    return False


def run_process(
    cmd: list[str],
    *,
    cwd: Path,
    env: dict[str, str],
    log_dir: Path,
    kill_after: float | None = None,
    interrupt_after: float | None = None,
) -> ProcRun:
    """Run *cmd*, capturing output in *log_dir*; never times out by default.

    *interrupt_after* sends SIGTERM to the process after that many seconds
    (the interrupt-latency check of a case); the latency is the time from
    the signal to the exit.  *kill_after* (opt-in) counts from there; an
    interrupted run that does not stop is killed after
    :data:`DEFAULT_INTERRUPT_KILL_AFTER` s when *kill_after* is None.
    """
    log_dir.mkdir(parents=True, exist_ok=True)
    out_path = log_dir / "stdout.txt"
    err_path = log_dir / "stderr.txt"
    t0 = time.monotonic()
    killed = False
    with open(out_path, "w", encoding="utf-8") as fout:
        with open(err_path, "w", encoding="utf-8") as ferr:
            try:
                proc = subprocess.Popen(  # noqa: S603 - argument list, no shell
                    cmd,
                    cwd=cwd,
                    env=env,
                    stdout=fout,
                    stderr=ferr,
                    stdin=subprocess.DEVNULL,
                    start_new_session=True,
                )
            except OSError as exc:
                return ProcRun(None, "", f"cannot run {cmd[0]}: {exc}", 0.0)
            latency: float | None = None
            with proc:
                if interrupt_after is not None:
                    try:
                        proc.wait(timeout=interrupt_after)
                    except subprocess.TimeoutExpired:
                        t_sig = time.monotonic()
                        proc.send_signal(signal.SIGTERM)
                        killed = _wait_or_kill(
                            proc,
                            kill_after
                            if kill_after is not None
                            else DEFAULT_INTERRUPT_KILL_AFTER,
                        )
                        latency = time.monotonic() - t_sig
                else:
                    killed = _wait_or_kill(proc, kill_after)
    wall = time.monotonic() - t0
    return ProcRun(
        returncode=proc.returncode,
        stdout=out_path.read_text(encoding="utf-8", errors="replace"),
        stderr=err_path.read_text(encoding="utf-8", errors="replace"),
        wall_s=wall,
        killed=killed,
        interrupt_latency=latency,
    )


def signal_name(returncode: int | None) -> str:
    """Signal name of a killed child (negative code or 128+N), else ''."""
    if returncode is None:
        return ""
    num = -returncode if returncode < 0 else returncode - 128
    if returncode >= 0 and not 128 < returncode < 128 + 65:
        return ""
    try:
        return signal.Signals(num).name
    except ValueError:
        return f"signal {num}"


_FATAL_SIGNAL_RE = re.compile(r"fatal (SIG[A-Z]+)")


def crash_signal(proc: ProcRun) -> str:
    """The signal that killed the run, from the exit code or gtopt's banner."""
    name = signal_name(proc.returncode)
    if name:
        return name
    m = _FATAL_SIGNAL_RE.search(proc.stderr)
    return m.group(1) if m else ""


def _tail(text: str) -> str:
    text = text.strip()
    return text[-_MAX_DETAIL:] if len(text) > _MAX_DETAIL else text


# ---------------------------------------------------------------------------
# gtopt path
# ---------------------------------------------------------------------------

_NON_OPTIMAL_RE = re.compile(
    r"non-optimal\s*:\s*\d+\s*\(([^)]*)\)",
)


def read_solution_rows(output_dir: Path) -> list[dict[str, str]]:
    """Rows of ``output_dir/solution.csv`` (empty when missing)."""
    path = output_dir / "solution.csv"
    if not path.is_file():
        return []
    with open(path, encoding="utf-8", newline="") as fh:
        return [dict(row) for row in csv.DictReader(fh)]


def gtopt_status(rows: list[dict[str, str]], log_text: str) -> str:
    """Map solution.csv statuses (and gtopt's summary line) to a status."""
    codes: list[int] = []
    for row in rows:
        try:
            codes.append(int(row.get("status", "-1")))
        except ValueError:
            codes.append(-1)
    if codes and all(c == 0 for c in codes):
        return "optimal"
    m = _NON_OPTIMAL_RE.search(log_text)
    breakdown = m.group(1) if m else ""
    if "primal infeasible" in breakdown or 1 in codes:
        return "infeasible"
    if "dual infeasible" in breakdown or 2 in codes:
        return "unbounded"
    return "not_optimal"


def gtopt_objective(rows: list[dict[str, str]]) -> float | None:
    """Sum of solution.csv ``obj_value`` over its rows (None when absent)."""
    total = 0.0
    seen = False
    for row in rows:
        try:
            total += float(row.get("obj_value", "nan"))
            seen = True
        except ValueError:
            return None
    return total if seen else None


def gtopt_solver_version(output_dir: Path) -> tuple[str, str]:
    """(solver, version) from ``solver_status.json`` ("highs/1.16.1")."""
    path = output_dir / "solver_status.json"
    try:
        data = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, json.JSONDecodeError):
        return "", ""
    raw = str(data.get("solver", "")) if isinstance(data, dict) else ""
    name, _, version = raw.partition("/")
    return name, version


def _log_text(output_dir: Path, proc: ProcRun) -> str:
    parts = [proc.stdout, proc.stderr]
    logs = output_dir / "logs"
    if logs.is_dir():
        for path in sorted(logs.glob("*.log")):
            parts.append(path.read_text(encoding="utf-8", errors="replace"))
    return "\n".join(parts)


@dataclass
class RunConfig:
    """Settings shared by every run of one corpus invocation."""

    gtopt_bin: str
    work_root: Path
    kill_after: float | None = None
    stall_seconds: float | None = None
    native_clis: dict[str, str] = field(default_factory=dict)
    versions: dict[str, str] = field(default_factory=dict)
    #: Versions of the native CLIs (``native_version``), by solver.
    native_versions: dict[str, str] = field(default_factory=dict)
    #: The gtopt binary has ``--solve-mps`` (``gtopt_has_solve_mps``).
    solve_mps: bool = True


def _work_dir(cfg: RunConfig, entry: CorpusEntry, solver: str, path: str) -> Path:
    work = cfg.work_root / f"{entry.id}__{solver}__{path}"
    if work.exists():
        shutil.rmtree(work)
    work.mkdir(parents=True)
    return work


def _stall_limit(cfg: RunConfig, entry: CorpusEntry) -> float:
    return cfg.stall_seconds if cfg.stall_seconds is not None else entry.stall_seconds


def _finish(
    result: RunResult, entry: CorpusEntry, proc: ProcRun, cfg: RunConfig
) -> RunResult:
    result.wall_s = proc.wall_s
    result.returncode = proc.returncode
    result.stalled = proc.killed or proc.wall_s > _stall_limit(cfg, entry)
    if result.objective is not None and entry.objective is not None:
        result.rel_err = objective_error(result.objective, entry.objective)
    result.expected = entry.objective
    return result


def _interrupt_outcome(
    result: RunResult, entry: CorpusEntry, proc: ProcRun
) -> RunResult:
    """Outcome of an interrupt case: how fast the run stopped."""
    latency = proc.interrupt_latency
    if latency is None:
        result.outcome = "ok"
        result.detail = (
            f"finished before the interrupt at {entry.interrupt_after:g} s "
            "(nothing checked)"
        )
        return result
    result.detail = (
        f"stopped {latency:.1f} s after SIGTERM at {entry.interrupt_after:g} s "
        f"(max {entry.max_interrupt_latency:g} s, exit {proc.returncode})"
    )
    too_slow = latency > entry.max_interrupt_latency
    result.outcome = "slow_interrupt" if too_slow else "ok"
    return result


def gtopt_has_solve_mps(gtopt_bin: str) -> bool:
    """True when *gtopt_bin* knows ``--solve-mps`` (an administrative probe)."""
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            [gtopt_bin, "--help"],
            capture_output=True,
            text=True,
            check=False,
            timeout=120,
        )
    except (OSError, subprocess.TimeoutExpired):
        return False
    return "--solve-mps" in proc.stdout


#: Extensions ``gtopt --solve-mps`` reads itself; others are decompressed.
SOLVE_MPS_SUFFIXES = (".mps", ".gz", ".zst")


def parse_solve_mps(text: str) -> NativeParse:
    """The ``key: value`` report of ``gtopt --solve-mps``."""
    status = ""
    objective: float | None = None
    version = ""
    for line in text.splitlines():
        key, sep, value = line.partition(": ")
        if not sep:
            continue
        value = value.strip()
        if key == "status":
            status = value
        elif key == "objective":
            try:
                objective = float(value)
            except ValueError:
                objective = None
        elif key == "solver":
            version = value.partition("/")[2]
    return NativeParse(status=status, objective=objective, version=version)


def run_gtopt_mps_entry(entry: CorpusEntry, solver: str, cfg: RunConfig) -> RunResult:
    """Solve an MPS entry through gtopt (``--solve-mps``) and the plugin."""
    if entry.problem is None:
        raise CorpusError(f"{entry.id}: no problem file ({entry.missing})")
    work = _work_dir(cfg, entry, solver, "gtopt")
    mps = entry.problem
    if mps.suffix not in SOLVE_MPS_SUFFIXES:
        mps = decompress_mps(mps, work / "problem")
    cmd = [
        cfg.gtopt_bin,
        "--solve-mps",
        str(mps),
        "--solver",
        solver,
        *entry.args,
        *entry.solver_args.get(solver, []),
    ]
    env = {**os.environ, **entry.solver_env.get(solver, {})}
    proc = run_process(cmd, cwd=work, env=env, log_dir=work, kill_after=cfg.kill_after)
    parsed = parse_solve_mps(proc.stdout)
    result = RunResult(
        case=entry.id,
        solver=solver,
        path="gtopt",
        outcome="error",
        solver_version=parsed.version or cfg.versions.get(solver, ""),
        work_dir=str(work),
    )
    if proc.killed:
        result.outcome = "stall"
        result.detail = f"killed after {cfg.kill_after:g} s (--kill-after)"
        return _finish(result, entry, proc, cfg)
    sig = crash_signal(proc)
    if sig:
        result.outcome = "crash"
        result.detail = f"{sig}: {_tail(proc.stderr)}"
        return _finish(result, entry, proc, cfg)
    if not parsed.status:
        result.detail = f"exit {proc.returncode}: {_tail(proc.stderr or proc.stdout)}"
        return _finish(result, entry, proc, cfg)
    result.status = parsed.status
    result.objective = parsed.objective
    result.outcome = classify(entry, parsed.status, parsed.objective)
    return _finish(result, entry, proc, cfg)


def run_gtopt_entry(entry: CorpusEntry, solver: str, cfg: RunConfig) -> RunResult:
    """Solve a gtopt-kind entry through the gtopt binary and the plugin."""
    if entry.problem is None:
        raise CorpusError(f"{entry.id}: no problem file ({entry.missing})")
    work = _work_dir(cfg, entry, solver, "gtopt")
    output_dir = work / "output"
    cmd = [
        cfg.gtopt_bin,
        str(entry.problem),
        "--solver",
        solver,
        "--set",
        f"output_directory={output_dir}",
        "--set",
        "output_format=csv",
        "--set",
        "output_compression=uncompressed",
        *entry.args,
        *entry.solver_args.get(solver, []),
    ]
    env = {**os.environ, **entry.solver_env.get(solver, {})}
    proc = run_process(
        cmd,
        cwd=entry.problem.parent,
        env=env,
        log_dir=work,
        kill_after=cfg.kill_after,
        interrupt_after=entry.interrupt_after,
    )
    _, version = gtopt_solver_version(output_dir)
    result = RunResult(
        case=entry.id,
        solver=solver,
        path="gtopt",
        outcome="error",
        solver_version=version or cfg.versions.get(solver, ""),
        work_dir=str(work),
    )
    if proc.killed and proc.interrupt_latency is not None:
        limit = (
            cfg.kill_after
            if cfg.kill_after is not None
            else DEFAULT_INTERRUPT_KILL_AFTER
        )
        result.outcome = "slow_interrupt"
        result.detail = (
            f"did not stop within {limit:g} s of the SIGTERM at "
            f"{entry.interrupt_after:g} s: killed"
        )
        return _finish(result, entry, proc, cfg)
    if proc.killed:
        result.outcome = "stall"
        result.detail = f"killed after {cfg.kill_after:g} s (--kill-after)"
        return _finish(result, entry, proc, cfg)
    sig = crash_signal(proc)
    if sig and not (proc.interrupt_latency is not None and sig == "SIGTERM"):
        result.outcome = "crash"
        result.detail = f"{sig}: {_tail(proc.stderr)}"
        return _finish(result, entry, proc, cfg)
    if entry.interrupt_after is not None:
        return _finish(_interrupt_outcome(result, entry, proc), entry, proc, cfg)
    rows = read_solution_rows(output_dir)
    if not rows:
        result.outcome = "error"
        result.detail = (
            f"exit {proc.returncode}, no solution.csv: "
            f"{_tail(proc.stderr or proc.stdout)}"
        )
        return _finish(result, entry, proc, cfg)
    result.status = gtopt_status(rows, _log_text(output_dir, proc))
    result.objective = gtopt_objective(rows)
    result.outcome = classify(entry, result.status, result.objective)
    return _finish(result, entry, proc, cfg)


# ---------------------------------------------------------------------------
# Native path (MPS through the solver's own CLI; opt-in)
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class NativeParse:
    """What a native CLI log says."""

    status: str
    objective: float | None
    version: str
    #: Final dual bound of a MIP, when the log reports one.
    bound: float | None = None


_HIGHS_VERSION = re.compile(r"(?:Running HiGHS|HiGHS version) (\d[\w.]*)")
_HIGHS_LP_STATUS = re.compile(r"Model status\s*:\s*(.+)")
_HIGHS_MIP_STATUS = re.compile(r"^\s+Status\s+(\S.*)$", re.MULTILINE)
_HIGHS_LP_OBJ = re.compile(r"Objective value\s*:\s*(\S+)")
_HIGHS_MIP_OBJ = re.compile(r"Primal bound\s+(\S+)")
_HIGHS_MIP_BOUND = re.compile(r"Dual bound\s+(\S+)")

_CPLEX_VERSION = re.compile(r"Interactive Optimizer (\d[\w.]*)")
_CPLEX_OBJ = re.compile(r"Objective\s*=\s*(\S+)")

_CUOPT_VERSION = re.compile(r"cuOpt (\d[\w.]*)")
_CUOPT_LP = re.compile(r"Status:\s*(\w[\w ]*?)\s+Objective:\s*(\S+)")
_CUOPT_MIP_SUMMARY = re.compile(
    r"Best objective\s+(\S+?),\s*best bound\s+(\S+?),\s*gap\s+([\d.eE+-]+)%"
)
_CUOPT_INFEASIBLE = re.compile(r"(?i)problem is infeasible|status:\s*infeasible")

#: cuOpt's default relative MIP gap, in percent: a summary at or below it
#: is a finished solve even when cuOpt prints no "Optimal" line.
_CUOPT_GAP_DONE_PCT = 0.01


def _float(text: str) -> float | None:
    try:
        return float(text)
    except ValueError:
        return None


def _status_word(text: str) -> str:
    low = text.lower()
    if "unbounded" in low or "dual infeasible" in low:
        return "unbounded"
    if "infeasible" in low:
        return "infeasible"
    if "optimal" in low:
        return "optimal"
    return "not_optimal"


def parse_highs(text: str) -> NativeParse:
    """Parse the ``highs`` CLI log (LP and MIP reports)."""
    ver = _HIGHS_VERSION.search(text)
    version = ver.group(1) if ver else ""
    mip = _HIGHS_MIP_STATUS.search(text)
    if mip and "Solving report" in text:
        obj = _HIGHS_MIP_OBJ.search(text)
        bound = _HIGHS_MIP_BOUND.search(text)
        return NativeParse(
            _status_word(mip.group(1)),
            _float(obj.group(1)) if obj else None,
            version,
            _float(bound.group(1)) if bound else None,
        )
    lp = _HIGHS_LP_STATUS.search(text)
    obj = _HIGHS_LP_OBJ.search(text)
    return NativeParse(
        _status_word(lp.group(1)) if lp else "not_optimal",
        _float(obj.group(1)) if obj else None,
        version,
    )


def parse_cplex(text: str) -> NativeParse:
    """Parse the CPLEX Interactive Optimizer log."""
    ver = _CPLEX_VERSION.search(text)
    version = ver.group(1) if ver else ""
    status = "not_optimal"
    for line in text.splitlines():
        low = line.lower()
        if "objective =" in low or "infeasible" in low or "unbounded" in low:
            if any(k in low for k in ("optimal", "infeasible", "unbounded")):
                status = _status_word(line)
                break
    obj = _CPLEX_OBJ.search(text)
    return NativeParse(status, _float(obj.group(1)) if obj else None, version)


def parse_cuopt(text: str) -> NativeParse:
    """Parse the ``cuopt_cli`` log (LP 'Status:' line or MIP summary)."""
    ver = _CUOPT_VERSION.search(text)
    version = ver.group(1) if ver else ""
    lp = _CUOPT_LP.search(text)
    if lp:
        return NativeParse(_status_word(lp.group(1)), _float(lp.group(2)), version)
    summary = _CUOPT_MIP_SUMMARY.search(text)
    gap = _float(summary.group(3)) if summary else None
    if "Optimal solution found" in text:
        status = "optimal"
    elif _CUOPT_INFEASIBLE.search(text):
        status = "infeasible"
    elif gap is not None and gap <= _CUOPT_GAP_DONE_PCT:
        status = "optimal"
    else:
        status = "not_optimal"
    if summary is None:
        return NativeParse(status, None, version)
    return NativeParse(
        status, _float(summary.group(1)), version, _float(summary.group(2))
    )


def native_command(solver: str, cli: str, mps: Path, extra: list[str]) -> list[str]:
    """Command line of the native CLI *cli* of *solver* on *mps*."""
    if solver == "highs":
        return [cli, *extra, "--model_file", str(mps)]
    if solver == "cplex":
        return [cli, "-c", f"read {mps}", *extra, "optimize"]
    if solver == "cuopt":
        return [cli, *extra, str(mps)]
    raise CorpusError(f"no native driver for solver '{solver}'")


#: Arguments that make each native CLI print its version banner and exit.
_NATIVE_VERSION_ARGS = {
    "highs": ["--version"],
    "cplex": ["-c", "quit"],
    "cuopt": ["--version"],
}


def native_version(solver: str, cli: str) -> str:
    """Version of the native CLI (a short administrative probe)."""
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            [cli, *_NATIVE_VERSION_ARGS[solver]],
            capture_output=True,
            text=True,
            errors="replace",
            timeout=120,
            check=False,
            stdin=subprocess.DEVNULL,
        )
    except (OSError, subprocess.TimeoutExpired, KeyError):
        return ""
    return NATIVE_PARSERS[solver](proc.stdout + "\n" + proc.stderr).version


NATIVE_PARSERS = {
    "highs": parse_highs,
    "cplex": parse_cplex,
    "cuopt": parse_cuopt,
}

#: Default executable names of the native CLIs (looked up on PATH).
NATIVE_CLI_NAMES = {"highs": "highs", "cplex": "cplex", "cuopt": "cuopt_cli"}


def decompress_mps(src: Path, dst_dir: Path) -> Path:
    """Copy *src* to *dst_dir* as a plain ``.mps`` (``.zst``/``.xz``/``.gz``)."""
    name = src.name
    dst_dir.mkdir(parents=True, exist_ok=True)
    if name.endswith(".xz"):
        dst = dst_dir / name[: -len(".xz")]
        dst.write_bytes(lzma.decompress(src.read_bytes()))
        return dst
    if name.endswith(".gz"):
        dst = dst_dir / name[: -len(".gz")]
        dst.write_bytes(gzip.decompress(src.read_bytes()))
        return dst
    if name.endswith(".zst"):
        dst = dst_dir / name[: -len(".zst")]
        with open(src, "rb") as fin, open(dst, "wb") as fout:
            zstandard.ZstdDecompressor().copy_stream(fin, fout)
        return dst
    dst = dst_dir / name
    shutil.copyfile(src, dst)
    return dst


def run_native_entry(entry: CorpusEntry, solver: str, cfg: RunConfig) -> RunResult:
    """Solve an MPS entry with the solver's own CLI (no gtopt involved)."""
    if entry.problem is None:
        raise CorpusError(f"{entry.id}: no problem file ({entry.missing})")
    cli = cfg.native_clis[solver]
    work = _work_dir(cfg, entry, solver, "native")
    mps = decompress_mps(entry.problem, work / "problem")
    cmd = native_command(solver, cli, mps, entry.native_args.get(solver, []))
    proc = run_process(
        cmd, cwd=work, env=dict(os.environ), log_dir=work, kill_after=cfg.kill_after
    )
    parsed = NATIVE_PARSERS[solver](proc.stdout + "\n" + proc.stderr)
    result = RunResult(
        case=entry.id,
        solver=solver,
        path="native",
        outcome="error",
        solver_version=parsed.version or cfg.native_versions.get(solver, ""),
        work_dir=str(work),
    )
    if proc.killed:
        result.outcome = "stall"
        result.detail = f"killed after {cfg.kill_after:g} s (--kill-after)"
        return _finish(result, entry, proc, cfg)
    sig = signal_name(proc.returncode)
    if sig:
        result.outcome = "crash"
        result.detail = f"{sig}: {_tail(proc.stderr)}"
        return _finish(result, entry, proc, cfg)
    if proc.returncode is None:
        result.detail = _tail(proc.stderr)
        return _finish(result, entry, proc, cfg)
    result.status = parsed.status
    result.objective = parsed.objective
    result.outcome = classify(entry, parsed.status, parsed.objective)
    if result.outcome == "ok" and bound_invalid(entry, parsed.bound):
        result.outcome = "wrong_bound"
        result.detail = (
            f"dual bound {parsed.bound:.10g} above the reference optimum "
            f"{entry.objective:.10g} (minimization)"
        )
    return _finish(result, entry, proc, cfg)


# ---------------------------------------------------------------------------
# Driver
# ---------------------------------------------------------------------------


def default_solver(available: list[str]) -> str:
    """gtopt's default solver among *available* ('' when none)."""
    for name in DEFAULT_PRIORITY:
        if name in available:
            return name
    return ""


def gpu_present() -> bool:
    """True when an NVIDIA device node exists (cuOpt can run)."""
    return Path("/dev/nvidiactl").exists()


def entry_paths(entry: CorpusEntry, native: bool) -> list[str]:
    """Solve paths of *entry*: gtopt always, native for MPS with --native."""
    if entry.kind == "mps" and native:
        return ["gtopt", "native"]
    return ["gtopt"]


def skip_reason(
    entry: CorpusEntry,
    solver: str,
    cfg: RunConfig,
    *,
    path: str,
    has_gpu: bool,
) -> str:
    """Why (entry, solver) on *path* is not run; '' when it runs."""
    reason = ""
    if entry.missing:
        reason = entry.missing
    elif solver in entry.unsupported:
        reason = "unsupported (meta.json)"
    elif entry.problem_class == "MIP" and solver in LP_ONLY_SOLVERS:
        reason = "LP-only solver"
    elif solver in GPU_SOLVERS and not has_gpu:
        reason = "no GPU on this host"
    elif path == "native" and solver not in cfg.native_clis:
        reason = f"no native CLI for {solver}"
    elif path == "gtopt" and entry.kind == "mps" and not cfg.solve_mps:
        reason = "this gtopt has no --solve-mps (older binary)"
    if reason:
        return reason
    versions = cfg.native_versions if path == "native" else cfg.versions
    kf = entry.known_failure(solver, versions.get(solver, ""), path)
    if kf is not None and kf.hang and cfg.kill_after is None:
        return f"known hang ({kf.issue}); run with --kill-after to include"
    return ""


def run_corpus(
    entries: list[CorpusEntry],
    solvers: list[str],
    cfg: RunConfig,
    *,
    native: bool = False,
    has_gpu: bool | None = None,
    progress: Any = None,
) -> list[RunResult]:
    """Run every entry with every solver and return the results."""
    gpu = gpu_present() if has_gpu is None else has_gpu
    results: list[RunResult] = []
    runs = [
        (entry, path, solver)
        for entry in entries
        for path in entry_paths(entry, native)
        for solver in solvers
    ]
    for entry, path, solver in runs:
        reason = skip_reason(entry, solver, cfg, path=path, has_gpu=gpu)
        if reason:
            result = RunResult(
                case=entry.id,
                solver=solver,
                path=path,
                outcome="skip",
                detail=reason,
                solver_version=cfg.versions.get(solver, ""),
                expected=entry.objective,
            )
        elif path == "native":
            result = run_native_entry(entry, solver, cfg)
        elif entry.kind == "mps":
            result = run_gtopt_mps_entry(entry, solver, cfg)
        else:
            result = run_gtopt_entry(entry, solver, cfg)
        apply_verdict(result, entry)
        results.append(result)
        if progress is not None:
            progress(result)
    return results


def default_work_root() -> Path:
    """A fresh work directory under ``$TMPDIR`` (kept for inspection)."""
    return Path(tempfile.mkdtemp(prefix="gtopt_solver_corpus_"))
