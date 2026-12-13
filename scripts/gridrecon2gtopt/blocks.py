# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Representative blocks of a year of hourly series.

The hours of the year are grouped by k-means on their (scaled) values;
each group becomes one block whose duration is its number of hours and
whose values are the group means, so the energy of every series is
kept.  The extreme hours that set the sizing of the network (the peak
of each ``extremes`` column and the minimum of the first one) are kept
as one-hour blocks of their own.

:func:`chronological_blocks` keeps the time order instead: consecutive
segments of hours (so a storage level carries from one block to the
next), with the extreme hours as one-hour blocks at their place in
time.  :func:`period_blocks` builds either kind per period (e.g. per
month, one stage each).

Input: a DataFrame with one row per hour and one column per series
(``demand`` as a fraction of its peak, availability factors in [0, 1]).
Output: one row per block with ``block``, ``hours`` and the same columns.
"""

from __future__ import annotations

import heapq
from collections.abc import Sequence
from typing import Any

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


def chronological_blocks(
    hourly: pd.DataFrame,
    k: int = 20,
    *,
    extremes: Sequence[str] = ("demand",),
    features: Sequence[str] | None = None,
) -> pd.DataFrame:
    """``k`` consecutive segments plus one-hour extreme blocks, in time order.

    Adjacent hours are merged greedily by the Ward criterion (the merge
    that least increases the within-segment variance of the scaled
    ``features``), the chronological time-period clustering of Pineda and
    Morales (IEEE Trans. Power Syst. 33(6), 2018,
    doi:10.1109/TPWRS.2018.2842093).  The peak hour of each ``extremes``
    column and the minimum hour of the first one stay one-hour blocks at
    their place in time and are never merged, so a storage level can be
    carried from block to block.  Each segment's values are the means of
    its hours (energy kept); ``start`` is the 0-based index of its first
    hour.
    """
    cols = list(hourly.columns)
    feats = list(features) if features is not None else cols
    data = hourly.to_numpy(dtype=float)
    n = len(hourly)
    keep: dict[int, str] = {}
    for c in extremes:
        keep.setdefault(int(np.argmax(hourly[c].to_numpy())), f"max_{c}")
    keep.setdefault(
        int(np.argmin(hourly[extremes[0]].to_numpy())), f"min_{extremes[0]}"
    )
    x = hourly[feats].to_numpy(dtype=float)
    scale = x.std(axis=0)
    scale[scale == 0.0] = 1.0
    x = x / scale
    runs = sum(1 for i in range(n) if i not in keep and (i == 0 or i - 1 in keep))
    if k < runs:
        raise ValueError(f"k = {k} is below the {runs} runs between the extremes")
    # segment state: start, size, feature sum; a doubly linked list over
    # segment heads with lazy deletion in the heap
    size = np.ones(n)
    total = x.copy()
    nxt = list(range(1, n + 1))
    prv = list(range(-1, n - 1))
    alive = np.ones(n, dtype=bool)
    version = np.zeros(n, dtype=np.int64)

    def cost(a: int, b: int) -> float:
        d = total[a] / size[a] - total[b] / size[b]
        return float(size[a] * size[b] / (size[a] + size[b]) * (d @ d))

    def mergeable(a: int, b: int) -> bool:
        return b < n and a not in keep and b not in keep

    heap: list[tuple[float, int, int, int, int]] = []
    for i in range(n - 1):
        if mergeable(i, i + 1):
            heap.append((cost(i, i + 1), i, i + 1, 0, 0))
    heapq.heapify(heap)
    segments = n - len(keep)
    while segments > k and heap:
        _, a, b, va, vb = heapq.heappop(heap)
        if not (alive[a] and alive[b]) or version[a] != va or version[b] != vb:
            continue
        # merge b into a
        size[a] += size[b]
        total[a] += total[b]
        alive[b] = False
        version[a] += 1
        nxt[a] = nxt[b]
        if nxt[b] < n:
            prv[nxt[b]] = a
        segments -= 1
        p, q = prv[a], nxt[a]
        if p >= 0 and mergeable(p, a):
            heapq.heappush(heap, (cost(p, a), p, a, int(version[p]), int(version[a])))
        if q < n and mergeable(a, q):
            heapq.heappush(heap, (cost(a, q), a, q, int(version[a]), int(version[q])))
    rows: list[dict[str, Any]] = []
    i = 0
    while i < n:
        j = nxt[i]
        m = data[i:j].mean(axis=0)
        name = f"b{len(rows) + 1:02d}"
        if i in keep:
            name += f"_{keep[i]}"
        rows.append(
            {"block": name, "start": i, "hours": float(j - i), **dict(zip(cols, m))}
        )
        i = j
    return pd.DataFrame(rows)


def period_blocks(
    hourly: pd.DataFrame,
    periods: Sequence[Any],
    k: int = 20,
    *,
    method: str = "kmeans",
    extremes: Sequence[str] = ("demand",),
    features: Sequence[str] | None = None,
    seed: int = 1,
) -> pd.DataFrame:
    """Blocks of each period (e.g. the month of each hour), one stage each.

    ``periods`` labels every hour; the hours of one label must be
    consecutive.  Each period gets its own ``k`` blocks plus its own
    extreme hours (``method`` = ``"kmeans"``: :func:`representative_blocks`,
    ``"chrono"``: :func:`chronological_blocks`).  Output: the blocks of
    period 1, then period 2, ... with a ``stage`` column (1-based) and
    block names prefixed ``s<stage>_``.
    """
    if method not in ("kmeans", "chrono"):
        raise ValueError(f"unknown block method {method!r}")
    lab = pd.Series(list(periods))
    if len(lab) != len(hourly):
        raise ValueError("periods: one label per hour")
    change = (lab != lab.shift()).to_numpy()
    if lab[change].duplicated().any():
        raise ValueError("periods: the hours of a period must be consecutive")
    starts = list(np.flatnonzero(change)) + [len(lab)]
    out = []
    for st, (a, b) in enumerate(zip(starts[:-1], starts[1:]), start=1):
        part = hourly.iloc[a:b].reset_index(drop=True)
        if method == "kmeans":
            if features is not None:
                raise ValueError("features: only with method 'chrono'")
            bt = representative_blocks(part, k, extremes=extremes, seed=seed)
        else:
            bt = chronological_blocks(part, k, extremes=extremes, features=features)
            bt["start"] += a
        bt.insert(0, "stage", st)
        bt["block"] = [f"s{st:02d}_{n}" for n in bt["block"]]
        out.append(bt)
    return pd.concat(out, ignore_index=True)
