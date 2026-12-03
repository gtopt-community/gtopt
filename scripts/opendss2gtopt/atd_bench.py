# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Structural statistics of the synthetic ATD feeders beside published
synthetic-feeder benchmarks.

Benchmarks (all public; the bulk data are downloaded at run time, only
the few published indicator values below are written in the code, with
their citation):

* **RNM / JRC** -- Prettico et al., *Distribution System Operators
  Observatory*, JRC EUR 27927, 2016 [:data:`JRC_DSO`, Table 4-2: median
  and 5 / 95 percentiles over the European DSO database] and the
  representative networks built with the Reference Network Model
  [:data:`RNM_REPRESENTATIVE`, Table 4-3: urban, semi-urban, rural].
* **NREL SMART-DS** v1.0 (2018: SFO, GSO, AUS; Palmintier et al.,
  validated by Krishnan et al., IEEE TSG 11(5), 2020): the per-feeder
  ``metrics.csv`` of every sub-region on the OEDI data lake
  (:func:`fetch_smartds`, :func:`smartds_stats`).
* **PNNL taxonomy** feeders (Schneider et al., PNNL-18035, 2008): the
  24 GridLAB-D prototypical feeders from github.com/gridlab-d/
  Taxonomy_Feeders (:func:`fetch_taxonomy`, :func:`taxonomy_stats`);
  the feeder peak kVA is Table 10 of the report
  (:data:`PNNL_TABLE10_KVA`).

