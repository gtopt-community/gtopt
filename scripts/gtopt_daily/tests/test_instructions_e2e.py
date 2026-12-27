# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every shipped instruction of the Coordinador, solved on a small case.

One plant and a gas unit.  Each instruction is solved twice:
without it, and the solution must break the order; with it, and the solution
must follow it.  The three kinds of stage are solved: ``hours``, two days hour
by hour; ``typical``, two phases of one typical day of 8 blocks in order; and
``blocks``, the same as plain load blocks.  In the last two the order holds for
the mean of a block.  The order is checked on the solution files with the limits
written here by hand, never with the text of the constraint.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
from collections.abc import Callable
from dataclasses import dataclass, field, replace
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.output_reader import read_stream_pandas

from gtopt_daily.calendar import Layout, NewStage
from gtopt_daily.instructions import (
    DEFAULT_FILE,
    HISTORY_FILE,
    BLOCK_FORMS,
    add_instructions,
    volume_at_level,
)

HOURS = 48
#: Hours of a load block.
WIDTH = 3
PMAX = 200.0
START_MW = 60.0
TOL = 1e-4
SERVICES = ("CPF", "CSF", "CTF")
#: Units and usable volume [hm3] (``None``: no reservoir) of every plant.
PLANTS: dict[str, tuple[list[str], tuple[float, float] | None]] = {
    "PANGUE": (["PANGUE_U1", "PANGUE_U2"], (0.0, 72.0)),
    "RALCO": (["RALCO_U1", "RALCO_U2"], (0.0, 1200.0)),
    "ANGOSTURA": (["ANGOSTURA_U1", "ANGOSTURA_U2", "ANGOSTURA_U3"], None),
    "ANTUCO": (["ANTUCO_U1", "ANTUCO_U2"], None),
    "ELTORO": (["EL_TORO_U1", "EL_TORO_U2"], (0.0, 6000.0)),
    "ABANICO": (["ABANICO"], None),
    "RUCUE": (["RUCUE"], None),
    "COLBUN": (["COLBUN_U1", "COLBUN_U2"], (0.0, 1600.0)),
    "PEHUENCHE": (["PEHUENCHE_U1", "PEHUENCHE_U2"], (0.0, 200.0)),
    "CIPRESES": (["CIPRESES_U1", "CIPRESES_U2", "CIPRESES_U3"], (0.0, 200.0)),
    "RAPEL": ([f"RAPEL_U{k}" for k in range(1, 6)], (0.0, 700.0)),
    "CANUTILLAR": (["CANUTILLAR_U1", "CANUTILLAR_U2"], (0.0, 1100.0)),
    "ALFALFAL": (["ALFALFAL"], None),
    "LAS_LAJAS": (["LAS_LAJAS"], None),
    "SAUZAL": (["SAUZAL"], None),
    "LA_HIGUERA": (["LA_HIGUERA"], None),
}


