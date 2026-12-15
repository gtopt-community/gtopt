# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Replay of recorded truth series from a file or a stream.

Long-form records, one value per row, time-sorted::

    time_s,kind,name,value      (or minute,kind,name,value; time_unit = min)
    0,demand,d2,118.4
    0,renewable,solar,35.0      (alias: gen_avail, the gtopt_sced replay kind)

Files: ``.csv``, ``.csv.gz``, ``.csv.zst`` (streamed, never fully loaded) or
``.parquet``.  Any iterable of CSV text lines (a pipe, ``sys.stdin``)
works through :meth:`ReplaySource.from_lines` -- the source reads ahead
only as far as the requested time needs.  Nothing here opens a socket.
"""

from __future__ import annotations

import csv
import math
from collections.abc import Iterable, Iterator
from pathlib import Path

from gtopt_shared.committed_csv import open_csv_text, resolve_csv_path
from gtopt_opsim.processes import interpolate

#: Accepted kinds and their canonical name.
KIND_ALIASES = {"demand": "demand", "renewable": "renewable", "gen_avail": "renewable"}

Row = tuple[float, str, str, float]


class ReplayError(ValueError):
    """Malformed replay input."""


def _rows_from_dicts(
    records: Iterable[dict[str, str]], time_col: str, scale: float, where: str
) -> Iterator[Row]:
    for line, rec in enumerate(records, start=2):
        try:
            t = float(rec[time_col]) * scale
            value = float(rec["value"])
            kind_raw = (rec["kind"] or "").strip()
            name = (rec["name"] or "").strip()
        except (KeyError, TypeError, ValueError) as exc:
            raise ReplayError(f"{where}:{line}: bad row ({exc})") from exc
        if kind_raw not in KIND_ALIASES:
            raise ReplayError(
                f"{where}:{line}: unknown kind {kind_raw!r} "
                f"(one of {', '.join(KIND_ALIASES)})"
            )
        if not (math.isfinite(t) and math.isfinite(value)):
            raise ReplayError(f"{where}:{line}: non-finite value")
        yield t, KIND_ALIASES[kind_raw], name, value


class ReplaySource:
    """Interpolated access to a time-sorted record stream."""

    def __init__(self, rows: Iterator[Row], interpolation: str = "linear") -> None:
        """Wrap a row iterator (consumed lazily)."""
        self._rows = rows
        self._mode = interpolation
        self._series: dict[tuple[str, str], tuple[list[float], list[float]]] = {}
        self._last_t = -math.inf
        self._done = False

    @classmethod
    def from_lines(
        cls,
        lines: Iterable[str],
        *,
        time_unit: str = "s",
        interpolation: str = "linear",
        where: str = "<stream>",
    ) -> ReplaySource:
        """Source over CSV text lines (header first)."""
        reader = csv.DictReader(iter(lines))
        time_col = "time_s" if time_unit == "s" else "minute"
        scale = 1.0 if time_unit == "s" else 60.0
        return cls(_rows_from_dicts(reader, time_col, scale, where), interpolation)

    @classmethod
    def from_path(
        cls, path: str | Path, *, time_unit: str = "s", interpolation: str = "linear"
    ) -> ReplaySource:
        """Source over a CSV (plain / .gz / .zst) or Parquet file."""
        # A named x.csv that is not there resolves to x.csv.zst / .gz (the
        # committed form of a CSV >= 4 KiB, docs/input-data.md).
        path = resolve_csv_path(path)
        if not path.exists():
            raise ReplayError(f"{path}: no such replay file")
        if path.suffix == ".parquet":
            import pyarrow.parquet as pq

            recs = [
                {k: str(v) for k, v in rec.items()}
                for rec in pq.read_table(path).to_pylist()
            ]
            time_col = "time_s" if time_unit == "s" else "minute"
            scale = 1.0 if time_unit == "s" else 60.0
            return cls(
                _rows_from_dicts(recs, time_col, scale, str(path)), interpolation
            )

        def lines() -> Iterator[str]:
            with open_csv_text(path) as fh:
                yield from fh

        return cls.from_lines(
            lines(), time_unit=time_unit, interpolation=interpolation, where=str(path)
        )

    def _read_until(self, key: tuple[str, str], t: float) -> None:
        """Read rows until ``key`` has a point after ``t`` (or EOF)."""
        while not self._done:
            series = self._series.get(key)
            if series is not None and series[0][-1] > t:
                return
            row = next(self._rows, None)
            if row is None:
                self._done = True
                return
            rt, kind, name, value = row
            if rt < self._last_t:
                raise ReplayError(f"replay not time-sorted at t = {rt:g} s")
            self._last_t = rt
            times, values = self._series.setdefault((kind, name), ([], []))
            if times and times[-1] == rt:
                values[-1] = value
            else:
                times.append(rt)
                values.append(value)

    def value(self, kind: str, name: str, t: float) -> float:
        """Recorded value of ``(kind, name)`` at ``t``."""
        key = (kind, name)
        self._read_until(key, t)
        series = self._series.get(key)
        if series is None:
            raise ReplayError(f"replay has no {kind} series {name!r}")
        times, values = series
        # Keep two points before t: enough for the interpolation, bounded memory.
        k = max(0, len(times) - 1)
        while k > 0 and times[k] > t:
            k -= 1
        if k > 1:
            del times[: k - 1]
            del values[: k - 1]
        return interpolate(times, values, t, self._mode)


def write_replay_csv(path: str | Path, rows: Iterable[Row]) -> Path:
    """Write records as a replay CSV (``time_s,kind,name,value``)."""
    path = Path(path)
    with path.open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["time_s", "kind", "name", "value"])
        for t, kind, name, value in rows:
            w.writerow([f"{t:g}", kind, name, f"{value:.6g}"])
    return path
