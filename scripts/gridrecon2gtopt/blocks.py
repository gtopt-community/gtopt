# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Representative blocks of a year of hourly series.

The hours of the year are grouped by k-means on their (scaled) values;
each group becomes one block whose duration is its number of hours and
whose values are the group means, so the energy of every series is
kept.  The extreme hours that set the sizing of the network (the peak
of each ``extremes`` column and the minimum of the first one) are kept
as one-hour blocks of their own.

Input: a DataFrame with one row per hour and one column per series
(``demand`` as a fraction of its peak, availability factors in [0, 1]).
Output: one row per block with ``block``, ``hours`` and the same columns.
"""

from __future__ import annotations

from collections.abc import Sequence

import numpy as np
import pandas as pd
from scipy.cluster.vq import kmeans2


def representative_blocks(
    hourly: pd.DataFrame,
    k: int = 20,
    *,
    extremes: Sequence[str] = ("demand",),
    seed: int = 1,
) -> pd.DataFrame:
    """``k`` clustered blocks plus one-hour extreme blocks."""
    cols = list(hourly.columns)
    data = hourly.to_numpy(dtype=float)
    keep: dict[str, int] = {}
    for c in extremes:
        keep[f"max_{c}"] = int(np.argmax(hourly[c].to_numpy()))
    keep[f"min_{extremes[0]}"] = int(np.argmin(hourly[extremes[0]].to_numpy()))
    special = sorted(set(keep.values()))
    rest = np.setdiff1d(np.arange(len(hourly)), special)
    x = data[rest]
    scale = x.std(axis=0)
    scale[scale == 0.0] = 1.0
    _, label = kmeans2(x / scale, k, seed=seed, minit="++")
    rows = []
    for lab in range(k):
        m = label == lab
        if not m.any():
            continue
        rows.append({"hours": float(m.sum()), **dict(zip(cols, x[m].mean(axis=0)))})
    rows.sort(key=lambda r: -r[cols[0]])
    out = [{"block": f"b{i + 1:02d}", **r} for i, r in enumerate(rows)]
    seen: set[int] = set()
    for name, h in keep.items():
        if h in seen:
            continue
        seen.add(h)
        out.append({"block": name, "hours": 1.0, **dict(zip(cols, data[h]))})
    return pd.DataFrame(out)
