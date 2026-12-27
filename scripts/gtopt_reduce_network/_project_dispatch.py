# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Project dispatch parquets from the reduced solution back to the original
nodal grid.

The reduced run writes per-element results indexed by the *cluster* bus
or the *aggregated* line uid. To make those results comparable with the
original nodal model we walk the busmap and aggregator table and rewrite
the relevant uid columns. For per-unit dispatch (Generator output) the
projection is a no-op on the *value* — only the bus column changes. For
load (Demand) the value is split across the original sub-elements.  Line
flows and losses follow ``line_conversion.csv`` (``_line_conversion``):
``flow_original = factor * flow_reduced``, with the sign of the original
line.

Only Parquet output is projected (CSV shards are not read).  Every Parquet
LEAF FILE under ``{kind}/`` is rewritten on its own and mirrored at the same
relative path, so the projected tree keeps the run's layout:

* ``output_partition = per_scene`` (default):
  ``{kind}/{name}.parquet/scene=<S>/part.parquet`` (``phase`` column kept);
* ``per_phase``: ``{kind}/{name}.parquet/scene=<S>/phase=<P>/part.parquet``;
* a legacy single ``{kind}/{name}.parquet`` file.

The ``{name}.parquet`` hive DIRECTORIES are never read as a whole (that
would project each dataset twice and collide with its own leaves).
"""

from __future__ import annotations

import logging
from pathlib import Path
from typing import Iterable

import numpy as np
import pandas as pd

from gtopt_shared.dataframe import write_parquet
from gtopt_reduce_network._busmap import (
    AggregatorRow,
    BusmapRow,
    load_aggregator,
    load_busmap,
)
from gtopt_reduce_network._line_conversion import (
    DROPPED_CORRIDOR,
    INTRA_CLUSTER,
    KEPT,
    LineConversionRow,
    load_line_conversion,
)

logger = logging.getLogger(__name__)

#: Line streams that are a flow [MW]
FLOW_STREAMS = frozenset({"flow_sol", "flowp_sol", "flown_sol"})


def project_results(
    reduced_dir: str | Path,
    *,
    busmap: list[BusmapRow] | str | Path,
    line_conversion: list[LineConversionRow] | str | Path,
    aggregator: list[AggregatorRow] | str | Path,
    output_dir: str | Path,
) -> dict[str, list[Path]]:
    """Walk the reduced output tree and emit projected nodal parquets.

    Returns a dict ``{kind: [output_paths]}``.
    """
    busmap_rows = busmap if isinstance(busmap, list) else load_busmap(busmap)
    conversion_rows = (
        line_conversion
        if isinstance(line_conversion, list)
        else load_line_conversion(line_conversion)
    )
    agg_rows = (
        aggregator if isinstance(aggregator, list) else load_aggregator(aggregator)
    )

    src = Path(reduced_dir)
    dst = Path(output_dir)
    dst.mkdir(parents=True, exist_ok=True)

    # Build the lookup tables.
    cluster_of_bus = {r.original_bus_uid: r.cluster_bus_uid for r in busmap_rows}
    bus_members: dict[int, list[int]] = {}
    for orig, clu in cluster_of_bus.items():
        bus_members.setdefault(clu, []).append(orig)

    conversion = pd.DataFrame(
        {
            "original": [r.original_line_uid for r in conversion_rows],
            "reduced": pd.array(
                [r.reduced_line_uid for r in conversion_rows], dtype="Int64"
            ),
            "factor": [r.factor for r in conversion_rows],
            "loss_share": [r.loss_share for r in conversion_rows],
            "rule": [r.rule for r in conversion_rows],
        }
    ).astype({"factor": float, "loss_share": float})
    n_intra = int((conversion["rule"] == INTRA_CLUSTER).sum())
    if n_intra:
        logger.warning(
            "%d original line(s) lie inside one reduced bus: the reduced "
            "solution has no flow for them, so they get no row",
            n_intra,
        )

    component_share: dict[tuple[str, int], list[tuple[int, float]]] = {}
    for ar in agg_rows:
        component_share.setdefault((ar.component_kind, ar.component_uid), []).append(
            (ar.original_bus_uid, ar.share)
        )

    out: dict[str, list[Path]] = {}

    # Generators / Demands / Batteries — values stay nodal; we rewrite the
    # bus index column when present.
    for kind in ("Generator", "Demand", "Battery"):
        for src_path in _list_parquets(src / kind):
            df = pd.read_parquet(src_path)
            df_out = _rewrite_bus_column(df, kind.lower(), component_share)
            out_path = dst / src_path.relative_to(src)
            out_path.parent.mkdir(parents=True, exist_ok=True)
            write_parquet(df_out, out_path, index=None, compression="snappy")
            out.setdefault(kind, []).append(out_path)

    # Lines — every original line from the reduced line that carries it.
    for src_path in _list_parquets(src / "Line"):
        stem = src_path.relative_to(src / "Line").parts[0].removesuffix(".parquet")
        df_out = _project_line_stream(src_path, stem, conversion)
        out_path = dst / src_path.relative_to(src)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        write_parquet(df_out, out_path, index=None, compression="snappy")
        out.setdefault("Line", []).append(out_path)

    # LMPs — copy cluster's λ to every original bus.
    for src_path in _list_parquets(src / "Bus"):
        df = pd.read_parquet(src_path)
        df_out = _broadcast_bus_column(df, bus_members)
        out_path = dst / src_path.relative_to(src)
        out_path.parent.mkdir(parents=True, exist_ok=True)
        write_parquet(df_out, out_path, index=None, compression="snappy")
        out.setdefault("Bus", []).append(out_path)

    return out


# ---------------------------------------------------------------------------


def _list_parquets(root: Path) -> list[Path]:
    """Parquet leaf FILES under @p root (hive ``*.parquet`` dirs excluded)."""
    if not root.exists():
        return []
    return sorted(p for p in root.rglob("*.parquet") if p.is_file())


def _rewrite_bus_column(
    df: pd.DataFrame,
    kind: str,
    component_share: dict[tuple[str, int], list[tuple[int, float]]],
) -> pd.DataFrame:
    """Rewrite the per-component bus column from cluster_uid back to original.

    Pure passthrough if the dataframe lacks a ``bus`` column or the kind
    has no entries in ``component_share`` (e.g. Battery may not be merged).
    """
    if "bus" not in df.columns and "bus_uid" not in df.columns:
        return df
    bus_col = "bus" if "bus" in df.columns else "bus_uid"
    uid_col = "uid" if "uid" in df.columns else None
    if uid_col is None:
        return df
    rows: list[pd.Series] = []
    for _, row in df.iterrows():
        comp_uid = int(row[uid_col])
        share_list = component_share.get((kind, comp_uid))
        if not share_list or len(share_list) == 1:
            if share_list and len(share_list) == 1:
                row = row.copy()
                row[bus_col] = share_list[0][0]
            rows.append(row)
            continue
        for orig_bus, share in share_list:
            new_row = row.copy()
            new_row[bus_col] = orig_bus
            for col in df.select_dtypes(include="number").columns:
                if col in (uid_col, bus_col):
                    continue
                new_row[col] = float(row[col]) * float(share)
            rows.append(new_row)
    return pd.DataFrame(rows, columns=df.columns).reset_index(drop=True)


def _twin_parquet(path: Path, stem: str, twin: str) -> Path:
    """The leaf of stream *twin* that matches leaf *path* of stream *stem*."""
    parts = [
        p.replace(stem, twin, 1) if p.startswith(f"{stem}.") else p for p in path.parts
    ]
    return Path(*parts)


def _project_line_stream(
    path: Path, stem: str, conversion: pd.DataFrame
) -> pd.DataFrame:
    """One Line leaf file on the original lines.

    Flows and losses follow the line conversion; an original line without a
    factor has no row.  Any other stream (duals, reduced costs, angles) is
    defined for the reduced line only, so it is kept for the lines the
    reduction left as they were.
    """
    df = pd.read_parquet(path)
    if not {"uid", "value"} <= set(df.columns):
        raise ValueError(f"{path}: a Line stream needs the columns uid and value")
    unknown = set(df["uid"]) - set(conversion["reduced"].dropna())
    if unknown:
        raise ValueError(
            f"{path}: reduced line(s) {sorted(unknown)[:5]} are not in the line "
            "conversion; use the one written by the same reduction"
        )
    if stem not in FLOW_STREAMS and stem != "loss_sol":
        kept = conversion.loc[conversion["rule"] == KEPT, "original"]
        return df[df["uid"].isin(kept)].reset_index(drop=True)

    coeff = "loss_share" if stem == "loss_sol" else "factor"
    keys = [c for c in df.columns if c not in ("uid", "value")]

    def convert(frame: pd.DataFrame, rows: pd.DataFrame) -> pd.DataFrame:
        out = frame.merge(rows, left_on="uid", right_on="reduced")
        out["value"] = out["value"] * out[coeff].abs()
        if stem == "flow_sol":
            out["value"] *= np.sign(out[coeff])
        out["uid"] = out["original"].astype(df["uid"].dtype)
        return out[df.columns]

    members = conversion[conversion["reduced"].notna()]
    if stem in ("flowp_sol", "flown_sol"):
        # A line that runs against its reduced line takes the other direction.
        twin = "flown_sol" if stem == "flowp_sol" else "flowp_sol"
        reverse = members[members["factor"] < 0.0]
        parts = [convert(df, members[members["factor"] >= 0.0])]
        twin_path = _twin_parquet(path, stem, twin)
        if not reverse.empty and not twin_path.is_file():
            raise ValueError(f"{path}: {twin} is needed too ({twin_path})")
        if not reverse.empty:
            parts.append(convert(pd.read_parquet(twin_path), reverse))
    else:
        parts = [convert(df, members)]

    idle = conversion.loc[conversion["rule"] == DROPPED_CORRIDOR, ["original"]]
    if not idle.empty and not df.empty:
        cells = df[keys].drop_duplicates() if keys else pd.DataFrame(index=[0])
        zeros = cells.merge(idle.rename(columns={"original": "uid"}), how="cross")
        zeros["value"] = 0.0
        parts.append(zeros[df.columns].astype(df.dtypes.to_dict()))
    out = pd.concat(parts, ignore_index=True)
    return out.sort_values([*keys, "uid"], ignore_index=True)


def _broadcast_bus_column(
    df: pd.DataFrame, bus_members: dict[int, list[int]]
) -> pd.DataFrame:
    if "uid" not in df.columns:
        return df
    rows: list[pd.Series] = []
    for _, row in df.iterrows():
        cluster_uid = int(row["uid"])
        members: Iterable[int] = bus_members.get(cluster_uid, [cluster_uid])
        for orig in members:
            new_row = row.copy()
            new_row["uid"] = orig
            rows.append(new_row)
    return pd.DataFrame(rows, columns=df.columns).reset_index(drop=True)
