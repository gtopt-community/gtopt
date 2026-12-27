# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every shipped order of the other operators, solved on a small case.

Guatemala (AMM), Peru (COES), Argentina (CAMMESA), Brazil (ONS) and Colombia
(CNO).  The case,
the checks and the three kinds of stage are those of
``test_instructions_e2e.py``: without the order the solution breaks it, with it
the solution follows it.  Here a plant can also have commitments, reserve
services of another operator and no reserve requirement.
"""

from __future__ import annotations

import os
import re
from collections.abc import Callable
from dataclasses import dataclass, field, replace
from datetime import datetime
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.output_reader import read_stream_pandas

from gtopt_daily.instructions import BLOCK_FORMS, add_instructions, shipped_files
from gtopt_daily.tests import test_instructions_e2e as cen
from gtopt_daily.tests.test_instructions_e2e import (
    ALL,
    HOURLY,
    TOL,
    Check,
    Order,
    Run,
    flat,
    flow,
    mean_flow,
    power,
)

E = 1e-3


@dataclass
class Case(Order):
    """An order and the small plant that breaks it."""

    #: Generators; none = one of the name of the plant.
    units: tuple[str, ...] = ()
    #: Usable volume [hm3] of the reservoir.
    lake: tuple[float, float] | None = None
    #: Volume at the start [hm3].
    start: float | None = None
    reserves: bool = False
    #: Reserve services of the units, 3 letters.
    services: tuple[str, ...] = ()
    #: Required reserve [MW] of every service.
    required: float = 60.0
    #: Largest reserve [MW] of a unit and service.
    offer: float = 20.0
    #: Smallest power [MW] of the ``Commitment`` of every unit; None = without.
    commitment: float | None = None
    start_cost: float = 0.0
    #: Lake without turbines: its gates are the only outlet.
    no_turbines: bool = False
    #: What the order needs and the plant does not have: a line, a fuel...
    change: Callable[[dict[str, Any]], None] | None = None


@dataclass
class Solved(Run):
    """The solution, with the state of the units and the demand."""

    status: pd.DataFrame = field(default_factory=pd.DataFrame)
    startup: pd.DataFrame = field(default_factory=pd.DataFrame)
    load: pd.Series = field(default_factory=pd.Series)
    #: Load of the second demand and flow of the first line [MW].
    second: pd.Series = field(default_factory=pd.Series)
    line: pd.Series = field(default_factory=pd.Series)

    def first_day(self) -> Solved:
        n = 24 // self.width
        return Solved(
            **vars(super().first_day()),
            status=self.status.iloc[:n],
            startup=self.startup.iloc[:n],
            load=self.load.iloc[:n],
            second=self.second.iloc[:n],
            line=self.line.iloc[:n],
        )


def volume(low: float, high: float) -> Check:
    """Volume between two values [hm3], at the end of every block."""
    return lambda r: bool(r.volume.between(low - E, high + E).all())


def volume_at(hour: int, value: float) -> Check:
    """Volume [hm3] at an hour of every day."""
    return lambda r: bool(
        (r.volume.iloc[hour // r.width - 1 :: 24 // r.width] - value).abs().max() <= E
    )


def same_volume(r: Run) -> bool:
    """The volume does not change inside a phase."""
    n = 48 if r.width == 1 else 24 // r.width
    return all(
        r.volume.iloc[k : k + n].diff().abs().max() <= E
        for k in range(0, len(r.volume), n)
    )


HOURLY.add(same_volume)


def none_given(service: str, unit: str = "", first: int = 0, last: int = 24) -> Check:
    """No reserve of the service, of one unit or of all."""

    def check(r: Run) -> bool:
        given = [
            v for (u, s), v in r.reserve.items() if s == service and unit in ("", u)
        ]
        assert given
        return all((v.loc[r.when(first, last)] <= TOL).all() for v in given)

    return check


def share_of_power(service: str, share: float) -> Check:
    """Every unit keeps at least a share of its power as reserve."""

    def check(r: Run) -> bool:
        total = sum(v for (_, s), v in r.reserve.items() if s == service)
        return bool((total >= share * r.power.sum(axis=1) - TOL).all())

    return check


def share_of_demand(service: str, share: float) -> Check:
    """The system keeps at least a share of the demand as reserve."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        total = sum(v for (_, s), v in r.reserve.items() if s == service)
        return bool((total >= share * r.load - TOL).all())

    return check


def on(low: int, high: int = 99) -> Check:
    """Number of units on, in every block."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        return bool(r.status.sum(axis=1).between(low - TOL, high + TOL).all())

    STATE.add(check)
    return check


def starts(most: int) -> Check:
    """Starts of the two days."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        return bool(r.startup.to_numpy().sum() <= most + TOL)

    HOURLY.add(check)
    CHRONOLOGICAL.add(check)
    return check


