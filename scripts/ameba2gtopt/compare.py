# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Compare a solved gtopt case with the published AMEBA results.

Per modeled year:

``gen_inv``
    new generation capacity built in the year, by technology [MW]
    (AMEBA: ``*_Generation investment [MW].csv``; gtopt: increase of
    ``Generator/capainst_sol``, batteries as energy / duration);
``tx_inv``
    new transmission capacity built in the year [MW];
``gen_twh``
    generation by technology [TWh] (AMEBA ``di_system`` ``<tech> gen
    [GW]`` x block duration; ESS is discharge minus charge);
``cmg``
    average marginal cost over all busbars, weighted by block duration
    [USD/MWh] (AMEBA ``di_marginal_cost``; gtopt ``Bus/balance_dual``).

Investments AMEBA makes in a year gtopt does not model are added to the
next modeled year.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from ameba2gtopt.reader import read_csv_file
from ameba2gtopt.writer import TECHNOLOGY_FILE

#: The comparison tables, in report order, with their unit.
TABLES = {
    "gen_inv": "new generation capacity [MW]",
    "tx_inv": "new transmission capacity [MW]",
    "gen_twh": "generation [TWh]",
    "cmg": "average marginal cost [USD/MWh]",
}
#: Buses the converter adds (internal nodes, not AMEBA busbars).
INTERNAL_BUS_SUFFIX = "_csp_bus"


# ----------------------------------------------------------------------
# gtopt side
def find_planning(case_dir: Path) -> Path:
    """The planning JSON of a case directory written by ``convert``."""
    hits = sorted(
        p for p in case_dir.glob("*.json") if not p.name.startswith(("v_", "."))
    )
    if len(hits) != 1:
        names = [h.name for h in hits]
        raise FileNotFoundError(
            f"{case_dir}: expected one planning JSON, found {names}"
        )
    return hits[0]


def _read_out(out: Path, cls: str, fld: str) -> pd.DataFrame:
    for suffix in (".parquet", ".csv"):
        path = out / cls / f"{fld}{suffix}"
        if suffix == ".csv" and path.is_file():
            return pd.read_csv(path)
        if suffix == ".parquet" and path.exists():
            # a file or a hive-partitioned dataset directory
            frame = pd.read_parquet(path)
            for col in ("stage", "block", "uid"):
                frame[col] = frame[col].astype("int64")
            return frame
    return pd.DataFrame({"stage": [], "block": [], "uid": [], "value": []}).astype(
        {"stage": "int64", "block": "int64", "uid": "int64", "value": float}
    )


def _first_stage_of_year(stage_year: dict[int, int]) -> dict[int, int]:
    out: dict[int, int] = {}
    for stage, year in sorted(stage_year.items()):
        out.setdefault(year, stage)
    return out


def _capacity_by_tech(
    frame: pd.DataFrame,
    stage_year: dict[int, int],
    tech: dict[int, str],
    scale: dict[int, float] | None = None,
) -> pd.DataFrame:
    """Installed capacity at the first stage of each year, by technology."""
    firsts = _first_stage_of_year(stage_year)
    years = sorted(firsts)
    frame = frame[frame["stage"].isin(firsts.values()) & frame["uid"].isin(tech)]
    if frame.empty:
        return pd.DataFrame(index=years)
    factor = frame["uid"].map(scale or {}).fillna(1.0) if scale else 1.0
    data = frame.assign(
        year=frame["stage"].map(stage_year),
        tech=frame["uid"].map(tech),
        mw=frame["value"] * factor,
    )
    wide = data.pivot_table(index="year", columns="tech", values="mw", aggfunc="sum")
    return wide.reindex(years).fillna(0.0)


def _increase(cap: pd.DataFrame) -> pd.DataFrame:
    return cap.diff().fillna(cap)


