# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Marginal emission factor of a bus with an LNG tank-fed CCGT.

Small single-bus cases taken from the LNG economics matrix
(``scripts/gtopt_lng_econ/cells.py`` on test/lng-economics-cases:
CCGT 400 MW, VOM 3 USD/MWh, 0.3 m³_LNG/MWh; coal 300 MW, 40 USD/MWh,
0.95 tCO2/MWh; diesel 300 MW, 200 USD/MWh, 0.75 tCO2/MWh; free solar;
one-week stages).  Each case is solved with the COST objective (nobody
pays for the emissions, they are only accounted) by a scipy/HiGHS
reference LP; the locational marginal emission factor of stage ``t`` is
the finite difference of the accounted emissions (plants + flare CO2e)
in the load of that stage, ΔE / ΔMWh [tCO2e/MWh].  The hand value is
:func:`gtopt_marginal_units.lng.tank_fed_rate` (or the marginal unit's
own rate).  The same cases run through the compiled gtopt.  A binary
that rejects ``LngTerminal.combustion_co2_factor`` predates the tank-fed
plant emissions (tanda 23) and skips; one that accepts it must
synthesise a ``<plant>_co2_via_lng_*`` source for every tank-fed plant,
or the test FAILS.

CCGT own rate: 0.3 m³/MWh x 1.268 tCO2/m³ = 0.3804 tCO2/MWh (the
cells round it to 0.37).
"""

from __future__ import annotations

import json
import subprocess
from dataclasses import dataclass, field, replace
from pathlib import Path

import numpy as np
import pandas as pd
import pytest
from scipy.optimize import linprog

from gtopt_marginal_units.lng import (
    CH4_GWP100,
    FLARE_CH4,
    FLARE_CO2,
    LNG_COMBUSTION_CO2,
    Boundary,
    FlareFactors,
    plant_rate,
    reroute_tank_value,
    tank_fed_rate,
)
from gtopt_shared.testing.built_gtopt import resolve_built_gtopt

WEEK = 168.0
HR = 0.3
E_CCGT = plant_rate(HR)  # 0.3804 tCO2/MWh
E_COAL = 0.95
E_DIESEL = 0.75
REGAS_FACTOR = 0.6  # km³ of gas per m³ of LNG (gtopt default)
FLARE = FlareFactors()


@dataclass
class Gen:
    """Generator: capacity [MW], cost [USD/MWh], rate [tCO2/MWh]."""

    name: str
    cap: float
    cost: float
    rate: float = 0.0
    tank_hr: float = 0.0  # m³_LNG/MWh drawn from the tank


@dataclass
class Tank:  # pylint: disable=too-many-instance-attributes
    """LNG terminal with cargoes landing at the start of a stage."""

    emax: float
    eini: float
    cargo: list[float]
    mode: str = "hard"  # hard | flare | reroute
    flare_cost: float = 1.1  # USD/m³
    flare: FlareFactors = field(default_factory=FlareFactors)
    # Net release cost diversion_cost − diversion_value [USD/m³]; gtopt
    # requires the net-back to cover the cost (≤ 0).  −5: a 5 USD/m³
    # net-back, above burning against free solar (−VOM/HR = −10) and far
    # below displacing coal (123 USD/m³), so only the surplus leaves.
    reroute_cost: float = -5.0
    reroute_rate: float = 0.0  # tCO2e/m³ counted for rerouted gas
    spot_volume: float = 0.0
    spot_max: float = 0.0
    spot_cost: float = 0.0
    efin: float | None = None
    efin_cost: float = 0.0


@dataclass
class Case:
    """Single-bus case, one block per stage."""

    name: str
    durations: list[float]
    demand: list[float]
    gens: list[Gen]
    tank: Tank
    voll: float = 1000.0


def ccgt() -> Gen:
    return Gen("ccgt", 400.0, 3.0, E_CCGT, HR)


def coal() -> Gen:
    return Gen("coal", 300.0, 40.0, E_COAL)


def diesel() -> Gen:
    return Gen("diesel", 300.0, 200.0, E_DIESEL)


def solar(cap: float) -> Gen:
    return Gen("solar", cap, 0.0)


# ── scipy reference ─────────────────────────────────────────────────────────


def _solve(case: Case) -> tuple[float, float]:  # pylint: disable=too-many-locals
    """(cost, accounted emissions) of the cost-optimal dispatch."""
    ns = len(case.durations)
    ng = len(case.gens)
    t = case.tank

    # variable layout: g[s,i], u[s], v[s], fl[s], x[s], n[s], short
    def ig(s: int, i: int) -> int:
        return s * ng + i

    iu = ns * ng
    iv = iu + ns
    ifl = iv + ns
    ix = ifl + ns
    isp = ix + ns
    ish = isp + ns
    nv = ish + 1
    c = np.zeros(nv)
    em = np.zeros(nv)
    bounds: list[tuple[float, float]] = [(0.0, 0.0)] * nv
    for s, d in enumerate(case.durations):
        for i, g in enumerate(case.gens):
            c[ig(s, i)] = g.cost * d
            em[ig(s, i)] = g.rate * d
            bounds[ig(s, i)] = (0.0, g.cap)
        c[iu + s] = case.voll * d
        bounds[iu + s] = (0.0, None)
        bounds[iv + s] = (0.0, t.emax)
        if t.mode == "flare":
            c[ifl + s] = t.flare_cost
            em[ifl + s] = t.flare.co2e
            bounds[ifl + s] = (0.0, None)
        if t.mode == "reroute" and t.cargo[s] > 0:
            c[ix + s] = t.reroute_cost * t.cargo[s]
            em[ix + s] = t.reroute_rate * t.cargo[s]
            bounds[ix + s] = (0.0, 1.0)
        if t.spot_volume > 0:
            c[isp + s] = t.spot_cost * t.spot_volume
            bounds[isp + s] = (0.0, t.spot_max)
    if t.efin is not None:
        c[ish] = t.efin_cost
        bounds[ish] = (0.0, None)
    a_eq, b_eq, a_ub, b_ub = [], [], [], []
    for s, d in enumerate(case.durations):
        row = np.zeros(nv)
        for i in range(ng):
            row[ig(s, i)] = 1.0
        row[iu + s] = 1.0
        a_eq.append(row)
        b_eq.append(case.demand[s])
        # v_s − v_{s−1} − cargo(1 − x) − vol·n + Σ hr·g·d + fl = 0
        row = np.zeros(nv)
        row[iv + s] = 1.0
        if s > 0:
            row[iv + s - 1] = -1.0
        row[ix + s] = t.cargo[s]
        row[isp + s] = -t.spot_volume
        row[ifl + s] = 1.0
        for i, g in enumerate(case.gens):
            row[ig(s, i)] = g.tank_hr * d
        a_eq.append(row)
        b_eq.append(t.cargo[s] + (t.eini if s == 0 else 0.0))
        if t.cargo[s] > 0:
            # room: v_{s−1} + cargo(1 − x) ≤ emax
            row = np.zeros(nv)
            if s > 0:
                row[iv + s - 1] = 1.0
            row[ix + s] = -t.cargo[s]
            a_ub.append(row)
            b_ub.append(t.emax - t.cargo[s] - (t.eini if s == 0 else 0.0))
    if t.efin is not None:
        row = np.zeros(nv)
        row[iv + ns - 1] = -1.0
        row[ish] = -1.0
        a_ub.append(row)
        b_ub.append(-t.efin)
    res = linprog(
        c,
        A_ub=np.array(a_ub) if a_ub else None,
        b_ub=np.array(b_ub) if b_ub else None,
        A_eq=np.array(a_eq),
        b_eq=np.array(b_eq),
        bounds=bounds,
        method="highs",
    )
    assert res.status == 0, res.message
    return float(res.fun), float(em @ res.x)


def scipy_lmef(case: Case, stage: int, delta: float = 0.01) -> float:
    """ΔE / ΔMWh of ``delta`` MW more load in ``stage`` [tCO2e/MWh]."""
    _, e0 = _solve(case)
    demand = list(case.demand)
    demand[stage] += delta
    _, e1 = _solve(replace(case, demand=demand))
    return (e1 - e0) / (delta * case.durations[stage])


def scipy_tank_value(case: Case, delta: float = 1.0) -> float:
    """ΔE / Δm³ of ``delta`` m³ more initial LNG [tCO2e/m³_LNG]."""
    _, e0 = _solve(case)
    _, e1 = _solve(replace(case, tank=replace(case.tank, eini=case.tank.eini + delta)))
    return (e1 - e0) / delta


# ── the cases ───────────────────────────────────────────────────────────────


def balanced() -> Case:
    """lng_econ_spot_marginal (no boil-off): spot cargo marginal."""
    return Case(
        "balanced",
        [WEEK] * 3,
        [600.0] * 3,
        [ccgt(), coal(), diesel()],
        Tank(100000, 0, [0, 0, 0], spot_volume=10000, spot_max=5, spot_cost=214),
    )


def coal_marginal() -> Case:
    """lng_econ_surplus_terminal: gas kept for its terminal value."""
    return Case(
        "coal_marginal",
        [WEEK] * 3,
        [300.0, 600.0, 300.0],
        [ccgt(), coal(), diesel(), solar(100)],
        Tank(60000, 50000, [0, 0, 0], efin=50000, efin_cost=214),
    )


def room(mode: str, solar_mw: float, **kw: object) -> Case:
    """lng_econ_room_*: 15 000 m³ must leave the tank in week 1."""
    return Case(
        f"room_{mode}",
        [WEEK] * 3,
        [300.0] * 3,
        [ccgt(), coal(), solar(solar_mw)],
        Tank(40000, 30000, [0, 25000, 0], mode=mode, **kw),  # type: ignore[arg-type]
    )


def reroute_room(reroute_rate: float = 0.0) -> Case:
    """Room case sold at a net-back, with 20 000 m³ kept for the horizon end.

    A net-back sale is taken whenever the gas has no better use, so
    without the end-of-horizon floor the whole cargo would be rerouted
    and the margin would be the gas left in the tank.  With the floor the
    sale is interior (10 040 ≤ rerouted ≤ 19 880 m³) and the extra MWh
    burns gas that would have been rerouted.
    """
    return room(
        "reroute",
        200.0,
        reroute_rate=reroute_rate,
        efin=20000.0,
        efin_cost=214.0,
    )


def ship() -> Case:
    """lng_econ_short_diesel: one cargo saved for the diesel week."""
    return Case(
        "ship",
        [WEEK] * 3,
        [300.0, 600.0, 300.0],
        [ccgt(), coal(), diesel(), solar(100)],
        Tank(50000, 0, [8000, 0, 0]),
    )


# ── hand vs scipy ───────────────────────────────────────────────────────────


def test_factor_defaults() -> None:
    assert E_CCGT == pytest.approx(0.3804)
    assert FLARE.co2e == pytest.approx(FLARE_CO2 + CH4_GWP100 * FLARE_CH4)
    assert FLARE.co2e == pytest.approx(1.47134)
    # 98 % destruction at 96.5 % combustion efficiency = gtopt defaults
    f98 = FlareFactors.from_destruction(0.98, 0.965)
    assert f98.co2 == pytest.approx(FLARE_CO2, abs=1e-3)
    assert f98.ch4 == pytest.approx(FLARE_CH4, abs=1e-4)
    with pytest.raises(ValueError):
        FlareFactors.from_destruction(1.5)
    with pytest.raises(ValueError):
        tank_fed_rate(0.38, 0.3, 0.0, own_use=1.0)
    assert reroute_tank_value(Boundary.NATIONAL) == 0.0
    assert reroute_tank_value(Boundary.GLOBAL) == LNG_COMBUSTION_CO2


def test_balanced_lng_marginal() -> None:
    """Spot LNG marginal: LMEF = the CCGT's own rate; tank value 0."""
    case = balanced()
    for s in range(3):
        assert scipy_lmef(case, s) == pytest.approx(E_CCGT, abs=1e-6)
    assert scipy_tank_value(case) == pytest.approx(0.0, abs=1e-9)
    assert tank_fed_rate(E_CCGT, HR, 0.0) == pytest.approx(E_CCGT)


