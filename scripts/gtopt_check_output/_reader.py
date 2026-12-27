# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read gtopt output and input files into pandas DataFrames."""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Any, Iterator, Mapping, cast

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.compute as pc
import pyarrow.dataset as pads

from gtopt_shared import output_reader

from gtopt_shared.case_files import load_case_planning

from . import _sealed
from ._store import SCENARIO_SHIFT, block_of_key

log = logging.getLogger(__name__)


def read_table(directory: Path, stem: str) -> pd.DataFrame | None:
    """Read a parquet or CSV table from *directory*/*stem*.{ext}.

    Handles three layouts transparently:

    * Legacy single file: ``{stem}.{ext}``.
    * Hive-partitioned parquet directory ``{stem}.parquet/`` in either
      ``output_partition`` (``scene=<N>/phase=<M>/part.parquet`` or
      ``scene=<N>/part.parquet`` with a ``phase`` column); ``scene`` and
      ``phase`` come back as int32 columns.
    * CSV shards ``{stem}_s<N>[_p<M>].{csv,csv.zst,csv.gz}``.

    All through :func:`gtopt_shared.output_reader.read_stream_pandas`.

    Parquet is preferred.  Returns ``None`` if nothing matches.  A
    sealed stream (``*.gtseal``) is decrypted in memory with the key of
    the active :mod:`._sealed` context, else recorded as SKIPPED and
    ``None`` is returned.

    .. warning::
       On wide hive-partitioned datasets (1000+ columns × thousands of
       rows × hundreds of partitions) this materialises the *entire*
       table into pandas.  For a typical gtopt 2-year run that's
       ~10 GB per stream — multiply by the half-dozen streams the
       check suite touches and you blow past 80 GB easily.  Use
       :func:`open_dataset` + the streaming helpers below
       (:func:`streaming_uid_sum`, :func:`streaming_uid_sum_per_col`,
       :func:`streaming_minmax_count_neg`) for those workloads.
       :func:`read_table` is fine for small per-element metadata
       tables (planning.json, solver_status.json, etc.).
    """
    sealed = _sealed.stream_files(directory, stem)
    if sealed is not None:
        mem = _sealed.open_sealed_stream(directory, stem, sealed)
        return None if mem is None else mem.to_table().to_pandas()
    try:
        return output_reader.read_stream_pandas(directory, stem)
    except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
        log.warning("failed to read %s: %s", stem, exc)
        return None


# ──────────────────────────────────────────────────────────────────────────
# Streaming readers for the wide per-(scene, phase) datasets.  None of these
# materialise the whole table in memory — they iterate the per-partition
# parquet files via pyarrow and aggregate column-wise.
# ──────────────────────────────────────────────────────────────────────────


def open_dataset(directory: Path, stem: str) -> pads.Dataset | None:
    """Open a parquet / CSV stream lazily.  Returns ``None`` if the
    stem is absent.  The returned :class:`pyarrow.dataset.Dataset` is
    the handle the streaming helpers iterate on — it does NOT load any
    data until :meth:`Dataset.scanner` or :meth:`to_batches` runs.

    Format precedence: parquet (hive-partitioned dir > single file) >
    per-(scene, phase) CSV shards.  Cases that set
    ``options.output_format = "csv"`` (e.g. the igtopt
    bat4b24 fixture) emit ``<stem>_s<scene>_p<phase>.csv`` instead of
    ``<stem>.parquet``; the check needs a CSV fallback so
    curtailment / fail / dual checks run regardless of the on-disk
    serialisation.

    Sealed streams (``*.gtseal``, confidential market mode) are decrypted
    in memory into a duck-typed :class:`._sealed.MemDataset` with the key
    of the active :mod:`._sealed` context; without a key (or when they
    cannot be opened) the stream is recorded as SKIPPED and ``None`` is
    returned -- never an error on ciphertext.

    While :func:`._checks.run_all_checks` runs, the stream comes from the
    shared :class:`._store.StreamStore`: read once for all the checks.
    """
    store = _sealed.current().store
    if store is not None and store.results_dir == directory:
        return cast("pads.Dataset | None", store.open(stem))
    return open_dataset_direct(directory, stem)


