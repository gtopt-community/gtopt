# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Readers of the public inputs (paths under ``~/data/fuentes``).

* :func:`read_transformers` -- SEC / Ministerio de Energía distribution
  transformer layer (piloto Esri Chile, ArcGIS FeatureServer
  ``TRANSFORMADOR_DISTRIBUIDORA``), GeoJSON as downloaded, joined with
  the per-transformer customer aggregates of the ``Empalme`` layer
  (count and capacity sum only; customer rows are never read).
* :func:`read_sales` -- CNE ``EyP2020.csv`` (VAD 2024-2028 area-typing
  annex): monthly regulated sales per company / comuna / primary SE.
* :func:`inventory_summary` -- SEC VNR installations inventory (Dec
  2020): km of MV / LV conductor by type, transformer count and kVA per
  comuna, decoded with :mod:`opendss2gtopt.atd_params`.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pandas as pd

TRANSFORMER_FIELDS = (
    "Trafo_dx_id",
    "Poste_id",
    "Trafo_capacidad",
    "Alimentador_id",
    "Poste_Latitud",
    "Poste_Longitud",
    "EG_capacidad_instalada",
    "Tipo_Demanda",
)


def read_transformers(
    geojson: Path, empalmes_json: Path | None = None, *, company: str = "EDELAYSEN"
) -> pd.DataFrame:
    """One row per transformer: id, kVA, feeder, lon, lat, customers.

    Only rows whose ``Descripcion`` equals ``company`` are kept (``"*"``
    keeps all).  Rows without coordinates are dropped (they cannot be
    placed); the count is kept in ``DataFrame.attrs["dropped_no_xy"]``.
    """
    with geojson.open(encoding="utf-8") as fh:
        feats = json.load(fh)["features"]
    rows = [f["properties"] for f in feats]
    df = pd.DataFrame(rows)
    if "Descripcion" in df and company != "*":
        df = df[df["Descripcion"] == company]
    df = df[[c for c in TRANSFORMER_FIELDS if c in df.columns]].copy()
    df = df.rename(
        columns={
            "Trafo_dx_id": "tx_id",
            "Poste_id": "pole_id",
            "Trafo_capacidad": "kva",
            "Alimentador_id": "feeder",
            "Poste_Latitud": "lat",
            "Poste_Longitud": "lon",
            "EG_capacidad_instalada": "dg_kw",
            "Tipo_Demanda": "hosting",
        }
    )
    n0 = len(df)
    df = df.dropna(subset=["lat", "lon"])
    df["tx_id"] = df["tx_id"].astype("int64").astype(str)
    df["feeder"] = df["feeder"].astype("int64").astype(str)
    df["customers"] = 0.0
    df["cap_empalme"] = 0.0
    if empalmes_json is not None:
        with empalmes_json.open(encoding="utf-8") as fh:
            agg = pd.DataFrame(json.load(fh))
        agg["tx_id"] = agg["Trafo_dx_id"].astype("int64").astype(str)
        df = df.drop(columns=["customers", "cap_empalme"]).merge(
            agg[["tx_id", "n_empalmes", "sum_cap_empalme"]].rename(
                columns={"n_empalmes": "customers", "sum_cap_empalme": "cap_empalme"}
            ),
            on="tx_id",
            how="left",
        )
        df[["customers", "cap_empalme"]] = df[["customers", "cap_empalme"]].fillna(0.0)
    df = df.reset_index(drop=True)
    df.attrs["dropped_no_xy"] = n0 - len(df)
    return df


def read_sales(eyp_csv: Path, company_id: int) -> pd.DataFrame:
    """Annual regulated sales [MWh] and Dec customers per comuna / SE / tariff."""
    df = pd.read_csv(
        eyp_csv, sep=";", decimal=",", encoding="latin-1", low_memory=False
    )
    df.columns = [c.strip() for c in df.columns]
    df = df[df["Id_Empresa"] == company_id].copy()
    df["customers"] = pd.to_numeric(
        df["Cantidad_clientes"].astype(str).str.replace(",", "."), errors="coerce"
    )
    df["level"] = df["Tarifa"].str[:2]  # "BT" / "AT"
    energy = (
        df.groupby(["Nombre_comuna", "Nombre_SE_primaria", "level"])["E1"].sum()
        / 1000.0
    )
    last = df["Mes"].max()
    cust = (
        df[df["Mes"] == last]
        .groupby(["Nombre_comuna", "Nombre_SE_primaria", "level"])["customers"]
        .sum()
    )
    out = pd.DataFrame({"mwh": energy, "customers": cust}).fillna(0.0).reset_index()
    out = out.rename(columns={"Nombre_comuna": "comuna", "Nombre_SE_primaria": "se"})
    monthly = df.groupby(["Nombre_comuna", "Mes"])["E1"].sum() / 1000.0
    out.attrs["monthly_mwh"] = monthly
    return out


