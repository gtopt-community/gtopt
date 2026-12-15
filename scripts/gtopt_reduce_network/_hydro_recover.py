# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Recover the columns ``hydro-reduce`` removed (``gtopt-net hydro-recover``).

Reads the reduced run's ``Generator/generation_sol``, ``Turbine/flow_sol``
and ``Waterway/flow_sol`` (any output layout, through
``gtopt_shared.output_reader``) and the mapping written by
``hydro-reduce``, and rebuilds per block:

* ``pass_through``: the removed waterway's flow (or the removed junction's
  drain) = the flow of the element that absorbed it;
* ``ror_series`` ``coupled``: the removed turbine's flow = the head
  turbine's flow; the downstream generator is still in the case, so its
  generation is read as is and the certificate checks the coupling
  ``g2 = r g1`` (largest residual [MW]);
* ``ror_series`` ``merged``: the per-plant generation
  ``g_i = (rate_i / rate_cum) g`` of the merged generator and the removed
  turbine's flow.

Mappings with several rounds (a chain collapsed one junction at a time)
are replayed in reverse order, so an element removed in a later round is
known when an earlier one refers to it.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.dataframe import write_parquet
from gtopt_shared.output_reader import open_results

_KEYS = ("scene", "phase", "scenario", "stage", "block")
_STEMS = {
    "Generator": "Generator/generation_sol",
    "Turbine": "Turbine/flow_sol",
    "Waterway": "Waterway/flow_sol",
}


@dataclass(slots=True)
class HydroRecovery:
    """Recovered columns (long table) and the certificate."""

    values: pd.DataFrame  # keys + class, name, uid, attribute, value
    certificate: dict[str, Any]


def _wide(out: Any, stem: str) -> pd.DataFrame | None:
    df = out.read_pandas(stem)
    if df is None or df.empty:
        return None
    keys = [k for k in _KEYS if k in df.columns and df[k].notna().all()]
    return df.pivot_table(index=keys, columns="uid", values="value", aggfunc="sum")


class _Columns:
    """Per-class wide frames, extended with the recovered columns."""

    def __init__(self, out_dir: str | Path) -> None:
        out = open_results(out_dir)
        self.frames: dict[str, pd.DataFrame | None] = {
            cls: _wide(out, stem) for cls, stem in _STEMS.items()
        }
        known = [f for f in self.frames.values() if f is not None]
        if not known:
            raise ValueError(f"{out_dir}: no generation / flow results")
        self.index = known[0].index
        for frame in known[1:]:
            self.index = self.index.union(frame.index)
        self.extra: dict[tuple[str, Any], np.ndarray] = {}

    def get(self, cls: str, uid: Any) -> np.ndarray:
        if (cls, uid) in self.extra:
            return self.extra[(cls, uid)]
        frame = self.frames.get(cls)
        if frame is None or uid not in frame.columns:
            raise KeyError(f"{cls} uid {uid}: not in the reduced results")
        return frame[uid].reindex(self.index).fillna(0.0).to_numpy(dtype=float)

    def put(self, cls: str, uid: Any, values: np.ndarray) -> None:
        self.extra[(cls, uid)] = values


def recover_hydro(mapping: dict[str, Any], out_dir: str | Path) -> HydroRecovery:
    """Rebuild the removed columns of the solved reduced run in @p out_dir."""
    cols = _Columns(out_dir)
    rows: list[tuple[str, str, Any, str, np.ndarray]] = []
    max_residual = 0.0
    for act in reversed(mapping.get("actions", [])):
        if act["kind"] == "pass_through":
            kept, gone = act["kept"], act["removed"]
            flow = cols.get(kept["class"], kept["uid"])
            if gone["class"] == "Waterway":
                cols.put("Waterway", gone["uid"], flow)
            rows.append(
                (gone["class"], gone["name"], gone["uid"], gone["column"], flow)
            )
            continue
        head_flow = cols.get("Turbine", act["head_turbine_uid"])
        cols.put("Turbine", act["removed_turbine_uid"], head_flow)
        rows.append(
            (
                "Turbine",
                act["removed_turbine"],
                act["removed_turbine_uid"],
                "flow",
                head_flow,
            )
        )
        if act["mode"] == "coupled":
            g1 = cols.get("Generator", act["head_generator_uid"])
            g2 = cols.get("Generator", act["removed_generator_uid"])
            residual = float(np.max(np.abs(g2 - act["ratio"] * g1), initial=0.0))
            max_residual = max(max_residual, residual)
            rows.append(
                (
                    "Generator",
                    act["removed_generator"],
                    act["removed_generator_uid"],
                    "generation",
                    g2,
                )
            )
        else:
            g = cols.get("Generator", act["head_generator_uid"])
            cum = float(act["cumulative_rate"])
            g1 = g * float(act["head_rate"]) / cum
            g2 = g * float(act["removed_rate"]) / cum
            cols.put("Generator", act["head_generator_uid"], g1)
            cols.put("Generator", act["removed_generator_uid"], g2)
            rows.append(
                (
                    "Generator",
                    act["head_generator"],
                    act["head_generator_uid"],
                    "generation",
                    g1,
                )
            )
            rows.append(
                (
                    "Generator",
                    act["removed_generator"],
                    act["removed_generator_uid"],
                    "generation",
                    g2,
                )
            )
    frames = []
    keys = cols.index.to_frame(index=False)
    for cls, name, uid, attr, values in rows:
        frame = keys.copy()
        frame["class"] = cls
        frame["name"] = str(name)
        frame["uid"] = uid
        frame["attribute"] = attr
        frame["value"] = values
        frames.append(frame)
    values_df = (
        pd.concat(frames, ignore_index=True)
        if frames
        else pd.DataFrame(columns=["class", "name", "uid", "attribute", "value"])
    )
    certificate = {
        "actions": len(mapping.get("actions", [])),
        "recovered_columns": len(rows),
        "coupling_max_residual_mw": max_residual,
        "model_changes": mapping.get("model_changes", []),
    }
    return HydroRecovery(values=values_df, certificate=certificate)


def save_recovery(rec: HydroRecovery, out_dir: str | Path) -> Path:
    """Write ``hydro_recovered.parquet`` into @p out_dir."""
    d = Path(out_dir)
    d.mkdir(parents=True, exist_ok=True)
    path = d / "hydro_recovered.parquet"
    write_parquet(rec.values, path)
    return path
