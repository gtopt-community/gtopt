# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""OSeMOSYS result tables from a gtopt run, and their comparison.

gtopt writes long-form ``<Class>/<field>_sol`` streams (``scenario,
stage, block, uid, value``; stage-level columns carry ``block = 0``),
read through :mod:`gtopt_shared.output_reader` so every layout works:
CSV or Parquet, compressed or not, one file, one per scene
(``output_partition = per_scene``: ``activity_sol_s0.csv``,
``activity_sol.parquet/scene=0/``) or one per (scene, phase)
(``per_phase``: ``activity_sol_s0_p0.csv``, ``.../scene=0/phase=0/``).
A missing stream is an error, never an empty table.  The tables are
rebuilt with the OSeMOSYS definitions:

* ``TotalTechnologyModelPeriodActivity`` [PJ] = sum of
  ``activity * duration / 8760`` over modes, slices and years;
* ``NewCapacity`` [GW] = sum over years of ``expcap * expmod``;
* ``AccumulatedNewCapacity`` [GW] (last year) = ``capainst - residual``;
* ``CapitalInvestment`` [M$] = sum of ``CapitalCost_y * NewCapacity_y``;
* ``AnnualVariableOperatingCost`` [M$] = sum of
  ``VariableCost * activity * YearSplit``;
* ``AnnualEmissions`` [Mt] = sum of ``EmissionActivityRatio * activity
  * YearSplit``.

Technologies without a capacity in gtopt (capital and fixed cost 0:
imports, RIV) have a degenerate OSeMOSYS capacity; their capacity rows
are reported as skipped.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pandas as pd

from gtopt_shared.committed_csv import read_csv_frame
from gtopt_shared.output_reader import read_stream_pandas
from osemosys2gtopt._convert import process_modes
from osemosys2gtopt._reader import OsemosysData

#: Upstream expectations, tests/test_gnu_mathprog.py of
#: OSeMOSYS/OSeMOSYS_GNU_MathProg (Apache-2.0).
UTOPIA_OBJECTIVE = 29446.86269  # M$ (glpsol, osemosys.txt)
UTOPIA_TABLES: dict[str, dict[str, float]] = {
    "AccumulatedNewCapacity_2010": {
        "E01": 2.279801,
        "E31": 0.11,
        "IMPDSL1": 77.597496,
        "IMPHCO1": 191.565506,
        "RHE": 46.867723,
        "RHO": 46.135248,
        "RL1": 18.901890,
        "SRE": 0.1,
        "TXD": 11.69,
        "RIV": 5.587785,
    },
    "NewCapacity": {
        "E01": 2.279801,
        "E31": 0.11,
        "IMPDSL1": 1717.805326,
        "IMPHCO1": 1451.847478,
        "RHE": 46.867723,
        "RHO": 46.135248,
        "RIV": 97.919280,
        "RL1": 34.303990,
        "SRE": 0.1,
        "TXD": 17.79,
    },
    "CapitalInvestment": {
        "E01": 2845.536735,
        "E31": 330.0,
        "RHE": 4218.095050,
        "RHO": 4613.524752,
        "SRE": 10.0,
        "TXD": 18572.76,
    },
    "AnnualVariableOperatingCost": {
        "E01": 90.471708,
        "E31": 0.000310,
        "E51": 0.000563,
        "IMPDSL1": 10618.931276,
        "IMPHCO1": 1884.827246,
        "RHE": 0.002048,
        "RHO": 0.006237,
        "RIV": 0.000968,
        "RL1": 0.001841,
        "TXD": 0.001709,
    },
    "AnnualEmissions": {"CO2": 163.516797, "NOX": 170.895},
    "TotalTechnologyModelPeriodActivity": {
        "E01": 301.572359341649,
        "E31": 30.98719154944,
        "E51": 56.29176,
        "IMPDSL1": 1061.89312756574,
        "IMPHCO1": 942.413622942653,
        "RHE": 204.751310891089,
        "RHO": 623.698689108911,
        "RL1": 184.1,
        "TXD": 170.895,
        "RIV": 96.8349735920001,
    },
}
UNITS = {
    "objective": "M$",
    "AccumulatedNewCapacity_2010": "GW",
    "NewCapacity": "GW",
    "CapitalInvestment": "M$",
    "AnnualVariableOperatingCost": "M$",
    "AnnualEmissions": "Mt",
    "TotalTechnologyModelPeriodActivity": "PJ",
}
#: Reference CSV file (glpsol ``results/``) of each table.
_REFERENCE_FILES = {
    "NewCapacity": "NewCapacity.csv",
    "CapitalInvestment": "CapitalInvestment.csv",
    "AnnualVariableOperatingCost": "AnnualVariableOperatingCost.csv",
    "AnnualEmissions": "AnnualEmissions.csv",
    "TotalTechnologyModelPeriodActivity": "TotalTechnologyModelPeriodActivity.csv",
}