def inventory_summary(parquet: Path, company_id: int) -> pd.DataFrame:
    """km of conductor and transformer count / kVA per comuna (active units).

    Columns: comuna_id, level (MT / BT), where (A aerial / S underground),
    material, section_mm2, wires, km; plus transformer rows with
    ``kind == "tx"`` (kva, count).  Codes decoded by
    :func:`opendss2gtopt.atd_params.conductor_code` / ``transformer_code``.
    """
    # pylint: disable=import-outside-toplevel
    from opendss2gtopt.atd_params import code_class, conductor_code, transformer_code

    df = pd.read_parquet(parquet)
    df = df[(df["estado"] == "A") & (df["empresa_id"] == company_id)]
    rows: list[dict[str, Any]] = []
    for r in df.itertuples(index=False):
        cudn = str(r.cudn)
        cls = code_class(cudn)
        level = "MT" if int(r.tipo_tension_id) == 1 else "BT"
        if cls == "conductor":
            c = conductor_code(cudn)
            if c is None:
                continue
            rows.append(
                {
                    "kind": "conductor",
                    "comuna_id": int(r.comuna_id),
                    "level": level,
                    "where": c["where"],
                    "material": c["material"],
                    "section_mm2": int(c["section"]),
                    "wires": int(c["wires"]),
                    "km": float(r.Cantidad),
                }
            )
        elif cls == "transformers":
            t = transformer_code(cudn)
            if t is None:
                continue
            rows.append(
                {
                    "kind": "tx",
                    "comuna_id": int(r.comuna_id),
                    "level": level,
                    "kva": float(t["kva"]),
                    "phases": int(t["phases"]),
                    "count": float(r.Cantidad),
                }
            )
        elif cls == "poles":
            rows.append(
                {
                    "kind": "pole",
                    "comuna_id": int(r.comuna_id),
                    "level": level,
                    "count": float(r.Cantidad),
                }
            )
    return pd.DataFrame(rows)


def read_billing(csv: Path, year: int, comunas: list[str]) -> pd.DataFrame:
    """Energía Abierta (CNE) regulated billing
    ``se_facturacion_clientes_regulados.csv``: annual MWh and December
    customers per comuna and level (``BT`` tariffs, the rest ``AT``)."""
    df = pd.read_csv(csv, sep=";", decimal=",", low_memory=False)
    df = df[(df["anio"] == year) & df["comuna"].isin(comunas)].copy()
    tariff = df["tarifa"].astype(str)
    df["level"] = tariff.where(~tariff.str.startswith("BT"), "BT")
    df.loc[df["level"] != "BT", "level"] = "AT"
    mwh = df.groupby(["comuna", "level"])["energia_kwh"].sum() / 1000.0
    last = df["mes"].max()
    cust = (
        df[df["mes"] == last].groupby(["comuna", "level"])["clientes_facturados"].sum()
    )
    out = pd.DataFrame({"mwh": mwh, "customers": cust}).fillna(0.0)
    return out.reset_index()


def read_daily_generation(
    xlsx: Path, year: int, *, system: str, subsystem: str
) -> pd.DataFrame:
    """CNE ``Generacion_Bruta_SSMM.xlsx``: daily gross generation [MWh] of
    ``subsystem`` per technology (one column each), one row per day."""
    raw = pd.read_excel(xlsx, sheet_name=str(year), header=None)
    hdr = raw.iloc[7:10].T
    hdr.columns = ["system", "tech", "sub"]
    body = raw.iloc[10:]
    body = body[pd.to_datetime(body[0], errors="coerce").notna()]
    cols = hdr[(hdr["system"] == system) & (hdr["sub"] == subsystem)]
    data: dict[str, Any] = {}
    for c, t in zip(cols.index, cols["tech"]):
        v = pd.to_numeric(body[c], errors="coerce").fillna(0.0).to_numpy()
        data[str(t)] = data.get(str(t), 0.0) + v
    return pd.DataFrame(data, index=pd.to_datetime(body[0]).dt.normalize())


def read_hourly_profiles(csv: Path) -> pd.DataFrame:
    """AMEBA profile CSV (``time``, ``scenario``, one column per element):
    one row per hour, element columns only."""
    df = pd.read_csv(csv)
    df = df.drop(columns=[c for c in ("time", "scenario") if c in df.columns])
    return df.apply(pd.to_numeric, errors="coerce").fillna(0.0)
