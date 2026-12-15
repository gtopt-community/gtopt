# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``run_gtopt --stop``: stop a running gtopt gracefully, then wait.

The graceful stop of the file-based run-control API: write
``<output>/sddp_stop_request.json`` (atomic, mode 0600, never through a
symlink -- the only form gtopt's default ``sddp_options.api_stop_auth =
owner`` trusts), then poll ``<output>/solver_status.json`` until it
reports a terminal status (``stopped``, ``done``, ``converged``, ...).
SDDP / cascade stop after the current iteration with their cuts saved;
the monolithic method interrupts the running LP / MIP and keeps its
incumbent.  This is what agents and scripts should use instead of
``kill`` (one ``kill -TERM`` is the signal equivalent; a second one
escalates to a fast stop).

The request is removed once the run has ended, so it cannot stop the
next run in the same directory; nothing is written when the status
already says the run ended.

Exit codes: 0 the run reached a terminal status (or ``--stop-wait 0``:
the request was written), 1 the stop file could not be written, 2 the
target could not be resolved, 3 the wait timed out.
"""

from __future__ import annotations

import sys
import time
from pathlib import Path
from typing import Any, TextIO

from gtopt_shared.status import (
    STATUS_FILE,
    TERMINAL_STATUSES,
    read_status,
    wait_for_terminal_status,
    write_stop_request,
)

from ._attach import resolve_target

#: Seconds between status polls while waiting.
STOP_POLL_S = 2.0


def resolve_stop_dir(target: str) -> Path | None:
    """The output directory of *target* (PID, case / output dir, status file).

    A directory that holds no status file yet (the run is still setting up)
    is taken as the output directory itself.
    """
    info = resolve_target(target)
    if info is not None:
        return info.output_dir
    p = Path(target).expanduser()
    return p if p.is_dir() else None


def _describe(data: dict[str, Any]) -> str:
    """One progress line of a status document."""
    parts = [f"status={data.get('status', '?')}"]
    if data.get("iteration") is not None:
        parts.append(f"iteration={data.get('iteration')}")
    if data.get("method"):
        parts.append(f"method={data.get('method')}")
    return " ".join(parts)


def stop_run(
    target: str,
    *,
    wait: float | None = None,
    poll: float = STOP_POLL_S,
    out: TextIO = sys.stdout,
    err: TextIO = sys.stderr,
) -> int:
    """Write the stop request for *target* and wait for the run to end.

    *wait*: ``None`` = wait without limit, ``0`` = do not wait, ``> 0`` =
    at most that many seconds.  Returns the exit code (module docstring).
    """
    out_dir = resolve_stop_dir(target)
    if out_dir is None:
        print(
            f"error: could not resolve --stop target '{target}' (a PID from "
            "`run_gtopt --list`, or the case / output directory)",
            file=err,
        )
        return 2
    status_path = out_dir / STATUS_FILE
    before = read_status(status_path)
    if before is not None and before.get("status") in TERMINAL_STATUSES:
        # Nothing to stop; a stop file left now would stop the NEXT run
        # in this directory after its first iteration.
        print(f"run already ended: {_describe(before)} ({status_path})", file=out)
        return 0
    path = write_stop_request(out_dir, source="run_gtopt --stop")
    if path is None:
        print(f"error: could not write the stop request in {out_dir}", file=err)
        return 1
    print(f"stop requested: {path} (mode 0600)", file=out)
    if wait is not None and wait <= 0:
        return 0
    print(
        f"waiting for {status_path} to report a terminal status"
        + (
            f" (at most {wait:g} s)"
            if wait is not None
            else " (Ctrl-C to stop waiting)"
        ),
        file=out,
    )
    last = [""]

    def show(data: dict[str, Any]) -> None:
        line = _describe(data)
        if line != last[0]:
            last[0] = line
            print(f"  {line}", file=out, flush=True)

    requested_at = time.time()
    final = wait_for_terminal_status(
        status_path,
        timeout=wait,
        poll=poll,
        on_update=show,
    )
    if final is None:
        print(
            f"error: no terminal status within {wait:g} s; the stop request "
            f"stays in place ({path})",
            file=err,
        )
        return 3
    took = time.time() - requested_at
    print(f"run ended: {_describe(final)} after {took:.0f} s", file=out)
    # The run is over: remove the request so it cannot stop the next run
    # in this directory (gtopt never deletes it).
    path.unlink(missing_ok=True)
    return 0
