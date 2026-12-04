# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Results of a solved reconstructed case, per block and per feeder.

Reads the gtopt CSV outputs (long format: scenario, stage, block, uid,
value) and the case JSON, and reports per block: served / curtailed load,
generation, LinDistFlow and AC losses (MW and % of served load), the AC
voltage range and the buses outside the ``vmin_pu`` / ``vmax_pu`` band,
per feeder.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pandas as pd


def _long(path: Path) -> pd.DataFrame:
    return (
        pd.read_csv(path)
        if path.exists()
        else pd.DataFrame(columns=["block", "uid", "value"])
    )


def _by_block(df: pd.DataFrame) -> dict[int, float]:
    return {int(k): float(v) for k, v in df.groupby("block")["value"].sum().items()}


def _weighted(df: pd.DataFrame, hours: dict[int, float]) -> pd.DataFrame:
    """Add ``mwh`` = value x block duration."""
    df = df.copy()
    df["mwh"] = df["value"] * df["block"].map(hours).fillna(0.0)
    return df


def energy_summary(  # pylint: disable=too-many-locals
    planning: dict[str, Any], results: Path, substations: list[str] | None = None
) -> dict[str, Any]:
    """Annual (duration-weighted) figures of a solved case.

    Energy served / curtailed, generation per unit and per technology
    (the suffix of the unit name: ``<central>_<technology>``), losses
    (``loss_sol``: the LP's own loss model; ``lossac_sol``: the AC check,
    when present), the peak block, the AC voltage band and the
    duration-weighted mean bus price (``balance_dual``) of ``substations``.
    """
    sysd = planning["system"]
    hours = {
        int(b["uid"]): float(b.get("duration", 1.0))
        for b in planning["simulation"]["block_array"]
    }
    gname = {g["uid"]: g["name"] for g in sysd["generator_array"]}
    bname = {b["uid"]: b["name"] for b in sysd["bus_array"]}
    load = _weighted(_long(results / "Demand/load_sol_s0_p0.csv"), hours)
    fail = _weighted(_long(results / "Demand/fail_sol_s0_p0.csv"), hours)
    gen = _weighted(_long(results / "Generator/generation_sol_s0_p0.csv"), hours)
    loss = _weighted(_long(results / "Line/loss_sol_s0_p0.csv"), hours)
    lac = _weighted(_long(results / "Line/lossac_sol_s0_p0.csv"), hours)
    gen["name"] = gen["uid"].map(gname)
    gen["tech"] = gen["name"].str.rsplit("_", n=1).str[-1]
    per_unit = gen.groupby("name")["mwh"].sum()
    per_tech = gen.groupby("tech")["mwh"].sum()
    served_by_block = load.groupby("block")["value"].sum()
    out: dict[str, Any] = {
        "hours": sum(hours.values()),
        "served_mwh": float(load["mwh"].sum()),
        "curtailed_mwh": float(fail["mwh"].sum()),
        "generation_mwh": float(gen["mwh"].sum()),
        "generation_mwh_by_unit": {str(k): float(v) for k, v in per_unit.items()},
        "generation_mwh_by_technology": {str(k): float(v) for k, v in per_tech.items()},
        "loss_lp_mwh": float(loss["mwh"].sum()),
        "loss_ac_mwh": float(lac["mwh"].sum()) if len(lac) else None,
        "peak_served_mw": float(served_by_block.max()) if len(load) else 0.0,
        "peak_block": int(served_by_block.idxmax()) if len(load) else None,
        "peak_generation_mw": (
            float(gen.groupby("block")["value"].sum().max()) if len(gen) else 0.0
        ),
    }
    v = _long(results / "Bus/vac_sol_s0_p0.csv")
    if len(v):
        out["v_ac_min"] = float(v["value"].min())
        out["v_ac_max"] = float(v["value"].max())
    lmp = _long(results / "Bus/balance_dual_s0_p0.csv")
    if len(lmp) and substations:
        lmp["name"] = lmp["uid"].map(bname)
        lmp["h"] = lmp["block"].map(hours)
        lmp = lmp[lmp["name"].isin(substations)]
        out["mean_price_by_substation"] = {
            str(k): float((g["value"] * g["h"]).sum() / g["h"].sum())
            for k, g in lmp.groupby("name")
        }
        pk = out["peak_block"]
        out["peak_price_by_substation"] = {
            str(k): float(g.loc[g["block"] == pk, "value"].sum())
            for k, g in lmp.groupby("name")
        }
    return out