def open_dataset_direct(directory: Path, stem: str) -> pads.Dataset | None:
    """:func:`open_dataset` without the shared store."""
    sealed = _sealed.stream_files(directory, stem)
    if sealed is not None:
        return cast(pads.Dataset, _sealed.open_sealed_stream(directory, stem, sealed))
    dataset = _open_plain_dataset(directory, stem)
    if dataset is None:
        _sealed.note_missing(stem)
    return dataset


def _open_plain_dataset(directory: Path, stem: str) -> pads.Dataset | None:
    """:func:`open_dataset` of a plaintext stream: every layout
    (``per_phase`` / ``per_scene`` hive datasets, single files, CSV
    shards plain / ``.zst`` / ``.gz``) through
    :func:`gtopt_shared.output_reader.open_stream`."""
    return output_reader.open_stream(directory, stem)


def dataset_uid_cols(dataset: pads.Dataset) -> list[str]:
    """Return the ``uid:*`` column names from a dataset's schema (no data
    read)."""
    return [n for n in dataset.schema.names if n.startswith("uid:")]


def dataset_layout(dataset: pads.Dataset) -> str:
    """Sniff the on-disk schema of *dataset*.

    Returns ``"long"`` when the dataset uses the 6-column
    ``(scenario, stage, block, uid, value)`` layout introduced
    2026-05-19 to shrink wide hive-partition outputs (set by
    ``options.output_layout: "long"``).  Returns ``"wide"`` (the
    historical default) when the dataset has one ``uid:N`` column per
    element.  The sniff is purely schema-based — no rows are read.

    Cheap test (`"uid" in dataset.schema.names`) instead of
    ``dataset_uid_cols`` is intentional: a wide dataset always has at
    least one ``uid:N`` column but never a bare ``uid`` column, and a
    long dataset always has the bare ``uid`` column.
    """
    names = set(dataset.schema.names)
    if "uid" in names and "value" in names:
        return "long"
    return "wide"


def _scan_batches(dataset: pads.Dataset, columns: list[str] | None) -> Iterator:
    """Yield record batches; clamp to the columns we asked for so the
    scanner reads minimal data off disk."""
    if dataset is None:
        return
    scanner = dataset.scanner(columns=columns) if columns else dataset.scanner()
    yield from scanner.to_batches()


def map_ints(keys: Any, table: Mapping[int, float], default: float) -> np.ndarray:
    """``table.get(key, default)`` of an integer column (Arrow, NumPy or
    pandas; a null key reads as 0), one lookup per distinct key."""
    if isinstance(keys, (pa.Array, pa.ChunkedArray)):
        keys = (
            pc.fill_null(keys, 0).to_numpy(zero_copy_only=False)
            if isinstance(keys, pa.Array)
            else pc.fill_null(keys, 0).to_numpy()
        )
    uniq, inverse = np.unique(np.asarray(keys), return_inverse=True)
    values = np.array([table.get(int(k), default) for k in uniq], dtype=np.float64)
    return values[inverse] if values.size else np.zeros(0)


def _sum_by_uid(uids: Any, values: Any) -> dict[int, float]:
    """Sum of *values* per uid (null uids and sums are dropped)."""
    grouped = pa.table({"uid": uids, "v": values}).group_by("uid")
    total = grouped.aggregate([("v", "sum")])
    return {
        int(u): float(s)
        for u, s in zip(total["uid"].to_pylist(), total["v_sum"].to_pylist())
        if u is not None and s is not None
    }


def streaming_uid_sum(dataset: pads.Dataset | None) -> float:
    """Σ over every cell of every uid:* column, streaming per partition
    batch.  Used wherever the old code had ``_to_wide(df).sum().sum()``.

    Layout-aware: dispatches to a long-form aggregator
    (`scenario, stage, block, uid, value` schema) when the dataset was
    written with `output_layout: "long"`.  The wide-form aggregator
    iterates all `uid:N` columns; the long-form aggregator iterates the
    single `value` column.  Result is identical because the zero rows a
    sparse stream omits do not change a sum.
    """
    if dataset is None:
        return 0.0
    if dataset_layout(dataset) == "long":
        total = 0.0
        for batch in _scan_batches(dataset, ["value"]):
            s = pc.sum(batch["value"]).as_py()
            if s is not None:
                total += float(s)
        return total
    cols = dataset_uid_cols(dataset)
    if not cols:
        return 0.0
    total = 0.0
    for batch in _scan_batches(dataset, cols):
        for col in cols:
            s = pc.sum(batch[col]).as_py()
            if s is not None:
                total += float(s)
    return total


