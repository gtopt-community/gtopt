# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Instructions with a variable or with a change of a technical minimum, solved.

Each one is solved twice on one day hour by hour and one more stage of load
blocks: without it, and the solution must break the order; with it, and the
solution must follow it.  The order is checked on the solution files with the
limits written here by hand, never with the text of the constraint.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
from collections.abc import Callable
from dataclasses import dataclass, field
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.output_reader import read_stream_pandas

from gtopt_daily.calendar import Layout, NewStage
from gtopt_daily.instructions import DEFAULT_FILE, add_instructions, volume_at_level
from gtopt_daily.tests.test_instructions_e2e import _BLOCK, _simulation

HOURS = 24
TOL = 1e-3
SERVICES = ("CPF", "CSF", "CTF")
#: Reserve that the system asks for, up and down, from 00:00 to 12:00 [MW].
ASKED = 10.0
_ENGINE = re.compile(r"horas_uc\(|minimo_tecnico\(")


@dataclass
class Unit:
    """A unit that costs more than the gas and must run, unless it says so."""

    name: str
    pmin: float
    pmax: float = 200.0
    gcost: float = 90.0
    must_run: bool = True
    start_mw: float = 0.0
    #: Fuels of a machine: one generator each, one configuration commitment.
    fuels: tuple[str, ...] = ()


@dataclass
class Run:
    """The solution of the first day; a machine is the sum of its fuels."""

    power: pd.DataFrame
    status: pd.DataFrame
    up: dict[tuple[str, str], pd.Series]
    down: dict[tuple[str, str], pd.Series]

    def reserve(self, unit: str, services: tuple[str, ...]) -> pd.Series:
        return self._sum(self.up, unit, services) + self._sum(self.down, unit, services)

    def low(self, unit: str, services: tuple[str, ...] = SERVICES) -> pd.Series:
        return self.power[unit] - self._sum(self.down, unit, services)

    def high(self, unit: str, services: tuple[str, ...] = SERVICES) -> pd.Series:
        return self.power[unit] + self._sum(self.up, unit, services)

    def _sum(
        self, side: dict[tuple[str, str], pd.Series], unit: str, names: tuple[str, ...]
    ) -> pd.Series:
        zero = pd.Series(0.0, index=self.power.index)
        return sum((side.get((unit, s), zero) for s in names), zero)


Check = Callable[[Run], bool]


def at_least(unit: str, mw: float) -> Check:
    """In service, never below *mw* with its down reserve in use."""

    def check(r: Run) -> bool:
        on = r.status[unit] > 0.5
        return bool(on.any() and (r.low(unit)[on] >= mw - TOL).all())

    return check


def reaches(unit: str, mw: float) -> Check:
    """In service, its lowest power is *mw*."""

    def check(r: Run) -> bool:
        on = r.status[unit] > 0.5
        return bool(on.any() and abs(r.power[unit][on].min() - mw) <= TOL)

    return check


def only_in(
    unit: str,
    services: tuple[str, ...],
    low: float,
    high: float = 1e9,
    *,
    setpoint: bool = False,
) -> Check:
    """The services are given, and only between two powers [MW]."""

    def check(r: Run) -> bool:
        given = r.reserve(unit, services) > TOL
        bottom = r.power[unit] if setpoint else r.low(unit, services)
        return bool(
            given.any()
            and (bottom[given] >= low - TOL).all()
            and (r.high(unit, services)[given] <= high + TOL).all()
        )

    return check


def out_of(unit: str, services: tuple[str, ...], low: float, high: float) -> Check:
    """The services are given, but not between two powers [MW]."""

    def check(r: Run) -> bool:
        given = r.reserve(unit, services) > TOL
        below = r.high(unit, services) <= low + TOL
        above = r.low(unit, services) >= high - TOL
        return bool(given.any() and (below | above)[given].all())

    return check


def one_of(unit: str, one: tuple[str, ...], other: tuple[str, ...]) -> Check:
    """Some reserve, and never both groups in one hour."""

    def check(r: Run) -> bool:
        a, b = r.reserve(unit, one), r.reserve(unit, other)
        return bool(
            (a + b).max() > TOL and (pd.concat([a, b], axis=1).min(axis=1) <= TOL).all()
        )

    return check


