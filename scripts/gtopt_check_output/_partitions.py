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

from collections.abc import Iterator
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
    datasets: dict[str, Any], streams: StreamSpec, driver: str
) -> Iterator[dict[str, pd.DataFrame | None]]:
    """Per partition of *driver*: ``{alias: long frame or None}``."""
    driver_ds = datasets.get(driver)
    if driver_ds is None:
        return
    groups = {
        alias: _group_fragments(ds) if ds is not None else {}
        for alias, ds in datasets.items()
    }
    for key in groups[driver]:
        frames: dict[str, pd.DataFrame | None] = {}
        for alias, (_, uids) in streams.items():
            frags = groups[alias].get(key)
            ds = datasets[alias]
            frames[alias] = (
                _read_long(ds, frags, uids) if ds is not None and frags else None
            )
        yield frames
