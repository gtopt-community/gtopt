# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read the semicolon CSV tables of an energy-and-reserve dispatch case.

Layout of IEEE DataPort 10.21227/79ag-as92 (M. Rodrigues, "Data for
Multistage Day-Ahead Scheduling of Energy and Reserves", 2023): one
directory per system with

* ``*bus_data.csv``: ``Bus_id; Gen_id; Load_id[; Bus_type]`` (type 3 =
  reference bus);
* ``*gen_data.csv``: ``Gen_id; Energy_Cost; Max_gen; Min_gen;
  Ramp_Limit; Up_reserve_cost; Dn_reserve_cost; Redispatch_Cost;
  Gen_Bus``;
* ``*branch_data.csv``: ``From_Bus; To_Bus; Transmission_Capacity;
  Reactance`` (MW, p.u.);
* ``*demand_data.csv``: ``Load_id; Load_bus[; Active_load]`` (MW);
* ``*simulation_data.csv``: ``[d0;] K; S; T; phi_1; flag_ms; L`` (base
  demand, stages, demand samples, hours, AR coefficient, multistage
  flag, lags);
* optionally ``*initial_demand.csv``: ``Bus_id; Load_id;
  Initial_demand``.

Files are matched by suffix, columns by name (case-insensitive); the
UTF-8 byte-order mark of the originals is accepted.
"""

from __future__ import annotations

import csv
import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

#: Required table suffixes.
TABLES: tuple[str, ...] = ("bus_data", "gen_data", "branch_data", "demand_data")


class DatasetError(ValueError):
    """The directory does not hold the expected tables / columns."""


@dataclass(frozen=True)
class ErGen:
    """One generator row (costs per MWh / per MW·h, powers in MW)."""

    gen_id: int
    bus: int
    energy_cost: float
    pmax: float
    pmin: float
    ramp: float
    up_cost: float
    dn_cost: float
    redispatch_cost: float


@dataclass(frozen=True)
class ErBranch:
    """One branch row."""

    from_bus: int
    to_bus: int
    capacity: float
    reactance: float


@dataclass(frozen=True)
class ErLoad:
    """One load row (``mw`` is ``None`` when the table has no value)."""

    load_id: int
    bus: int
    mw: float | None


@dataclass
class ErDataset:
    """Every table of one system directory."""

    buses: list[int]
    reference_buses: list[int]
    gens: list[ErGen]
    branches: list[ErBranch]
    loads: list[ErLoad]
    simulation: dict[str, Any]
    source: str = ""

    @property
    def hours(self) -> int:
        """Day-ahead horizon ``T`` [h] (24 when absent)."""
        return int(self.simulation.get("t", 24))


def _rows(path: Path) -> list[dict[str, str]]:
    """Rows of a semicolon CSV with lower-case keys.

    A row with more fields than the header is an error: ``DictReader``
    files the surplus under the key ``None`` as a list, which crashed the
    ``.strip()`` below with an ``AttributeError``."""
    try:
        with path.open(encoding="utf-8-sig", newline="") as fh:
            reader = csv.DictReader(fh, delimiter=";")
            rows = []
            for row in reader:
                if None in row:
                    raise DatasetError(
                        f"{path}:{reader.line_num}: {len(reader.fieldnames or ())} "
                        f"columns in the header, more fields in the row "
                        f"(extra: {row[None]!r})"
                    )
                if any((v or "").strip() for v in row.values()):
                    rows.append(
                        {
                            (k or "").strip().lower(): (v or "").strip()
                            for k, v in row.items()
                        }
                    )
            return rows
    except (UnicodeDecodeError, csv.Error) as exc:
        raise DatasetError(f"{path}: not a readable CSV table: {exc}") from exc


def _float(text: str, what: str) -> float:
    """A finite number (``nan`` / ``inf`` reach the LP as NaN bounds and
    the JSON as invalid ``NaN`` literals)."""
    try:
        value = float(text)
    except ValueError as exc:
        raise DatasetError(f"{what}: not a number: {text!r}") from exc
    if not math.isfinite(value):
        raise DatasetError(f"{what}: non-finite number {text!r}")
    return value


def _find(directory: Path, suffix: str) -> Path | None:
    """The one ``*<suffix>.csv`` of *directory* (``None`` when absent)."""
    hits = sorted(
        p
        for p in directory.iterdir()
        if p.is_file()
        and p.name.lower().endswith(f"{suffix}.csv")
        and not p.name.startswith("._")
    )
    if len(hits) > 1:
        raise DatasetError(f"{directory}: several *{suffix}.csv: {hits}")
    return hits[0] if hits else None


def _required(directory: Path, suffix: str) -> Path:
    """The one ``*<suffix>.csv`` of *directory*; error when absent."""
    path = _find(directory, suffix)
    if path is None:
        raise DatasetError(f"{directory}: no *{suffix}.csv")
    return path


def _get(row: dict[str, str], *keys: str, table: str) -> str:
    for k in keys:
        if k in row and row[k] != "":
            return row[k]
    raise DatasetError(f"{table}: missing column {keys[0]!r} (row {row})")


def _scalar(text: str) -> Any:
    low = text.lower()
    if low in ("true", "false"):
        return low == "true"
    try:
        num = float(text)
    except ValueError:
        return text
    if not math.isfinite(num):
        raise DatasetError(f"simulation_data: non-finite number {text!r}")
    return int(num) if num.is_integer() else num


def read_dataset(directory: Path) -> ErDataset:
    """Read one system directory of the dataset."""
    directory = Path(directory)
    if not directory.is_dir():
        raise DatasetError(f"{directory}: not a directory")
    bus_rows = _rows(_required(directory, "bus_data"))
    gen_rows = _rows(_required(directory, "gen_data"))
    br_rows = _rows(_required(directory, "branch_data"))
    ld_rows = _rows(_required(directory, "demand_data"))
    sim_path = _find(directory, "simulation_data")
    sim_rows = _rows(sim_path) if sim_path else []
    simulation = {k: _scalar(v) for k, v in (sim_rows[0] if sim_rows else {}).items()}

    buses = [int(_get(r, "bus_id", table="bus_data")) for r in bus_rows]
    refs = [int(r["bus_id"]) for r in bus_rows if r.get("bus_type") == "3"]
    gens = [
        ErGen(
            gen_id=int(_get(r, "gen_id", table="gen_data")),
            bus=int(_get(r, "gen_bus", table="gen_data")),
            energy_cost=_float(
                _get(r, "energy_cost", table="gen_data"), "gen_data energy_cost"
            ),
            pmax=_float(_get(r, "max_gen", table="gen_data"), "gen_data max_gen"),
            pmin=_float(_get(r, "min_gen", table="gen_data"), "gen_data min_gen"),
            ramp=_float(
                r.get("ramp_limit") or _get(r, "max_gen", table="gen_data"),
                "gen_data ramp_limit",
            ),
            up_cost=_float(r.get("up_reserve_cost") or "0", "gen_data up_reserve_cost"),
            dn_cost=_float(r.get("dn_reserve_cost") or "0", "gen_data dn_reserve_cost"),
            redispatch_cost=_float(
                r.get("redispatch_cost") or "0", "gen_data redispatch_cost"
            ),
        )
        for r in gen_rows
    ]
    branches = [
        ErBranch(
            from_bus=int(_get(r, "from_bus", table="branch_data")),
            to_bus=int(_get(r, "to_bus", table="branch_data")),
            capacity=_float(
                _get(r, "transmission_capacity", table="branch_data"),
                "branch_data transmission_capacity",
            ),
            reactance=_float(
                _get(r, "reactance", table="branch_data"), "branch_data reactance"
            ),
        )
        for r in br_rows
    ]
    loads = [
        ErLoad(
            load_id=int(_get(r, "load_id", table="demand_data")),
            bus=int(_get(r, "load_bus", table="demand_data")),
            mw=(
                _float(r["active_load"], "demand_data active_load")
                if r.get("active_load")
                else None
            ),
        )
        for r in ld_rows
    ]
    known = set(buses)
    for g in gens:
        if g.bus not in known:
            raise DatasetError(f"generator {g.gen_id}: unknown bus {g.bus}")
    for b in branches:
        if b.from_bus not in known or b.to_bus not in known:
            raise DatasetError(f"branch {b.from_bus}-{b.to_bus}: unknown bus")
    for ld in loads:
        if ld.bus not in known:
            raise DatasetError(f"load {ld.load_id}: unknown bus {ld.bus}")
    return ErDataset(
        buses=buses,
        reference_buses=refs,
        gens=gens,
        branches=branches,
        loads=loads,
        simulation=simulation,
        source=directory.name,
    )