def streaming_uid_sum_per_col(
    dataset: pads.Dataset | None,
) -> dict[int, float]:
    """Σ per uid column, keyed by integer uid.  Streaming.

    Layout-aware: when the dataset is long-form, we group on the `uid`
    column using `pyarrow.compute.hash_aggregate`-style reduction
    (implemented here as a manual per-batch group-by because pyarrow's
    public group-by API requires `Table.group_by(...)` which materialises
    a full table).  When wide, we iterate `uid:N` columns.
    """
    if dataset is None:
        return {}
    if dataset_layout(dataset) == "long":
        out: dict[int, float] = {}
        for batch in _scan_batches(dataset, ["uid", "value"]):
            # Group-by via a single pyarrow table aggregation per batch.
            # Each batch is bounded by `scanner` (default 1 Mi rows) so
            # the per-batch table never blows memory.
            tbl = pa.table({"uid": batch["uid"], "value": batch["value"]})
            grouped = tbl.group_by("uid").aggregate([("value", "sum")])
            uids = grouped["uid"].to_pylist()
            sums = grouped["value_sum"].to_pylist()
            for u, s in zip(uids, sums):
                if u is None or s is None:
                    continue
                out[int(u)] = out.get(int(u), 0.0) + float(s)
        return out
    cols = dataset_uid_cols(dataset)
    out = {int(c.split(":")[1]): 0.0 for c in cols}
    for batch in _scan_batches(dataset, cols):
        for col in cols:
            s = pc.sum(batch[col]).as_py()
            if s is not None:
                out[int(col.split(":")[1])] += float(s)
    return out


def streaming_uid_stats(
    dataset: pads.Dataset | None,
) -> dict[str, float]:
    """Aggregate count / min / max / sum / mean / negative-count across
    every uid:* cell.  Mean is computed from sum / count to avoid
    needing a single-shot pyarrow ``mean`` over the whole table.

    Layout-aware.  `count` is the number of rows present in the file:
    every cell of a dense stream (duals always; `_sol` / `_cost` by
    default), only the non-zero ones of a sparse stream
    (`output_dense_continuous = false`), where `mean` is then the mean
    given non-zero.
    """
    if dataset is None:
        return {}
    if dataset_layout(dataset) == "long":
        n = 0
        total = 0.0
        mn = float("inf")
        mx = float("-inf")
        n_neg = 0
        for batch in _scan_batches(dataset, ["value"]):
            arr_clean = pc.drop_null(batch["value"])
            cnt = pc.count(arr_clean).as_py() or 0
            if cnt == 0:
                continue
            n += int(cnt)
            # ``arr_clean`` is non-empty and null-free here, so the
            # sums below are never ``None``.
            total += float(pc.sum(arr_clean).as_py())
            cur_min = pc.min(arr_clean).as_py()
            if cur_min is not None and cur_min < mn:
                mn = float(cur_min)
            cur_max = pc.max(arr_clean).as_py()
            if cur_max is not None and cur_max > mx:
                mx = float(cur_max)
            n_neg += int(pc.sum(pc.less(arr_clean, 0.0)).as_py())
        if n == 0:
            return {
                "count": 0,
                "sum": 0.0,
                "min": 0.0,
                "max": 0.0,
                "mean": 0.0,
                "n_neg": 0,
            }
        return {
            "count": n,
            "sum": total,
            "min": mn,
            "max": mx,
            "mean": total / n,
            "n_neg": n_neg,
        }
    cols = dataset_uid_cols(dataset)
    if not cols:
        return {}
    n = 0
    total = 0.0
    mn = float("inf")
    mx = float("-inf")
    n_neg = 0
    for batch in _scan_batches(dataset, cols):
        for col in cols:
            arr = batch[col]
            arr_clean = pc.drop_null(arr)
            cnt = pc.count(arr_clean).as_py() or 0
            if cnt == 0:
                continue
            n += int(cnt)
            # ``arr_clean`` is non-empty and null-free here, so the
            # sums below are never ``None``.
            total += float(pc.sum(arr_clean).as_py())
            cur_min = pc.min(arr_clean).as_py()
            if cur_min is not None and cur_min < mn:
                mn = float(cur_min)
            cur_max = pc.max(arr_clean).as_py()
            if cur_max is not None and cur_max > mx:
                mx = float(cur_max)
            n_neg += int(pc.sum(pc.less(arr_clean, 0.0)).as_py())
    if n == 0:
        return {"count": 0, "sum": 0.0, "min": 0.0, "max": 0.0, "mean": 0.0, "n_neg": 0}
    return {
        "count": n,
        "sum": total,
        "min": mn,
        "max": mx,
        "mean": total / n,
        "n_neg": n_neg,
    }


