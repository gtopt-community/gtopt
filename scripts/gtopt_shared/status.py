# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Find and read gtopt's ``solver_status.json`` (one shared reader).

gtopt rewrites ``<output_directory>/solver_status.json`` while it runs
(``source/solver_status.cpp``) and registers itself under
``$XDG_CACHE_HOME/gtopt/runs/<pid>``.  ``run_gtopt`` (dashboard, batch
heartbeat, ``--list`` / ``--attach``, exit-code check) and
``gtopt_monitor`` all read that file; this module is the single copy of
"where is it and how do I read it":

* :func:`read_status` / :func:`load_status` -- tolerant JSON readers (a
  half-written file, a stale file from an earlier run, a non-object
  payload, a FIFO / device / directory planted at the name, a file over
  :data:`MAX_STATUS_BYTES` never raise or block).
* :func:`write_stop_request` -- the graceful-stop file, written
  atomically with mode 0600 and never through a symlink (gtopt's default
  ``sddp_options.api_stop_auth = owner`` ignores any other file);
  :func:`wait_for_terminal_status` -- poll until the run ends.
* :func:`find_status_file` / :func:`find_planning_json` -- locate the
  files of a case directory.
* :func:`registry_dir`, :class:`RunInfo`, :func:`enrich_run_info` -- the
  live-run registry and its one-row summary.
* :func:`status_progress`, :func:`progress_fraction`,
  :func:`format_progress` -- the generic ``"progress"`` block any long
  computation may publish (``StatusProgress`` in
  ``include/gtopt/solver_status_document.hpp``).
* Schema constants shared with the C++ writer (:data:`PASS_NAMES`, file
  names).
"""

from __future__ import annotations

import json
import math
import os
import socket
import stat
import tempfile
import time
from collections.abc import Callable
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.json_input import (
    find_json_file,
    is_json_name,
    json_files_in,
    load_json,
)

#: The status file gtopt writes under ``options.output_directory``.
STATUS_FILE = "solver_status.json"
#: Names written by older gtopt builds (probed after :data:`STATUS_FILE`).
LEGACY_STATUS_FILES = ("sddp_status.json", "monolithic_status.json")
#: The graceful-stop file gtopt's SDDP loop polls.
STOP_REQUEST_FILE = "sddp_stop_request.json"
#: Conventional output dirs of a case (newer cases: ``output``; older and
#: cascade cases: ``results``), probed when the planning JSON is silent.
CONVENTIONAL_OUTPUT_DIRS = ("output", "results")
#: Largest status document read (bytes).  gtopt's own file stays far below
#: (history + phase grid of a long SDDP run: a few MiB); anything larger is
#: not a status file and is refused instead of being loaded into memory.
MAX_STATUS_BYTES = 64 * 1024 * 1024
#: Statuses gtopt writes when a run has ended (``final_status`` of the
#: SDDP / cascade / monolithic writers).  ``converged`` is included: the
#: run is finishing (simulation pass, outputs) and a stop has nothing left
#: to cut short.
TERMINAL_STATUSES = frozenset(
    {
        "done",
        "stopped",
        "max_iterations",
        "stalled",
        "error",
        "converged",
        "simulation_ub_mismatch",
    }
)
#: Mode of the stop-request file.  gtopt's ``api_stop_auth = owner`` also
#: trusts 0664 in the user's primary group; the writer stays strict (0600).
STOP_REQUEST_MODE = 0o600

#: Key :func:`load_status` adds with the file age in seconds.
STATUS_AGE_KEY = "_status_age_s"

#: ``SolverStatusSnapshot::current_pass`` (C++) -> name.
PASS_NAMES = {0: "idle", 1: "forward", 2: "backward"}


#: Key of the generic progress block in the status document.
PROGRESS_KEY = "progress"

#: Counters of the progress block, in display order -> short label.
PROGRESS_COUNTERS = (
    ("steps", "steps"),
    ("rejected", "rejected"),
    ("iterations", "iters"),
    ("factorizations", "factorizations"),
    ("events", "events"),
)


def _number(value: Any) -> float | None:
    """*value* as a finite float, or ``None`` (bools are not numbers)."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    out = float(value)
    return out if math.isfinite(out) else None


def status_progress(data: Any) -> dict[str, Any] | None:
    """The ``"progress"`` block of status document *data*, or ``None``.

    ``None`` when *data* is not a mapping, the block is absent (every
    document of a producer that does not fill it) or malformed (not an
    object, or no ``kind``).
    """
    if not isinstance(data, dict):
        return None
    block = data.get(PROGRESS_KEY)
    if not isinstance(block, dict) or not isinstance(block.get("kind"), str):
        return None
    return block