def _read_sol(out_dir: Path, field: str) -> pd.DataFrame:
    """The ``CarrierProcess/<field>_sol`` stream, in any gtopt layout.

    Raises ``FileNotFoundError`` when the stream is absent: a silent empty
    frame would report every table as 0.
    """
    stem = f"CarrierProcess/{field}_sol"
    df = read_stream_pandas(out_dir, stem)
    if df is None:
        raise FileNotFoundError(
            f"{out_dir}: no gtopt output stream {stem} (csv or parquet, "
            "single or partitioned); is this a gtopt output directory of "
            "the converted case?"
        )
    return df


def read_objective(out_dir: Path) -> float:
    """``obj_value`` of ``solution.csv`` (summed over cells)."""
    sol = read_csv_frame(out_dir / "solution.csv")
    return float(sol["obj_value"].sum())


def gtopt_tables(
    out_dir: Path, data: OsemosysData, region: str | None = None
) -> dict[str, Any]:
    """Rebuild the OSeMOSYS tables from the gtopt output directory."""
    region = region or str(data.sets["REGION"][0])
    techs = [str(t) for t in data.sets["TECHNOLOGY"]]
    years = data.years
    slices = [str(s) for s in data.sets["TIMESLICE"]]
    n_slices = len(slices)

    def year_split(stage: int, block: int) -> float:
        # Global block uid -> (year, slice): blocks are numbered year-major.
        local = (block - 1) % n_slices
        return data.get("YearSplit", slices[local], years[stage - 1])

    activity: dict[str, float] = dict.fromkeys(techs, 0.0)
    varcost: dict[str, float] = dict.fromkeys(techs, 0.0)
    emissions: dict[str, float] = {str(e): 0.0 for e in data.sets["EMISSION"]}
    tech_modes = {t: process_modes(data, region, t) or [1] for t in techs}
    n_fields = max(len(m) for m in tech_modes.values())
    for pos in range(n_fields):
        field = "activity" if pos == 0 else f"activity_{pos + 1}"
        df = _read_sol(out_dir, field)
        for row in df.itertuples(index=False):
            if int(row.uid) > len(techs):
                continue  # <fuel>_dump sinks
            tech = techs[int(row.uid) - 1]
            if pos >= len(tech_modes[tech]):
                continue
            mode = tech_modes[tech][pos]
            pj = float(row.value) * year_split(int(row.stage), int(row.block))
            year = years[int(row.stage) - 1]
            activity[tech] += pj
            varcost[tech] += pj * data.get("VariableCost", region, tech, mode, year)
            for e in emissions:
                emissions[e] += pj * data.get(
                    "EmissionActivityRatio", region, tech, e, mode, year
                )

    expmod = _read_sol(out_dir, "expmod")
    capainst = _read_sol(out_dir, "capainst")
    new_cap: dict[str, float] = {}
    capital: dict[str, float] = {}
    for row in expmod.itertuples(index=False):
        tech = techs[int(row.uid) - 1]
        year = years[int(row.stage) - 1]
        unit = data.get("CapacityOfOneTechnologyUnit", region, tech, year)
        built = float(row.value) * (unit if unit > 0.0 else 1.0)
        new_cap[tech] = new_cap.get(tech, 0.0) + built
        capital[tech] = capital.get(tech, 0.0) + built * data.get(
            "CapitalCost", region, tech, year
        )
    accumulated: dict[str, float] = {}
    last = capainst[capainst["stage"] == len(years)]
    for row in last.itertuples(index=False):
        tech = techs[int(row.uid) - 1]
        accumulated[tech] = float(row.value) - data.get(
            "ResidualCapacity", region, tech, years[-1]
        )
    tables: dict[str, Any] = {
        "TotalTechnologyModelPeriodActivity": activity,
        "AnnualVariableOperatingCost": varcost,
        "AnnualEmissions": emissions,
        "NewCapacity": new_cap,
        "AccumulatedNewCapacity_2010": accumulated,
        "CapitalInvestment": capital,
    }
    solution = out_dir / "solution.csv"
    if solution.exists():
        tables["objective"] = read_objective(out_dir)
    return tables