def test_coal_marginal() -> None:
    """Gas inframarginal (kept for its terminal value): coal sets it."""
    case = coal_marginal()
    assert scipy_lmef(case, 0) == pytest.approx(E_COAL, abs=1e-6)
    assert scipy_lmef(case, 1) == pytest.approx(E_CCGT, abs=1e-6)
    assert scipy_lmef(case, 2) == pytest.approx(E_COAL, abs=1e-6)


def test_hard_take_or_pay_curtails_solar() -> None:
    """Forced burn against curtailed solar: LMEF 0; LNG worth +1.268/m³."""
    case = room("hard", 300.0)
    assert scipy_lmef(case, 0) == pytest.approx(0.0, abs=1e-6)
    lam = scipy_tank_value(case)
    assert lam == pytest.approx(LNG_COMBUSTION_CO2, abs=1e-6)
    assert tank_fed_rate(E_CCGT, HR, lam) == pytest.approx(0.0, abs=1e-6)


def test_flare_negative_marginal_emissions() -> None:
    """Extra load burns gas otherwise flared: 0.3804 − 0.3·1.47134 < 0."""
    case = room("flare", 200.0)
    lmef = scipy_lmef(case, 0)
    hand = tank_fed_rate(E_CCGT, HR, FLARE.co2e)
    assert hand == pytest.approx(-0.06100, abs=1e-5)
    assert lmef == pytest.approx(hand, abs=1e-6)
    assert scipy_tank_value(case) == pytest.approx(FLARE.co2e, abs=1e-6)
    # CO2 only (no methane slip): slightly positive
    assert tank_fed_rate(E_CCGT, HR, FLARE.co2) == pytest.approx(0.0132, abs=1e-4)
    # later weeks: the gas left at the horizon end is burnt, own rate
    assert scipy_lmef(case, 2) == pytest.approx(E_CCGT, abs=1e-6)