def streaming_sol_weighted_sum_per_uid(
    dataset: pads.Dataset | None,
    block_durations: dict[int, float],
) -> dict[int, float]:
    """Σ over (s,t,b) of  value(s,t,b,uid) × duration(b) — per uid.
    Returns ``{uid: total_energy_or_cost_for_that_uid}``.  Streaming.

    Layout-aware: long-form path computes `value × duration[block]`
    per row and then groups on `uid` (per-batch); wide-form path
    iterates `uid:N` columns.
    """
    if dataset is None:
        return {}
    if dataset_layout(dataset) == "long":
        out: dict[int, float] = {}
        for batch in _scan_batches(
            dataset, [*_weight_cols(dataset, block_durations), "uid", "value"]
        ):
            dur_arr = pa.array(row_weights(batch, block_durations))
            weighted = pc.multiply(batch["value"].cast("float64"), dur_arr)
            for uid, total in _sum_by_uid(batch["uid"], weighted).items():
                out[uid] = out.get(uid, 0.0) + total
        return out
    cols = dataset_uid_cols(dataset)
    out = {int(c.split(":")[1]): 0.0 for c in cols}
    for batch in _scan_batches(
        dataset, [*cols, *_weight_cols(dataset, block_durations)]
    ):
        dur_arr = pa.array(row_weights(batch, block_durations))
        for col in cols:
            weighted = pc.multiply(batch[col].cast("float64"), dur_arr)
            s = pc.sum(weighted).as_py()
            if s is not None:
                out[int(col.split(":")[1])] += float(s)
    return out


def fragment_cell_key(fragment: object) -> str:
    """Key shared by the fragments of every stream that hold the same
    cells: the path under ``<stem>.parquet/`` (``scene=S/phase=P/...`` or,
    ``per_scene``, ``scene=S/part.parquet``), ``s<S>_p<P>`` / ``s<S>`` for
    CSV shards, ``""`` for an in-memory or single-file fragment."""
    path = str(getattr(fragment, "path", ""))
    idx = path.rfind(".parquet/")
    if idx >= 0:
        return path[idx + len(".parquet/") :]
    _, scene, phase = output_reader.split_shard(path)
    if scene is None:
        return ""
    return f"s{scene}" if phase is None else f"s{scene}_p{phase}"