def progress_fraction(progress: dict[str, Any]) -> float | None:
    """Completed fraction in ``[0, 1]`` of a progress block.

    The continuous measure wins: ``(t - t_start) / (t_end - t_start)``
    (``t_start`` defaults to 0) when ``t`` and ``t_end`` are set, else
    ``done / total``.  ``None`` when neither is usable (missing, not
    finite, empty range).
    """
    t = _number(progress.get("t"))
    t_end = _number(progress.get("t_end"))
    if t is not None and t_end is not None:
        t_start = _number(progress.get("t_start")) or 0.0
        span = t_end - t_start
        if span > 0:
            return min(1.0, max(0.0, (t - t_start) / span))
    done = _number(progress.get("done"))
    total = _number(progress.get("total"))
    if done is not None and total is not None and total > 0:
        return min(1.0, max(0.0, done / total))
    return None


def _fmt_value(value: float) -> str:
    """Compact rendering of a position (``1.25``, ``1e-05``, ``3``)."""
    return f"{value:.6g}"


def format_eta(seconds: float) -> str:
    """``42s`` / ``3m05s`` / ``2h07m`` for a non-negative duration."""
    secs = int(round(max(0.0, seconds)))
    if secs < 60:
        return f"{secs}s"
    if secs < 3600:
        return f"{secs // 60}m{secs % 60:02d}s"
    return f"{secs // 3600}h{(secs % 3600) // 60:02d}m"


def progress_position(progress: dict[str, Any]) -> str | None:
    """``t=1.25/10 s`` or ``3/8`` (the measure :func:`progress_fraction`
    uses), or ``None`` when the block has neither."""
    t = _number(progress.get("t"))
    t_end = _number(progress.get("t_end"))
    unit = progress.get("unit")
    suffix = f" {unit}" if isinstance(unit, str) and unit else ""
    if t is not None:
        end = f"/{_fmt_value(t_end)}" if t_end is not None else ""
        return f"t={_fmt_value(t)}{end}{suffix}"
    done = _number(progress.get("done"))
    if done is not None:
        total = _number(progress.get("total"))
        end = f"/{int(total)}" if total is not None else ""
        return f"{int(done)}{end}"
    return None


def progress_counters(progress: dict[str, Any]) -> list[tuple[str, int]]:
    """``[(label, value), ...]`` of the counters present, display order."""
    out: list[tuple[str, int]] = []
    for key, label in PROGRESS_COUNTERS:
        value = _number(progress.get(key))
        if value is not None:
            out.append((label, int(value)))
    return out


def format_progress(progress: dict[str, Any]) -> str:
    """One plain-text line for a progress block.

    ``dae [fault bus 7]  t=1.25/10 s  12.5%  steps=1500  iters=4200
    ETA 42s`` -- every part only when the block has it.
    """
    parts = [str(progress.get("kind", "?"))]
    label = progress.get("label")
    if isinstance(label, str) and label:
        parts[0] += f" [{label}]"
    position = progress_position(progress)
    if position:
        parts.append(position)
    frac = progress_fraction(progress)
    if frac is not None:
        parts.append(f"{100.0 * frac:.1f}%")
    parts.extend(f"{label_}={value}" for label_, value in progress_counters(progress))
    step = _number(progress.get("step_size"))
    if step is not None:
        parts.append(f"h={_fmt_value(step)}")
    eta = _number(progress.get("eta_s"))
    if eta is not None:
        parts.append(f"ETA {format_eta(eta)}")
    return "  ".join(parts)


def read_status_bytes(path: Path, max_bytes: int | None = None) -> bytes | None:
    """The bytes of the status file at *path*, or ``None``.

    Opened non-blocking (a FIFO planted at the name never blocks the
    reader) and read only when it is a regular file of at most
    *max_bytes* (default :data:`MAX_STATUS_BYTES`).  Symlinks are
    followed: reading through one is harmless, and gtopt itself never
    writes through one.
    """
    if max_bytes is None:
        max_bytes = MAX_STATUS_BYTES
    flags = os.O_RDONLY | getattr(os, "O_NONBLOCK", 0) | getattr(os, "O_CLOEXEC", 0)
    try:
        fd = os.open(path, flags)
    except OSError:
        return None
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode) or st.st_size > max_bytes:
            return None
        chunks: list[bytes] = []
        remaining = max_bytes + 1
        while remaining > 0:
            chunk = os.read(fd, min(remaining, 1 << 20))
            if not chunk:
                break
            chunks.append(chunk)
            remaining -= len(chunk)
        data = b"".join(chunks)
        return None if len(data) > max_bytes else data
    except OSError:
        return None
    finally:
        os.close(fd)


