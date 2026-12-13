# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Check each cascade level as soon as it is written, while gtopt runs.

A cascade with ``cascade_options.write_level_outputs`` writes every
intermediate level into ``<out>/<level>/`` and drops its
``level_summary.json`` there LAST, after the level's solution, duals and
cuts.  :class:`LevelWatcher` polls ``<out>`` (a cheap directory listing
every :data:`POLL_SECONDS`) for new summaries and runs the output checks
(:func:`gtopt_check_output.main.check_level`) on each new level in its own
thread, so negative prices, unserved demand, fictitious losses, ... of an
early level show up before the last level ends.  The compact line of
each level goes to *emit*; the results are kept for the post-run check
(:func:`run_gtopt._checks.post_check_output`), which then checks only the
levels still missing and the final output.

There is no timeout on the checks: :meth:`LevelWatcher.stop` lets the
running level finish, then does one last scan.
"""

from __future__ import annotations

import logging
import threading
from collections.abc import Callable
from pathlib import Path
from typing import Any

log = logging.getLogger(__name__)

#: Seconds between two scans of the output directory.
POLL_SECONDS = 2.0


class LevelWatcher:
    """Background checker of the cascade level dirs of one run."""

    def __init__(  # pylint: disable=too-many-arguments
        self,
        output_dir: Path,
        candidates: list[Path],
        *,
        mode: str = "cheap",
        key_file: str | None = None,
        workers: int = 1,
        emit: Callable[[str], None] | None = None,
        poll_seconds: float = POLL_SECONDS,
    ) -> None:
        self.output_dir = output_dir
        self.candidates = candidates
        self.mode = mode
        self.key_file = key_file
        self.workers = workers
        self.emit = emit or (lambda line: log.info("%s", line))
        self.poll_seconds = poll_seconds
        self.done: dict[str, Any] = {}
        self._stop = threading.Event()
        self._thread: threading.Thread | None = None

    def scan(self) -> int:
        """Check every level dir not checked yet; returns how many."""
        from gtopt_check_output._levels import (  # noqa: PLC0415
            compact_line,
            intermediate_levels,
        )
        from gtopt_check_output.main import check_level, mode_kwargs  # noqa: PLC0415

        count = 0
        for level in intermediate_levels(self.output_dir):
            if level.name in self.done:
                continue
            extra: dict = {"workers": self.workers} if self.workers > 1 else {}
            try:
                res = check_level(
                    self.output_dir,
                    level,
                    self.candidates,
                    key_file=self.key_file,
                    **mode_kwargs(self.mode),
                    **extra,
                )
            except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
                log.warning(
                    "level check [%s] failed: %s: %s",
                    level.name,
                    type(exc).__name__,
                    exc,
                )
                self.done[level.name] = None
                continue
            self.done[level.name] = res
            self.emit(f"output checks {compact_line(res.entry)}")
            count += 1
        return count

    def _loop(self) -> None:
        while not self._stop.wait(self.poll_seconds):
            self.scan()

    def start(self) -> None:
        """Start the polling thread (call after gtopt was started)."""
        if self.mode == "off" or self._thread is not None:
            return
        self._thread = threading.Thread(
            target=self._loop, name="gtopt-level-checks", daemon=True
        )
        self._thread.start()

    def stop(self) -> None:
        """Stop polling: wait for the running check, then scan once more."""
        if self._thread is None:
            return
        self._stop.set()
        self._thread.join()
        self._thread = None
        self.scan()

    def results(self) -> dict[str, Any]:
        """``{level name: LevelResult}`` of the levels checked so far
        (a failed level maps to ``None``)."""
        return {k: v for k, v in self.done.items() if v is not None}
