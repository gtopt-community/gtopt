# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Resample the base (PLP) schedules onto the new stage / block layout.

Rules (documented in docs/scripts/gtopt_daily.md):

* **block-indexed** tables (``stage``, ``block`` columns): the value of a
  new block is the hour-weighted mean of the base values of the hours it
  covers (exact for a 1-hour block: the base value of that hour).  Rate
  quantities (MW, $/MWh, m3/s) keep their meaning.  Integer-typed values
  (e.g. ``Line/active``) are rounded back to integers.
* **stage-indexed** tables (``stage``, no ``block``): the value of a new
  stage is the base value of the base stage that contains its *last*
  hour (end-of-stage storage bounds).  In the ``months`` layout only the
  storage classes (:data:`STAGE_END_CLASSES`) keep that rule; the others
  (costs, line status) take the hour-weighted mean of the base stages.
* tables without a ``stage`` column are copied unchanged.
* **deterministic stages** (phase 0): rows of scenario-indexed tables in
  those stages are replaced by the probability-weighted scenario mean,
  identical in every scenario, so that every scene solves the same
  phase 0 (design doc section 4.4).
"""

from __future__ import annotations

from collections.abc import Iterable, Mapping
from typing import Any
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.dataframe import int32_table

from gtopt_daily.base import BaseCase
from gtopt_daily.calendar import MODE_MONTHS, Layout

_INDEX_COLS = ("scenario", "stage", "block")

#: Classes whose per-stage values are bounds at the end of the stage.
STAGE_END_CLASSES = frozenset({"Battery", "Reservoir", "VolumeRight"})


@dataclass
class Resampler:
    """Precomputed base -> new block weights for one (base, layout)."""

    n_base_blocks: int
    #: hour counts, shape (n_base_blocks, n_new_blocks)
    weights: np.ndarray
    #: new block index -> new stage index
    new_block_stage: np.ndarray
    #: new stage index -> base stage index (stage of the last hour)
    stage_source: np.ndarray
    base_block_uids: np.ndarray
    base_stage_uids: np.ndarray
    deterministic_stage_uids: frozenset[int] = field(default_factory=frozenset)
    #: hour counts, shape (n_base_stages, n_new_stages): per-stage values
    #: other than storage bounds are hour-weighted means (``months``
    #: layout); None = every per-stage value is the last hour's
    stage_weights: np.ndarray | None = None

    @property
    def n_new_blocks(self) -> int:
        """Number of blocks of the new layout."""
        return int(self.weights.shape[1])


def make_resampler(
    base: BaseCase, layout: Layout, deterministic_phases: Iterable[int] = (0,)
) -> Resampler:
    """Hour-count weights from every base block to every new block."""
    hour_block = base.hour_block
    n_base = len(base.simulation["block_array"])
    blocks = [b for st in layout.stages for b in st.blocks]
    weights = np.zeros((n_base, len(blocks)))
    new_block_stage = np.empty(len(blocks), dtype=np.int64)
    j = 0
    for s_idx, st in enumerate(layout.stages):
        for b in st.blocks:
            np.add.at(weights[:, j], hour_block[list(b)], 1.0)
            new_block_stage[j] = s_idx
            j += 1
    stage_source = np.array(
        [int(base.hour_stage[st.last_hour]) for st in layout.stages], dtype=np.int64
    )
    det = set(deterministic_phases)
    det_uids = frozenset(
        s_idx + 1 for s_idx, st in enumerate(layout.stages) if st.phase in det
    )
    stage_weights = None
    if layout.mode == MODE_MONTHS:
        stage_weights = np.zeros((len(base.stage_uids()), len(layout.stages)))
        for s_idx, st in enumerate(layout.stages):
            for b in st.blocks:
                np.add.at(stage_weights[:, s_idx], base.hour_stage[list(b)], 1.0)
    return Resampler(
        n_base_blocks=n_base,
        weights=weights,
        new_block_stage=new_block_stage,
        stage_source=stage_source,
        base_block_uids=np.array(base.block_uids(), dtype=np.int64),
        base_stage_uids=np.array(base.stage_uids(), dtype=np.int64),
        deterministic_stage_uids=det_uids,
        stage_weights=stage_weights,
    )


def _resample_blocks(df: pd.DataFrame, rs: Resampler) -> pd.DataFrame:
    keys = [c for c in df.columns if c not in ("stage", "block", "value")]
    uid_pos = {int(u): i for i, u in enumerate(rs.base_block_uids)}
    bidx = df["block"].map(uid_pos)
    if bidx.isna().any():
        bad = sorted(df.loc[bidx.isna(), "block"].unique().tolist())[:5]
        raise ValueError(f"unknown block uids {bad}")
    df = df.assign(_b=bidx.astype(np.int64))
    if keys:
        grouped = df.groupby(keys, sort=True)
        key_frame = grouped.size().reset_index()[keys]
        key_id = grouped.ngroup().to_numpy()
    else:
        key_frame = pd.DataFrame(index=[0])
        key_id = np.zeros(len(df), dtype=np.int64)
    n_keys = len(key_frame)
    vals = np.zeros((n_keys, rs.n_base_blocks))
    mask = np.zeros((n_keys, rs.n_base_blocks))
    vals[key_id, df["_b"].to_numpy()] = df["value"].to_numpy(dtype=float)
    mask[key_id, df["_b"].to_numpy()] = 1.0
    num = vals @ rs.weights
    den = mask @ rs.weights
    with np.errstate(invalid="ignore", divide="ignore"):
        new = np.where(den > 0, num / np.where(den > 0, den, 1.0), np.nan)
    k_idx, j_idx = np.nonzero(~np.isnan(new))
    out = key_frame.iloc[k_idx].reset_index(drop=True)
    out["stage"] = rs.new_block_stage[j_idx] + 1
    out["block"] = j_idx + 1
    out["value"] = new[k_idx, j_idx]
    return out


def _resample_stages(df: pd.DataFrame, rs: Resampler) -> pd.DataFrame:
    parts = []
    for s_new, s_base in enumerate(rs.stage_source):
        sel = df[df["stage"] == rs.base_stage_uids[s_base]]
        if sel.empty:
            continue
        parts.append(sel.assign(stage=s_new + 1))
    if not parts:
        return df.iloc[0:0].copy()
    return pd.concat(parts, ignore_index=True)


def _mean_stages(df: pd.DataFrame, rs: Resampler, weights: np.ndarray) -> pd.DataFrame:
    """Hour-weighted mean of the base stages that have a row."""
    keys = [c for c in df.columns if c not in ("stage", "value")]
    pos = {int(u): i for i, u in enumerate(rs.base_stage_uids)}
    row = df["stage"].map(pos).to_numpy(dtype=np.int64)
    parts = []
    for s_new in range(weights.shape[1]):
        w = weights[row, s_new]
        sel = df[w > 0].assign(_w=w[w > 0])
        sel["_wv"] = sel["value"].to_numpy(dtype=float) * sel["_w"]
        agg = sel.groupby(keys, sort=True)[["_wv", "_w"]].sum().reset_index()
        agg["value"] = agg["_wv"] / agg["_w"]
        parts.append(agg[keys + ["value"]].assign(stage=s_new + 1))
    return pd.concat(parts, ignore_index=True)


def _deterministic(
    df: pd.DataFrame, rs: Resampler, scenario_weights: Mapping[int, float]
) -> pd.DataFrame:
    if "scenario" not in df.columns or not rs.deterministic_stage_uids:
        return df
    det = df["stage"].isin(rs.deterministic_stage_uids)
    if not det.any():
        return df
    sub = df[det]
    keys = [c for c in sub.columns if c not in ("scenario", "value")]
    w = sub["scenario"].map(lambda s: scenario_weights.get(int(s), 0.0))
    if float(w.sum()) <= 0.0:
        w = pd.Series(1.0, index=sub.index)
    tmp = sub.assign(_wv=sub["value"] * w, _w=w)
    agg = tmp.groupby(keys, sort=False)[["_wv", "_w"]].sum().reset_index()
    agg["value"] = agg["_wv"] / agg["_w"]
    agg = agg.drop(columns=["_wv", "_w"])
    scen = pd.DataFrame({"scenario": sorted(sub["scenario"].unique())})
    mean = scen.merge(agg, how="cross")
    return pd.concat([df[~det], mean[df.columns]], ignore_index=True)


def resample_frame(
    df: pd.DataFrame,
    rs: Resampler,
    scenario_weights: Mapping[int, float] | None = None,
    cls: str | None = None,
) -> pd.DataFrame:
    """Resample one long-format schedule table of class *cls*."""
    if "stage" not in df.columns:
        return df
    if "value" not in df.columns:
        raise ValueError(
            "only the long layout (index columns + 'value') is supported; "
            f"got columns {list(df.columns)}"
        )
    is_int = pd.api.types.is_integer_dtype(df["value"])
    if "block" in df.columns:
        out = _resample_blocks(df, rs)
    elif rs.stage_weights is not None and cls not in STAGE_END_CLASSES:
        out = _mean_stages(df, rs, rs.stage_weights)
    else:
        out = _resample_stages(df, rs)
    out = _deterministic(out, rs, scenario_weights or {})
    if is_int:
        out["value"] = np.rint(out["value"]).astype(df["value"].dtype)
    front = [c for c in _INDEX_COLS if c in out.columns]
    rest = [c for c in out.columns if c not in front and c != "value"]
    out = out[front + rest + ["value"]]
    return out.sort_values(front + rest, kind="stable").reset_index(drop=True)


def resample_file(
    src: Path,
    dst: Path,
    rs: Resampler,
    scenario_weights: Mapping[int, float] | None = None,
) -> int:
    """Resample *src* parquet into *dst*; return the row count written."""
    table = pq.read_table(src)
    df = table.to_pandas()
    out = resample_frame(df, rs, scenario_weights, src.parent.name)
    schema = pa.Schema.from_pandas(out, preserve_index=False)
    # keep the source column types where the column survives
    fields = []
    for f in schema:
        idx = table.schema.get_field_index(f.name)
        fields.append(table.schema.field(idx) if idx >= 0 else f)
    dst.parent.mkdir(parents=True, exist_ok=True)
    # Integer columns as int32 (gtopt file policy), whatever the source had.
    pq.write_table(
        int32_table(
            pa.Table.from_pandas(out, schema=pa.schema(fields), preserve_index=False)
        ),
        dst,
        compression="zstd",
    )
    return len(out)


def _is_num(x: Any) -> bool:
    return isinstance(x, (int, float)) and not isinstance(x, bool)


def resample_inline(value: Any, rs: Resampler, base: BaseCase) -> Any | None:
    """Resample an inline per-stage / ``[stage][block]`` list of the base.

    A list with one number per base stage becomes one number per new stage
    (the value of the stage holding the new stage's last hour); a list of
    per-stage block lists (``[stage][block]``, the PLP layout) becomes the
    hour-weighted mean on every new block, ``[new stage][block]``.  Any
    other value returns None (left as is).
    """
    stages = base.simulation["stage_array"]
    n_st = len(stages)
    if not isinstance(value, list) or len(value) != n_st:
        return None
    if all(_is_num(v) for v in value):
        return [float(value[int(s)]) for s in rs.stage_source]
    if not all(
        isinstance(row, list)
        and len(row) == int(st["count_block"])
        and all(_is_num(v) for v in row)
        for row, st in zip(value, stages, strict=True)
    ):
        return None
    rows = []
    for row, st in zip(value, stages, strict=True):
        first = int(st["first_block"])
        for k, v in enumerate(row):
            rows.append((int(st["uid"]), int(rs.base_block_uids[first + k]), float(v)))
    df = pd.DataFrame(rows, columns=["stage", "block", "value"])
    out = _resample_blocks(df, rs)
    n_new = int(rs.new_block_stage.max()) + 1 if rs.n_new_blocks else 0
    res: list[list[float]] = [[] for _ in range(n_new)]
    for stg, v in zip(out["stage"].to_numpy(), out["value"].to_numpy(), strict=True):
        res[int(stg) - 1].append(float(v))
    return res


def resample_inline_system(
    system: dict[str, Any], rs: Resampler, base: BaseCase
) -> list[str]:
    """Resample every inline stage / block schedule of *system* in place."""
    done: list[str] = []
    for arr_name, arr in system.items():
        if not isinstance(arr, list):
            continue
        for e in arr:
            if not isinstance(e, dict):
                continue
            for k, v in list(e.items()):
                new = resample_inline(v, rs, base)
                if new is not None:
                    e[k] = new
                    done.append(f"{arr_name}:{e.get('name')}.{k}")
    return done
