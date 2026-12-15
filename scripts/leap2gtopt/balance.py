# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""National energy balance (sector x carrier x year) from a gtopt run.

Rebuilds a LEAP/BNE-style balance in TJ from the converter's manifest and
gtopt's output directory, and compares it with references (LEAP results
exports, the national energy balance).  Flow vocabulary follows the IEA
short names used by the energy-balance prototype on the study branch:

* ``TFC``      final consumption served, per sector (LP demands + the
  pending carriers' D0, which are exogenous: served by definition);
* ``UNMET``    unserved final demand (LP fail columns);
* ``TRANS_OUT`` / ``TRANS_IN``  transformation outputs (positive) and
  inputs (negative) per process;
* ``SUPPLY``   resource supply (gas supply, backstops).

The long table has columns ``year, carrier, flow, item, value_tj,
source`` (``source`` = ``lp`` or ``d0``).
"""

from __future__ import annotations

import json
import logging
from collections.abc import Sequence
from pathlib import Path
from typing import Any

import pandas as pd

from gtopt_shared.output_reader import open_results

__all__ = ["BALANCE_COLUMNS", "compare", "read_balance"]

logger = logging.getLogger(__name__)

BALANCE_COLUMNS = ["year", "carrier", "flow", "item", "value_tj", "source"]

#: (array, output stream, flow, sign) per element family.
_STREAMS: dict[str, list[tuple[str, str, int]]] = {
    "demand_array": [("Demand/load_sol", "TFC", 1), ("Demand/fail_sol", "UNMET", 1)],
    "gas_demand_array": [
        ("GasDemand/load_sol", "TFC", 1),
        ("GasDemand/fail_sol", "UNMET", 1),
    ],
    "hydrogen_demand_array": [("HydrogenDemand/load_sol", "TFC", 1)],
    "generator_array": [("Generator/generation_sol", "TRANS_OUT", 1)],
    "gas_supply_array": [("GasSupply/flow_sol", "SUPPLY", 1)],
    "gas_turbine_array": [("GasTurbine/fuel_sol", "TRANS_IN", -1)],
    "carrier_converter_array": [("CarrierConverter/input_sol", "TRANS_IN", -1)],
}
_CLASS = {
    "demand_array": "Demand",
    "gas_demand_array": "GasDemand",
    "hydrogen_demand_array": "HydrogenDemand",
    "generator_array": "Generator",
    "gas_supply_array": "GasSupply",
    "gas_turbine_array": "GasTurbine",
    "carrier_converter_array": "CarrierConverter",
}
_CARRIER = {"electric": "electricity", "gas": "natural_gas", "hydrogen": "hydrogen"}


def _long(frame: pd.DataFrame) -> pd.DataFrame:
    """Normalise a stream to ``stage, block, uid, value`` (wide -> long)."""
    if "uid" in frame.columns:
        return frame[["stage", "block", "uid", "value"]]
    wide = [c for c in frame.columns if str(c).startswith("uid:")]
    out = frame.melt(id_vars=["stage", "block"], value_vars=wide, var_name="uid")
    out["uid"] = out["uid"].str.slice(4).astype(int)
    return out


def _energy(frame: pd.DataFrame, durations: dict[int, float]) -> pd.DataFrame:
    """Per-block rate x block hours (or per-block energy when no block)."""
    out = _long(frame).copy()
    out["energy"] = out["value"] * out["block"].map(durations).fillna(1.0)
    return out.groupby(["stage", "uid"], as_index=False)["energy"].sum()


def read_balance(case_dir: Path, output_dir: Path | None = None) -> pd.DataFrame:
    """The balance of one converted + solved case (long form, TJ)."""
    manifest: dict[str, Any] = json.loads(
        (case_dir / "leap2gtopt_manifest.json").read_text(encoding="utf-8")
    )
    years: list[int] = manifest["years"]
    planning_file = case_dir / manifest["planning"]
    planning = json.loads(planning_file.read_text(encoding="utf-8"))
    durations = {
        b["uid"]: float(b["duration"]) for b in planning["simulation"]["block_array"]
    }
    res = open_results(output_dir or case_dir / "output")
    rows: list[tuple[Any, ...]] = []
    by_array: dict[str, list[dict[str, Any]]] = {}
    for elem in manifest["elements"]:
        by_array.setdefault(elem["array"], []).append(elem)
    for array, streams in _STREAMS.items():
        elems = {e["uid"]: e for e in by_array.get(array, [])}
        if not elems:
            continue
        for stream, flow, sign in streams:
            frame = res.read_pandas(stream)
            if frame is None or frame.empty:
                continue
            for rec in _energy(frame, durations).itertuples(index=False):
                elem = elems.get(int(rec.uid))
                if elem is None:
                    continue
                year = years[int(rec.stage) - 1]
                carrier = _CARRIER.get(elem.get("route", ""), elem.get("fuel", ""))
                item = elem.get("sector") or elem.get("process") or elem["name"]
                value = sign * float(rec.energy) * float(elem.get("to_tj", 1.0))
                rows.append((year, carrier, flow, item, value, "lp"))
                if array == "generator_array" and elem.get("feedstocks"):
                    _pending_inputs(
                        rows, elem, year, float(rec.energy), int(rec.stage) - 1
                    )
    d0_path = case_dir / "d0.parquet"
    pending = {p["fuel"] for p in manifest.get("pending", [])}
    if d0_path.exists() and pending:
        d0 = pd.read_parquet(d0_path)
        for rec in d0[d0["fuel"].isin(pending)].itertuples(index=False):
            rows.append(
                (int(rec.year), rec.fuel, "TFC", rec.sector, float(rec.value_tj), "d0")
            )
    out = pd.DataFrame(rows, columns=BALANCE_COLUMNS)
    return out.groupby(BALANCE_COLUMNS[:4] + ["source"], as_index=False)[
        "value_tj"
    ].sum()[BALANCE_COLUMNS]


def _pending_inputs(
    rows: list[tuple[Any, ...]], elem: dict[str, Any], year: int, mwh: float, idx: int
) -> None:
    """Fuel burnt by a generator on a carrier without a gtopt node."""
    effs: Sequence[float] = elem.get("efficiency") or [1.0]
    eff = effs[min(idx, len(effs) - 1)] or 1.0
    for fuel, share in elem["feedstocks"].items():
        if fuel == "natural_gas" and elem.get("has_gas_turbine", False):
            continue
        rows.append(
            (
                year,
                fuel,
                "TRANS_IN",
                elem.get("process", elem["name"]),
                -share * mwh * 3.6e-3 / eff,
                "lp",
            )
        )


def compare(
    balance: pd.DataFrame,
    reference: pd.DataFrame,
    keys: Sequence[str] = ("year", "carrier"),
    flow: str = "TFC",
) -> pd.DataFrame:
    """gtopt vs a reference (``value_tj`` columns), with the relative gap."""
    ours = (
        balance[balance["flow"] == flow]
        .groupby(list(keys), as_index=False)["value_tj"]
        .sum()
    )
    ref = reference.groupby(list(keys), as_index=False)["value_tj"].sum()
    out = ours.merge(
        ref, on=list(keys), how="outer", suffixes=("_gtopt", "_ref")
    ).fillna(0.0)
    denom = out["value_tj_ref"].abs().where(out["value_tj_ref"].abs() > 0)
    out["rel_diff"] = (out["value_tj_gtopt"] - out["value_tj_ref"]) / denom
    return out.sort_values(list(keys)).reset_index(drop=True)