def mean(what: str, high: float) -> Check:
    """Mean of every stage of the flow [m3/s] or of the power [MW]."""

    def check(r: Run) -> bool:
        values = r.flow if what == "flow" else r.power.sum(axis=1)
        n = 48 if r.width == 1 else 24 // r.width
        return bool((values.groupby(values.index // n).mean() <= high + TOL).all())

    return check


def day_energy(most: float) -> Check:
    """Energy of every day [MWh]."""

    def check(r: Run) -> bool:
        mw = r.power.sum(axis=1)
        return bool(
            (mw.groupby(mw.index * r.width // 24).mean() * 24 <= most + E).all()
        )

    return check


def band(unit: str, low: float, high: float) -> Check:
    """The unit gives RSF only between two powers [MW]."""

    def check(r: Run) -> bool:
        mw, given = r.power[unit], r.reserve[unit, "RSF"]
        out = (mw < low - TOL) | (mw + given / 2 > high + TOL)
        return not bool((out & (given > TOL)).any())

    HOURLY.add(check)
    return check


def giving(low: int, high: int, service: str, least_mw: float = 0.01) -> Check:
    """Number of units that give the service, in every block."""

    def check(r: Run) -> bool:
        gives = [v >= least_mw - TOL for (_, s), v in r.reserve.items() if s == service]
        return bool(sum(g.astype(int) for g in gives).between(low, high).all())

    HOURLY.add(check)
    return check


def given_at_most(service: str, mw: float) -> Check:
    """Up reserve of the plant; the solution has up plus down [MW]."""

    def check(r: Run) -> bool:
        total = sum(v for (_, s), v in r.reserve.items() if s == service)
        return bool((total / 2 <= mw + TOL).all())

    return check


def levels(top: float, high: float, low: float, middle: float = 0.0) -> Check:
    """Hours of the day above *middle* (default: *low*), and the largest power."""

    def check(r: Run) -> bool:
        mw = r.power.sum(axis=1)
        above = (mw > (middle or low) + TOL).groupby(mw.index * r.width // 24)
        return bool((above.sum() * r.width <= high).all() and mw.max() <= top + TOL)

    HOURLY.add(check)
    return check


def hours_at_most(mw: float, least: float) -> Check:
    """Hours of the day with this power or less."""

    def check(r: Run) -> bool:
        total = r.power.sum(axis=1)
        low = (total <= mw + TOL).groupby(total.index * r.width // 24)
        return bool((low.sum() * r.width >= least).all())

    HOURLY.add(check)
    return check


def three_or_four_hours(r: Run) -> bool:
    """3 hours at full power or 4 hours at 80 MW, the rest at 10 MW."""
    mw = r.power.sum(axis=1)
    days = mw.groupby(mw.index // 24)
    full = days.apply(lambda d: (d > 80 + TOL).sum())
    some = days.apply(lambda d: (d > 10 + TOL).sum())
    return bool((((full == 0) & (some <= 4)) | ((some == full) & (full <= 3))).all())


def on_hours(most: float) -> Check:
    """Hours of the day with the plant on."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        up = r.status.sum(axis=1)
        hours = up.groupby(up.index * r.width // 24).sum() * r.width
        return bool((hours <= most + TOL).all())

    return check


def follows(first: str, second: str) -> Check:
    """The first unit is on only when the second one is."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        state = r.status.set_axis(r.power.columns, axis=1)
        return bool((state[first] <= state[second] + TOL).all())

    return check


def always_on(unit: str) -> Check:
    """The unit is on in every block."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        return bool((r.status.set_axis(r.power.columns, axis=1)[unit] > 1 - TOL).all())

    return check


def same_day_water(first: str, second: str) -> Check:
    """Two plants of 1 MW per m3/s give the same energy every day."""

    def check(r: Run) -> bool:
        gap = r.power[first] - r.power[second]
        return bool((gap.groupby(gap.index * r.width // 24).sum().abs() <= 0.1).all())

    return check


def never_down(r: Run) -> bool:
    """The release does not go down."""
    return bool((r.flow.diff().iloc[1:] >= -TOL).all())


HOURLY.add(never_down)


def second_load(most: float) -> Check:
    """Largest load of the second demand [MW]."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        return bool(r.second.max() <= most + TOL)

    return check


def second_step(most: float) -> Check:
    """Largest change of the load of the second demand in one hour [MW]."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        steps = r.second.diff().abs().iloc[1:]
        return bool(steps.max() <= most * r.width + TOL)

    HOURLY.add(check)
    return check


def line_flow(most: float) -> Check:
    """Largest flow of the line [MW]."""

    def check(r: Run) -> bool:
        assert isinstance(r, Solved)
        return bool(r.line.max() <= most + TOL)

    return check


def burnt(rate: float = 0.0, day: float = 0.0) -> Check:
    """Fuel with a heat rate of 0.01 per MWh: in one hour, or in a day."""

    def check(r: Run) -> bool:
        fuel = 0.01 * r.power.sum(axis=1)
        if rate:
            return bool(fuel.max() <= rate + 1e-4)
        mean = fuel.groupby(fuel.index * r.width // 24).mean()
        return bool((24 * mean <= day + 1e-3).all())

    return check


def one_of_two(first: str, second: str, mw: float) -> Check:
    """In every hour one of the two plants stays below *mw*."""
    return lambda r: bool((r.power[[first, second]].min(axis=1) <= mw + TOL).all())


def flat_weekend(r: Run) -> bool:
    """The power does not change inside the case, a Saturday and a Sunday."""
    return bool(r.power.sum(axis=1).diff().abs().iloc[1:].max() <= TOL)


def flat_days(r: Run) -> bool:
    """The power is the same in all the hours of the case."""
    return bool(r.power.sum(axis=1).diff().abs().iloc[1:].max() <= TOL)


def by_band(limit: float) -> Check:
    """Mean outflow of every stage [m3/s]."""
    return mean("flow", limit)


#: Checks on the state of the units: plain load blocks have no commitments.
STATE: set[Check] = set()
#: Checks of the hourly stage alone.
CHRONOLOGICAL: set[Check] = set()

#: In half of the hours the demand is lower than the inflow gives.
LOW: dict[str, Any] = {"demand": (20.0, 1500.0)}
#: A plant that wants to run at full load.
BIG = {"demand": (2500.0, 4000.0), "pmax": 700.0}


def least(plant: str, mw: float, **kwargs: Any) -> Case:
    """A smallest power of the plant [MW]."""
    return Case(
        plant, [power(mw, ALL)], dear=True, pmax=600.0, demand=(700, 900), **kwargs
    )


def most(plant: str, mw: float, **kwargs: Any) -> Case:
    """A largest power of the plant [MW]."""
    values = {"checks": [power(0, mw)], **BIG, "pmax": 1.2 * mw, **kwargs}
    return Case(plant, **values)


def least_flow(plant: str, value: float, first: int = 0, last: int = 24) -> Case:
    """A smallest flow below the plant [m3/s]."""
    top = 1.5 * value
    return Case(
        plant, [flow(value, ALL, first, last)], dear=True, pmax=top, demand=(top, top)
    )


def fixed_flow(plant: str, value: float, **kwargs: Any) -> Case:
    """A fixed release [m3/s]: the plant runs only in the hours of high demand."""
    return Case(
        plant,
        [flow(value, value)],
        lake=(0.0, 1000.0),
        inflow=value,
        pmax=2.0 * value + 100.0,
        demand=(50.0, 4000.0),
        **kwargs,
    )


def lake(plant: str, low: float, high: float, top: float | None = None) -> Case:
    """A smallest volume [hm3]: the plant would empty the lake."""
    return Case(
        plant,
        [volume(low, high)],
        lake=(0.0, top or 2.0 * low),
        start=1.05 * low if high >= ALL else (low + high) / 2,
        inflow=5.0,
        pmax=1500.0,
        demand=(1500.0, 1500.0),
    )


def dry(plant: str, high: float, low: float = 0.0) -> Case:
    """A largest volume [hm3]: the lake would fill."""
    return Case(
        plant,
        [volume(low, high)],
        dear=True,
        lake=(0.0, 3.0 * high),
        start=high,
        inflow=20.0,
    )


def system_reserve(service: str, least_mw: float) -> Check:
    """The system keeps at least this reserve [MW]."""

    def check(r: Run) -> bool:
        total = sum(v for (_, s), v in r.reserve.items() if s == service)
        return bool((total >= least_mw - TOL).all())

    return check


def fast_reserve(least_mw: float) -> Case:
    """The fast reserve RRa of Guatemala, from units that are not paid for it."""
    return Case(
        "TAM",
        [system_reserve("RRa", least_mw)],
        units=("TAM-G1", "TAM-G2"),
        services=("RRa",),
        reserves=True,
        required=0.0,
        offer=200.0,
        demand=(150.0, 600.0),
    )


def no_service(plant: str, service: str, first: int = 0, last: int = 24) -> Case:
    """No reserve of the service; the plant still gives the other one."""
    other = "RRR" if service == "RRO" else "RPF"
    return Case(
        plant,
        [none_given(service, first=first, last=last)],
        services=(service, other),
        reserves=True,
        free=(other,),
    )


def no_reserve_of(plant: str, first: int = 0, last: int = 24, **kwargs: Any) -> Case:
    """No RSF of some units; the frequency reserve is still there."""
    return replace(no_service(plant, "RSF", first, last), **kwargs)


def stays_on(plant: str) -> Case:
    """The plant is dear, and has to be on."""
    return Case(plant, [on(1)], dear=True, commitment=10.0)


def tg4(*checks: Check, **kwargs: Any) -> Case:
    """TG4 of Malacas, that wants to run at its 100 MW all the day."""
    values: dict[str, Any] = {"pmax": 100.0, "demand": (700.0, 900.0), **kwargs}
    return Case("MALACAS_TG4", list(checks), commitment=10.0, **values)


def with_fuel(name: str) -> Callable[[dict[str, Any]], None]:
    """The plant burns 0.01 units of a fuel per MWh."""

    def change(system: dict[str, Any]) -> None:
        system["fuel_array"] = [{"uid": 1, "name": name, "price": 0.0}]
        for g in system["generator_array"][:-1]:
            g.update(fuel=name, heat_rate=0.01)

    return change


def second_demand(name: str, low: float, high: float) -> Case:
    """A second demand that jumps between two loads [MW]."""

    def change(system: dict[str, Any]) -> None:
        rows = system["demand_array"][0]["lmax"]
        load = [[low, high] * (len(row) // 2) for row in rows]
        system["demand_array"].append({"uid": 2, "name": name, "bus": 1, "lmax": load})

    return Case("CHX", [], change=change)


def export(name: str, limit: float) -> Case:
    """The cheap plant feeds a dear system through a line."""

    def change(system: dict[str, Any]) -> None:
        system["bus_array"].append({"uid": 2, "name": "far"})
        system["demand_array"][0]["bus"] = 2
        system["generator_array"][-1]["bus"] = 2
        system["line_array"] = [
            {
                "uid": 1,
                "name": name,
                "bus_a": 1,
                "bus_b": 2,
                "tmax_ab": 2.0 * limit,
                "tmax_ba": 2.0 * limit,
                "reactance": 0.1,
            }
        ]

    top = 2.0 * limit
    return Case("CHX", [line_flow(limit)], change=change, pmax=top, demand=(top, top))


def _gas_by_turns(system: dict[str, Any]) -> None:
    """The gas unit gives the load in one block, and a part in the next one."""
    rows = system["demand_array"][0]["lmax"]
    top = [[6000.0, 500.0] * (len(row) // 2) for row in rows]
    system["generator_array"][-1]["pmax"] = top


def _own_water(system: dict[str, Any]) -> None:
    """The second unit is a plant of its own, on another river."""
    system["junction_array"].append({"uid": 3, "name": "EL_CHANAR", "drain": True})
    system["turbine_array"][1]["junction_a"] = "EL_CHANAR"
    system["flow_array"][0]["discharge"] = 300.0
    system["flow_array"].append(
        {"uid": 2, "name": "neuquen", "junction": "EL_CHANAR", "discharge": 80.0}
    )


def _few_offers(system: dict[str, Any]) -> None:
    """Reserve costs more in every unit than in the one before."""
    for k, p in enumerate(system["reserve_provision_array"]):
        p["urcost"] = p["drcost"] = float(k)


def banded(start: float, limit: float, plant: str, day: str) -> Case:
    """A lake that starts in a band of its useful volume (0 to 1000 hm3)."""
    return Case(
        plant,
        [by_band(limit)],
        lake=(0.0, 1000.0),
        start=start,
        inflow=1100.0,
        pmax=1000.0,
        demand=(1000.0, 1000.0),
        day=day,
        first_phase=True,
    )


UNITS = {f"{p}": (f"{p}_G1", f"{p}_G2") for p in ("CHAGLLA", "CAHUA", "MATUCANA")}
#: Two units with RSF that the system lacks.
AGC: dict[str, Any] = {
    "services": ("RSF",),
    "reserves": True,
    "commitment": 5.0,
}

AMM = {
    "rrr_3_por_ciento": Case(
        "CHX",
        [share_of_power("RRR", 0.03)],
        units=("CHX-H1", "CHX-H2"),
        services=("RRR",),
        reserves=True,
        required=0.0,
    ),
    "chixoy_paquete_semanal": Case(
        "CHX",
        [mean("power", 90)],
        units=("CHX-H1", "CHX-H2"),
        params={"chixoy_paquete_semanal": 90},
        day="2022-01-08",  # to the end of a Sunday
        demand=(400, 500),
    ),
    "jurun_paquete_semanal": Case(
        "JUR",
        [mean("power", 25)],
        params={"jurun_paquete_semanal": 25},
        day="2022-01-08",
        demand=(400, 500),
    ),
    "amatitlan_compuertas": Case(
        "AMATITLAN",
        [flow(0, 1, 6, 12)],
        lake=(0.0, 1.5),
        start=1.5,
        inflow=8.0,
        no_turbines=True,
    ),
    "santa_lucia_18_mw": least("SANTA_LUCIA", 18),
    "sjo_110_mw": Case("SJO", [power(110, 110)]),
    "sjo_78_mw": most("SJO", 78),
    "rra_2026_2027": fast_reserve(195.5),
}
AMM_HISTORY = {
    "xacbal_horario": Case("XAC", [power(0, 0, first=6, last=18)]),
    "sjo_78_mw_2022": most("SJO", 78, checks=[power(0, 78, first=0, last=4)]),
    "sjo_120_mw_2022": most("SJO", 120),
    "sjo_120_mw_2023": most("SJO", 120),
    "sjo_punta_2023": most(
        "SJO",
        130,
        checks=[power(0, 130, first=18, last=22), power(0, 110, first=0, last=18)],
    ),
    "genor_3_unidades": Case(
        "GEN",
        [on(3)],
        units=("GEN-B1", "GEN-B2", "GEN-B3", "GEN-B4"),
        dear=True,
        commitment=10.0,
    ),
    "ter_b_1_unidad": Case(
        "TER", [on(1)], units=("TER-B1", "TER-B2"), dear=True, commitment=10.0
    ),
    "chixoy_sin_rro": no_service("CHX", "RRO"),
    "xacbal_sin_rro": no_service("XAC", "RRO", 0, 16),
    "xacbal_toma_cerrada": Case("XAC", [flow(0, 0, 6, 18)]),
    "xacbal_delta_967_m": Case(
        "XAD",
        [volume_at(6, 0.4)],
        lake=(0.0, 1.0),
        start=0.5,
        inflow=20.0,
        params={"xacbal_delta_967_m": 0.4},
    ),
    "rra_2021_2022": fast_reserve(91.46),
    "rra_2022_2023": fast_reserve(109.35),
    "rra_2023_2024": fast_reserve(130.11),
    "rra_2024_enero": fast_reserve(130.67),
    "rra_2024_2025": fast_reserve(148.22),
    "rra_2025_2026": fast_reserve(178.84),
    "chixoy_linea_220_mw": most("CHX", 220, checks=[power(0, 220, first=8, last=17)]),
    "jaguar_y_tierra_del_sol": Case(
        "JEN",
        [
            power(0, 80, "JEN-C1", first=7, last=14),
            power(0, 80, "JEN-C2", first=7, last=14),
            power(0, 35, "TSO-F", first=7, last=14),
        ],
        units=("JEN-C1", "JEN-C2", "TSO-F"),
        **BIG,
    ),
    "exportacion_ser_260_mw": export("GUATEMALA_SER", 260),
    "porteo_el_salvador_100_mw": export("EL_SALVADOR_NS", 100),
    "porteo_el_salvador_120_mw": export("EL_SALVADOR_NS", 120),
    "importacion_mexico_180_mw": export("MEXICO_GUATEMALA", 180),
    "hae_rampa_50_mw": replace(second_demand("HAE", 0, 400), checks=[second_step(50)]),
    "hae_rampa_40_mw": replace(second_demand("HAE", 0, 400), checks=[second_step(40)]),
    "hae_50_mw": replace(second_demand("HAE", 80, 100), checks=[second_load(50)]),
    "cempro_10_mw": replace(second_demand("CEMPRO", 20, 30), checks=[second_load(10)]),
    "cempro_12_mw": replace(second_demand("CEMPRO", 20, 30), checks=[second_load(12)]),
    **{
        f"yolanda_o_carrizo_{month}": Case(
            "YOLANDA",
            [one_of_two("YOLANDA", "EL_CARRIZO", 25)],
            units=("YOLANDA", "EL_CARRIZO"),
            pmax=50.0,
            commitment=0.0,
            demand=(700.0, 900.0),
        )
        for month in ("abril", "julio")
    },
    "candelaria_en_cascada": Case(
        "CANDELARIA",
        [follows("CANDELARIA", "SECACAO")],
        units=("CANDELARIA", "SECACAO"),
        commitment=10.0,
        change=lambda s: s["generator_array"][1].update(gcost=90.0),
        demand=(700.0, 900.0),
    ),
    "chixoy_120_mw_2025": most("CHX", 120),
    "jurun_lavado": Case(
        "AMATITLAN",
        [flow(4, ALL, 1, 6), flow(2, ALL, 6, 24)],
        lake=(0.0, 3.0),
        start=2.0,
        inflow=1.0,
        no_turbines=True,
    ),
}
COES = {
    "carhuaquero_caudal_min": least_flow("CARHUAQUERO", 5, 7, 22),
    "aguila_ecologico": least_flow("CERRO_DEL_AGUILA_MINI", 21.8),
    "condorcerro_min": least_flow("CANON_DEL_PATO", 45),
    "malacas_tg4_gas": Case("MALACAS_TG4", [day_energy(1020)], demand=(400, 500)),
    "malacas_conjunto": most("MALACAS", 105, units=("MALACAS_TG4", "MALACAS_TG6")),
    "gallito_ciego_sin_rsf": no_service("GALLITO_CIEGO", "RSF"),
    "cahua_g2_sin_rsf": no_service("CAHUA_G2", "RSF"),
    "yuncan_g3_continua": Case("YUNCAN_G3", [on(1)], dear=True, commitment=10.0),
    "aguila_g1_sin_parar": Case(
        "CERRO_DEL_AGUILA_G1", [on(1)], dear=True, commitment=10.0
    ),
    "canon_del_pato_230_mw": most("CANON_DEL_PATO", 230),
    "chimay_rio": Case("CHIMAY", [power(0, 75, first=0, last=18), flow(0, 45, 0, 18)]),
    "restitucion_min": lake("RESTITUCION", 0.52, ALL),
    "chaglla_banda_rsf": Case(
        "CHAGLLA",
        [band("CHAGLLA_G1", 180, 233), band("CHAGLLA_G2", 180, 233)],
        units=UNITS["CHAGLLA"],
        pmax=260.0,
        free=("RSF",),
        **AGC,
    ),
    "cahua_banda_rsf": Case(
        "CAHUA",
        [band("CAHUA_G1", 12, 20.7), band("CAHUA_G2", 12, 21)],
        units=UNITS["CAHUA"],
        pmax=22.0,
        demand=(15.0, 100.0),
        offer=4.0,
        free=("RSF",),
        **AGC,
    ),
}
COES_HISTORY = {
    "carhuaquero_2022": least_flow("CARHUAQUERO", 5, 5, 24),
    "carhuaquero_2022_2024": least_flow("CARHUAQUERO", 5),
    "carhuaquero_2024": least_flow("CARHUAQUERO", 5, 6, 22),
    "huampani_2022": least_flow("HUAMPANI", 21),
    "canon_del_pato_115_mw": least("CANON_DEL_PATO", 115),
    "canon_del_pato_100_mw_2022": least("CANON_DEL_PATO", 100),
    "canon_del_pato_100_mw": least("CANON_DEL_PATO", 100),
    "yaupi_45_mw": least("YAUPI", 45),
    "yaupi_70_mw": least("YAUPI", 70),
    "huinco_100_mw": least("HUINCO", 100),
    "charcani_v_70_mw": least("CHARCANI_V", 70),
    "cheves_g1_25_mw": least("CHEVES_G1", 25),
    "fenix_460_mw": least("FENIX", 460),
    "fenix_407_mw": least("FENIX", 407),
    "canon_del_pato_purga": most(
        "CANON_DEL_PATO", 170, checks=[power(0, 170, first=3, last=5)]
    ),
    "santa_rosa_tg8_100_mw": Case("SANTA_ROSA_TG8", [power(100, 100)]),
    "cheves_plana": Case(
        "CHEVES", [flat, power(0, 84, "CHEVES_G2")], units=("CHEVES_G1", "CHEVES_G2")
    ),
    "picunche_2022": lake("PICUNCHE", 0.185, 0.487, 1.0),
    "picunche_2024": lake("PICUNCHE", 0.085, 0.437, 1.0),
    "checras_2022": lake("CHECRAS", 0.245, 0.578, 1.0),
    "checras_2024": lake("CHECRAS", 0.152, 0.528, 1.0),
    "pallca_2022": lake("PALLCA", 0.563, 0.636, 1.0),
    "pallca_2023": lake("PALLCA", 0.463, 0.636, 1.0),
    "chaglla_2022": replace(
        lake("CHAGLLA", 346.63, 356.298, 400.0), start=347.0, pmax=3000.0
    ),
    "huallamayo_max": dry("HUALLAMAYO", 1.4),
    "tulumayo_min_2022": lake("TULUMAYO", 0.4, ALL),
    "tulumayo_min_2024": lake("TULUMAYO", 0.35799, ALL),
    "sheque_min": lake("SHEQUE", 0.25, ALL),
    "shapiringo_min": lake("SHAPIRINGO", 0.086, ALL),
    "restitucion_fijo": Case(
        "RESTITUCION", [volume(0.58, 0.58)], lake=(0.0, 1.0), start=0.58, inflow=50.0
    ),
    "fenix_arranques": Case(
        "FENIX_GT11",
        [starts(3)],
        commitment=100.0,
        day="2022-04-09",
        demand=(20.0, 150.0),
    ),
    "quitaracsa_continua": Case("QUITARACSA", [on(1)], dear=True, commitment=10.0),
    "chimay_g2_sin_rsf": no_service("CHIMAY_G2", "RSF"),
    "platanal_g2_sin_rsf": no_service("PLATANAL_G2", "RSF"),
    "canon_del_pato_sin_rsf": no_service("CANON_DEL_PATO", "RSF"),
    "platanal_pasada": Case(
        "RESTITUCION", [same_volume], lake=(0.0, 1.0), start=0.5, inflow=50.0, **LOW
    ),
    "canon_del_pato_pasada": Case(
        "SAN_DIEGO", [same_volume], lake=(0.0, 1.0), start=0.5, inflow=50.0, **LOW
    ),
    **{
        name: most(plant, mw)
        for name, plant, mw in (
            ("cheves_168_mw", "CHEVES", 168),
            ("malpaso_45_mw", "MALPASO", 45.4),
            ("canon_del_pato_g1_32_mw", "CANON_DEL_PATO_G1", 32),
            ("la_virgen_74_mw", "LA_VIRGEN", 74),
            ("talara_tg5_92_mw", "TALARA_TG5", 92),
            ("quitaracsa_g2_28_mw", "QUITARACSA_G2", 28),
            ("matucana_g1_40_mw", "MATUCANA_G1", 40),
            ("yaupi_82_mw", "YAUPI", 82),
            ("callahuanca_g4_27_mw", "CALLAHUANCA_G4", 27),
            ("restitucion_g2_45_mw", "RESTITUCION_G2", 45),
            ("punta_lomitas_200_mw", "PUNTA_LOMITAS", 200),
            ("matarani_55_mw", "MATARANI", 55),
            ("kallpa_850_mw", "KALLPA", 850),
            ("mantaro_650_mw", "MANTARO", 650),
            ("san_gaban_iii_g1_55_mw", "SAN_GABAN_III_G1", 55),
            ("canon_del_pato_242_mw", "CANON_DEL_PATO", 242),
        )
    },
    **{
        name: least(plant, mw)
        for name, plant, mw in (
            ("kallpa_tg3_min_130_mw", "KALLPA_TG3", 130),
            ("huinco_120_mw", "HUINCO", 120),
            ("ventanilla_330_mw", "VENTANILLA", 330),
            ("ventanilla_tg4_104_mw", "VENTANILLA_TG4", 104),
            ("santo_domingo_265_mw", "SANTO_DOMINGO", 265),
            ("cerro_del_aguila_g2_70_mw", "CERRO_DEL_AGUILA_G2", 70),
            ("fenix_214_mw", "FENIX", 214),
        )
    },
    **{
        name: no_reserve_of(plant)
        for name, plant in (
            ("cerro_del_aguila_g2_sin_rsf", "CERRO_DEL_AGUILA_G2"),
            ("santa_rosa_tg8_sin_rsf", "SANTA_ROSA_TG8"),
            ("matucana_g1_sin_rsf", "MATUCANA_G1"),
            ("ventanilla_sin_rsf_2023", "VENTANILLA"),
            ("ventanilla_sin_rsf_2025", "VENTANILLA"),
            ("chilca_1_sin_rsf", "CHILCA_1"),
            ("fenix_sin_rsf_2024", "FENIX"),
            ("las_flores_tg1_sin_rsf", "LAS_FLORES_TG1"),
            ("cerro_del_aguila_sin_rsf", "CERRO_DEL_AGUILA"),
            ("huinco_g1_sin_rsf", "HUINCO_G1"),
            ("cheves_sin_rsf", "CHEVES"),
        )
    },
    "huinco_sin_rsf_7_14": no_reserve_of("HUINCO", 7, 14),
    **{
        name: stays_on(plant)
        for name, plant in (
            ("san_gaban_ii_sin_parar", "SAN_GABAN_II"),
            ("cerro_del_aguila_g2_sin_parar", "CERRO_DEL_AGUILA_G2"),
            ("huinco_una_unidad", "HUINCO"),
            ("cheves_sin_parar", "CHEVES"),
            ("ventanilla_tg4_sin_parar", "VENTANILLA_TG4"),
        )
    },
    "aguaytia_una_unidad": Case(
        "AGUAYTIA",
        [on(0, 1)],
        units=("AGUAYTIA_TG1", "AGUAYTIA_TG2"),
        commitment=10.0,
        demand=(700.0, 900.0),
    ),
    "aguaytia_gas_por_hora": Case(
        "AGUAYTIA",
        [burnt(rate=0.5)],
        change=with_fuel("GAS_AGUAYTIA"),
        demand=(700.0, 900.0),
    ),
    **{
        name: Case(
            "AGUAYTIA",
            [burnt(day=value)],
            change=with_fuel("GAS_AGUAYTIA"),
            demand=(700.0, 900.0),
        )
        for name, value in (
            ("aguaytia_gas_19", 19),
            ("aguaytia_gas_12", 12),
            ("aguaytia_gas_23_5", 23.5),
            ("aguaytia_gas_5_4", 5.4),
        )
    },
    "malacas_tgn4_o_tg6": Case(
        "MALACAS",
        [on(0, 1), power(0, 35, "MALACAS_TGN4")],
        units=("MALACAS_TGN4", "MALACAS_TG6"),
        commitment=10.0,
        demand=(700.0, 900.0),
        blocks={"checks": [power(0, 35, "MALACAS_TGN4")]},
    ),
    "chimay_orden": Case(
        "CHIMAY",
        [follows("CHIMAY_G2", "CHIMAY_G1")],
        units=("CHIMAY_G1", "CHIMAY_G2"),
        commitment=10.0,
        change=lambda s: s["generator_array"][0].update(gcost=90.0),
        demand=(100.0, 400.0),
    ),
    "cheves_para_g2_primero": Case(
        "CHEVES",
        [always_on("CHEVES_G1")],
        units=("CHEVES_G1", "CHEVES_G2"),
        commitment=10.0,
        dear=True,
    ),
    "matucana_15_m3s": Case(
        "MATUCANA",
        [flow(0, 15)],
        demand=(700.0, 900.0),
    ),
    "matucana_sin_rsf_2025": no_reserve_of("MATUCANA"),
    "chimay_75_mw_0_18": Case(
        "CHIMAY",
        [power(0, 75, first=0, last=18), flow(0, 45, 0, 18)],
        demand=(700.0, 900.0),
    ),
    "chimay_75_mw_7_18": Case(
        "CHIMAY",
        [power(0, 75, first=7, last=18), flow(0, 45, 7, 18)],
        demand=(700.0, 900.0),
        blocks={"checks": [flow(0, 45, 9, 18)]},
    ),
    "cheves_plana_g2_84_mw": Case(
        "CHEVES",
        [on(2), flat_days, power(0, 84, "CHEVES_G2")],
        units=("CHEVES_G1", "CHEVES_G2"),
        commitment=10.0,
        blocks={"checks": [power(0, 84, "CHEVES_G2")]},
    ),
    "cerro_del_aguila_max_agc": Case(
        "CERRO_DEL_AGUILA",
        [
            band("CERRO_DEL_AGUILA_G1", 0, 180),
            band("CERRO_DEL_AGUILA_G2", 0, 193),
            band("CERRO_DEL_AGUILA_G3", 0, 180),
        ],
        units=tuple(f"CERRO_DEL_AGUILA_G{k}" for k in (1, 2, 3)),
        pmax=210.0,
        demand=(500.0, 1500.0),
        free=("RSF",),
        **AGC,
    ),
    "matucana_rsf_un_grupo": Case(
        "MATUCANA", [giving(0, 1, "RSF")], units=UNITS["MATUCANA"], free=("RSF",), **AGC
    ),
    **{
        name: Case(
            "CANON_DEL_PATO",
            checks,
            units=tuple(f"CANON_DEL_PATO_G{k}" for k in range(1, 7)),
            services=("RSF",),
            reserves=True,
            required=200.0,
            offer=40.0,
            demand=(700.0, 1500.0),
            free=("RSF",),
        )
        for name, checks in (
            (
                "canon_del_pato_rsf_sin_g1_g4",
                [
                    none_given("RSF", "CANON_DEL_PATO_G1"),
                    none_given("RSF", "CANON_DEL_PATO_G4"),
                ],
            ),
            ("canon_del_pato_rsf_59_mw", [given_at_most("RSF", 59)]),
        )
    },
    "malacas_tg4_2_horas": tg4(levels(100, 2, 10)),
    "malacas_tg4_80_mw_4_horas": tg4(levels(80, 4, 10)),
    "malacas_tg4_80_mw_5_horas": tg4(levels(80, 5, 10)),
    "malacas_tg4_85_mw_6_horas": tg4(levels(85, 6, 35)),
    "malacas_tg4_tres_niveles": tg4(
        levels(100, 6, 35, middle=60), hours_at_most(35, 6)
    ),
    "malacas_tg4_3_o_4_horas": tg4(three_or_four_hours),
}
CAMMESA = {
    "arroyito_450": fixed_flow("ARROYITO", 450),
    "chanar_450": fixed_flow("EL_CHANAR", 450),
    "valle_grande_65": fixed_flow("VALLE_GRANDE", 65),
    "tigre_75": fixed_flow("EL_TIGRE", 75),
    **{
        f"reserva_{m}_min": Case(
            "ALICURA",
            [share_of_demand(s, share)],
            services=(s,),
            reserves=True,
            required=0.0,
            demand=(150.0, 600.0),
        )
        for m, s, share in ((5, "R5M", 0.021), (10, "R10", 0.021), (20, "R20", 0.03))
    },
}
CAMMESA_HISTORY = {
    "arroyito_170": fixed_flow("ARROYITO", 170),
    "arroyito_340": least_flow("ARROYITO", 340),
    "arroyito_358": least_flow("ARROYITO", 358),
    "arroyito_riego_2026": fixed_flow("ARROYITO", 400),
    "arroyito_212": least_flow("ARROYITO", 212),
    "arroyito_336": least_flow("ARROYITO", 336),
    "arroyito_280": least_flow("ARROYITO", 280),
    "chanar_135": least_flow("EL_CHANAR", 135),
    "chanar_46": least_flow("EL_CHANAR", 46),
    "ullum_corte_2022": Case("ULLUM", [flow(0, 0)], lake=(0.0, 400.0)),
    "ullum_corte_2026": Case("ULLUM", [flow(0, 0)], lake=(0.0, 400.0)),
    "las_maderas_fin_de_semana": Case(
        "LAS_MADERAS", [flow(0, 0)], lake=(0.0, 400.0), day="2023-02-11"
    ),
    # Thursday and Friday: one unit
    "punta_negra_una_unidad": Case(
        "PUNTA_NEGRA",
        [on(0, 1)],
        units=("PUNTA_NEGRA_U1", "PUNTA_NEGRA_U2"),
        commitment=10.0,
        demand=(450.0, 1500.0),
    ),
    "atucha2_400_mw": most("ATUCHA2", 400),
    "puerto_tv07_130_mw": most("PUERTO_TV07", 130),
    "garabi_1650_mw": most("GARABI", 1650),
    "banderita_sigue_chanar": Case(
        "PLANICIE_BANDERITA",
        [same_day_water("PLANICIE_BANDERITA", "EL_CHANAR")],
        units=("PLANICIE_BANDERITA", "EL_CHANAR"),
        change=_own_water,
        demand=(700.0, 900.0),
    ),
    "casa_de_piedra_7_horas": Case(
        "CASA_DE_PIEDRA", [on_hours(7)], commitment=10.0, demand=(700.0, 900.0)
    ),
    "arroyito_rampa_250": Case(
        "ARROYITO",
        [never_down, flow(250, ALL)],
        dear=True,
        day="2022-08-17",
        pmax=600.0,
        demand=(700.0, 700.0),
        blocks={"checks": [flow(250, ALL)]},
        change=_gas_by_turns,
    ),
    "obligado_tg02_gasoil": Case(
        "V_OBLIGADO_TG02",
        [levels(100, 8, 10)],
        commitment=10.0,
        pmax=100.0,
        demand=(700.0, 900.0),
    ),
    "punta_negra_horario": Case(
        "PUNTA_NEGRA",
        [
            power(17, 17, "PUNTA_NEGRA_U1", 9, 24),
            power(17, 17, "PUNTA_NEGRA_U2", 18, 24),
        ],
        units=("PUNTA_NEGRA_U1", "PUNTA_NEGRA_U2"),
    ),
    "san_juan_paquete_6100_mwh": Case(
        "CARACOLES",
        [mean("power", 6100 / 168)],
        units=("CARACOLES", "PUNTA_NEGRA", "ULLUM"),
        demand=(400.0, 500.0),
        day="2024-09-28",
    ),
    "caracoles_9500_mwh": Case(
        "CARACOLES",
        [mean("power", 9500 / 168)],
        demand=(400.0, 500.0),
        day="2024-10-26",
    ),
    "cuesta_del_viento_106_mwh": Case("CUESTA_DEL_VIENTO", [day_energy(106)]),
    "quebrada_ullum_240_mwh": Case("QUEBRADA_ULLUM", [power(10, 10)]),
    "nihuil_i_15_50_mw": Case(
        "NIHUIL_I", [power(15, 50)], demand=(700.0, 900.0), pmax=80.0
    ),
    "yacyreta_plana_fin_de_semana": Case(
        "YACYRETA", [flat_weekend], day="2023-08-26", inflow=200.0
    ),
}
ONS = {
    "jupia_min": least_flow("JUPIA", 3300),
    **{
        f"{plant}_min": least_flow(plant.upper(), value)
        for plant, value in (
            ("salto_osorio", 200),
            ("salto_caxias", 200),
            ("baixo_iguacu", 350),
            ("santa_clara", 6.47),
            ("sao_roque", 13.7),
            ("garibaldi", 13),
            ("machadinho", 120),
            ("ita", 150),
            ("foz_do_chapeco", 200),
            ("quebra_queixo", 0.5),
            ("sao_jose", 43.8),
            ("passo_sao_joao", 50),
            ("dona_francisca", 14.8),
        )
    },
    "dona_francisca_max": Case(
        "DONA_FRANCISCA",
        [flow(0, 1450)],
        lake=(0.0, 400.0),
        pmax=2000.0,
        demand=(2500.0, 3000.0),
        day="2025-11-01",
    ),
    "serra_da_mesa_min": replace(least_flow("SERRA_DA_MESA", 100), day="2025-01-10"),
    "serra_da_mesa_min:seca": replace(
        least_flow("SERRA_DA_MESA", 300), day="2025-07-10"
    ),
    "estreito_min": least_flow("ESTREITO", 744),
    "marimbondo_15": replace(lake("MARIMBONDO", 1.5, ALL, 10.0), start=2.0),
    "agua_vermelha_15": replace(lake("AGUA_VERMELHA", 1.5, ALL, 10.0), start=2.0),
    "porto_primavera_min": Case(
        "PORTO_PRIMAVERA",
        [mean_flow(3900, ALL)],
        dear=True,
        pmax=6000.0,
        demand=(5000.0, 5000.0),
    ),
    "salto_santiago_17000": Case(
        "SALTO_SANTIAGO",
        [flow(0, 17000)],
        lake=(0.0, 50000.0),
        start=4000.0,
        inflow=19000.0,
        pmax=20000.0,
        demand=(20000.0, 20000.0),
    ),
    "passo_real_2400": Case(
        "PASSO_REAL",
        [flow(0, 2400)],
        lake=(0.0, 3000.0),
        start=1500.0,
        inflow=2300.0,
        pmax=3000.0,
        demand=(3000.0, 3000.0),
    ),
    "barra_bonita_navegacion": lake("BARRA_BONITA", 47.8, ALL, 100.0),
    "promissao_navegacion": lake("PROMISSAO", 28.7, ALL, 100.0),
    "tres_irmaos_navegacion": lake("TRES_IRMAOS", 45.5, ALL, 100.0),
    "furnas_franjas:atencion_humeda": banded(450, 500, "FURNAS", "2025-01-11"),
    "furnas_franjas:atencion_seca": banded(450, 846, "FURNAS", "2025-07-12"),
    "furnas_franjas:restriccion": banded(150, 400, "FURNAS", "2025-07-12"),
    "mascarenhas_franjas:atencion_humeda": banded(
        600, 500, "MASCARENHAS_DE_MORAES", "2025-01-11"
    ),
    "mascarenhas_franjas:restriccion": banded(
        100, 400, "MASCARENHAS_DE_MORAES", "2025-01-11"
    ),
}
ONS_HISTORY = {
    **{
        name: Case(
            plant,
            [mean("flow", value)],
            lake=(0.0, 5000.0),
            inflow=2.2 * value,  # no use in keeping water for the second phase
            pmax=2.0 * value,
            demand=(3000.0, 3000.0),
            day=day,
        )
        for name, plant, value, day in (
            ("furnas_atencion", "FURNAS", 500, "2024-12-07"),
            ("emborcacao_atencion", "EMBORCACAO", 140, "2024-12-07"),
            ("xingo_enero_2026", "XINGO", 950, "2026-01-10"),
            ("furnas_2023", "FURNAS", 500, "2023-01-07"),
            ("emborcacao_2023", "EMBORCACAO", 200, "2023-01-07"),
            ("itumbiara_2023", "ITUMBIARA", 784, "2023-01-07"),
        )
    },
    "xingo_procesion": Case(
        "XINGO", [mean_flow(1300, ALL)], dear=True, pmax=2000.0, demand=(1500, 2000)
    ),
    "tocantins_playas": Case(
        "SERRA_DA_MESA",
        [mean_flow(600, ALL)],
        dear=True,
        pmax=1000.0,
        demand=(800, 900),
    ),
    "passo_real_325_m": replace(
        dry("PASSO_REAL", 50.0), params={"passo_real_325_m": 50}
    ),
}
CNO, CNO_HISTORY = (
    {
        f"agc_{n}_unidades": Case(
            "GUAVIO",
            [giving(n, 99, "AGC", 5)],
            units=tuple(f"GUAVIO_U{k}" for k in range(1, 9)),
            services=("AGC",),
            reserves=True,
            required=30.0,
            params={f"agc_{n}_unidades_reserva": 5},
            commitment=5.0,
            demand=(500.0, 1500.0),
            change=_few_offers,
        )
    }
    for n in (6, 5)
)
OPERATORS: dict[str, dict[str, Case]] = {
    "amm": AMM,
    "amm_historial": AMM_HISTORY,
    "coes": COES,
    "coes_historial": COES_HISTORY,
    "cammesa": CAMMESA,
    "cammesa_historial": CAMMESA_HISTORY,
    "ons": ONS,
    "ons_historial": ONS_HISTORY,
    "cno": CNO,
    "cno_historial": CNO_HISTORY,
}


def test_every_file_and_instruction_has_a_case() -> None:
    """A new file or a new instruction needs its case here."""
    files = shipped_files()
    assert set(files) - {"cen", "cen_historial", "historial"} == set(OPERATORS)
    for name, orders in OPERATORS.items():
        assert set(cen._blocks(files[name])) == {k.split(":")[0] for k in orders}, name


def _system(case: Case, lmax: list[list[float]]) -> dict[str, Any]:
    """The system of the Chilean orders, with what the other ones need."""
    units = list(case.units or (case.plant,))
    with pytest.MonkeyPatch.context() as patch:
        patch.setitem(cen.PLANTS, case.plant, (units, case.lake))
        patch.setattr(cen, "SERVICES", case.services)
        system = cen._case(case, lmax)
    for zone in system["reserve_zone_array"]:
        zone["urreq"] = zone["drreq"] = case.required
        if not case.required:  # nobody pays for it and it costs the units
            zone["urcost"] = zone["drcost"] = 0.0
    for provision in system["reserve_provision_array"]:
        provision["urmax"] = provision["drmax"] = case.offer
    if not case.required:
        for p in system["reserve_provision_array"]:
            p["urcost"] = p["drcost"] = 1.0
    if case.start is not None:
        system["reservoir_array"][0]["eini"] = case.start
    if case.commitment is not None:
        for g in system["generator_array"][:-1]:
            g["initial_generation"] = 0.0
        system["commitment_array"] = [
            {
                "uid": k,
                "name": f"uc_{u}",
                "generator": u,
                "pmin": case.commitment,
                "noload_cost": 100.0,
                "startup_cost": 10.0,
                "initial_status": 0.0,
            }
            for k, u in enumerate(units, start=1)
        ]
    if case.no_turbines:
        system["turbine_array"] = []
        system["waterway_array"] = [
            {
                "uid": 1,
                "name": "gates",
                "junction_a": case.plant,
                "junction_b": "sea",
                "fmax": 50.0,
            }
        ]
    if case.change:
        case.change(system)
    return system


def _solve(path: Path, system: dict[str, Any], layout: Any) -> Solved:
    run = cen._solve(path, system, layout, single_bus="line_array" not in system)
    n = len(run.power)
    names = list(run.power.columns)

    def table(name: str, uids: list[int]) -> pd.DataFrame:
        sol = read_stream_pandas(path / "out", name)
        if sol is None:
            return pd.DataFrame(0.0, index=range(n), columns=uids)
        wide = sol.pivot_table(index="block", columns="uid", values="value")
        return wide.reindex(
            index=range(1, n + 1), columns=uids, fill_value=0.0
        ).set_axis(range(n))

    if system.get("waterway_array"):
        run.flow = run.flow + table("Waterway/flow_sol", [1])[1]
    uids = list(range(1, len(names) + 1))
    return Solved(
        **vars(run),
        status=table("Commitment/status_sol", uids),
        startup=table("Commitment/startup_sol", uids),
        load=table("Demand/load_sol", [1])[1],
        second=table("Demand/load_sol", [2])[2].fillna(0.0),
        line=table("Line/flow_sol", [1])[1].fillna(0.0),
    )


@pytest.mark.integration
@pytest.mark.parametrize("mode", ["hours", "typical", "blocks"])
@pytest.mark.parametrize(
    ("source", "name", "case"),
    [
        pytest.param(source, name, case, id=f"{source}-{name}")
        for source, orders in OPERATORS.items()
        for name, case in orders.items()
    ],
)
def test_the_order_is_followed(
    tmp_path: Path, source: str, name: str, case: Case, mode: str
) -> None:
    """Broken without the order, followed with it, in the three kinds of stage."""
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    file = shipped_files()[source]
    if mode != "hours":
        case = replace(case, **case.blocks)
    start = cen._only(file, name, case, tmp_path / "one.tampl")
    layout = cen._layout(mode, start, cen._days(file, name, start))
    lmax = [list(case.demand) * (len(st.blocks) // 2) for st in layout.stages]
    system = _system(case, lmax)
    path = tmp_path / "with"
    path.mkdir()
    rep = add_instructions(system, layout, path, tmp_path / "one.tampl")
    assert rep is not None
    (entry,) = rep["instructions"]
    if mode == "hours":
        assert entry["rows"]
    else:  # the file says how the blocks have it
        kind = "tipica" if mode == "typical" else "bloques"
        forms = {f[kind] for f in entry["forms"].values()} - {"not applied"}
        form = forms.pop() if len(forms) == 1 else "not applied"
        words = {v: k for k, v in BLOCK_FORMS.items()}
        assert entry["notes"][kind].startswith(words[form])
        if not entry["rows"]:  # nothing to solve: the file says so
            assert form == "not applied"
            return
    run = _solve(path, system, layout)
    path = tmp_path / "without"
    path.mkdir()
    free = _solve(path, _system(case, lmax), layout)
    last_day = f"hasta='{start:%Y-%m-%d}'" in cen._blocks(file)[name.split(":")[0]]
    if last_day or (case.first_phase and mode != "hours"):
        run, free = run.first_day(), free.first_day()  # an order of one day
    for k, check in enumerate(case.checks):
        assert not check(free), f"check {k}: the case never breaks it"
        assert check(run), f"check {k}: the order is not followed"
    for service in case.free:
        given = sum(v.sum() for (_, s), v in run.reserve.items() if s == service)
        assert given > 1.0, f"{service}: the order does not forbid it"


def test_the_dates_are_those_of_the_sample() -> None:
    """Orders from 2022 on; the main files hold no order of before 2022."""
    for name in OPERATORS:
        text = shipped_files()[name].read_text(encoding="utf-8")
        for since in re.findall(r"desde='([\d-]+)'", text):
            assert datetime.fromisoformat(since) >= datetime(2021, 12, 22)
