# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Join several output streams one (scene, phase) partition at a time.

The negative-price checks need two or more streams of the same time cell
side by side (a bus dual and a generation, a flow and a loss).  This
helper opens every stream lazily (:func:`._reader.open_dataset`: every
layout, sealed streams included), groups the fragments by partition key
and yields, per partition of the *driver* stream, one long
``(scenario, stage, block, uid, value)`` frame per stream (``None`` when
that stream has no such partition).  At most one partition of each stream
is in memory at a time.
"""

from __future__ import annotations

from collections.abc import Callable, Iterator
from pathlib import Path
from typing import Any

import pandas as pd

from ._loss_exposure import _group_fragments, _read_long
from ._reader import open_dataset

#: ``{alias: (stem, uids or None)}`` of the streams to read.
StreamSpec = dict[str, tuple[str, set[int] | None]]


def open_streams(results_dir: Path, streams: StreamSpec) -> dict[str, Any]:
    """``{alias: dataset or None}`` of *streams* (no data read)."""
    return {
        alias: open_dataset(results_dir, stem) for alias, (stem, _) in streams.items()
    }


def iter_partitions(
    datasets: dict[str, Any],
    streams: StreamSpec,
    driver: str,
    wanted: Callable[[pd.DataFrame], bool] | None = None,
) -> Iterator[dict[str, pd.DataFrame | None]]:
    """Per partition of *driver*: ``{alias: long frame or None}``.  With
    *wanted*, only the partitions whose *driver* frame it accepts: the
    other streams of the rest are not read."""
    driver_ds = datasets.get(driver)
    if driver_ds is None:
        return
    groups = {
        alias: _group_fragments(ds) if ds is not None else {}
        for alias, ds in datasets.items()
    }

    def _read(alias: str, key: str) -> pd.DataFrame | None:
        frags = groups[alias].get(key)
        return _read_long(datasets[alias], frags, streams[alias][1]) if frags else None

    for key in groups[driver]:
        first = _read(driver, key)
        if wanted is not None and (first is None or not wanted(first)):
            continue
        yield {
            alias: first if alias == driver else _read(alias, key) for alias in streams
        }