def test_flare_low_destruction_sensitivity() -> None:
    """91 % flare destruction (Plant et al. 2022): far more negative."""
    f91 = FlareFactors.from_destruction(0.91)
    case = room("flare", 200.0, flare=f91)
    hand = tank_fed_rate(E_CCGT, HR, f91.co2e)
    assert f91.co2e == pytest.approx(2.2642, abs=1e-3)
    assert hand == pytest.approx(-0.2989, abs=1e-3)
    assert scipy_lmef(case, 0) == pytest.approx(hand, abs=1e-6)


@pytest.mark.parametrize("boundary", list(Boundary))
def test_reroute_boundaries(boundary: Boundary) -> None:
    """Rerouted gas: national +0.3804, global ≈ 0 tCO2/MWh."""
    lam = reroute_tank_value(boundary)
    case = reroute_room(lam)
    hand = tank_fed_rate(E_CCGT, HR, lam)
    assert scipy_lmef(case, 0) == pytest.approx(hand, abs=1e-6)
    expected = E_CCGT if boundary is Boundary.NATIONAL else 0.0
    assert hand == pytest.approx(expected, abs=1e-9)


def test_regas_own_use_adds_per_mwh() -> None:
    """Regas own use α and emissions e_r: + HR/(1 − α)·e_r per MWh."""
    alpha, e_r = 0.015, 0.015 * LNG_COMBUSTION_CO2
    base = tank_fed_rate(E_CCGT, HR, 0.0)
    with_regas = tank_fed_rate(E_CCGT, HR, 0.0, regas_rate=e_r, own_use=alpha)
    assert with_regas - base == pytest.approx(HR / (1 - alpha) * e_r)
    assert with_regas - base == pytest.approx(0.00579, abs=1e-5)


