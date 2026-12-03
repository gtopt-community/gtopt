# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Solver timeout policy of gtopt_check_lp.

One place for the solver time budget (``--timeout`` / config ``timeout``):

- :data:`DEFAULT_SOLVER_TIMEOUT` -- default budget per solver (2 h);
- :data:`MAX_SOLVER_TIMEOUT` -- upper clamp.  ``subprocess`` waits with
  ``poll()`` in milliseconds (a C ``int``), so ``--timeout 315360000``
  crashed with ``OverflowError: timeout is too large``;
- :data:`EXIT_SOLVER_TIMEOUT` -- exit code when a solver hit the budget;
- :func:`timeout_message` / :func:`find_solver_timeouts` -- the canonical
  "stopped by timeout" text and its detection in combined solver output,
  so a timeout is never reported as a solver failure or an infeasibility
  verdict.

Network timeouts (NEOS XML-RPC requests, AI HTTP calls, connectivity
probes) are administrative and are *not* governed by this module.
"""

from __future__ import annotations

import argparse
import re
import sys

DEFAULT_SOLVER_TIMEOUT = 7200
"""Default seconds a single solver may run (2 hours)."""

MAX_SOLVER_TIMEOUT = 7 * 24 * 3600
"""Largest accepted solver timeout (7 days); larger values are clamped.

Well below the ``poll()`` limit of 2**31 - 1 ms (~24.8 days)."""

EXIT_SOLVER_TIMEOUT = 3
"""Exit code when at least one solver stopped by timeout (not in --quiet)."""

_TIMEOUT_RE = re.compile(
    r"(?P<solver>[^\n]+?) stopped by timeout after (?P<secs>\d+) s \(--timeout\)"
)


def timeout_message(solver: str, timeout: int) -> str:
    """Return the canonical message for *solver* stopped after *timeout* s."""
    return (
        f"{solver} stopped by timeout after {timeout} s (--timeout); "
        "no conflict/IIS obtained. Re-run with a larger --timeout."
    )


def find_solver_timeouts(output: str) -> list[tuple[str, int]]:
    """Return ``(solver, seconds)`` for every timeout message in *output*.

    Duplicates (same solver and seconds) are reported once, in order.
    """
    found: list[tuple[str, int]] = []
    for match in _TIMEOUT_RE.finditer(output):
        item = (match.group("solver").strip(), int(match.group("secs")))
        if item not in found:
            found.append(item)
    return found


def clamp_solver_timeout(timeout: int, *, warn: bool = True) -> int:
    """Clamp *timeout* to ``[1, MAX_SOLVER_TIMEOUT]``.

    A value above the maximum is lowered (with a warning on stderr when
    *warn*); a value below 1 becomes 1.
    """
    if timeout > MAX_SOLVER_TIMEOUT:
        if warn:
            print(
                f"Warning: --timeout {timeout} s is too large; "
                f"clamped to {MAX_SOLVER_TIMEOUT} s (7 days).",
                file=sys.stderr,
            )
        return MAX_SOLVER_TIMEOUT
    return max(timeout, 1)


def parse_timeout_arg(value: str) -> int:
    """``argparse`` type for ``--timeout``: positive int, clamped to the max.

    Raises :class:`argparse.ArgumentTypeError` for a non-integer or a
    value below 1.
    """
    try:
        seconds = int(value)
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"invalid timeout {value!r}: expected a whole number of seconds"
        ) from None
    if seconds < 1:
        raise argparse.ArgumentTypeError(
            f"invalid timeout {seconds}: must be at least 1 second"
        )
    return clamp_solver_timeout(seconds)


def config_timeout(raw: str) -> int:
    """Return the solver timeout from a config-file string.

    An invalid or non-positive value falls back to
    :data:`DEFAULT_SOLVER_TIMEOUT` with a warning; a huge one is clamped.
    """
    try:
        seconds = int(raw)
    except ValueError:
        seconds = 0
    if seconds < 1:
        print(
            f"Warning: invalid config timeout {raw!r}; "
            f"using {DEFAULT_SOLVER_TIMEOUT} s.",
            file=sys.stderr,
        )
        return DEFAULT_SOLVER_TIMEOUT
    return clamp_solver_timeout(seconds)