def one_climbs(r: Run) -> bool:
    """Both units of Colbun climb some time, never in the same hour."""
    climbs = r.power[["COLBUN_U1", "COLBUN_U2"]].diff().iloc[1:] > TOL
    return bool(climbs.any().all() and not climbs.all(axis=1).any())


def u2_stops(plant: str) -> Check:
    """Unit 1 never stops while unit 2 goes on; one of them stops."""

    def check(r: Run) -> bool:
        on = r.status[[f"{plant}_U1", f"{plant}_U2"]] > 0.5
        both = on.shift(1, fill_value=True).all(axis=1)
        lost = both & ~on.all(axis=1)
        return bool(lost.any() and not (both & ~on.iloc[:, 0] & on.iloc[:, 1]).any())

    return check


def alone(r: Run) -> bool:
    """Angostura U3: 40 MW alone and 24 MW with another unit in service."""
    others = r.status[["ANGOSTURA_U1", "ANGOSTURA_U2"]].max(axis=1) > 0.5
    power = r.low("ANGOSTURA_U3")
    return bool(
        others.any()
        and (~others).any()
        and (power[~others] >= 40 - TOL).all()
        and abs(power[others].min() - 24) <= TOL
    )


def total(plant: str, mw: float) -> Check:
    """Power of the plant with every unit in service."""

    def check(r: Run) -> bool:
        units = [u for u in r.power if u.startswith(plant)]
        on = (r.status[units] > 0.5).all(axis=1)
        return bool(on.all() and (r.power[units].sum(axis=1) >= mw - TOL).all())

    return check


@dataclass
class Order:
    """An instruction, the case that breaks it and what it asks for."""

    units: list[Unit]
    #: Without the instruction each of these is broken.
    checks: list[Check]
    #: These too hold with it; the case alone may follow them.
    also: list[Check] = field(default_factory=list)
    #: Services that the system asks for.
    asked: tuple[str, ...] = ()
    #: Demand before and from 12:00 [MW].
    demand: tuple[float, float] = (1000.0, 1000.0)
    gas: float = 3000.0
    #: Junction of the units, and the level [m a.s.l.] of its lake.
    plant: str = ""
    level: float | None = None
    params: dict[str, float] = field(default_factory=dict)
    #: The instruction writes a ``let``; it writes variables.
    lets: int = 0
    binaries: int = 0


def _mt(name: str, mw: float, pmax: float = 400.0) -> Order:
    """A raised technical minimum of a machine with two gases."""
    unit = Unit(name, 50, pmax, fuels=("GN_A", "GNL_E"))
    return Order([unit], [at_least(name, mw)], asked=("CTF",))


def _range(
    name: str,
    services: tuple[str, ...],
    low: float,
    high: float = 1e9,
    *,
    fuels: tuple[str, ...] = (),
    pmax: float = 400.0,
    cheap: bool = False,
    **more: Any,
) -> Order:
    """A service that a unit gives only in a range of its power."""
    unit = Unit(name, 5, pmax, gcost=1.0 if cheap else 90.0, fuels=fuels)
    check = only_in(name, services, low, high, **more)
    return Order([unit], [check], asked=services, binaries=1)


GAS = ("GN_A", "GNL_E")
_COLBUN = {
    "units": [
        Unit(f"COLBUN_U{k}", 5, gcost=float(k), must_run=False, start_mw=20)
        for k in (1, 2)
    ],
    "checks": [one_climbs],
    "demand": (40.0, 400.0),
    "plant": "COLBUN",
    "binaries": 1,
}


def _stop(plant: str) -> Order:
    units = [
        Unit(f"{plant}_U{k}", 100, 250, gcost=cost, must_run=False, start_mw=200)
        for k, cost in ((1, 2.0), (2, 1.0))
    ]
    return Order(units, [u2_stops(plant)], demand=(400.0, 150.0))


def _angostura(pmin: float, **more: Any) -> Order:
    units = [
        Unit("ANGOSTURA_U1", 74, 140, gcost=60, must_run=False),
        Unit("ANGOSTURA_U2", 74, 140, gcost=70, must_run=False),
        Unit("ANGOSTURA_U3", pmin, 47),
    ]
    return Order(units, [alone], demand=(150.0, 300.0), gas=200.0, **more)