def test_multistage_ship_intertemporal() -> None:
    """Gas saved for the diesel week: margin is intertemporal."""
    case = ship()
    assert scipy_lmef(case, 0) == pytest.approx(E_COAL, abs=1e-6)
    assert scipy_lmef(case, 1) == pytest.approx(E_DIESEL, abs=1e-6)
    assert scipy_lmef(case, 2) == pytest.approx(E_COAL, abs=1e-6)
    # one more m³ displaces diesel in week 2: (0.3804 − 0.75)/0.3
    lam = scipy_tank_value(case)
    assert lam == pytest.approx((E_CCGT - E_DIESEL) / HR, abs=1e-6)
    # burning one MWh of gas now = one MWh of diesel later
    assert tank_fed_rate(E_CCGT, HR, lam) == pytest.approx(E_DIESEL, abs=1e-9)


# ── gtopt binary (tanda 23) ─────────────────────────────────────────────────


def _planning(case: Case) -> dict:
    gens = []
    for i, g in enumerate(case.gens):
        gj: dict = {
            "uid": i + 1,
            "name": g.name,
            "bus": "b1",
            "gcost": g.cost,
            "capacity": g.cap,
        }
        if g.rate and not g.tank_hr:
            gj["emission_rate"] = g.rate
        gens.append(gj)
    t = case.tank
    term: dict = {
        "uid": 1,
        "name": "gnl",
        "emin": 0,
        "emax": t.emax,
        "eini": t.eini,
        "annual_standing_loss": 0,
        "delivery": t.cargo,
        "delivery_mode": "arrival",
        "surplus_mode": t.mode,
        "use_state_variable": True,
        "combustion_co2_factor": LNG_COMBUSTION_CO2,
        "generators": [
            {"generator": g.name, "heat_rate": g.tank_hr}
            for g in case.gens
            if g.tank_hr
        ],
    }
    gas_nodes: list[dict] = []
    if t.mode == "flare":
        # Gas-side flare at the terminal's gas node, per km³ of gas
        # (0.6 km³/m³_LNG); the factors per m³ of LNG are divided by ρ.
        gas_nodes = [{"uid": 1, "name": "gnl_gas"}]
        term |= {
            "gas_node": "gnl_gas",
            "flare_cost": t.flare_cost / REGAS_FACTOR,
            "flare_capacity": 1.0e6,
            "flare_co2_factor": t.flare.co2 / REGAS_FACTOR,
            "flare_ch4_factor": t.flare.ch4 / REGAS_FACTOR,
        }
    if t.mode == "reroute":
        if t.reroute_cost > 0.0:
            raise ValueError("gtopt reroute needs diversion_value >= cost")
        term |= {"diversion_cost": 0.0, "diversion_value": -t.reroute_cost}
    if t.spot_volume:
        term |= {
            "spot_cargo_volume": t.spot_volume,
            "spot_cargo_max": [t.spot_max] * len(case.durations),
            "spot_cost": t.spot_cost,
        }
    if t.efin is not None:
        term |= {"efin": t.efin, "efin_cost": t.efin_cost}
    k = 0
    blocks, stages = [], []
    for s, d in enumerate(case.durations):
        blocks.append({"uid": s + 1, "duration": d})
        stages.append({"uid": s + 1, "first_block": k, "count_block": 1})
        k += 1
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "annual_discount_rate": 0.0,
            "model_options": {
                "use_single_bus": True,
                "demand_fail_cost": case.voll,
                "scale_objective": 1.0,
            },
        },
        "simulation": {
            "block_array": blocks,
            "stage_array": stages,
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "name": case.name,
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [
                {
                    "uid": 1,
                    "name": "d1",
                    "bus": "b1",
                    "lmax": [[v] for v in case.demand],
                    "capacity": max(case.demand) + 1.0,
                }
            ],
            "generator_array": gens,
            **({"gas_node_array": gas_nodes} if gas_nodes else {}),
            "lng_terminal_array": [term],
        },
    }


