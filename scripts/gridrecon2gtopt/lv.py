# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-transformer aggregates of the SEC ``Empalme`` layer (LV side).

Each row of the layer is one customer connection (empalme) with the
transformer it hangs from.  This module reduces the rows to one record
per transformer and never returns customer-level data:

* ``customers`` -- number of connections;
* ``cap_code_2`` .. ``cap_code_5`` -- connections per ``Capacidad_empalme``
  value.  For Edelaysén the field only takes the values 2, 3, 4, 5
  (41,275 / 104 / 578 / 286 of 42,243 rows), so it is a capacity CLASS
  code, not kW; its legend is not published (data request);
* ``lv_reach_m`` -- largest distance transformer pole -> connection pole.
  For Edelaysén it is ~0 m: the layer places every connection at its
  transformer's pole, so it gives no LV geometry (finding, 2026-12-03).
"""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pandas as pd

from gridrecon2gtopt.geo import LocalProjection

CAP_CODES = (2, 3, 4, 5)
AGG_COLUMNS = (
    "tx_id",
    "customers",
    *(f"cap_code_{c}" for c in CAP_CODES),
    "lv_reach_m",
)


def empalme_aggregates(
    empalme_geojson: Path,
    transformers: pd.DataFrame,
    *,
    company: str = "EDELAYSEN",
) -> pd.DataFrame:
    """One row per transformer (columns :data:`AGG_COLUMNS`).

    ``transformers`` needs ``tx_id``, ``lon``, ``lat``.
    """
    with empalme_geojson.open(encoding="utf-8") as fh:
        feats = json.load(fh)["features"]
    rows = [
        (
            f["properties"].get("Trafo_dx_id"),
            f["properties"].get("Capacidad_empalme"),
            f["properties"].get("Poste_Longitud"),
            f["properties"].get("Poste_Latitud"),
        )
        for f in feats
        if f["properties"].get("Descripcion", company) == company
    ]
    del feats
    e = pd.DataFrame(rows, columns=["tx", "cap", "lon", "lat"]).dropna(subset=["tx"])
    e["tx_id"] = e["tx"].astype("int64").astype(str)
    txy = transformers.set_index("tx_id")[["lon", "lat"]]
    proj = LocalProjection(float(txy["lon"].mean()), float(txy["lat"].mean()))
    ex, ey = proj.xy(e["lon"].to_numpy(dtype=float), e["lat"].to_numpy(dtype=float))
    e["x"], e["y"] = ex, ey
    known = e["tx_id"].isin(txy.index)
    tx_lon = e.loc[known, "tx_id"].map(txy["lon"]).to_numpy(dtype=float)
    tx_lat = e.loc[known, "tx_id"].map(txy["lat"]).to_numpy(dtype=float)
    tx_x, tx_y = proj.xy(tx_lon, tx_lat)
    e["reach"] = np.nan
    e.loc[known, "reach"] = np.hypot(e.loc[known, "x"] - tx_x, e.loc[known, "y"] - tx_y)
    out = e.groupby("tx_id").agg(customers=("tx", "size"), lv_reach_m=("reach", "max"))
    for c in CAP_CODES:
        out[f"cap_code_{c}"] = (e["cap"] == c).groupby(e["tx_id"]).sum().astype(float)
    out["customers"] = out["customers"].astype(float)
    out["lv_reach_m"] = out["lv_reach_m"].fillna(0.0)
    return out.reset_index()[list(AGG_COLUMNS)]