def _pangue(unit: str, mw: float) -> dict[str, Order]:
    kept = only_in(unit, SERVICES, 80)
    return {
        "": Order(
            [Unit(unit, 80)], [reaches(unit, mw)], [kept], SERVICES, lets=1, binaries=1
        ),
        ":reserva": Order([Unit(unit, 10)], [kept], asked=SERVICES, binaries=1),
    }


def _rapel(unit: str, low: float, agc: float, **more: Any) -> Order:
    return Order(
        [Unit(unit, 20, 95)],
        [at_least(unit, low), only_in(unit, ("CSF",), agc, **more)],
        asked=("CSF",),
        binaries=1,
    )


#: One case per instruction; ``name:part`` for one that needs more.
ORDERS: dict[str, Order] = {
    "colbun_toma_418_420": Order(**_COLBUN, level=419),
    "colbun_toma_418": Order(**_COLBUN, level=417),
    **{f"pangue_u1_minimo_2025{k}": v for k, v in _pangue("PANGUE_U1", 20).items()},
    **{f"pangue_u1_minimo{k}": v for k, v in _pangue("PANGUE_U1", 20).items()},
    **{f"pangue_u2_minimo{k}": v for k, v in _pangue("PANGUE_U2", 15).items()},
    "antuco_u2_minimo": Order(
        [Unit("ANTUCO_U2", 80)], [reaches("ANTUCO_U2", 30)], lets=1
    ),
    "rapel_u3_u4_minimo": Order(
        [Unit("RAPEL_U3", 35, 95), Unit("RAPEL_U4", 35, 95)],
        [reaches("RAPEL_U3", 25), reaches("RAPEL_U4", 25)],
        asked=("CSF",),
        lets=2,
        binaries=2,
    ),
    "rapel_u3_u4_minimo:agc": Order(
        [Unit("RAPEL_U3", 20, 95), Unit("RAPEL_U4", 20, 95)],
        [only_in("RAPEL_U3", ("CSF",), 35), only_in("RAPEL_U4", ("CSF",), 35)],
        asked=("CSF",),
        binaries=2,
    ),
    "rapel_u3_minimo": _rapel("RAPEL_U3", 50, 58),
    "rapel_u4_minimo": _rapel("RAPEL_U4", 50, 58, setpoint=True),
    "pehuenche_u1_minimo": Order(
        [Unit("PEHUENCHE_U1", 100, 285)],
        [at_least("PEHUENCHE_U1", 140)],
        asked=("CSF",),
    ),
    "angostura_u3_minimo": _angostura(40, lets=1),
    "angostura_u3_minimo:sola": _angostura(24),
    "eltoro_u1_no_con_tres": Order(
        [Unit(f"EL_TORO_U{k}", 10, 110) for k in range(1, 5)],
        [total("EL_TORO", 4 * 10 + 20)],
        plant="ELTORO",
        params={"eltoro_minimo": 10, "eltoro_margen": 20},
    ),
    "eltoro_u1_no_en_minimo": Order(
        [Unit("EL_TORO_U1", 10, 110)],
        [at_least("EL_TORO_U1", 30)],
        params={"eltoro_u1_minimo": 10, "eltoro_u1_margen": 20},
    ),
    "ralco_detiene_u2": _stop("RALCO"),
    "pangue_detiene_u2": _stop("PANGUE"),
    "curillinque_ctf": _range("CURILLINQUE", ("CTF",), 15, pmax=89),
    "san_isidro_csf": _range("SAN_ISIDRO-TG+TV", ("CSF",), 200, 260, fuels=GAS),
    "san_isidro_csf:arriba": _range(
        "SAN_ISIDRO-TG+TV", ("CSF",), 200, 260, fuels=GAS, cheap=True
    ),
    "san_isidro_2_minimo": _mt("SAN_ISIDRO_2-TG+TV", 145),
    "quintero_1a_csf": _range("QUINTERO_1A", ("CSF",), 90, 120, fuels=GAS),
    "quintero_1a_csf:arriba": _range(
        "QUINTERO_1A", ("CSF",), 90, 120, fuels=GAS, cheap=True
    ),
    "quintero_1b_minimo": _mt("QUINTERO_1B", 95),
    "quintero_cpf_o_csf": Order(
        [Unit("QUINTERO_1A", 50, fuels=GAS), Unit("QUINTERO_1B", 50, fuels=GAS)],
        [one_of(f"QUINTERO_{k}", ("CPF",), ("CSF",)) for k in ("1A", "1B")],
        asked=("CPF", "CSF"),
        binaries=2,
    ),
    "nueva_renca_minimo": Order(
        [Unit("NUEVA_RENCA-TG+TV", 50, 400, fuels=GAS)],
        [
            at_least("NUEVA_RENCA-TG+TV", 200),
            only_in("NUEVA_RENCA-TG+TV", ("CPF",), 240),
        ],
        asked=("CPF",),
        binaries=1,
    ),
    "tocopilla_u16_minimo_junio": _mt("TOCOPILLA_U16-TG+TV", 140),
    "tocopilla_u16_minimo_julio": _mt("TOCOPILLA_U16-TG+TV", 130),
    "tocopilla_u16_minimo": Order(
        [Unit("TOCOPILLA_U16-TG+TV", 50, 400, fuels=GAS)],
        [
            at_least("TOCOPILLA_U16-TG+TV", 130),
            only_in("TOCOPILLA_U16-TG+TV", ("CPF", "CSF"), 144),
        ],
        asked=("CPF", "CSF"),
        binaries=1,
    ),
    "nehuenco_2_rango": Order(
        [Unit("NEHUENCO_2-TG+TV", 50, 400, fuels=GAS)],
        [
            at_least("NEHUENCO_2-TG+TV", 250),
            only_in("NEHUENCO_2-TG+TV", ("CSF",), 285, 350),
        ],
        asked=("CSF",),
        binaries=1,
    ),
    "nehuenco_2_rango:arriba": Order(
        [Unit("NEHUENCO_2-TG+TV", 50, 400, gcost=1.0, fuels=GAS)],
        [only_in("NEHUENCO_2-TG+TV", ("CSF",), 285, 350)],
        asked=("CSF",),
        binaries=1,
    ),
    "los_vientos_minimo": Order(
        [Unit("LOS_VIENTOS", 50, 130, fuels=GAS)], [at_least("LOS_VIENTOS", 70)]
    ),
    "los_vientos_minimo:diesel": Order(
        [Unit("LOS_VIENTOS", 50, 130)], [at_least("LOS_VIENTOS", 68)]
    ),
    # the unit costs little and has 78 MW: it runs inside the zone
    "taltal_2_zona": Order(
        [Unit("TALTAL_2", 5, 78, gcost=1.0, fuels=GAS)],
        [out_of("TALTAL_2", SERVICES, 70, 85)],
        asked=SERVICES,
        binaries=2,
    ),
    "taltal_1_zona": Order(
        [Unit("TALTAL_1", 72, 120, fuels=GAS)],
        [out_of("TALTAL_1", ("CSF",), 70, 90)],
        asked=("CSF",),
        binaries=2,
    ),
    "atacama_diesel": Order(
        [Unit(f"ATA-TG{k}", 5, 120, fuels=("DIE",)) for k in ("1A", "1B", "2A", "2B")],
        [only_in(f"ATA-TG{k}", ("CPF", "CSF"), 50) for k in ("1A", "1B", "2A", "2B")],
        asked=("CPF", "CSF"),
        binaries=4,
    ),
    "san_gabriel_cpf": Order(
        [Unit("SAN_GABRIEL_EO", 50)],
        [one_of("SAN_GABRIEL_EO", ("CPF",), ("CSF", "CTF"))],
        asked=SERVICES,
        binaries=1,
    ),
    "ceme1_cpf_o_ctf": Order(
        [Unit("CEME1_FV", 50)],
        [one_of("CEME1_FV", ("CPF",), ("CTF",))],
        asked=("CPF", "CTF"),
        binaries=1,
    ),
    "ceme1_cpf_minimo": _range("CEME1_FV", ("CPF",), 36, setpoint=True),
    "horizonte_minimo": Order(
        [Unit("HORIZONTE_NORTE_EO", 5, 408), Unit("HORIZONTE_SUR_EO", 5, 408)],
        [
            only_in(f"HORIZONTE_{k}_EO", ("CPF", "CTF"), 110, setpoint=True)
            for k in ("NORTE", "SUR")
        ],
        asked=("CPF", "CTF"),
        binaries=2,
    ),
}


