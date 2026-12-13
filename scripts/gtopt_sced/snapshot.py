# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Engine input: the system snapshot of one dispatch instant.

The dispatch engine (``ScedEngine`` / ``agc``) is stateless per call
apart from the warm-start basis and the carried binding state: every
call takes one :class:`Snapshot` (measurements, forecast corrections,
offers) and returns set points, regulation bands and prices.  Whoever
produces snapshots -- a recorded stream, the operation simulator, or a
future SCADA/EMS bridge -- implements :class:`SnapshotSource`; this
package ships only the file reader :class:`SnapshotStream` and opens no
network connection (internal sub-hourly dispatch analysis, §6.1).

Snapshot stream file: CSV (``.csv`` / ``.csv.gz``) in long form, one
value per row::

    minute,kind,name,value
    0,demand,d1,118.4        # served-load measurement / forecast [MW]
    0,gen_avail,solar1,35.0  # available output of a variable unit [MW]
    0,gen_mw,g1,80.2         # telemetered output [MW] -> initial power
    0,status,g1,0            # unit availability (0 = tripped / out)
    0,offer,g1,42.5          # energy offer for the window [$/MWh]
    0,ace,area1,-3.5         # area control error [MW], > 0 = over-generation

``minute`` counts from the upstream case origin (block 1 start).  One
snapshot is also a JSON object (:meth:`Snapshot.to_json`).
"""

from __future__ import annotations

import csv
import math
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Protocol

from gtopt_shared.committed_csv import open_csv_text

KINDS = ("demand", "gen_avail", "gen_mw", "status", "offer", "ace")


@dataclass(slots=True)
class Snapshot:
    """All measurements of one time stamp [min from the case origin]."""

    minute: float
    demand: dict[str, float] = field(default_factory=dict)
    gen_avail: dict[str, float] = field(default_factory=dict)
    gen_mw: dict[str, float] = field(default_factory=dict)
    status: dict[str, float] = field(default_factory=dict)
    offer: dict[str, float] = field(default_factory=dict)
    ace: dict[str, float] = field(default_factory=dict)

    def total_ace(self) -> float:
        """Sum of the area control errors [MW] (0 when none recorded)."""
        return float(sum(self.ace.values()))

    def to_json(self) -> dict[str, Any]:
        """The JSON object of the snapshot (schema in the design doc)."""
        out: dict[str, Any] = {"minute": self.minute}
        for kind in KINDS:
            values = getattr(self, kind)
            if values:
                out[kind] = dict(values)
        return out

    @classmethod
    def from_json(cls, data: dict[str, Any]) -> Snapshot:
        """Parse :meth:`to_json` output; unknown keys are an error."""
        unknown = set(data) - {"minute", *KINDS}
        if unknown:
            raise ValueError(f"snapshot: unknown keys {sorted(unknown)}")
        snap = cls(float(data["minute"]))
        for kind in KINDS:
            for name, value in (data.get(kind) or {}).items():
                val = float(value)
                if not math.isfinite(val):
                    raise ValueError(f"snapshot: non-finite {kind} {name}")
                getattr(snap, kind)[str(name)] = val
        return snap


class SnapshotSource(Protocol):
    """Anything that yields snapshots in time order."""

    def snapshots(self) -> Iterator[Snapshot]:
        """Yield the snapshots in increasing ``minute``."""

    def at(self, minute: float) -> Snapshot | None:
        """The snapshot stamped exactly ``minute`` (``None`` if absent)."""


class SnapshotStream:
    """Snapshots read from a long-form CSV file (file input only)."""

    def __init__(self, path: str | Path) -> None:
        """Read and index the whole file."""
        self.path = Path(path)
        self._by_minute: dict[float, Snapshot] = {}
        # Plain, .gz or .zst (a committed stream >= 4 KiB is .csv.zst; a
        # named x.csv that is not there resolves to x.csv.zst).
        with open_csv_text(self.path) as fh:
            reader = csv.DictReader(fh)
            missing = {"minute", "kind", "name", "value"} - set(reader.fieldnames or [])
            if missing:
                raise ValueError(f"{self.path}: missing columns {sorted(missing)}")
            for line, row in enumerate(reader, start=2):
                kind = (row["kind"] or "").strip()
                if kind not in KINDS:
                    raise ValueError(
                        f"{self.path}:{line}: unknown kind {kind!r} "
                        f"(one of {', '.join(KINDS)})"
                    )
                minute = float(row["minute"])
                value = float(row["value"])
                if not (math.isfinite(minute) and math.isfinite(value)):
                    raise ValueError(f"{self.path}:{line}: non-finite value")
                snap = self._by_minute.setdefault(minute, Snapshot(minute))
                getattr(snap, kind)[row["name"].strip()] = value

    def snapshots(self) -> Iterator[Snapshot]:
        """Yield the snapshots in increasing ``minute``."""
        for minute in sorted(self._by_minute):
            yield self._by_minute[minute]

    def at(self, minute: float) -> Snapshot | None:
        """The snapshot stamped exactly ``minute`` (``None`` if absent)."""
        return self._by_minute.get(float(minute))

    def minutes(self) -> list[float]:
        """All time stamps, sorted."""
        return sorted(self._by_minute)