def streaming_pairwise_weighted_sum(
    dataset_a: pads.Dataset | None,
    dataset_b: pads.Dataset | None,
    block_durations: dict[int, float],
) -> float:
    """Σ over (s,t,b,uid) of  a(s,t,b,uid) × b(s,t,b,uid) × duration(b).

    Used by `compute_cost_breakdown` to compute the generation cost as
    `srmc × generation × duration` without materialising either
    dataset as a wide pandas DataFrame.

    Both datasets must share the same hive partitioning + schema (which
    is the case by construction for `Generator/srmc_sol` and
    `Generator/generation_sol` — both are emitted from the same
    `STBIndexHolder` keyed on (scene, phase, stage, block, uid).
    We iterate (scene, phase) fragments in lockstep and assume the
    row ordering within each partition matches.  Per fragment we read
    only the uid columns + the block column, multiply elementwise, and
    sum.
    """
    if dataset_a is None or dataset_b is None:
        return 0.0

    # Long-form fast path: each row is `(scenario, stage, block, uid,
    # value)`.  Join on `(scenario, stage, block, uid)` per fragment
    # pair (both datasets share the hive partitioning, so paired
    # fragments cover the same scene/phase), then sum
    # `a.value × b.value × duration(block)`.
    layout_a = dataset_layout(dataset_a)
    layout_b = dataset_layout(dataset_b)
    if layout_a == "long" and layout_b == "long":
        map_a = {fragment_cell_key(f): f for f in dataset_a.get_fragments()}
        total = 0.0
        for frag_b in dataset_b.get_fragments():
            key = fragment_cell_key(frag_b)
            frag_a = map_a.get(key)
            if frag_a is None:
                continue
            tbl_a = frag_a.to_table(
                columns=["scenario", "stage", "block", "uid", "value"]
            )
            tbl_b = frag_b.to_table(
                columns=["scenario", "stage", "block", "uid", "value"]
            )
            if tbl_a.num_rows == 0 or tbl_b.num_rows == 0:
                continue
            # Inner-join on the composite key.  Use pandas for the
            # join — pyarrow's `Table.join` is also available but
            # requires Acero (not always present); pandas merge is
            # universally available and the per-partition fragment is
            # small (≤ a few million rows).
            df_a = tbl_a.to_pandas()
            df_b = tbl_b.to_pandas()
            merged = df_a.merge(
                df_b,
                on=["scenario", "stage", "block", "uid"],
                suffixes=("_a", "_b"),
                how="inner",
            )
            if merged.empty:
                continue
            dur = row_weights(merged, block_durations)
            total += float((merged["value_a"] * merged["value_b"] * dur).sum())
        return total

    cols_a = set(dataset_uid_cols(dataset_a))
    cols_b = set(dataset_uid_cols(dataset_b))
    shared = sorted(cols_a & cols_b)
    if not shared:
        return 0.0

    # Iterate fragments in matched order.  `Dataset.get_fragments()`
    # returns one fragment per hive partition file; key fragments by
    # the relative path under `<stem>.parquet/` (e.g.
    # `scene=12/phase=49/part.parquet`) so the two datasets line up
    # regardless of fragment enumeration order.
    map_a = {fragment_cell_key(f): f for f in dataset_a.get_fragments()}

    shared_set = set(shared)
    total = 0.0
    for frag_b in dataset_b.get_fragments():
        key = fragment_cell_key(frag_b)
        frag_a = map_a.get(key)
        if frag_a is None:
            continue
        # Each fragment carries its own physical schema: gtopt only
        # emits a uid:N column on a (scene, phase) when that uid has
        # data there.  Intersect the requested columns with both
        # fragments' actual schemas to avoid `ArrowInvalid: No match
        # for FieldRef.Name(uid:N)`.
        names_a = set(frag_a.physical_schema.names)
        names_b = set(frag_b.physical_schema.names)
        cols_here = sorted(shared_set & names_a & names_b)
        if not cols_here:
            continue
        columns_to_read = [*cols_here, *_weight_cols(dataset_b, block_durations)]
        tbl_a = frag_a.to_table(columns=columns_to_read)
        tbl_b = frag_b.to_table(columns=columns_to_read)
        # The block column is identical between the two tables (both
        # tables share the same prelude rows).
        dur_arr = pa.array(row_weights(tbl_b, block_durations))
        for col in cols_here:
            prod = pc.multiply(tbl_a[col].cast("float64"), tbl_b[col].cast("float64"))
            weighted = pc.multiply(prod, dur_arr)
            s = pc.sum(weighted).as_py()
            if s is not None:
                total += float(s)
    return total


