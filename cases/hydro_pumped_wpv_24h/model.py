"""Shared data and declared assumptions of the hydro_pumped_wpv_24h case.

Read by ``make_case.py`` (writes the gtopt JSONs) and ``reference_lp.py``
(independent scipy/HiGHS model).  Only the *data* is shared; the two
scripts write the equations separately.
"""

import csv
from dataclasses import dataclass
from pathlib import Path

DATA = Path(__file__).resolve().parent / "data"

#: hm³ per (m³/s · h)
FCR = 0.0036
#: Constant natural inflow into reservoir A [m³/s] (assumption: the
#: dataset gives no inflows; 300 m³/s puts the daily joint output of the
#: "full" wind/PV day at 37 420 MWh, inside the published Pareto range).
INFLOW_A = 300.0
#: Usable volume of the daily-regulation reservoirs B, C, D as hours of
#: plant maximum flow (assumption: the storage curves named in the
#: description are not in the dataset).
DAILY_STORAGE_HOURS = 8.0
#: Reservoir A (multi-year): large, non-binding volume [hm³].
A_VOLUME = 2000.0
#: Pump efficiency of the reversible unit A4 [p.u.] (assumption).
PUMP_EFFICIENCY = 0.85
#: Grid (residual-load) supply capacity [MW], non-binding.
GRID_CAPACITY = 20000.0


@dataclass(frozen=True)
class Plant:
    name: str
    capacity_mw: float
    qmax_m3s: float

    @property
    def rho(self) -> float:
        """Production factor [MW/(m³/s)] = installed MW / max flow."""
        return self.capacity_mw / self.qmax_m3s

    @property
    def volume_hm3(self) -> float:
        if self.name == "A":
            return A_VOLUME
        return self.qmax_m3s * DAILY_STORAGE_HOURS * FCR


@dataclass(frozen=True)
class Unit:
    plant: str
    name: str
    pmax_mw: float
    pump_mw: float
    zones_mw: tuple[tuple[float, float], ...]


def _rows(name: str) -> list[dict[str, str]]:
    with (DATA / name).open(newline="", encoding="utf-8") as fh:
        return list(csv.DictReader(fh))


def plants() -> dict[str, Plant]:
    return {
        r["plant"]: Plant(r["plant"], float(r["capacity_mw"]), float(r["qmax_m3s"]))
        for r in _rows("plants.csv")
    }


def units() -> list[Unit]:
    out = []
    for r in _rows("units.csv"):
        zones = tuple(
            (float(lo), float(hi))
            for lo, hi in (z.split("-") for z in r["zones_mw"].split(";"))
        )
        out.append(
            Unit(r["plant"], r["unit"], float(r["pmax_mw"]), float(r["pump_mw"]), zones)
        )
    return out


def profiles(day: str) -> dict[str, list[float]]:
    """24 h MW profiles for ``day`` in {"full", "lack"}."""
    rows = _rows("profiles.csv")
    return {
        "load": [float(r["load_mw"]) for r in rows],
        "wind": [float(r[f"wind_{day}_mw"]) for r in rows],
        "pv": [float(r[f"pv_{day}_mw"]) for r in rows],
    }


#: Plant order down the cascade (A → B → C → D → river).
CASCADE = ("A", "B", "C", "D")

#: Case variants: (wind/PV day, pumped storage on, forbidden zones on).
VARIANTS = {
    "hp_full": ("full", True, False),
    "hp_full_nopump": ("full", False, False),
    "hp_lack": ("lack", True, False),
    "hp_full_fz": ("full", True, True),
}
