# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-circuit line flows of a solved exact-reduced run.

Reads the reduced run's ``Line/flow_sol``, ``Generator/generation_sol``
and ``Demand/load_sol`` (any output layout, through
``gtopt_shared.output_reader``) and the ``.exactmap.json`` written by
``exact-reduce``, and writes ``<out>/Line/flow_sol.parquet`` keyed by the
ORIGINAL line uids (long layout: the output keys, ``uid``, ``value``):

* a kept line: its own flow;
* a merged member: ``sign · share · F`` of its equivalent (Kirchhoff:
  the susceptance share, the unique split; transport: the capacity share,
  one optimal split among the equivalent ones);
* an antenna line: the net injection (generation - load) of the
  components of the subtree it fed, oriented leaf → parent;
* a dead-end line: 0.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.dataframe import write_parquet
from gtopt_shared.output_reader import open_results

from gtopt_reduce_network._exact_reduce import recover_line_flows

_KEYS = ("scene", "phase", "scenario", "stage", "block")


def _wide(out: Any, stem: str) -> pd.DataFrame | None:
    df = out.read_pandas(stem)
    if df is None or df.empty:
        return None
    keys = [k for k in _KEYS if k in df.columns and df[k].notna().all()]
    return df.pivot_table(index=keys, columns="uid", values="value", aggfunc="sum")


def recover_exact_flows(
    mapping: dict[str, Any], reduced_dir: str | Path, out_dir: str | Path
) -> Path:
    """Write the per-circuit flows of @p reduced_dir; return the file."""
    out = open_results(reduced_dir)
    flows = _wide(out, "Line/flow_sol")
    if flows is None:
        raise ValueError(f"{reduced_dir}: no Line/flow_sol results")
    index = flows.index
    gen = _wide(out, "Generator/generation_sol")
    load = _wide(out, "Demand/load_sol")

    def col(frame: pd.DataFrame | None, uid: int) -> np.ndarray:
        if frame is None or uid not in frame.columns:
            return np.zeros(len(index))
        return frame[uid].reindex(index).fillna(0.0).to_numpy(dtype=float)

    eq_flows = {int(u): col(flows, int(u)) for u in flows.columns}
    injections: dict[int, Any] = {}
    for leaf, comps in mapping.get("leaf_components", {}).items():
        net = np.zeros(len(index))
        for g in comps["generators"]:
            net += col(gen, int(g))
        for d in comps["demands"]:
            net -= col(load, int(d))
        injections[int(leaf)] = net
    per_line = recover_line_flows(mapping, eq_flows, injections)
    keys = index.to_frame(index=False)
    parts = []
    for uid in sorted(per_line):
        part = keys.copy()
        part["uid"] = uid
        part["value"] = np.broadcast_to(
            np.asarray(per_line[uid], dtype=float), (len(index),)
        )
        parts.append(part)
    frame = pd.concat(parts, ignore_index=True)
    path = Path(out_dir) / "Line" / "flow_sol.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    write_parquet(frame, path)
    return path