The common indicators (:data:`INDICATORS`) are those the RNM / JRC
study defines: LV circuit km per LV customer, LV customers per MV/LV
transformer, transformer kVA per LV customer, MV km per MV supply point
(MV/LV transformers + MV customers), underground shares; plus MV km,
peak MW and customers per feeder.
"""

from __future__ import annotations

import csv
import math
import re
import statistics
import urllib.request
from collections.abc import Iterable
from pathlib import Path
from typing import Any

from .atd_params import ATDParams

MILE_KM = 1.609344
FT_KM = 0.0003048

INDICATORS = (
    ("lv_km_per_lv_cust", "LV km / LV customer"),
    ("lv_cust_per_tx", "LV customers / MV-LV tx"),
    ("tx_kva_per_lv_cust", "tx kVA / LV customer"),
    ("mv_km_per_supply_point", "MV km / MV supply point"),
    ("mv_ug_pct", "MV underground %"),
    ("lv_ug_pct", "LV underground %"),
    ("mv_km_per_feeder", "MV km / feeder"),
    ("peak_mw_per_feeder", "peak MW / feeder"),
    ("cust_per_feeder", "customers / feeder"),
)

BENCH_KEYS = [*INDICATORS, ("tx_kva_per_peak_kw", "tx kVA / peak kW")]

#: JRC EUR 27927 (2016), Table 4-2: European DSO database (5th
#: percentile, median, 95th percentile).
JRC_DSO: dict[str, tuple[float, float, float]] = {
    "lv_km_per_lv_cust": (0.0104, 0.023, 0.0542),
    "lv_cust_per_tx": (24.9, 90.0, 209.2),
    "tx_kva_per_lv_cust": (2.37, 3.8, 9.12),
    "mv_km_per_supply_point": (0.27, 0.73, 1.46),
    "mv_ug_pct": (14.4, 56.0, 100.0),
    "lv_ug_pct": (22.2, 79.0, 99.8),
}

#: JRC EUR 27927 (2016), Table 4-3: RNM representative large-scale
#: networks.
RNM_REPRESENTATIVE: dict[str, dict[str, float]] = {
    "urban": {
        "lv_km_per_lv_cust": 0.004,
        "lv_cust_per_tx": 101.0,
        "tx_kva_per_lv_cust": 6.499,
        "mv_km_per_supply_point": 0.2,
        "mv_ug_pct": 100.0,
        "lv_ug_pct": 86.0,
    },
    "semi-urban": {
        "lv_km_per_lv_cust": 0.008,
        "lv_cust_per_tx": 87.0,
        "tx_kva_per_lv_cust": 6.995,
        "mv_km_per_supply_point": 0.3,
        "mv_ug_pct": 74.0,
        "lv_ug_pct": 42.0,
    },
    "rural": {
        "lv_km_per_lv_cust": 0.027,
        "lv_cust_per_tx": 51.0,
        "tx_kva_per_lv_cust": 5.209,
        "mv_km_per_supply_point": 0.8,
        "mv_ug_pct": 15.0,
        "lv_ug_pct": 4.0,
    },
}

#: PNNL-18035 (2008), Table 10: (kV, approximate feeder loading kVA).
PNNL_TABLE10_KVA: dict[str, tuple[float, float]] = {
    "R1-12.47-1": (12.5, 7152),
    "R1-12.47-2": (12.47, 2836),
    "R1-12.47-3": (12.47, 1362),
    "R1-12.47-4": (12.47, 5334),
    "R1-25.00-1": (24.9, 2105),
    "R2-12.47-1": (12.47, 6046),
    "R2-12.47-2": (12.47, 6098),
    "R2-12.47-3": (12.47, 1411),
    "R2-25.00-1": (24.9, 17021),
    "R2-35.00-1": (34.5, 8893),
    "R3-12.47-1": (12.47, 8417),
    "R3-12.47-2": (12.47, 4322),
    "R3-12.47-3": (12.47, 7880),
    "R4-12.47-1": (13.8, 5530),
    "R4-12.47-2": (12.5, 2218),
    "R4-25.00-1": (24.9, 948),
    "R5-12.47-1": (13.8, 9430),
    "R5-12.47-2": (12.47, 4500),
    "R5-12.47-3": (13.8, 9200),
    "R5-12.47-4": (12.47, 7700),
    "R5-12.47-5": (12.47, 8700),
    "R5-25.00-1": (22.9, 12050),
    "R5-35.00-1": (34.5, 11800),
    "GC-12.47-1": (12.47, 5200),
}

SMARTDS_BUCKET = "https://oedi-data-lake.s3.amazonaws.com/"
SMARTDS_PREFIX = "SMART-DS/v1.0/2018/"
TAXONOMY_RAW = "https://raw.githubusercontent.com/gridlab-d/Taxonomy_Feeders/master/"


# --------------------------------------------------------------------------
# downloads (run time; nothing committed)
# --------------------------------------------------------------------------
def _get(url: str) -> bytes:
    if not url.startswith("https://"):
        raise ValueError(f"refusing non-HTTPS URL {url!r}")
    req = urllib.request.Request(url, headers={"User-Agent": "gtopt-atd-bench/0.1"})  # noqa: S310
    with urllib.request.urlopen(req, timeout=300) as resp:  # noqa: S310
        return bytes(resp.read())


def smartds_regions(cities: Iterable[str] = ("SFO", "GSO", "AUS")) -> list[str]:
    """Sub-region prefixes of SMART-DS v1.0 (2018) on the OEDI bucket."""
    out: list[str] = []
    for city in cities:
        xml = _get(
            f"{SMARTDS_BUCKET}?list-type=2&prefix={SMARTDS_PREFIX}{city}/&delimiter=/"
        ).decode()
        out += [
            p
            for p in re.findall(r"<Prefix>([^<]+/)</Prefix>", xml)
            if p.count("/") == 5 and "full_dataset" not in p
        ]
    return out


def fetch_smartds(dest: Path, regions: Iterable[str] | None = None) -> list[Path]:
    """Download the base-scenario ``metrics.csv`` of every sub-region."""
    dest.mkdir(parents=True, exist_ok=True)
    out = []
    for reg in regions if regions is not None else smartds_regions():
        name = "_".join(reg.rstrip("/").split("/")[-2:]) + ".csv"
        path = dest / name
        if not path.is_file():
            path.write_bytes(
                _get(f"{SMARTDS_BUCKET}{reg}scenarios/base_timeseries/metrics.csv")
            )
        out.append(path)
    return out


def fetch_taxonomy(dest: Path) -> list[Path]:
    """Download the 24 PNNL taxonomy feeders (GridLAB-D ``.glm``)."""
    dest.mkdir(parents=True, exist_ok=True)
    out = []
    for name in PNNL_TABLE10_KVA:
        path = dest / f"{name}.glm"
        if not path.is_file():
            path.write_bytes(_get(f"{TAXONOMY_RAW}{name}.glm"))
        out.append(path)
    return out


# --------------------------------------------------------------------------
# statistics
# --------------------------------------------------------------------------
def _f(row: dict[str, str], key: str) -> float:
    try:
        return float(row.get(key) or 0.0)
    except ValueError:
        return 0.0


def smartds_feeder(row: dict[str, str]) -> dict[str, float]:
    """Indicators of one SMART-DS feeder (``metrics.csv`` row)."""
    mv = _f(row, "Medium Voltage Length (miles)") * MILE_KM
    lv = _f(row, "Low Voltage Length (miles)") * MILE_KM
    ntx = _f(row, "Number of Transformers")
    n_mv = _f(row, "Number of Medium Voltage Loads")
    cust = _f(row, "Total Number of Customers")
    lv_cust = max(cust - n_mv, 0.0)
    return {
        "lv_km_per_lv_cust": lv / lv_cust if lv_cust else float("nan"),
        "lv_cust_per_tx": lv_cust / ntx if ntx else float("nan"),
        "tx_kva_per_lv_cust": 1000.0
        * _f(row, "Total Transformer Capacity (MVA)")
        / lv_cust
        if lv_cust
        else float("nan"),
        "mv_km_per_supply_point": mv / (ntx + n_mv) if ntx + n_mv else float("nan"),
        "mv_ug_pct": 100.0
        - _f(row, "Overhead Percentage of Medium Voltage Line Miles"),
        "lv_ug_pct": 100.0 - _f(row, "Overhead Percentage of Low Voltage Line Miles"),
        "mv_km_per_feeder": mv,
        "peak_mw_per_feeder": _f(row, "Total Peak Planning Load (MW)"),
        "cust_per_feeder": cust,
        "rural_pct": _f(row, "Percentage of Rural Customers"),
        "tx_kva_per_peak_kw": _f(row, "Total Transformer Capacity (MVA)")
        / _f(row, "Total Peak Planning Load (MW)")
        if _f(row, "Total Peak Planning Load (MW)") > 0
        else float("nan"),
    }


def _median(rows: list[dict[str, float]]) -> dict[str, float]:
    out = {}
    for key, _ in BENCH_KEYS:
        vals = [r[key] for r in rows if key in r and not math.isnan(r[key])]
        out[key] = statistics.median(vals) if vals else float("nan")
    out["n"] = float(len(rows))
    return out


def smartds_stats(paths: Iterable[Path]) -> dict[str, dict[str, float]]:
    """Median indicators of the SMART-DS feeders, split by the share of
    rural customers (``urban`` < 50 % <= ``rural``)."""
    feeders = []
    for path in paths:
        with open(path, encoding="utf-8", newline="") as fh:
            feeders += [smartds_feeder(r) for r in csv.DictReader(fh)]
    feeders = [f for f in feeders if f["cust_per_feeder"] > 0]
    return {
        "urban": _median([f for f in feeders if f["rural_pct"] < 50.0]),
        "rural": _median([f for f in feeders if f["rural_pct"] >= 50.0]),
    }


_OBJ_RE = re.compile(r"object\s+([A-Za-z_]+)(:\d+)?\s*\{")


def _glm_objects(text: str) -> list[tuple[str, dict[str, str]]]:
    """(class, properties) of every object of a GridLAB-D model (nested
    objects too); parsed as text, nothing is executed."""
    out = []
    for m in _OBJ_RE.finditer(text):
        depth, j = 1, m.end()
        while depth and j < len(text):
            depth += {"{": 1, "}": -1}.get(text[j], 0)
            j += 1
        props = {}
        for stmt in text[m.end() : j - 1].split(";"):
            kv = stmt.strip().split(None, 1)
            if len(kv) == 2 and "{" not in stmt and "}" not in stmt:
                props[kv[0]] = kv[1]
        props["_id"] = f"{m.group(1)}{m.group(2) or ''}"
        out.append((m.group(1), props))
    return out


def _num(text: str) -> float:
    m = re.search(r"[-+]?\d*\.?\d+(?:[eE][-+]?\d+)?", text or "")
    return float(m.group(0)) if m else 0.0


def taxonomy_feeder(path: Path) -> dict[str, float]:
    """Indicators of one PNNL taxonomy feeder.  Each ``triplex_meter``
    is one service transformer's aggregated load (not one customer), so
    only the MV indicators are comparable."""
    text = re.sub(r"//[^\n]*", "", path.read_text(encoding="utf-8", errors="replace"))
    objs = _glm_objects(text)
    cfg = {}
    for kind, p in objs:
        if kind == "transformer_configuration":
            rating = sum(_num(p.get(f"power{ph}_rating", "")) for ph in "ABC")
            cfg[p.get("name", p["_id"]).strip()] = rating or _num(
                p.get("power_rating", "")
            )
    mv_oh = mv_ug = 0.0
    ntx = 0
    kva = 0.0
    n_load = 0
    for kind, p in objs:
        km = _num(p.get("length", "")) * FT_KM
        if kind == "overhead_line":
            mv_oh += km
        elif kind == "underground_line":
            mv_ug += km
        elif kind == "transformer":
            rating = cfg.get(p.get("configuration", "").strip(), 0.0)
            if rating < 2500.0:  # not the substation transformer
                ntx += 1
                kva += rating
        elif kind == "load":
            n_load += 1
    mv = mv_oh + mv_ug
    _, peak = PNNL_TABLE10_KVA.get(path.stem, (0.0, float("nan")))
    return {
        "mv_km_per_feeder": mv,
        "mv_ug_pct": 100.0 * mv_ug / mv if mv else float("nan"),
        "mv_km_per_supply_point": mv / (ntx + n_load) if ntx + n_load else float("nan"),
        "peak_mw_per_feeder": peak / 1000.0,
        "tx_kva_per_peak_kw": kva / peak
        if not math.isnan(peak) and peak > 0
        else float("nan"),
    }


def taxonomy_stats(paths: Iterable[Path]) -> dict[str, float]:
    """Median indicators of the taxonomy feeders (GC-12.47-1, a single
    industrial load, excluded)."""
    rows = [taxonomy_feeder(p) for p in paths if not p.stem.startswith("GC")]
    out = _median(rows)
    vals = [
        r["tx_kva_per_peak_kw"] for r in rows if not math.isnan(r["tx_kva_per_peak_kw"])
    ]
    out["tx_kva_per_peak_kw"] = statistics.median(vals) if vals else float("nan")
    return out


def synthetic_feeder(manifest: dict[str, Any]) -> dict[str, float]:
    """Indicators of one synthetic feeder from its manifest
    (:func:`.atd_feeders.build_feeder`)."""
    spec = manifest["spec"]
    sec = manifest["sections"].values()
    groups = manifest["groups"].values()
    mv = [s for s in sec if s["cls"].startswith("MT")]
    lv = [s for s in sec if s["cls"].startswith("BT")]
    mv_km = sum(float(s["km"]) for s in mv)
    lv_km = sum(float(s["km"]) * float(s["units"]) for s in lv)
    ntx = sum(float(g["units"]) for g in groups)
    kva = sum(float(g["units"]) * float(g["kva"]) for g in groups)
    lv_cust = sum(float(g["customers"]) for g in groups)
    n_mv = float(spec.get("customers_mv", 0.0))
    growth = float(manifest.get("growth", 1.0))
    lv_peak_kw = sum(float(g["kw"]) for g in groups) * growth
    peak_kw = lv_peak_kw + float(spec.get("kw_mv", 0.0)) * growth
    mv_ug = sum(float(s["km"]) for s in mv if s["cls"] == "MT-S")
    lv_ug = sum(float(s["km"]) * float(s["units"]) for s in lv if s["cls"] == "BT-S")
    return {
        "lv_km_per_lv_cust": lv_km / lv_cust if lv_cust else float("nan"),
        "lv_cust_per_tx": lv_cust / ntx if ntx else float("nan"),
        "tx_kva_per_lv_cust": kva / lv_cust if lv_cust else float("nan"),
        "mv_km_per_supply_point": mv_km / (ntx + n_mv) if ntx + n_mv else float("nan"),
        "mv_ug_pct": 100.0 * mv_ug / mv_km if mv_km else float("nan"),
        "lv_ug_pct": 100.0 * lv_ug / lv_km if lv_km else float("nan"),
        "mv_km_per_feeder": mv_km,
        "peak_mw_per_feeder": peak_kw / 1000.0,
        "cust_per_feeder": lv_cust + n_mv,
        "tx_kva_per_peak_kw": kva / lv_peak_kw if lv_peak_kw else float("nan"),
    }


def synthetic_stats(
    manifests: list[dict[str, Any]], weights: list[float]
) -> dict[str, float]:
    """Weighted mean of :func:`synthetic_feeder` over the representative
    feeders of one ATD."""
    rows = [synthetic_feeder(m) for m in manifests]
    tot = sum(weights)
    out = {}
    for key in [k for k, _ in INDICATORS] + ["tx_kva_per_peak_kw"]:
        out[key] = (
            sum(w * r[key] for w, r in zip(weights, rows, strict=True)) / tot
            if tot
            else float("nan")
        )
    return out


def atd_input_stats(p: ATDParams) -> dict[str, float]:
    """The same indicators from the ATD's own public data (inputs of the
    generator)."""
    lv_cust = p.customers_bt
    return {
        "lv_km_per_lv_cust": p.km_bt / lv_cust if lv_cust else float("nan"),
        "lv_cust_per_tx": p.customers_per_tx,
        "tx_kva_per_lv_cust": p.n_transformers * p.avg_tx_kva / lv_cust
        if lv_cust
        else float("nan"),
        "mv_km_per_supply_point": p.km_mt / (p.n_transformers + p.customers_at)
        if p.n_transformers + p.customers_at
        else float("nan"),
        "mv_ug_pct": 100.0 * p.mt_underground_share,
        "lv_ug_pct": 100.0 * p.bt_underground_share,
    }


def _cell(v: float | None, key: str) -> str:
    if v is None or math.isnan(v):
        return "-"
    if key == "lv_km_per_lv_cust":
        return f"{v:.4f}"
    if abs(v) >= 100:
        return f"{v:,.0f}"
    return f"{v:.2f}" if abs(v) < 10 else f"{v:.1f}"


def bench_table(rows: list[tuple[str, dict[str, float]]]) -> str:
    """Markdown table: one row per source, one column per indicator."""
    out = [
        "| Source | " + " | ".join(label for _, label in BENCH_KEYS) + " |",
        "|---|" + "---|" * len(BENCH_KEYS),
    ]
    for name, row in rows:
        out.append(
            f"| {name} | "
            + " | ".join(_cell(row.get(key), key) for key, _ in BENCH_KEYS)
            + " |"
        )
    return "\n".join(out)


def published_rows() -> list[tuple[str, dict[str, float]]]:
    """The benchmark columns written in this module (JRC / RNM)."""
    cols: list[tuple[str, dict[str, float]]] = [
        ("JRC DSO median", {k: v[1] for k, v in JRC_DSO.items()}),
    ]
    cols += [(f"RNM {k}", dict(v)) for k, v in RNM_REPRESENTATIVE.items()]
    return cols