def read_status(path: Path | None, *, since: float | None = None) -> dict | None:
    """Parse the status JSON at *path*.

    Returns ``None`` when *path* is ``None``, missing, unreadable, not a
    regular file, larger than :data:`MAX_STATUS_BYTES`, not valid JSON
    (gtopt may be rewriting it), not a JSON object, or -- with *since* (an
    epoch time) -- older than *since* (left over from a previous run).
    """
    if path is None:
        return None
    try:
        if since is not None and path.stat().st_mtime < since:
            return None
    except OSError:
        return None
    raw = read_status_bytes(path)
    if raw is None:
        return None
    try:
        data = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, ValueError, RecursionError):
        return None
    return data if isinstance(data, dict) else None


def write_stop_request(output_dir: Path, source: str = "run_gtopt") -> Path | None:
    """Ask the gtopt run writing to *output_dir* to stop gracefully.

    Writes ``<output_dir>/sddp_stop_request.json`` atomically: a private
    temporary (``mkstemp``: ``O_EXCL``, mode 0600) in the same directory,
    fsync, then ``os.replace`` -- which replaces a symlink planted at the
    name instead of writing through it.  The result is the own regular
    0600 file gtopt's ``api_stop_auth = owner`` policy trusts.  gtopt
    never reads the content; the payload only says who asked and when.

    Returns the written path, or ``None`` when it could not be written.
    """
    path = output_dir / STOP_REQUEST_FILE
    payload = json.dumps({"requested_at": time.time(), "source": source}, indent=2)
    tmp_name: str | None = None
    try:
        output_dir.mkdir(parents=True, exist_ok=True)
        fd, tmp_name = tempfile.mkstemp(
            prefix=f".{STOP_REQUEST_FILE}.{os.getpid()}.",
            suffix=".tmp",
            dir=output_dir,
        )
        with os.fdopen(fd, "w", encoding="utf-8") as fh:
            os.fchmod(fh.fileno(), STOP_REQUEST_MODE)
            fh.write(payload + "\n")
            fh.flush()
            os.fsync(fh.fileno())
        os.replace(tmp_name, path)
        tmp_name = None
    except OSError:
        return None
    finally:
        if tmp_name is not None:
            try:
                os.unlink(tmp_name)
            except OSError:
                pass
    return path


def wait_for_terminal_status(
    status_path: Path,
    *,
    timeout: float | None = None,
    poll: float = 1.0,
    since: float | None = None,
    on_update: Callable[[dict[str, Any]], None] | None = None,
    clock: Callable[[], float] = time.monotonic,
    sleep: Callable[[float], None] = time.sleep,
) -> dict[str, Any] | None:
    """Poll *status_path* until its ``status`` is in :data:`TERMINAL_STATUSES`.

    Returns the terminal document, or ``None`` when *timeout* seconds
    passed first (``None`` = no limit).  *on_update* sees every document
    read (progress display).  *since* ignores a file older than that
    epoch time (a stale status of an earlier run).
    """
    deadline = None if timeout is None else clock() + max(0.0, timeout)
    while True:
        data = read_status(status_path, since=since)
        if data is not None:
            if on_update is not None:
                on_update(data)
            if data.get("status") in TERMINAL_STATUSES:
                return data
        if deadline is not None and clock() >= deadline:
            return None
        sleep(poll)


def load_status(
    path: Path | None,
    *,
    since: float | None = None,
    stamp_age: bool = False,
) -> dict[str, Any]:
    """:func:`read_status`, but ``{}`` instead of ``None``.

    With *stamp_age* the file age in seconds is stored under
    :data:`STATUS_AGE_KEY` so a monitor can flag stale telemetry.
    """
    data = read_status(path, since=since)
    if data is None or path is None:
        return {}
    if stamp_age:
        try:
            data[STATUS_AGE_KEY] = max(0.0, time.time() - path.stat().st_mtime)
        except OSError:
            pass
    return data


def find_planning_json(case_dir: Path, *, prefer_sanitized: bool = True) -> Path | None:
    """Locate the planning JSON of a case.

    *case_dir* may be the JSON file itself.  For a directory:
    ``<dir>/<dir_name>.json``, then (with *prefer_sanitized*) a
    ``*_sanitized.json`` copy, then any ``*.json`` (sorted by name).
    Each name also matches its ``.json.gz`` / ``.json.zst`` variant
    (the plain file wins).
    """
    if case_dir.is_file() and is_json_name(case_dir):
        return case_dir
    candidate = find_json_file(case_dir / f"{case_dir.name}.json")
    if candidate is not None:
        return candidate
    patterns = ("*_sanitized", "*") if prefer_sanitized else ("*",)
    for pattern in patterns:
        for p in json_files_in(case_dir, pattern):
            return p
    return None