def streaming_sol_weighted_sum(
    dataset: pads.Dataset | None,
    block_durations: dict[int, float],
    coef_per_uid: dict[int, float] | None = None,
    *,
    abs_value: bool = False,
) -> float:
    """Σ over (s,t,b,uid) of  value(s,t,b,uid) × duration(b) ×
    coef(uid).  If ``coef_per_uid`` is None, the per-uid coefficient
    is taken to be 1 (i.e. result = Σ value × duration(b)).

    When ``abs_value=True``, the per-row ``value`` is replaced by
    ``|value|`` before the weighted sum — required when the input is a
    SIGNED quantity (e.g. ``Line/flow_sol``) and the caller wants the
    magnitude-weighted total (e.g. transmission ``tcost × |flow| ×
    duration``).  Default ``False`` preserves the legacy
    sign-preserving behaviour used by every other caller.

    Streaming: never materialises the full table.  Used by the cost
    breakdown so we get the right physical answer without paying the
    pandas wide-DF memory cost.
    """
    if dataset is None:
        return 0.0
    if dataset_layout(dataset) == "long":
        total = 0.0
        for batch in _scan_batches(
            dataset, [*_weight_cols(dataset, block_durations), "uid", "value"]
        ):
            dur_arr = pa.array(row_weights(batch, block_durations))
            coef_arr = pa.array(
                np.ones(batch.num_rows)
                if coef_per_uid is None
                else map_ints(batch["uid"], coef_per_uid, 0.0)
            )
            value_arr = batch["value"].cast("float64")
            if abs_value:
                value_arr = pc.abs(value_arr)
            prod = pc.multiply(value_arr, dur_arr)
            weighted = pc.multiply(prod, coef_arr)
            s = pc.sum(weighted).as_py()
            if s is not None:
                total += float(s)
        return total
    cols = dataset_uid_cols(dataset)
    if not cols:
        return 0.0
    total = 0.0
    for batch in _scan_batches(
        dataset, [*cols, *_weight_cols(dataset, block_durations)]
    ):
        dur_arr = pa.array(row_weights(batch, block_durations))
        for col in cols:
            uid = int(col.split(":")[1])
            coef = 1.0 if coef_per_uid is None else coef_per_uid.get(uid, 0.0)
            if coef == 0.0:
                continue
            value_arr = batch[col].cast("float64")
            if abs_value:
                value_arr = pc.abs(value_arr)
            weighted = pc.multiply(value_arr, dur_arr)
            s = pc.sum(weighted).as_py()
            if s is not None:
                total += float(s) * coef
    return total


def streaming_sqr_weighted_sum_per_uid(
    dataset: pads.Dataset | None,
    block_durations: dict[int, float],
    coef_per_uid: dict[int, float],
) -> dict[int, float]:
    """Σ over (s,t,b) per uid of  value² × duration(b) × coef(uid).
    Streaming (peak memory ≈ one record batch); keeps the per-uid
    breakdown.  Used by ``check_transmission_losses`` to rank
    lines by their analytical loss contribution and to flag potential
    loss-arbitrage candidates (lines with much larger flow than the
    net transfer they accomplish).
    """
    out: dict[int, float] = {}
    if dataset is None:
        return out
    if dataset_layout(dataset) == "long":
        for batch in _scan_batches(
            dataset, [*_weight_cols(dataset, block_durations), "uid", "value"]
        ):
            dur_arr = pa.array(row_weights(batch, block_durations))
            value_arr = batch["value"].cast("float64")
            work = pc.multiply(pc.multiply(value_arr, value_arr), dur_arr)
            for uid, total in _sum_by_uid(batch["uid"], work).items():
                coef = coef_per_uid.get(uid, 0.0)
                if coef != 0.0:
                    out[uid] = out.get(uid, 0.0) + total * coef
        return out
    cols = dataset_uid_cols(dataset)
    if not cols:
        return out
    for batch in _scan_batches(
        dataset, [*cols, *_weight_cols(dataset, block_durations)]
    ):
        dur_arr = pa.array(row_weights(batch, block_durations))
        for col in cols:
            uid = int(col.split(":")[1])
            coef = coef_per_uid.get(uid, 0.0)
            if coef == 0.0:
                continue
            value_arr = batch[col].cast("float64")
            sqr = pc.multiply(value_arr, value_arr)
            weighted = pc.multiply(sqr, dur_arr)
            s = pc.sum(weighted).as_py()
            if s is not None:
                out[uid] = out.get(uid, 0.0) + float(s) * coef
    return out


def streaming_abs_weighted_sum_per_uid(
    dataset: pads.Dataset | None,
    block_durations: dict[int, float],
) -> dict[int, float]:
    """Σ over (s,t,b) per uid of  |value| × duration(b).
    Used by ``check_transmission_losses`` to compute per-line
    throughput (sum of absolute flow energy).  Combined with the
    per-line analytical loss energy this yields a loss / throughput
    ratio that flags loss-arbitrage candidates.
    """
    out: dict[int, float] = {}
    if dataset is None:
        return out
    if dataset_layout(dataset) == "long":
        for batch in _scan_batches(
            dataset, [*_weight_cols(dataset, block_durations), "uid", "value"]
        ):
            dur_arr = pa.array(row_weights(batch, block_durations))
            work = pc.multiply(pc.abs(batch["value"].cast("float64")), dur_arr)
            for uid, total in _sum_by_uid(batch["uid"], work).items():
                out[uid] = out.get(uid, 0.0) + total
        return out
    cols = dataset_uid_cols(dataset)
    if not cols:
        return out
    for batch in _scan_batches(
        dataset, [*cols, *_weight_cols(dataset, block_durations)]
    ):
        dur_arr = pa.array(row_weights(batch, block_durations))
        for col in cols:
            uid = int(col.split(":")[1])
            value_arr = batch[col].cast("float64")
            absv = pc.abs(value_arr)
            weighted = pc.multiply(absv, dur_arr)
            s = pc.sum(weighted).as_py()
            if s is not None:
                out[uid] = out.get(uid, 0.0) + float(s)
    return out


