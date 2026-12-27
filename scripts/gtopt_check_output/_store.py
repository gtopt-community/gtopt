# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""One reader of the output streams, shared by every check of a run.

The checks need the same few streams again and again (the bus prices
alone are used by nine of them).  :class:`StreamStore` opens and reads
each stream ONCE per output set:

* **in memory** (the usual case): when the large streams together have at
  most :data:`MAX_CELLS` cells, every stream is read whole, as one table.
  A check then does one vectorised pass over the output set instead of
  one pass per (scene, phase) partition file;
* **partition by partition** (very large output sets, or an old layout
  without the ``scenario`` / ``stage`` / ``block`` columns): only the
  open dataset handle is shared, and the checks read one partition at a
  time as before, with bounded memory.

The store hangs on the active :class:`._sealed.SealedContext` for one
:func:`._checks.run_all_checks` call.  Each check that asks for a stream
gets the sealed-output records (decrypted, unavailable, omitted) of that
stream attributed to it, also when the stream was read for another check:
the redaction and the SKIPPED lines do not depend on who read it first.
"""

from __future__ import annotations

import threading
from collections.abc import Callable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa

from . import _sealed

#: Cells (rows x value columns) of the large streams up to which an
#: output set is read whole.  About 40 bytes per cell in the worst case.
MAX_CELLS = 60_000_000
#: Streams whose size decides between the two ways of reading.
LARGE_STREAMS = (
    "Bus/balance_dual",
    "Generator/generation_sol",
    "Line/flow_sol",
    "Line/loss_sol",
    "Battery/finp_sol",
    "Battery/fout_sol",
)
TIME_COLUMNS = ("scenario", "stage", "block")


def canonical_frame(table: pa.Table) -> pd.DataFrame | None:
    """Long ``(scenario, stage, block, uid, value)`` frame of *table* in
    either layout, integer keys, one row per key (the last one wins).
    Missing time columns become 1; ``None`` without a value column."""
    names = table.column_names
    tcols = [c for c in TIME_COLUMNS if c in names]
    if "uid" in names and "value" in names:
        frame = table.select([*tcols, "uid", "value"]).to_pandas()
    else:
        ucols = [n for n in names if n.startswith("uid:")]
        if not ucols:
            return None
        frame = (
            table.select([*tcols, *ucols])
            .to_pandas()
            .melt(id_vars=tcols, var_name="uid", value_name="value")
        )
        frame["uid"] = frame["uid"].str.split(":", n=1).str[1]
    frame["uid"] = pd.to_numeric(frame["uid"], errors="coerce")
    if frame["uid"].isna().any():
        frame = frame.dropna(subset=["uid"])
    out = pd.DataFrame(index=frame.index)
    for col in TIME_COLUMNS:
        out[col] = (
            pd.to_numeric(frame[col], errors="coerce").fillna(1).astype("int64")
            if col in frame.columns
            else np.int64(1)
        )
    out["uid"] = frame["uid"].astype("int64")
    out["value"] = pd.to_numeric(frame["value"], errors="coerce").fillna(0.0)
    out["value"] = out["value"].astype("float64")
    dup = out.duplicated(subset=[*TIME_COLUMNS, "uid"], keep="last")
    return out[~dup] if dup.any() else out


class MemStream(_sealed.MemDataset):
    """A whole stream in memory: one fragment, and its canonical frame."""

    def __init__(self, table: pa.Table) -> None:
        super().__init__([("", table.combine_chunks(), {})])
        self._frame: pd.DataFrame | None = None
        self._has_frame = False
        self._lock = threading.Lock()

    def frame(self) -> pd.DataFrame | None:
        """:func:`canonical_frame` of the stream, built once.  Read only:
        callers filter or copy it."""
        with self._lock:
            if not self._has_frame:
                self._frame = canonical_frame(self.get_fragments()[0].to_table())
                self._has_frame = True
            return self._frame


@dataclass
class _Entry:
    dataset: Any
    #: Sealed-output records made while the stream was opened.
    records: _sealed.SealedContext


@dataclass
class StreamStore:
    """The streams of one output directory (module doc).  Thread safe."""

    results_dir: Path
    opener: Callable[[Path, str], Any]
    #: The run's :class:`._resolve.CaseFields` (set by ``run_all_checks``).
    fields: Any = None
    entries: dict[str, _Entry] = field(default_factory=dict)
    _handles: dict[str, Any] = field(default_factory=dict)
    _whole: bool | None = None
    _lock: threading.Lock = field(default_factory=threading.Lock)
    _stem_locks: dict[str, threading.Lock] = field(default_factory=dict)

    def whole(self) -> bool:
        """True when this output set is read whole (decided once)."""
        with self._lock:
            if self._whole is None:
                self._whole = self._fits()
            return self._whole

    def _fits(self) -> bool:
        cells = 0
        for stem in LARGE_STREAMS:
            if _sealed.stream_present(self.results_dir, stem):
                continue  # decrypted in memory anyway
            dataset = self.opener(self.results_dir, stem)
            self._handles[stem] = dataset
            if dataset is None:
                continue
            names = dataset.schema.names
            if any(c not in names for c in TIME_COLUMNS):
                return False
            width = sum(n.startswith("uid:") for n in names) or 1
            cells += dataset.count_rows() * width
            if cells > MAX_CELLS:
                return False
        return True

    def open(self, stem: str) -> Any:
        """The dataset of *stem* (``None`` when absent or unreadable),
        read on the first call; its sealed-output records are added to
        the caller's context on every call."""
        whole = self.whole()
        with self._lock:
            lock = self._stem_locks.setdefault(stem, threading.Lock())
        with lock:
            entry = self.entries.get(stem)
            if entry is None:
                entry = self.entries[stem] = self._read(stem, whole)
        ctx = _sealed.current()
        for name, missing in entry.records.unavailable.items():
            ctx.note_unavailable(name, missing.reason, missing.files)
        for stems in entry.records.decrypted.values():
            for name in stems:
                ctx.note_decrypted(name)
        return entry.dataset

    def _read(self, stem: str, whole: bool) -> _Entry:
        records = _sealed.current().child("")
        with _sealed.using(records):
            dataset = self._handles.pop(stem, None)
            if dataset is None:
                dataset = self.opener(self.results_dir, stem)
            if dataset is not None and whole:
                dataset = MemStream(dataset.to_table())
        return _Entry(dataset, records)


#: Bits below the scenario in a :func:`time_key`.
SCENARIO_SHIFT = 40


def time_key(frame: pd.DataFrame) -> np.ndarray:
    """One integer per ``(scenario, stage, block)`` row of *frame*."""
    return (
        (frame["scenario"].to_numpy(np.int64) << SCENARIO_SHIFT)
        | (frame["stage"].to_numpy(np.int64) << 24)
        | frame["block"].to_numpy(np.int64)
    )


def block_of_key(keys: np.ndarray) -> np.ndarray:
    """The block uid of :func:`time_key` values."""
    return keys & ((1 << 24) - 1)