@dataclass
class Run:
    """The solution of two days, by hour or by block of *width* hours."""

    width: int
    power: pd.DataFrame
    flow: pd.Series
    volume: pd.Series
    reserve: dict[tuple[str, str], pd.Series]

    def when(self, first: int = 0, last: int = 24, days: int = 2) -> list[int]:
        """Blocks inside *first*:00 to *last*:00 of the first *days*."""
        return [
            k
            for k in range(min(24 * days // self.width, len(self.power)))
            if first <= k * self.width % 24 <= last - self.width
        ]

    def steps(self, first: int = 0, last: int = 24, days: int = 2) -> pd.Series:
        """Change of the generation [MW] from the block before, inside the window."""
        total = self.power.sum(axis=1)
        step = total.diff()
        step.iloc[0] = total.iloc[0] - START_MW
        inside = self.when(first, last, days)
        if self.width > 1:  # every hour from the start of the block before
            w = self.width
            inside = [k for k in inside if first < k * w % 24 - w + 1 and k * w % 24]
        assert inside
        return step.loc[inside]

    def first_day(self) -> Run:
        """The solution of the first day or phase."""
        n = 24 // self.width
        return Run(
            self.width,
            self.power.iloc[:n],
            self.flow.iloc[:n],
            self.volume.iloc[:n],
            {k: v.iloc[:n] for k, v in self.reserve.items()},
        )


Check = Callable[[Run], bool]


#: Checks that compare one hour with the next: plain load blocks have none.
HOURLY: set[Check] = set()


def climb(limit: float, first: int = 0, last: int = 24, days: int = 2) -> Check:
    """The plant never climbs more than *limit* MW in one hour."""

    def check(r: Run) -> bool:
        return bool((r.steps(first, last, days) <= limit * r.width + TOL).all())

    HOURLY.add(check)
    return check


def flat(r: Run) -> bool:
    """The generation only changes at midnight, and there is some."""
    some = r.power.sum(axis=1).sum() > 1.0
    return bool(some and (r.steps(1, 24).abs() <= TOL).all())


def power(
    low: float,
    high: float,
    unit: str = "",
    first: int = 0,
    last: int = 24,
    days: int = 2,
) -> Check:
    """Power of one unit, or of the plant, between two values [MW]."""

    def check(r: Run) -> bool:
        mw = (r.power[unit] if unit else r.power.sum(axis=1)).loc[
            r.when(first, last, days)
        ]
        return bool(mw.between(low - TOL, high + TOL).all())

    return check


def flow(
    low: float, high: float, first: int = 0, last: int = 24, days: int = 2
) -> Check:
    """Turbined and spilled water between two values [m3/s]."""

    def check(r: Run) -> bool:
        water = r.flow.loc[r.when(first, last, days)]
        return bool(water.between(low - TOL, high + TOL).all())

    return check


def mean_flow(low: float, high: float) -> Check:
    """Mean of every day between two values [m3/s]."""

    def check(r: Run) -> bool:
        mean = r.flow.groupby(r.flow.index * r.width // 24).mean()
        return bool(mean.between(low - TOL, high + TOL).all())

    return check


def level(lake: str, low: float, high: float, at_end: bool = False) -> Check:
    """Level of the reservoir between two values [m a.s.l.]."""

    def check(r: Run) -> bool:
        vol = r.volume.iloc[-1:] if at_end else r.volume
        top = volume_at_level(lake, high) if high < 1e5 else 1e9
        bottom = volume_at_level(lake, low) if low > 0 else -1.0
        return bool(vol.between(bottom - 1e-2, top + 1e-2).all())

    return check


def no_reserve(
    *services: str, unit: str = "", first: int = 0, last: int = 24, days: int = 2
) -> Check:
    """No reserve of these services (none given: all) in these hours."""

    def check(r: Run) -> bool:
        return all(
            (r.reserve[u, s].loc[r.when(first, last, days)] <= TOL).all()
            for u in ([unit] if unit else r.power.columns)
            for s in (services or SERVICES)
        )

    return check


@dataclass
class Order:
    """An instruction, the case that breaks it and what it asks for."""

    plant: str
    checks: list[Check]
    #: The hydro costs more than the gas: it does not run by itself.
    dear: bool = False
    inflow: float = 100.0
    #: Level [m a.s.l.] at the start.
    level: float | None = None
    #: First day of the case, when it is not ``desde``.
    day: str | None = None
    params: dict[str, float] = field(default_factory=dict)
    #: Services that the order leaves free: the plant still gives them.
    free: tuple[str, ...] = ()
    #: The plant gives reserve: 60 MW up and down of every service.
    reserves: bool = True
    #: Demand of the even and of the odd hours [MW].
    demand: tuple[float, float] = (150.0, 1500.0)
    pmax: float = PMAX
    #: It depends on the level at the start: the first phase alone has it.
    first_phase: bool = False
    #: A plant without power in the whole case.
    out: str = ""
    #: Fields that differ with load blocks.
    blocks: dict[str, Any] = field(default_factory=dict)


ALL = 1e9
#: A demand that takes a plant at full load in every hour [MW].
FULL = (700.0, 1500.0)
#: A larger plant: a block of 3 hours can climb three times as much.
LARGE = {"pmax": 1500.0, "inflow": 1500.0, "demand": (150.0, 4000.0)}
#: One case per instruction; ``name:part`` for one that needs two cases.
ORDERS: dict[str, Order] = {
    # Biobio
    "pangue_caudal_min": Order(
        "PANGUE", [flow(40, ALL)], dear=True, inflow=20, reserves=False
    ),
    "pangue_subida": Order("PANGUE", [climb(180)], blocks=LARGE),
    "pangue_subida_2025": Order("PANGUE", [climb(180)], blocks=LARGE),
    "pangue_subida_verano_2026": Order("PANGUE", [climb(50)]),
    "pangue_caudal_diario": Order("PANGUE", [mean_flow(65, ALL)], dear=True, inflow=40),
    "pangue_cota_max": Order(
        "PANGUE", [level("PANGUE", 0, 509.5)], dear=True, level=509.4
    ),
    "pangue_caudal_max": Order("PANGUE", [flow(0, 50, 7, 17, 1)]),
    "angostura_verano": Order(
        "ANGOSTURA", [climb(0, 9, 21), no_reserve(first=9, last=21)]
    ),
    "angostura_u2_sin_csf": Order(
        "ANGOSTURA", [no_reserve("CSF", unit="ANGOSTURA_U2")], free=("CPF", "CTF")
    ),
    "angostura_sin_csf": Order("ANGOSTURA", [no_reserve("CSF")], free=("CPF", "CTF")),
    "ralco_u1_sin_csf": Order(
        "RALCO", [no_reserve("CSF", unit="RALCO_U1")], free=("CPF", "CTF")
    ),
    # Laja
    "antuco_subida": Order(
        "ANTUCO",
        [climb(82, 0, 19), climb(110), climb(82, 22, 24)],
        blocks={**LARGE, "checks": [climb(82, 0, 19)]},
    ),
    "antuco_constante": Order("ANTUCO", [flat]),
    "antuco_sin_cpf_csf": Order("ANTUCO", [no_reserve("CPF", "CSF")], free=("CTF",)),
    "eltoro_tasa_diaria": Order(
        "ELTORO", [mean_flow(60, 60)], params={"eltoro_tasa_doh": 60}
    ),
    "eltoro_sin_csf": Order("ELTORO", [no_reserve("CSF")], free=("CPF", "CTF")),
    "eltoro_sin_cpf": Order("ELTORO", [no_reserve("CPF")], free=("CSF", "CTF")),
    "abanico_minimo": Order("ABANICO", [power(5, ALL)], dear=True, reserves=False),
    "rucue_sin_ctf": Order("RUCUE", [no_reserve("CTF")], free=("CPF", "CSF")),
    # Maule
    "colbun_cota_marzo": Order(
        "COLBUN", [level("COLBUN", 421, 1e6)], level=421.1, first_phase=True
    ),
    "colbun_cota_abril": Order(
        "COLBUN", [level("COLBUN", 420.5, 1e6)], level=420.6, first_phase=True
    ),
    "colbun_cota_418": Order(
        "COLBUN", [no_reserve("CPF", "CSF")], level=417, first_phase=True, free=("CTF",)
    ),
    "colbun_crecida_septiembre": Order("COLBUN", [no_reserve(days=1)]),
    "colbun_crecida_octubre": Order("COLBUN", [no_reserve()]),
    "pehuenche_crecida": Order("PEHUENCHE", [no_reserve(days=1)]),
    "pehuenche_u1_sin_cpf": Order(
        "PEHUENCHE", [no_reserve("CPF", unit="PEHUENCHE_U1")], free=("CSF", "CTF")
    ),
    # Saturday 6 December 2025: the target is the end of Sunday
    "invernada_cota_lunes": Order(
        "CIPRESES",
        [level("CIPRESES", 0, 1315.21, at_end=True)],
        dear=True,
        level=1315.2,
        day="2025-12-06",
        blocks={"day": "2025-12-08"},  # a week, Monday to Sunday
    ),
    "cipreses_u1_sin_csf": Order(
        "CIPRESES", [no_reserve("CSF", unit="CIPRESES_U1", days=1)], free=("CPF", "CTF")
    ),
    # Others
    "rapel_crecida_julio": Order(
        "RAPEL",
        [
            power(0, mw, f"RAPEL_U{k}", days=1)
            for k, mw in enumerate((45, 45, 70, 70, 65), start=1)
        ],
    ),
    "rapel_crecida_agosto": Order("RAPEL", [no_reserve(days=1)]),
    "canutillar_crecida": Order("CANUTILLAR", [no_reserve(days=1)]),
    "alfalfal_sin_reserva": Order("ALFALFAL", [no_reserve()]),
    "las_lajas_sin_reserva": Order("LAS_LAJAS", [no_reserve()]),
    "sauzal_sin_ctf": Order("SAUZAL", [no_reserve("CTF")], free=("CPF", "CSF")),
    "sauzal_sin_sauzalito": Order(
        "SAUZAL", [flow(0, 45), power(0, 45)], out="SAUZALITO"
    ),
}
HISTORY: dict[str, Order] = {
    # Biobio
    "pangue_u2_sin_csf_2020": Order(
        "PANGUE", [no_reserve("CSF", unit="PANGUE_U2")], free=("CPF", "CTF")
    ),
    "pangue_u2_sin_cpf_csf_2020": Order(
        "PANGUE", [no_reserve("CPF", "CSF", unit="PANGUE_U2")], free=("CTF",)
    ),
    "pangue_subida_2021": Order("PANGUE", [climb(50), no_reserve()]),
    "pangue_minimo_dia_2023": Order(
        "PANGUE", [power(20, ALL, first=6, last=17, days=1)], dear=True, reserves=False
    ),
    "ralco_sin_reserva_2020": Order("RALCO", [no_reserve()]),
    "ralco_sin_cpf_csf_2020": Order("RALCO", [no_reserve("CPF", "CSF")], free=("CTF",)),
    "ralco_cota_baja": Order(
        "RALCO", [no_reserve("CPF", "CSF")], level=695, first_phase=True, free=("CTF",)
    ),
    "ralco_u2_sin_csf_2024": Order(
        "RALCO", [no_reserve("CSF", unit="RALCO_U2")], free=("CPF", "CTF")
    ),
    "ralco_crecida_2023_08": Order(
        "RALCO", [power(400, 400, days=1), no_reserve(days=1)], dear=True, demand=FULL
    ),
    "ralco_crecida_2023_09": Order(
        "RALCO", [power(400, 400, days=1), no_reserve(days=1)], dear=True, demand=FULL
    ),
    "ralco_acceso_2023": Order(
        "RALCO", [no_reserve("CPF", "CSF", days=1)], free=("CTF",)
    ),
    "angostura_verano_2020": Order(
        "ANGOSTURA",
        [climb(0, 9, 21), no_reserve("CPF", "CTF", first=9, last=21)],
        free=("CSF",),
    ),
    "angostura_verano_2022": Order(
        "ANGOSTURA",
        [climb(0, 9, 21), no_reserve("CPF", "CTF", first=9, last=21)],
        free=("CSF",),
    ),
    # Laja
    "antuco_riego_2020": Order(
        "ANTUCO", [climb(20), no_reserve("CPF", "CSF")], free=("CTF",)
    ),
    "antuco_u1_sin_cpf_csf_2020": Order(
        "ANTUCO", [no_reserve("CPF", "CSF", unit="ANTUCO_U1")], free=("CTF",)
    ),
    "antuco_constante_2021": Order("ANTUCO", [flat]),
    "antuco_subida_2021": Order(
        "ANTUCO", [climb(40), no_reserve("CPF", "CSF")], free=("CTF",)
    ),
    "antuco_riego_2022": Order("ANTUCO", [climb(40), no_reserve()]),
    "antuco_riego_2022:minimo": Order("ANTUCO", [power(80, ALL)], dear=True),
    "antuco_constante_2024": Order("ANTUCO", [flat]),
    "antuco_subida_2024": Order(
        "ANTUCO",
        [climb(64), no_reserve("CPF", "CSF", unit="ANTUCO_U2")],
        free=("CTF",),
    ),
    "eltoro_27_m3s": Order("ELTORO", [flow(27, 27, days=1)]),
    "eltoro_tasa_diaria_2021": Order(
        "ELTORO", [mean_flow(45, 45)], params={"eltoro_tasa_2021": 45}
    ),
    "eltoro_sin_csf_2021": Order("ELTORO", [no_reserve("CSF")], free=("CPF", "CTF")),
    "eltoro_sin_reserva_2023": Order("ELTORO", [no_reserve(days=1)]),
    # Maule
    "cipreses_u1_sin_reserva_2020": Order(
        "CIPRESES", [no_reserve(unit="CIPRESES_U1")], free=SERVICES
    ),
    "cipreses_u3_maximo_2020": Order("CIPRESES", [power(0, 31, "CIPRESES_U3")]),
    "invernada_cota_2021": Order(
        "CIPRESES", [level("CIPRESES", 0, 1313.43)], dear=True, level=1313.4
    ),
    "colbun_cota_418_2020": Order(
        "COLBUN", [no_reserve("CPF", "CSF")], level=417, first_phase=True, free=("CTF",)
    ),
    "colbun_crecida_2023": Order("COLBUN", [no_reserve(days=1)]),
    # Others
    "rapel_u2_plena_carga_2023": Order(
        "RAPEL",
        [power(200, 200, "RAPEL_U2", days=1), no_reserve(unit="RAPEL_U2", days=1)],
        dear=True,
        free=SERVICES,
        demand=FULL,
    ),
    "canutillar_crecida_2023": Order("CANUTILLAR", [no_reserve(days=1)]),
    "canutillar_160_mw": Order("CANUTILLAR", [power(160, ALL)], dear=True, demand=FULL),
    "la_higuera_sin_ctf_2022": Order(
        "LA_HIGUERA", [no_reserve("CTF")], free=("CPF", "CSF")
    ),
    "la_higuera_minimo_2025": Order(
        "LA_HIGUERA", [power(90, ALL)], dear=True, reserves=False
    ),
    "las_lajas_sin_reserva_2022": Order("LAS_LAJAS", [no_reserve()]),
}

_BLOCK = re.compile(r"{% call instruccion\(\s*id='(\w+)'.*?{% endcall %}", re.S)


def _blocks(source: Path) -> dict[str, str]:
    text = source.read_text(encoding="utf-8")
    return {m[1]: m[0] for m in _BLOCK.finditer(text)}


def _only(source: Path, name: str, order: Order, path: Path) -> datetime:
    """Write the file with this instruction alone; the first day of the case."""
    text = _blocks(source)[name.split(":")[0]].replace("activa=False", "activa=True")
    for param, value in order.params.items():
        text, n = re.subn(rf"(param {param} .*default )0;", rf"\g<1>{value};", text)
        assert n == 1, param
    path.write_text(f"module one;\n{text}\n", encoding="utf-8")
    since = re.search(r"desde='([\d-]+)'", text)
    assert since is not None
    return datetime.fromisoformat(order.day or since[1])


def _case(order: Order, lmax: list[list[float]]) -> dict[str, Any]:
    """The plant, a gas unit at 50 USD/MWh and a demand that jumps every hour."""
    units, lake = PLANTS[order.plant]
    n = len(units)
    system: dict[str, Any] = {
        "name": "t",
        "bus_array": [{"uid": 1, "name": "b"}],
        "demand_array": [
            {
                "uid": 1,
                "name": "d",
                "bus": 1,
                "lmax": lmax,
            }
        ],
        "generator_array": [
            {
                "uid": k,
                "name": u,
                "bus": 1,
                "gcost": 90.0 if order.dear else 1.0,
                "pmax": order.pmax,
                "initial_generation": START_MW / n,
            }
            for k, u in enumerate(units, start=1)
        ]
        + [{"uid": 20, "name": "gas", "bus": 1, "gcost": 50.0, "pmax": 6000.0}],
        "turbine_array": [
            {
                "uid": k,
                "name": u,
                "generator": u,
                "junction_a": order.plant,
                "junction_b": "sea",
                "production_factor": 1.0,
            }
            for k, u in enumerate(units, start=1)
        ],
        "junction_array": [
            {"uid": 1, "name": order.plant, "drain": lake is None},
            {"uid": 2, "name": "sea", "drain": True},
        ],
        "flow_array": [
            {
                "uid": 1,
                "name": "inflow",
                "junction": order.plant,
                "discharge": order.inflow if lake else 1.2 * order.pmax * n,
            }
        ],
        "reserve_zone_array": [
            {
                "uid": k,
                "name": f"{s}_RS",
                "urreq": 60.0,
                "drreq": 60.0,
                "urcost": 500.0,
                "drcost": 500.0,
            }
            for k, s in enumerate(SERVICES, start=1)
        ],
        "reserve_provision_array": [
            {
                "uid": 10 * i + k,
                "name": f"{u}_{s}",
                "generator": u,
                "reserve_zones": [f"{s}_RS"],
                "urmax": 20.0,
                "drmax": 20.0,
            }
            for i, u in enumerate(units, start=1)
            for k, s in enumerate(SERVICES, start=1)
        ],
    }
    if order.out:
        system["generator_array"].append(
            {"uid": 21, "name": order.out, "bus": 1, "gcost": 1.0, "pmax": 0.0}
        )
    if not order.reserves:
        system["reserve_zone_array"] = []
        system["reserve_provision_array"] = []
    if lake:
        low, high = lake
        start = volume_at_level(order.plant, order.level) if order.level else 0.7 * high
        system["reservoir_array"] = [
            {
                "uid": 1,
                "name": order.plant,
                "junction": order.plant,
                "eini": start,
                "emin": low,
                "emax": high,
                "spillway_cost": 0.0,
                "spillway_capacity": 5000.0,
            }
        ]
    return system


def _layout(mode: str, start: datetime, days: int) -> Layout:
    """``hours``: 48 hours in one stage; ``blocks``: two phases of *days* days."""
    if mode == "hours":
        end = start + timedelta(hours=HOURS)
        hours = tuple((h,) for h in range(HOURS))
        week = NewStage(0, "week", start, end, hours, True)
        return Layout(start, start.date(), (week,), 0)
    stages = []
    for k in range(2):
        first = 24 * days * k
        blocks = tuple(
            tuple(first + 24 * d + h + i for d in range(days) for i in range(WIDTH))
            for h in range(0, 24, WIDTH)
        )
        begin = start + timedelta(hours=first)
        end = begin + timedelta(days=days)
        stages.append(
            NewStage(
                k,
                "week",
                begin,
                end,
                blocks,
                mode == "typical",
                period_hours=24.0 if mode == "typical" else None,
            )
        )
    return Layout(start, start.date(), tuple(stages), 0)


def _simulation(layout: Layout) -> dict[str, Any]:
    sim: dict[str, Any] = {
        "block_array": [],
        "stage_array": [],
        "scenario_array": [{"uid": 1}],
    }
    for k, st in enumerate(layout.stages, start=1):
        sim["stage_array"].append(
            {
                "uid": k,
                "first_block": len(sim["block_array"]),
                "count_block": len(st.blocks),
                "chronological": st.chronological,
                **({"period_hours": st.period_hours} if st.period_hours else {}),
                "month": st.start.strftime("%B").lower(),
            }
        )
        for b in st.blocks:
            uid = len(sim["block_array"]) + 1
            sim["block_array"].append({"uid": uid, "duration": float(len(b))})
    if len(layout.stages) > 1:
        sim["phase_array"] = [
            {"uid": k + 1, "first_stage": k, "count_stage": 1}
            for k in range(len(layout.stages))
        ]
    return sim


def _solve(
    path: Path, system: dict[str, Any], layout: Layout, single_bus: bool = True
) -> Run:
    sim = _simulation(layout)
    case = {
        "options": {
            "method": "sddp" if "phase_array" in sim else "monolithic",
            "input_directory": ".",
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_directory": "out",
            "model_options": {
                "use_single_bus": single_bus,
                "demand_fail_cost": 1000.0,
            },
            "sddp_options": {"max_iterations": 3},
        },
        "simulation": sim,
        "system": system,
    }
    (path / "t.json").write_text(json.dumps(case), encoding="utf-8")
    res = subprocess.run(
        [os.environ["GTOPT_BIN"], "t.json"],
        cwd=path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]
    n = len(sim["block_array"])

    def series(name: str, uid: int) -> pd.Series:
        sol = read_stream_pandas(path / "out", name)
        if sol is None:  # a field that is zero everywhere is not written
            return pd.Series(0.0, index=range(n))
        value = sol[sol["uid"] == uid].set_index("block")["value"]
        return value.reindex(range(1, n + 1), fill_value=0.0).set_axis(range(n))

    names = [g["name"] for g in system["generator_array"] if g["uid"] < 20]
    water = sum(series("Turbine/flow_sol", k + 1) for k in range(len(names)))
    if system.get("reservoir_array"):
        water = water + series("Reservoir/drain_sol", 1)
    provided = {}
    for p in system["reserve_provision_array"]:
        up, down = (
            series(f"ReserveProvision/{way}provision_sol", p["uid"])
            for way in ("u", "d")
        )
        provided[p["generator"], p["name"][-3:]] = up + down
    return Run(
        width=2 * 24 // n,
        power=pd.DataFrame(
            {k: series("Generator/generation_sol", i + 1) for i, k in enumerate(names)}
        ),
        flow=water,
        volume=series("Reservoir/energy_sol", 1),
        reserve=provided,
    )


@pytest.mark.parametrize(
    ("source", "orders"), [(DEFAULT_FILE, ORDERS), (HISTORY_FILE, HISTORY)]
)
def test_every_instruction_has_a_case(source: Path, orders: dict[str, Order]) -> None:
    text = _blocks(source)
    # those with units of a row of the PCP: test_instructions_pcp_e2e.py; those
    # with commitments: test_instructions_uc_e2e.py
    other = re.compile(r"fila_pcp\(|horas_uc\(|minimo_tecnico\(")
    mine = {name for name in text if not other.search(text[name])}
    assert mine == {name.split(":")[0] for name in orders}


def _days(source: Path, name: str, start: datetime) -> int:
    """Days of a stage of load blocks: a week, or one day for a short order."""
    until = re.search(r"hasta='([\d-]+)'", _blocks(source)[name.split(":")[0]])
    last = datetime.fromisoformat(until[1]) if until else datetime.max
    return 7 if last - start >= timedelta(days=13) else 1


@pytest.mark.integration
@pytest.mark.parametrize("mode", ["hours", "typical", "blocks"])
@pytest.mark.parametrize(
    ("source", "name", "order"),
    [
        pytest.param(source, name, order, id=name)
        for source, orders in ((DEFAULT_FILE, ORDERS), (HISTORY_FILE, HISTORY))
        for name, order in orders.items()
    ],
)
def test_the_instruction_is_followed(
    tmp_path: Path, source: Path, name: str, order: Order, mode: str
) -> None:
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    if mode != "hours":
        order = replace(order, **order.blocks)
    start = _only(source, name, order, tmp_path / "one.tampl")
    layout = _layout(mode, start, _days(source, name, start))
    lmax = [list(order.demand) * (len(st.blocks) // 2) for st in layout.stages]
    checks = [c for c in order.checks if mode != "blocks" or c not in HOURLY]
    runs = {}
    for label in ("without", "with") if checks else ("with",):
        path = tmp_path / label
        path.mkdir()
        system = _case(order, lmax)
        if label == "with":
            rep = add_instructions(system, layout, path, tmp_path / "one.tampl")
            assert rep is not None
            (entry,) = rep["instructions"]
            assert bool(entry["rows"]) == bool(checks)
            if mode != "hours":  # the file says how the blocks have it
                kind = "tipica" if mode == "typical" else "bloques"
                forms = {f[kind] for f in entry["forms"].values()}
                form = forms.pop() if len(forms) == 1 else "approximate"
                assert entry["notes"][kind].startswith(
                    next(k for k, v in BLOCK_FORMS.items() if v == form)
                )
            if mode == "hours":  # but the rows of the load blocks
                assert all(row.endswith("_bloques") for row in entry["left_out"])
        if not checks:
            return
        run = _solve(path, system, layout)
        runs[label] = run.first_day() if mode != "hours" and order.first_phase else run
    for k, check in enumerate(checks):
        assert not check(runs["without"]), f"check {k}: the case never breaks it"
        assert check(runs["with"]), f"check {k}: the instruction is not followed"
    for service in order.free:
        given = sum(
            v.sum() for (_, s), v in runs["with"].reserve.items() if s == service
        )
        assert given > 1.0, f"{service}: the order does not forbid it"