def load_planning(json_path: Path) -> dict:
    """Load a planning JSON file (with its ``system_files`` merged)."""
    return load_case_planning(json_path)


def get_block_durations(planning: dict) -> dict[int, float]:
    """Return {block_uid: duration_hours} from the planning dict."""
    blocks = planning.get("simulation", {}).get("block_array", [])
    result: dict[int, float] = {}
    for blk in blocks:
        uid = blk.get("uid", 0)
        dur = blk.get("duration", 1.0)
        result[uid] = dur
    return result


class BlockWeights(dict[int, float]):
    """Block durations [h] plus the scenario probabilities: a sum weighted
    with it is the EXPECTED value over the scenarios (the probabilities are
    normalised to 1), not the sum of all of them."""

    def __init__(self, planning: dict) -> None:
        super().__init__(get_block_durations(planning))
        rows = planning.get("simulation", {}).get("scenario_array", []) or []
        prob = {
            int(r.get("uid", i + 1)): float(r.get("probability_factor", 1.0) or 0.0)
            for i, r in enumerate(rows)
        }
        total = sum(prob.values())
        #: scenario uid -> probability; empty = one scenario, weight 1.
        self.prob = (
            {k: v / total for k, v in prob.items()} if len(prob) > 1 and total else {}
        )

    @property
    def note(self) -> str:
        """``", expected value over N scenarios"`` (``""`` for one)."""
        if not self.prob:
            return ""
        return f", expected value over {len(self.prob)} scenarios"


def row_weights(rows: Any, weights: Mapping[int, float]) -> np.ndarray:
    """Weight of each row of *rows* (a record batch or a frame): the hours
    of its block, times the probability of its scenario when *weights* is
    a :class:`BlockWeights`."""
    out = map_ints(rows["block"], weights, 1.0)
    prob = getattr(weights, "prob", None)
    names = rows.columns if isinstance(rows, pd.DataFrame) else rows.schema.names
    if prob and "scenario" in names:
        out = out * map_ints(rows["scenario"], prob, 0.0)
    return out


def energy_weights(keys: np.ndarray, weights: Mapping[int, float]) -> np.ndarray:
    """:func:`row_weights` of :func:`._store.time_key` values."""
    out = map_ints(block_of_key(keys), weights, 1.0)
    prob = getattr(weights, "prob", None)
    return out * map_ints(keys >> SCENARIO_SHIFT, prob, 0.0) if prob else out


def _weight_cols(dataset: Any, weights: Mapping[int, float]) -> list[str]:
    """Time columns :func:`row_weights` needs from *dataset*."""
    prob = getattr(weights, "prob", None)
    has = "scenario" in dataset.schema.names
    return ["scenario", "block"] if prob and has else ["block"]


def get_stage_durations(planning: dict) -> dict[int, float]:
    """Return {stage_uid: duration_hours}: the sum of the durations of
    the stage's blocks (``first_block`` / ``count_block`` into
    ``block_array``), else the stage's own ``duration`` field."""
    sim = planning.get("simulation", {})
    durations = [float(b.get("duration", 1.0)) for b in sim.get("block_array", [])]
    result: dict[int, float] = {}
    for st in sim.get("stage_array", []):
        uid = int(st.get("uid", 0))
        first = st.get("first_block")
        count = st.get("count_block")
        if first is not None and count is not None:
            result[uid] = sum(durations[int(first) : int(first) + int(count)])
        elif "duration" in st:
            result[uid] = float(st["duration"])
    return result