def planning_output_dir(json_path: Path | None) -> Path | None:
    """``options.output_directory`` of a planning JSON, resolved against
    the JSON's directory; ``None`` when unset or unreadable."""
    if json_path is None:
        return None
    try:
        planning = load_json(json_path)
    except (OSError, ValueError):
        return None
    options = planning.get("options") if isinstance(planning, dict) else None
    out_opt = options.get("output_directory", "") if isinstance(options, dict) else ""
    if not isinstance(out_opt, str) or not out_opt:
        return None
    p = Path(out_opt)
    return p if p.is_absolute() else json_path.parent / p


def find_status_file(case_dir: Path, output_dir: Path | None = None) -> Path:
    """The status file of the case at *case_dir*.

    Candidate output dirs, in order: *output_dir* (the resolved run
    output dir, when known), the planning JSON's
    ``options.output_directory``, then :data:`CONVENTIONAL_OUTPUT_DIRS`.
    The first one holding :data:`STATUS_FILE` (or a legacy name) wins;
    when none exists yet the canonical path in the first candidate is
    returned so the caller can keep polling it.
    """
    base = case_dir.parent if case_dir.is_file() else case_dir
    candidate_dirs: list[Path] = []
    if output_dir is not None:
        candidate_dirs.append(output_dir)
    declared = planning_output_dir(find_planning_json(case_dir))
    if declared is not None:
        candidate_dirs.append(declared)
    candidate_dirs.extend(base / sub for sub in CONVENTIONAL_OUTPUT_DIRS)

    for cand in candidate_dirs:
        for name in (STATUS_FILE, *LEGACY_STATUS_FILES):
            status = cand / name
            if status.is_file():
                return status
    return candidate_dirs[0] / STATUS_FILE


# ---------------------------------------------------------------------------
# Live-run registry
# ---------------------------------------------------------------------------


def registry_dir() -> Path:
    """``$XDG_CACHE_HOME/gtopt/runs`` (or the HOME-derived path).

    Mirrors ``solver_status.cpp::runs_registry_dir`` on the C++ side.
    """
    xdg = os.environ.get("XDG_CACHE_HOME") or ""
    if xdg:
        base = Path(xdg)
    else:
        home = os.environ.get("HOME") or ""
        base = Path(home) / ".cache" if home else Path(".")
    return base / "gtopt" / "runs"


def registry_host(hostname: str | None = None) -> str:
    """This host's name as gtopt writes it in a registry entry name.

    ``[A-Za-z0-9._-]`` kept, any other character replaced by ``_``
    (mirrors ``solver_status.cpp::registry_host``).
    """
    name = socket.gethostname() if hostname is None else hostname
    return "".join(
        c if (c.isascii() and (c.isalnum() or c in "._-")) else "_" for c in name
    )


def parse_registry_entry(name: str) -> tuple[int, str] | None:
    """``(pid, host)`` of a registry entry name, or ``None``.

    gtopt names an entry ``<pid>@<host>`` (the registry lives under
    ``$HOME``, which several hosts may share over NFS); older builds wrote
    a bare ``<pid>`` (host ``""``: this host).
    """
    pid_text, _, host = name.partition("@")
    if not pid_text.isdigit():
        return None
    return int(pid_text), host


@dataclass(slots=True)
class RunInfo:
    """Snapshot of one live (or recently-live) gtopt run."""

    pid: int
    output_dir: Path
    status: str | None = None  # "running" / "converged" / ...
    iteration: int | None = None
    max_iterations: int | None = None
    lower_bound: float | None = None
    #: master value before the ``lower_bound_mode = best`` running max
    lower_bound_raw: float | None = None
    upper_bound: float | None = None
    gap: float | None = None
    elapsed_s: float | None = None
    method: str | None = None
    case_name: str | None = None
    alive: bool = True
    #: Host of the run ("" = this host / a legacy entry).  A run of another
    #: host sharing the home cannot be probed with ``kill(pid, 0)``.
    host: str = ""


def enrich_run_info(info: RunInfo) -> RunInfo:
    """Fill *info* from its ``solver_status.json`` (unchanged when the
    file is missing or unreadable)."""
    data = load_status(info.output_dir / STATUS_FILE)
    if not data:
        return info
    info.status = data.get("status")
    info.iteration = data.get("iteration")
    info.max_iterations = data.get("max_iterations")
    info.lower_bound = data.get("lower_bound")
    info.lower_bound_raw = data.get("lower_bound_raw")
    info.upper_bound = data.get("upper_bound")
    info.gap = data.get("gap")
    info.elapsed_s = data.get("elapsed_s")
    info.method = data.get("method")
    # Best-effort case name = parent of output_dir: gtopt cases write to
    # ``<case>/output/`` or ``<case>/results/``.
    info.case_name = info.output_dir.parent.name or info.output_dir.name
    return info