def gtopt_tables(
    case_dir: Path, output_dir: Path | None = None
) -> dict[str, pd.DataFrame]:
    """The comparison tables of a solved gtopt case."""
    path = find_planning(case_dir)
    planning: dict[str, Any] = json.loads(path.read_text(encoding="utf-8"))
    out = output_dir or path.parent / planning.get("options", {}).get(
        "output_directory", "output"
    )
    system = planning["system"]
    sim = planning["simulation"]
    stage_year = {int(s["uid"]): int(str(s["name"])[:4]) for s in sim["stage_array"]}
    years = sorted(set(stage_year.values()))
    tech = pd.read_csv(case_dir / TECHNOLOGY_FILE)
    tech_of = {(r["class"], r["name"]): r["technology"] for _, r in tech.iterrows()}
    # net injection per gross MW (generators: 1 - auxserv; batteries: the
    # power derating); older technology files have no column
    net_of = {
        (r["class"], r["name"]): float(r["net"]) if "net" in r and r["net"] > 0 else 1.0
        for _, r in tech.iterrows()
    }

    def uids(cls: str, array: str) -> dict[int, str]:
        return {
            int(e["uid"]): tech_of[(cls, e["name"])]
            for e in system.get(array, [])
            if (cls, e["name"]) in tech_of
        }

    gen_tech = uids("Generator", "generator_array")
    bat_tech = uids("Battery", "battery_array")
    # gross power built = energy / (energy_power_ratio × derating)
    hours = {
        int(b["uid"]): float(b.get("energy_power_ratio") or 1.0)
        * net_of.get(("Battery", b["name"]), 1.0)
        for b in system.get("battery_array", [])
    }
    gen_net = {
        int(e["uid"]): net_of.get(("Generator", e["name"]), 1.0)
        for e in system.get("generator_array", [])
    }
    gcap = _capacity_by_tech(
        _read_out(out, "Generator", "capainst_sol"), stage_year, gen_tech
    )
    bcap = _capacity_by_tech(
        _read_out(out, "Battery", "capainst_sol"),
        stage_year,
        bat_tech,
        {u: 1.0 / h for u, h in hours.items()},
    )
    cap = pd.concat([gcap, bcap], axis=1)
    cap = cap.T.groupby(level=0).sum().T.reindex(years).fillna(0.0)
    line_tech = {int(e["uid"]): "Transmission" for e in system.get("line_array", [])}
    lcap = _capacity_by_tech(
        _read_out(out, "Line", "capainst_sol"), stage_year, line_tech
    )

    dur = {int(b["uid"]): float(b["duration"]) for b in sim["block_array"]}
    gen = _read_out(out, "Generator", "generation_sol")
    gen = gen[gen["uid"].isin(gen_tech)]
    gen = gen.assign(
        year=gen["stage"].map(stage_year),
        tech=gen["uid"].map(gen_tech),
        # gross generation, as AMEBA reports it
        mwh=gen["value"] * gen["block"].map(dur) / gen["uid"].map(gen_net),
    )
    gen_twh = (
        gen.pivot_table(index="year", columns="tech", values="mwh", aggfunc="sum") / 1e6
        if not gen.empty
        else pd.DataFrame(index=years)
    )
    net = pd.Series(0.0, index=years)
    for fld, sign in (("fout_sol", 1.0), ("finp_sol", -1.0)):
        flow = _read_out(out, "Battery", fld)
        flow = flow[flow["uid"].isin(bat_tech)]
        mwh = sign * flow["value"] * flow["block"].map(dur)
        net = net.add(mwh.groupby(flow["stage"].map(stage_year)).sum(), fill_value=0.0)
    if bat_tech:
        gen_twh["ESS"] = net / 1e6
    gen_twh = gen_twh.reindex(years).fillna(0.0)

    return {
        "gen_inv": _increase(cap),
        "tx_inv": _increase(lcap.reindex(columns=["Transmission"]).fillna(0.0)),
        "gen_twh": gen_twh,
        "cmg": _average_price(out, planning, stage_year, dur),
    }


def _average_price(
    out: Path,
    planning: dict[str, Any],
    stage_year: dict[int, int],
    dur: dict[int, float],
) -> pd.DataFrame:
    """Duration-weighted average of the bus duals over AMEBA busbars."""
    sim = planning["simulation"]
    buses = [
        int(b["uid"])
        for b in planning["system"].get("bus_array", [])
        if not str(b["name"]).endswith(INTERNAL_BUS_SUFFIX)
    ]
    blocks = [
        (int(s["uid"]), int(b["uid"]))
        for s in sim["stage_array"]
        for b in sim["block_array"][
            int(s["first_block"]) : int(s["first_block"]) + int(s["count_block"])
        ]
    ]
    index = pd.MultiIndex.from_tuples(
        [(st, bl, u) for st, bl in blocks for u in buses],
        names=["stage", "block", "uid"],
    )
    dual = _read_out(out, "Bus", "balance_dual")
    # sparse output: an absent row is 0
    price = (
        dual.groupby(["stage", "block", "uid"])["value"]
        .sum()
        .reindex(index)
        .fillna(0.0)
        .reset_index()
    )
    weight = price["block"].map(dur)
    year = price["stage"].map(stage_year)
    cmg = (price["value"] * weight).groupby(year).sum() / weight.groupby(year).sum()
    return pd.DataFrame({"CMg": cmg})


# ----------------------------------------------------------------------
# AMEBA side
def _glob_one(root: Path, pattern: str) -> Path | None:
    hits = sorted(root.glob(pattern))
    return hits[0] if hits else None