def streaming_stage_weighted_sum(
    dataset: pads.Dataset | None,
    stage_durations: dict[int, float],
    prob: Mapping[int, float] | None = None,
) -> float:
    """Σ over (s,t,uid) of  value(s,t,uid) × duration(t) for a STAGE-level
    stream (one row per stage, e.g. ``<Class>/capacost_sol``, an hourly
    cost rate that the LP charges over the whole stage).  Streaming;
    long and wide layouts.  Stages missing from ``stage_durations``
    weigh 0.  With *prob* (scenario probabilities) the sum is the
    expected value."""
    if dataset is None:
        return 0.0
    long_form = dataset_layout(dataset) == "long"
    cols = ["value"] if long_form else dataset_uid_cols(dataset)
    total = 0.0
    scen = ["scenario"] if prob and "scenario" in dataset.schema.names else []
    for batch in _scan_batches(dataset, [*cols, "stage", *scen]):
        weight = map_ints(batch["stage"], stage_durations, 0.0)
        if scen and prob:
            weight = weight * map_ints(batch["scenario"], prob, 0.0)
        dur = pa.array(weight)
        for col in cols:
            s = pc.sum(pc.multiply(batch[col].cast("float64"), dur)).as_py()
            if s is not None:
                total += float(s)
    return total


def get_generator_info(planning: dict) -> pd.DataFrame:
    """Return a DataFrame with generator uid, name, type, bus, pmax."""
    gens = planning.get("system", {}).get("generator_array", [])
    rows = []
    for g in gens:
        uid = g.get("uid", 0)
        name = g.get("name", f"uid:{uid}")
        gtype = g.get("type", "unknown")
        bus = g.get("bus", "")
        pmax = g.get("pmax", 0)
        if isinstance(pmax, (int, float)):
            pmax_val = float(pmax)
        else:
            pmax_val = 0.0  # file-referenced
        rows.append(
            {
                "uid": uid,
                "name": name,
                "type": gtype,
                "bus": bus,
                "pmax": pmax_val,
            }
        )
    return pd.DataFrame(rows)


def get_line_info(planning: dict) -> pd.DataFrame:
    """Return a DataFrame with line uid, name, bus_a, bus_b, tmax,
    resistance, voltage.  Resistance / voltage are used by
    ``check_transmission_losses`` to compute the analytical
    ``R · P² / V²`` loss estimate per line."""
    lines = planning.get("system", {}).get("line_array", [])
    rows = []
    for ln in lines:
        uid = ln.get("uid", 0)
        name = ln.get("name", f"uid:{uid}")
        bus_a = ln.get("bus_a", "")
        bus_b = ln.get("bus_b", "")
        tmax = ln.get("tmax_ab", ln.get("tmax", 0))
        if isinstance(tmax, (int, float)):
            tmax_val = float(tmax)
        else:
            tmax_val = 0.0
        resistance = ln.get("resistance", 0.0)
        voltage = ln.get("voltage", 0.0)
        rows.append(
            {
                "uid": uid,
                "name": name,
                "bus_a": bus_a,
                "bus_b": bus_b,
                "tmax": tmax_val,
                "resistance": (
                    float(resistance) if isinstance(resistance, (int, float)) else 0.0
                ),
                "voltage": (
                    float(voltage) if isinstance(voltage, (int, float)) else 0.0
                ),
            }
        )
    return pd.DataFrame(rows)


def get_generator_profile_info(planning: dict) -> pd.DataFrame:
    """Return a DataFrame with generator profile uid, name, generator uid."""
    profiles = planning.get("system", {}).get("generator_profile_array", [])
    gen_info = get_generator_info(planning)
    # Build name→uid mapping for generators
    gen_name_to_uid: dict[str, int] = {}
    for _, row in gen_info.iterrows():
        gen_name_to_uid[row["name"]] = int(row["uid"])

    rows = []
    for gp in profiles:
        uid = gp.get("uid", 0)
        name = gp.get("name", f"uid:{uid}")
        gen_ref = gp.get("generator", "")
        # generator can be a uid (int) or a name (str)
        if isinstance(gen_ref, int):
            gen_uid = gen_ref
        elif isinstance(gen_ref, str) and gen_ref.isdigit():
            gen_uid = int(gen_ref)
        else:
            gen_uid = gen_name_to_uid.get(str(gen_ref), -1)
        rows.append({"uid": uid, "name": name, "generator_uid": gen_uid})
    return pd.DataFrame(rows)