def _names(unit: Unit) -> list[str]:
    return [f"{unit.name}_{f}" for f in unit.fuels] or [unit.name]


def _commitment(uid: int, unit: Unit) -> dict[str, Any]:
    item: dict[str, Any] = {
        "uid": uid,
        "initial_status": 1.0 if unit.start_mw or unit.must_run else 0.0,
        "initial_hours": 100.0,
        "must_run": unit.must_run,
        "startup_cost": 1.0,
        "shutdown_cost": 1.0,
    }
    if unit.fuels:
        members = [
            {"generator": n, "name": f"uc_{n}", "pmin": unit.pmin} for n in _names(unit)
        ]
        return {**item, "name": f"uc_cfg_{unit.name}", "members": members}
    name = f"uc_{unit.name}"
    return {**item, "name": name, "generator": unit.name, "pmin": unit.pmin}


def _case(order: Order) -> dict[str, Any]:
    """The units, a gas plant at 50 USD/MWh and the reserve that is asked."""
    half = HOURS // 2
    day = [order.demand[0]] * half + [order.demand[1]] * half
    later = [sum(order.demand) / 2] * 4
    asked = [[ASKED] * half + [0.0] * half, [0.0] * 4]
    generators = [
        {
            "name": name,
            "bus": 1,
            "gcost": u.gcost + k,
            "pmax": u.pmax,
            "initial_generation": u.start_mw,
        }
        for u in order.units
        for k, name in enumerate(_names(u))
    ]
    generators.append({"name": "gas", "bus": 1, "gcost": 50.0, "pmax": order.gas})
    generators = [{"uid": k, **g} for k, g in enumerate(generators, start=1)]
    system: dict[str, Any] = {
        "name": "t",
        "bus_array": [{"uid": 1, "name": "b"}],
        "demand_array": [{"uid": 1, "name": "d", "bus": 1, "lmax": [day, later]}],
        "generator_array": generators,
        "commitment_array": [
            _commitment(k, u) for k, u in enumerate(order.units, start=1)
        ],
        # one zone per unit: each one has its own reserve to give
        "reserve_zone_array": [
            {
                "uid": 10 * i + k,
                "name": f"{s}_{u.name}",
                "urreq": asked,
                "drreq": asked,
                "urcost": 2000.0,
                "drcost": 2000.0,
            }
            for i, u in enumerate(order.units, start=1)
            for k, s in enumerate(order.asked, start=1)
        ],
        "reserve_provision_array": [
            {
                "uid": 100 * i + 10 * j + k,
                "name": f"{name}__{s}",
                "generator": name,
                "reserve_zones": [f"{s}_{u.name}"],
                "urmax": 2 * ASKED,
                "drmax": 2 * ASKED,
                "shared_headroom": True,
            }
            for i, u in enumerate(order.units, start=1)
            for j, name in enumerate(_names(u))
            for k, s in enumerate(order.asked, start=1)
        ],
    }
    if order.plant:
        hydro = [g for g in generators if g["name"] != "gas"]
        water = sum(g["pmax"] for g in hydro)
        system["junction_array"] = [
            {"uid": 1, "name": order.plant, "drain": True},
            {"uid": 2, "name": "sea", "drain": True},
        ]
        system["flow_array"] = [
            {"uid": 1, "name": "in", "junction": order.plant, "discharge": water}
        ]
        system["turbine_array"] = [
            {
                "uid": g["uid"],
                "name": g["name"],
                "generator": g["name"],
                "junction_a": order.plant,
                "junction_b": "sea",
                "production_factor": 1.0,
            }
            for g in hydro
        ]
    if order.level:
        system["reservoir_array"] = [
            {
                "uid": 1,
                "name": order.plant,
                "junction": order.plant,
                "eini": volume_at_level(order.plant, order.level),
                "emin": 0.0,
                "emax": 1600.0,
            }
        ]
    return system