def _to_modeled(frame: pd.DataFrame, years: list[int]) -> pd.DataFrame:
    """Sum the rows of gap years into the next modeled year."""
    modeled = np.array(sorted(years))
    idx = np.searchsorted(modeled, frame.index.to_numpy(), side="left")
    keep = idx < len(modeled)
    part = frame[keep].copy()
    part.index = modeled[idx[keep]]
    return part.groupby(level=0).sum().reindex(modeled).fillna(0.0)


def _investments(path: Path, column: str | None, years: list[int]) -> pd.DataFrame:
    inv = read_csv_file(path)
    inv["year"] = inv["time"].astype(str).str[:4].astype(int)
    if column is None:
        wide = inv.groupby("year")["value [MW]"].sum().to_frame("Transmission")
    else:
        wide = inv.pivot_table(
            index="year", columns=column, values="value [MW]", aggfunc="sum"
        )
    return _to_modeled(wide, years)


def ameba_tables(
    reference: Path, blocks: pd.DataFrame | None, years: list[int]
) -> dict[str, pd.DataFrame]:
    """The comparison tables of the published AMEBA run in *reference*.

    *blocks* is the AMEBA ``blocksTable`` (stage, block, duration [h]);
    without it the energy and price tables are skipped.
    """
    tables: dict[str, pd.DataFrame] = {}
    path = _glob_one(reference, "*Generation investment [[]MW[]].csv")
    if path is not None:
        tables["gen_inv"] = _investments(path, "technology", years)
    path = _glob_one(reference, "*Transmission investment [[]MW[]].csv")
    if path is not None:
        tables["tx_inv"] = _investments(path, None, years)
    if blocks is None:
        return tables
    bt = blocks.set_axis(["stage_id", "block_id", "dur"], axis=1)
    path = _glob_one(reference, "*di_system.csv*")
    if path is not None:
        data = read_csv_file(path).merge(bt, on=["stage_id", "block_id"])
        cols = [
            c
            for c in data.columns
            if c.endswith(" gen [GW]") and c != "Renewable gen [GW]"
        ]
        energy = data[cols].mul(data["dur"], axis=0)
        energy.columns = [c.removesuffix(" gen [GW]") for c in cols]
        twh = energy.groupby(data["year"]).sum() / 1000.0
        tables["gen_twh"] = twh.reindex([y for y in years if y in twh.index])
    path = _glob_one(reference, "*di_marginal_cost.csv*")
    if path is not None:
        data = read_csv_file(path).merge(bt, on=["stage_id", "block_id"])
        weighted = data["Marginal price [USD/MWh]"] * data["dur"]
        cmg = (
            weighted.groupby(data["year"]).sum()
            / data["dur"].groupby(data["year"]).sum()
        )
        tables["cmg"] = pd.DataFrame({"CMg": cmg}).reindex(
            [y for y in years if y in cmg.index]
        )
    return tables


# ----------------------------------------------------------------------
def compare_case(
    case_dir: Path,
    reference: Path | None,
    *,
    output_dir: Path | None = None,
    blocks: pd.DataFrame | None = None,
) -> dict[str, pd.DataFrame]:
    """gtopt vs AMEBA tables, columns ``<item> gtopt`` / ``<item> ameba``."""
    ours = gtopt_tables(case_dir, output_dir)
    years = [int(y) for y in ours["cmg"].index]
    theirs = ameba_tables(reference, blocks, years) if reference else {}
    out: dict[str, pd.DataFrame] = {}
    for key, frame in ours.items():
        ref = theirs.get(key, pd.DataFrame(index=years))
        cols = sorted(set(frame.columns) | set(ref.columns))
        parts = {}
        for col in cols:
            parts[f"{col} gtopt"] = (
                frame.reindex(index=years)[col] if col in frame else 0.0
            )
            if key in theirs:
                parts[f"{col} ameba"] = (
                    ref.reindex(index=years)[col] if col in ref else 0.0
                )
        joined = pd.DataFrame(parts, index=years).fillna(0.0)
        keep = [c for c in joined.columns if joined[c].abs().max() > 1e-6]
        out[key] = joined[keep]
        out[key].index.name = "year"
    return out


def format_report(tables: dict[str, pd.DataFrame]) -> str:
    """Plain-text report, one block per table, with its unit."""
    lines: list[str] = []
    for key, frame in tables.items():
        lines.append(f"== {key}: {TABLES.get(key, '')}")
        digits = 2 if key in ("gen_twh", "cmg") else 0
        lines.append(frame.round(digits).to_string())
        lines.append("")
    return "\n".join(lines)