def _sum_stream(out: Path, rel: str) -> float:
    total = 0.0
    for f in sorted(out.glob(f"{rel}*.csv")):
        df = pd.read_csv(f)
        if "value" in df.columns:
            total += float(df["value"].sum())
        else:
            total += float(
                df[[c for c in df.columns if c.startswith("uid:")]].sum().sum()
            )
    return total


def _synthesised_plants(out: Path) -> set[str]:
    """Tank-fed plants with a ``*_co2_via_lng_*`` source in the output
    planning (an emitting source with no dispatch writes no
    ``emissions_sol`` row, so the output rows cannot tell)."""
    planning = json.loads((out / "planning.json").read_text(encoding="utf-8"))
    system = planning.get("system", {})
    by_uid = {g["uid"]: g["name"] for g in system.get("generator_array", [])}
    names: set[str] = set()
    for src in system.get("emission_source_array", []):
        if "_via_lng_" in str(src.get("name", "")):
            gen = src.get("generator")
            names.add(str(by_uid.get(gen, gen)))
    return names


def _gtopt_emissions(exe: Path, case: Case, work: Path) -> float:
    work.mkdir(parents=True, exist_ok=True)
    js = work / "case.json"
    js.write_text(json.dumps(_planning(case)), encoding="utf-8")
    out = work / "out"
    proc = subprocess.run(  # noqa: S603 - argv list, no shell
        [str(exe), str(js), "-d", str(out)],
        check=False,
        capture_output=True,
        text=True,
    )
    if proc.returncode != 0 and "combustion_co2_factor" in proc.stderr:
        pytest.skip("gtopt binary predates the tank-fed plant emissions")
    assert proc.returncode == 0, proc.stderr[-2000:]
    # The binary knows the field: every tank-fed plant must emit.
    tank_fed = {g.name for g in case.gens if g.tank_hr}
    missing = tank_fed - _synthesised_plants(out)
    assert not missing, f"no tank-fed plant EmissionSource for {sorted(missing)}"
    return _sum_stream(out, "EmissionSource/emissions_sol") + _sum_stream(
        out, "LngTerminal/flare_co2e_sol"
    )


@pytest.mark.parametrize(
    ("make", "stage"),
    [
        (balanced, 0),
        (coal_marginal, 0),
        (lambda: room("hard", 300.0), 0),
        (lambda: room("flare", 200.0), 0),
        (reroute_room, 0),
        (ship, 1),
    ],
)
def test_gtopt_lmef_matches_scipy(make, stage: int, tmp_path: Path) -> None:
    """gtopt cost solve + accounted emissions = the scipy reference."""
    exe = resolve_built_gtopt()
    if exe is None:
        pytest.skip("gtopt binary not available")
    case = make()
    delta = 1.0
    e0 = _gtopt_emissions(exe, case, tmp_path / "base")
    demand = list(case.demand)
    demand[stage] += delta
    e1 = _gtopt_emissions(exe, replace(case, demand=demand), tmp_path / "more")
    lmef = (e1 - e0) / (delta * case.durations[stage])
    assert lmef == pytest.approx(scipy_lmef(case, stage, delta), abs=1e-4)
