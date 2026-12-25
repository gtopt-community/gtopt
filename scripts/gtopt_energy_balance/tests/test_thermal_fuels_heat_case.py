# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The cases/thermal_fuels_heat golden run (HiGHS): merit order, heat pumps
and a closed energy balance.  Reads the committed golden output, so no
solver is needed (the e2e CTest re-solves the case against it)."""

from __future__ import annotations

import importlib.util
import json
from collections import defaultdict
from pathlib import Path
from typing import Any

import pytest

from gtopt_energy_balance import CaseBalance, aggregate
from gtopt_energy_balance.balance import max_statdiff
from gtopt_shared.output_reader import read_stream

CASE_DIR = Path(__file__).resolve().parents[3] / "cases" / "thermal_fuels_heat"
OUT = CASE_DIR / "output"
REGIONS = ("araucania", "los_rios", "aysen")
JULY = 7


@pytest.fixture(name="planning", scope="module")
def _planning() -> dict[str, Any]:
    with (CASE_DIR / "thermal_fuels_heat.json").open(encoding="utf-8") as fh:
        data: dict[str, Any] = json.load(fh)
    return data


def _by_uid_stage(rel: str) -> dict[tuple[int, int], float]:
    """Σ value per (uid, stage) of a stream, in any gtopt output layout."""
    out: dict[tuple[int, int], float] = defaultdict(float)
    table = read_stream(OUT, rel.removesuffix(".csv"))
    assert table is not None, rel
    cols = table.to_pydict()
    for uid, stage, value in zip(cols["uid"], cols["stage"], cols["value"]):
        out[(int(uid), int(stage))] += float(value)
    return out


def _converters(planning: dict[str, Any]) -> list[dict[str, Any]]:
    convs: list[dict[str, Any]] = planning["system"]["carrier_converter_array"]
    return convs


def _heat_out(planning: dict[str, Any]) -> dict[tuple[str, int], float]:
    """Useful heat (MWh_th/h) per (converter name, stage)."""
    inp = _by_uid_stage("CarrierConverter/input_sol.csv")
    out = {}
    for c in _converters(planning):
        for m in range(1, 13):
            eff = c["efficiency"]
            eta = eff if isinstance(eff, (int, float)) else eff[m - 1][0]
            out[(c["name"], m)] = inp[(c["uid"], m)] * eta
    return out


def test_generator_reproduces_case(planning: dict[str, Any]) -> None:
    spec = importlib.util.spec_from_file_location(
        "thermal_make_case", CASE_DIR / "make_case.py"
    )
    assert spec is not None and spec.loader is not None
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    assert json.loads(json.dumps(mod.build(), ensure_ascii=False)) == planning


def test_merit_order_by_fuel_cost(planning: dict[str, Any]) -> None:
    heat = _heat_out(planning)
    dual = _by_uid_stage("ThermalNode/balance_dual.csv")
    # Araucanía, uid 1: the heat price walks the device stack —
    # wood 65.14, pellet 71.87, resistive (50 + 60)/1 = 110 and, in
    # July, the kerosene heater 1050 / 7.884 = 133.18 USD/MWh_th.
    assert dual[(1, 4)] == pytest.approx(65.14, abs=0.01)
    assert dual[(1, 5)] == pytest.approx(71.87, abs=0.01)
    assert dual[(1, 6)] == pytest.approx(110.0, abs=0.01)
    assert dual[(1, JULY)] == pytest.approx(133.18, abs=0.01)
    assert heat[("kerosene_heater_araucania", JULY)] > 0.0
    for m in range(1, 13):
        if m != JULY:
            assert heat[("kerosene_heater_araucania", m)] == pytest.approx(0.0)
    # LPG (the dearest device everywhere) never runs.
    for r in REGIONS:
        for m in range(1, 13):
            assert heat[(f"lpg_heater_{r}", m)] == pytest.approx(0.0, abs=1e-9)
    # Cheap firewood first: the wood stove runs whenever its supply is
    # not exhausted before the pellet stove does.
    for r in REGIONS:
        for m in range(1, 13):
            if heat[(f"pellet_stove_{r}", m)] > 1e-6:
                assert heat[(f"wood_stove_{r}", m)] > 0.0


def test_heat_pumps_raise_winter_electric_demand(planning: dict[str, Any]) -> None:
    inp = _by_uid_stage("CarrierConverter/input_sol.csv")
    elec = [c["uid"] for c in _converters(planning) if c["from_carrier"] == "electric"]
    mw = [sum(inp[(u, m)] for u in elec) for m in range(1, 13)]
    assert mw[JULY - 1] > 20 * mw[0]  # July vs January
    assert mw[JULY - 1] == pytest.approx(69.6, abs=0.1)
    # The Valdivia bus price follows the heat value through the heat
    # pump once the Temuco–Valdivia line binds (50 → 139.6 USD/MWh).
    bus = _by_uid_stage("Bus/balance_dual.csv")
    assert bus[(2, 1)] == pytest.approx(50.0)
    assert bus[(2, JULY)] == pytest.approx(139.6, abs=0.01)


def test_balance_closes(planning: dict[str, Any]) -> None:
    case = CaseBalance(planning, OUT)
    rows = aggregate(case.build(), case.products, case.probability, lambda _: "y")
    assert max_statdiff(rows) < 1e-6
    tot: dict[tuple[str, str, str], float] = defaultdict(float)
    for r in rows:
        if r.scenario == 0:
            tot[(r.flow, r.product, r.sector)] += r.value
    assert tot[("USEFULDIFF", "thermal", "")] == pytest.approx(0.0, abs=0.1)
    assert tot[("USEFUL", "thermal", "RESIDENT")] == pytest.approx(
        tot[("USEFUL_SUPPLY", "thermal", "RESIDENT")], rel=1e-8
    )
    assert tot[("USEFUL", "thermal", "RESIDENT")] == pytest.approx(
        2_274_285.1, rel=1e-6
    )
    assert tot[("TFC", "electric", "RESIDENT")] == pytest.approx(368_138.9, rel=1e-6)
    # the pellet-mill nodes are the pellet product without a mapping file
    # (internal #805 item 7); firewood + pellets = 580 973.8 t
    wood = tot[("TFC", "firewood", "RESIDENT")]
    pellet = tot[("TFC", "pellet", "RESIDENT")]
    assert pellet > 0.0
    assert wood + pellet == pytest.approx(580_973.8, rel=1e-6)
    assert tot[("TFC", "kerosene", "RESIDENT")] == pytest.approx(2_080.6, rel=1e-4)
    # pellet mills are domestic production, not imports
    assert tot[("INDPROD", "firewood", "")] == pytest.approx(wood, rel=1e-6)
    assert tot[("INDPROD", "pellet", "")] == pytest.approx(pellet, rel=1e-6)
    assert tot[("IMPORTS", "firewood", "")] == pytest.approx(0.0)
    assert tot[("IMPORTS", "pellet", "")] == pytest.approx(0.0)
    assert tot[("ELASTIC", "thermal", "RESIDENT")] == pytest.approx(
        -126_630.1, rel=1e-6
    )