def _layout(start: datetime) -> Layout:
    """One day hour by hour, and one day of four plain load blocks."""
    end = start + timedelta(hours=HOURS)
    hours = tuple((h,) for h in range(HOURS))
    blocks = tuple(tuple(range(24 + 6 * k, 30 + 6 * k)) for k in range(4))
    week = NewStage(0, "week", start, end, hours, True)
    later = NewStage(1, "later", end, end + timedelta(days=1), blocks, False)
    return Layout(start, start.date(), (week, later), 0)


def _solve(path: Path, order: Order, system: dict[str, Any], layout: Layout) -> Run:
    sim = _simulation(layout)
    case = {
        "options": {
            "input_directory": ".",
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_directory": "out",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1000.0},
            "solver_options": {"mip_gap": 1e-6},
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
    assert res.returncode == 0, res.stdout[-3000:] + res.stderr[-3000:]

    def series(name: str, uid: int) -> pd.Series:
        sol = read_stream_pandas(path / "out", name)
        if sol is None:  # a field that is zero everywhere is not written
            return pd.Series(0.0, index=range(HOURS))
        value = sol[sol["uid"] == uid].set_index("block")["value"]
        value = value.reindex(range(1, HOURS + 1), fill_value=0.0)
        return value.set_axis(range(HOURS))

    zero = pd.Series(0.0, index=range(HOURS))
    uid = {g["name"]: g["uid"] for g in system["generator_array"]}
    power = {
        u.name: sum(
            (series("Generator/generation_sol", uid[n]) for n in _names(u)), zero
        )
        for u in order.units
    }
    status = {
        u.name: series("Commitment/status_sol", k)
        for k, u in enumerate(order.units, start=1)
    }

    def given(way: str) -> dict[tuple[str, str], pd.Series]:
        """Reserve of every unit and service, all its fuels."""
        field_name = f"ReserveProvision/{way}provision_sol"
        return {
            (u.name, s): sum(
                (
                    series(field_name, 100 * i + 10 * j + k)
                    for j in range(len(_names(u)))
                ),
                zero,
            )
            for i, u in enumerate(order.units, start=1)
            for k, s in enumerate(order.asked, start=1)
        }

    return Run(pd.DataFrame(power), pd.DataFrame(status), given("u"), given("d"))


def _blocks() -> dict[str, str]:
    text = DEFAULT_FILE.read_text(encoding="utf-8")
    return {m[1]: m[0] for m in _BLOCK.finditer(text) if _ENGINE.search(m[0])}


def _source(name: str, order: Order, path: Path) -> datetime:
    """Write the file with this instruction alone; the first day of the case."""
    text = _blocks()[name.split(":")[0]].replace("activa=False", "activa=True")
    for param, value in order.params.items():
        text, n = re.subn(rf"(param {param} .*default )0;", rf"\g<1>{value};", text)
        assert n == 1, param
    path.write_text(f"module one;\n{text}\n", encoding="utf-8")
    since = re.search(r"desde='([\d-]+)'", text)
    assert since is not None
    return datetime.fromisoformat(since[1])


def test_every_instruction_with_commitments_has_a_case() -> None:
    assert set(_blocks()) == {name.split(":")[0] for name in ORDERS}


@pytest.mark.parametrize("name", list(ORDERS))
def test_nothing_without_commitments(tmp_path: Path, name: str) -> None:
    """No variable, no ``let`` and no constraint in a case without them."""
    order = ORDERS[name]
    start = _source(name, order, tmp_path / "one.tampl")
    system = _case(order)
    system["commitment_array"] = []
    rep = add_instructions(system, _layout(start), tmp_path, tmp_path / "one.tampl")
    assert rep is not None
    (entry,) = rep["instructions"]
    assert not entry["rows"] and not entry["vars"] and not entry["lets"]
    text = (tmp_path / "one.pampl").read_text(encoding="utf-8")
    assert not re.search(r"^(var|let|constraint) ", text, re.M)
    assert "user_constraint_files" not in system


@pytest.mark.integration
@pytest.mark.parametrize("name", list(ORDERS))
def test_the_instruction_is_followed(tmp_path: Path, name: str) -> None:
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    order = ORDERS[name]
    source = tmp_path / "one.tampl"
    layout = _layout(_source(name, order, source))
    runs = {}
    for label in ("without", "with"):
        path = tmp_path / label
        path.mkdir()
        system = _case(order)
        if label == "with":
            rep = add_instructions(system, layout, path, source)
            assert rep is not None
            (entry,) = rep["instructions"]
            assert (len(entry["lets"]), len(entry["vars"])) == (
                order.lets,
                order.binaries,
            ), entry["left_out"]
        runs[label] = _solve(path, order, system, layout)
    for k, check in enumerate(order.checks):
        assert not check(runs["without"]), f"check {k}: the case never breaks it"
    for k, check in enumerate([*order.checks, *order.also]):
        assert check(runs["with"]), f"check {k}: the instruction is not followed"