def validate(case_dir: Path, results: Path) -> dict[str, Any]:
    """Per-block / per-feeder summary (JSON-serialisable)."""
    case_json = next(p for p in case_dir.glob("*.json") if p.name != "calibration.json")
    planning = json.loads(case_json.read_text(encoding="utf-8"))
    sysd = planning["system"]
    bus_uid = {b["uid"]: b for b in sysd["bus_array"]}
    vmin = {b["uid"]: b.get("vmin_pu", 0.0) for b in sysd["bus_array"]}
    vmax = {b["uid"]: b.get("vmax_pu", 9.0) for b in sysd["bus_array"]}
    bus_feeder: dict[str, str] = {}
    for ln in sysd["line_array"]:
        fd = ln["name"].split("_")[0].lstrip("f")
        bus_feeder.setdefault(ln["bus_b"], fd)
    load = _by_block(_long(results / "Demand/load_sol_s0_p0.csv"))
    fail = _by_block(_long(results / "Demand/fail_sol_s0_p0.csv"))
    gen = _by_block(_long(results / "Generator/generation_sol_s0_p0.csv"))
    loss = _by_block(_long(results / "Line/loss_sol_s0_p0.csv"))
    lac = _long(results / "Line/lossac_sol_s0_p0.csv")
    lossac = _by_block(lac)
    line_group = {
        ln["uid"]: ("backbone" if ln["name"].startswith("bb_") else "feeders")
        for ln in sysd["line_array"]
    }
    lac["group"] = lac["uid"].map(line_group)
    v = _long(results / "Bus/vac_sol_s0_p0.csv")
    v["name"] = v["uid"].map(lambda u: bus_uid[u]["name"])
    v["feeder"] = v["name"].map(bus_feeder).fillna("source")
    v["low"] = v["value"] < v["uid"].map(vmin) - 1e-6
    v["high"] = v["value"] > v["uid"].map(vmax) + 1e-6
    blocks = sorted(load)
    bname = {
        b["uid"]: b.get("name", str(b["uid"]))
        for b in planning["simulation"]["block_array"]
    }
    names = [bname.get(b, str(b)) for b in blocks]
    out: dict[str, Any] = {"case": case_json.name, "blocks": {}}
    for i, b in enumerate(blocks):
        served = load.get(b, 0.0)
        vb = v[v["block"] == b]
        out["blocks"][names[i] if i < len(names) else str(b)] = {
            "served_mw": served,
            "curtailed_mw": fail.get(b, 0.0),
            "generation_mw": gen.get(b, 0.0),
            "loss_ldf_mw": loss.get(b, 0.0),
            "loss_ac_mw": lossac.get(b, 0.0),
            "loss_ac_pct": 100.0 * lossac.get(b, 0.0) / served if served > 0 else 0.0,
            "loss_ac_mw_by_group": {
                str(k): float(x)
                for k, x in lac[lac["block"] == b]
                .groupby("group")["value"]
                .sum()
                .items()
            },
            "v_ac_min": float(vb["value"].min()) if len(vb) else None,
            "v_ac_max": float(vb["value"].max()) if len(vb) else None,
            "buses_low": int(vb["low"].sum()),
            "buses_high": int(vb["high"].sum()),
            "feeders": {
                str(fd): {
                    "v_min": float(g["value"].min()),
                    "buses_low": int(g["low"].sum()),
                }
                for fd, g in vb.groupby("feeder")
            },
        }
    return out