def reference_tables(ref_dir: Path) -> dict[str, Any]:
    """The same tables from an OSeMOSYS (glpsol) ``results/`` directory."""
    tables: dict[str, Any] = {}
    for name, fname in _REFERENCE_FILES.items():
        df = read_csv_frame(ref_dir / fname)
        key = "EMISSION" if name == "AnnualEmissions" else "TECHNOLOGY"
        tables[name] = df.groupby(key)["VALUE"].sum().to_dict()
    acc = read_csv_frame(ref_dir / "AccumulatedNewCapacity.csv")
    last = acc[acc["YEAR"] == acc["YEAR"].max()]
    tables["AccumulatedNewCapacity_2010"] = dict(
        zip(last["TECHNOLOGY"], last["VALUE"], strict=True)
    )
    return tables


@dataclass
class Row:
    """One compared value."""

    table: str
    key: str
    gtopt: float | None
    expected: float
    note: str = ""

    def ok(self, rtol: float, atol: float) -> bool:
        """True when the value matches (or the row is skipped)."""
        if self.note:
            return True
        if self.gtopt is None:
            return False
        return abs(self.gtopt - self.expected) <= atol + rtol * abs(self.expected)


def compare_tables(tables: dict[str, Any], ref_dir: Path | None = None) -> list[Row]:
    """Rows of gtopt vs the reference (default: upstream UTOPIA tables)."""
    expected: dict[str, Any] = (
        reference_tables(ref_dir) if ref_dir else dict(UTOPIA_TABLES)
    )
    rows: list[Row] = []
    if "objective" in tables:
        rows.append(Row("objective", "total", tables["objective"], UTOPIA_OBJECTIVE))
    capacity_tables = ("NewCapacity", "AccumulatedNewCapacity_2010")
    for table, values in expected.items():
        got = tables.get(table, {})
        for key, exp in sorted(values.items()):
            if table in capacity_tables and key not in got:
                rows.append(
                    Row(table, key, None, exp, "skipped: free capacity (degenerate)")
                )
                continue
            rows.append(Row(table, key, got.get(key, 0.0), exp))
    return rows


def format_report(rows: list[Row], rtol: float = 1e-3, atol: float = 1e-4) -> str:
    """Plain-text report, one line per value, with units."""
    lines = [f"{'table':36s} {'key':8s} {'gtopt':>16s} {'expected':>16s} unit  ok"]
    for r in rows:
        unit = UNITS.get(r.table, "")
        got = "-" if r.gtopt is None else f"{r.gtopt:16.6f}"
        mark = r.note or ("ok" if r.ok(rtol, atol) else "DIFF")
        lines.append(
            f"{r.table:36s} {r.key:8s} {got:>16s} {r.expected:16.6f} {unit:5s} {mark}"
        )
    return "\n".join(lines)
