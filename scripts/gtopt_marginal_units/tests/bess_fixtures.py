# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic inputs for the BESS siting screen tests."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any, Optional

import numpy as np
import pandas as pd

# daily shapes (24 h): flat, solar duck curve, evening peak
FLAT = np.full(24, 50.0)
DUCK = np.array(
    [60.0] * 7
    + [40.0, 20.0, 5.0]
    + [0.0] * 7
    + [30.0, 80.0, 120.0, 110.0, 90.0, 70.0, 65.0]
)
PEAK = np.array([30.0] * 18 + [90.0] * 4 + [30.0] * 2)


def bus_prices(n_days: int = 2) -> dict[int, np.ndarray]:
    """Bus uid → hourly series of ``n_days`` days."""
    return {
        1: np.tile(FLAT, n_days),
        2: np.tile(DUCK, n_days),
        3: np.tile(PEAK, n_days),
    }


def planning(
    n_days: int = 2,
    *,
    n_scen: int = 1,
    block_hour_map: Optional[Any] = None,
    blocks: Optional[list[dict[str, Any]]] = None,
    stages: Optional[list[dict[str, Any]]] = None,
) -> dict[str, Any]:
    """A 3-bus planning with hourly chronological blocks by default."""
    n = 24 * n_days
    sim: dict[str, Any] = {
        "block_array": blocks or [{"uid": k + 1, "duration": 1.0} for k in range(n)],
        "stage_array": stages
        or [
            {"uid": d + 1, "first_block": 24 * d, "count_block": 24, "month": "january"}
            for d in range(n_days)
        ],
        "scenario_array": [
            {"uid": s + 1, "probability_factor": 1.0} for s in range(n_scen)
        ],
    }
    if block_hour_map is not None:
        sim["block_hour_map"] = block_hour_map
    return {
        "options": {},
        "simulation": sim,
        "system": {
            "bus_array": [
                {"uid": 1, "name": "Alfa220", "voltage": 220},
                {"uid": 2, "name": "Beta110", "voltage": 110},
                {"uid": 3, "name": "Gamma066", "voltage": 66},
                {"uid": 4, "name": "BAT_X_int_bus"},
            ],
            "line_array": [
                {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "tmax_ab": 100.0},
                {
                    "uid": 2,
                    "name": "l23",
                    "bus_a": "Beta110",
                    "bus_b": 3,
                    "tmax_ab": 50.0,
                },
                {"uid": 3, "name": "lx", "bus_a": 1, "bus_b": 99},
            ],
            "battery_array": [
                {
                    "uid": 10,
                    "name": "BAT_A",
                    "bus": 2,
                    "pmax_discharge": 30.0,
                    "emax": 120.0,
                },
                {"uid": 11, "name": "BAT_B", "bus": "Gamma066", "capacity": 10.0},
                {"uid": 12, "name": "BAT_C"},
            ],
        },
    }


def write_output(
    out_dir: Path,
    plan: dict[str, Any],
    prices: dict[int, np.ndarray],
    *,
    n_scen: int = 1,
    scen_scale: Optional[list[float]] = None,
    layout: str = "long",
    flows: bool = True,
) -> Path:
    """Write ``planning.json``, ``Bus/balance_dual`` and ``Line/flow_sol``."""
    out_dir.mkdir(parents=True, exist_ok=True)
    (out_dir / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    sim = plan["simulation"]
    stage_of = {}
    for st in sim["stage_array"]:
        for k in range(st["first_block"], st["first_block"] + st["count_block"]):
            stage_of[sim["block_array"][k]["uid"]] = st["uid"]
    rows = []
    scale = scen_scale or [1.0] * n_scen
    for s in range(n_scen):
        for uid, series in prices.items():
            for k, b in enumerate(sim["block_array"]):
                rows.append(
                    {
                        "scenario": s + 1,
                        "stage": stage_of[b["uid"]],
                        "block": b["uid"],
                        "uid": uid,
                        "value": float(series[k]) * scale[s],
                    }
                )
    df = pd.DataFrame(rows)
    (out_dir / "Bus").mkdir(exist_ok=True)
    if layout == "wide":
        wide = df.pivot_table(
            index=["scenario", "stage", "block"], columns="uid", values="value"
        )
        wide.columns = [f"uid:{c}" for c in wide.columns]
        wide.reset_index().to_parquet(out_dir / "Bus" / "balance_dual.parquet")
    else:
        df.to_parquet(out_dir / "Bus" / "balance_dual.parquet")
    if flows:
        frows = []
        for k, b in enumerate(sim["block_array"]):
            frows.append(
                {
                    "scenario": 1,
                    "stage": stage_of[b["uid"]],
                    "block": b["uid"],
                    "uid": 1,
                    "value": 100.0 if k % 2 else 10.0,
                }
            )
            frows.append(
                {
                    "scenario": 1,
                    "stage": stage_of[b["uid"]],
                    "block": b["uid"],
                    "uid": 2,
                    "value": -50.0,
                }
            )
        (out_dir / "Line").mkdir(exist_ok=True)
        pd.DataFrame(frows).to_parquet(out_dir / "Line" / "flow_sol.parquet")
    return out_dir


def hourly_table(n_days: int = 3) -> pd.DataFrame:
    """Hourly long table of two CEN-like bars."""
    rows = []
    for d in range(n_days):
        date = 20260101 + d
        for h in range(24):
            rows.append(
                {
                    "bus": "ALFA__________220",
                    "name": "ALFA",
                    "kv": 220.0,
                    "date": date,
                    "hour": h,
                    "price": DUCK[h],
                }
            )
            rows.append(
                {
                    "bus": "BETA__________110",
                    "name": "BETA",
                    "kv": 110.0,
                    "date": date,
                    "hour": h,
                    "price": FLAT[h] + d,
                }
            )
    return pd.DataFrame(rows)
