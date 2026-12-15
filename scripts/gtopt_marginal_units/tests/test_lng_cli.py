# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LNG tank-fed plants in the marginal-emission attribution.

A plant fed from an LNG tank is marginal with its consequential rate
``e_own + hr/(1−α)(e_regas − λ)``, not its own combustion rate: in the
flare cell of the LNG economics matrix (``lng_econ_room_flare`` with
200 MW of solar) one more MWh burns 0.3 m³ that would otherwise be
flared, so the bus emits 0.3804 − 0.3 × 1.47134 = −0.0610 tCO2e/MWh, not
+0.3804 tCO2/MWh.
"""

from __future__ import annotations

import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_canonical_feed import Bus, Cells, Generator, Topology
from gtopt_marginal_units import main as mu
from gtopt_marginal_units._lp_duals import GtoptLpDuals
from gtopt_marginal_units.constants import EXIT_OK
from gtopt_marginal_units.lng import (
    LNG_COMBUSTION_CO2,
    Boundary,
    FlareFactors,
    TankLink,
    UnitCost,
    outlet_tank_value,
    plant_rate,
    tank_fed_rates,
    tank_links_from_planning,
)

HR = 0.3
E_CCGT = plant_rate(HR)  # 0.3804 tCO2/MWh
FLARE_CO2E = FlareFactors().co2e  # 1.47134 tCO2e/m³
UNITS = [
    UnitCost(uid=1, cost=3.0, rate=E_CCGT),  # ccgt (VOM only)
    UnitCost(uid=2, cost=40.0, rate=0.95),  # coal
    UnitCost(uid=3, cost=200.0, rate=0.75),  # diesel
    UnitCost(uid=4, cost=0.0, rate=0.0),  # solar
]


def _planning(mode: str, **term: object) -> dict:
    return {
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}],
            "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": 300}],
            "generator_array": [
                {"uid": 1, "name": "ccgt", "bus": "b1", "gcost": 3},
                {"uid": 2, "name": "coal", "bus": "b1", "gcost": 40},
                {"uid": 4, "name": "solar", "bus": "b1", "gcost": 0},
            ],
            "lng_terminal_array": [
                {
                    "uid": 7,
                    "name": "gnl",
                    "surplus_mode": mode,
                    "generators": [{"generator": "ccgt", "heat_rate": HR}],
                    **term,
                }
            ],
        }
    }


def _one_link(planning: dict) -> TankLink:
    links = tank_links_from_planning(planning)
    assert len(links) == 1
    return links[0]


# ── links and the outlet rule ───────────────────────────────────────────────


def test_tank_links_from_planning() -> None:
    link = _one_link(_planning("flare", spot_cost=214.0, efin_cost=[200.0]))
    assert (link.gen_uid, link.terminal_uid, link.heat_rate) == (1, 7, HR)
    assert link.flare_cost == pytest.approx(1.1)
    assert link.reroute_cost is None
    assert link.purchase_costs == (214.0, 200.0)
    assert link.combustion == LNG_COMBUSTION_CO2
    rr = _one_link(_planning("reroute", diversion_cost=5.0, diversion_value=1.0))
    assert rr.flare_cost is None
    assert rr.reroute_cost == pytest.approx(4.0)
    # legacy (mode unset): outlets from the data; zero heat rate skipped
    p = _planning("flare")
    term = p["system"]["lng_terminal_array"][0]
    del term["surplus_mode"]
    term["spillway_cost"] = 2.0
    term["generators"].append({"generator": "uid:2", "heat_rate": 0.0})
    term["generators"].append({"generator": "nobody", "heat_rate": 0.2})
    legacy = _one_link(p)
    assert legacy.flare_cost == pytest.approx(2.0)
    assert not tank_links_from_planning({"system": {}})


@pytest.mark.parametrize(
    ("mode", "value", "boundary", "lam"),
    [
        ("flare", -1.1, Boundary.NATIONAL, FLARE_CO2E),  # flared
        ("reroute", -3.21, Boundary.NATIONAL, 0.0),  # leaves the country
        ("reroute", -3.21, Boundary.GLOBAL, LNG_COMBUSTION_CO2),
        ("hard", -10.0, Boundary.NATIONAL, LNG_COMBUSTION_CO2),  # vs solar
        ("hard", (200.0 - 3.0) / HR, Boundary.NATIONAL, (E_CCGT - 0.75) / HR),
        ("hard", 214.0, Boundary.NATIONAL, 0.0),  # replaces a spot cargo
    ],
)
def test_outlet_tank_value(
    mode: str, value: float, boundary: Boundary, lam: float
) -> None:
    link = _one_link(_planning(mode, spot_cost=214.0))
    got = outlet_tank_value(link, value, UNITS, E_CCGT, boundary=boundary)
    assert got == pytest.approx(lam)


def test_outlet_tank_value_unmatched() -> None:
    link = _one_link(_planning("hard"))
    assert outlet_tank_value(link, 77.7, UNITS, E_CCGT) is None
    orphan = TankLink(gen_uid=99, terminal_uid=7, heat_rate=HR)
    assert outlet_tank_value(orphan, 5.0, UNITS, E_CCGT) is None


def test_tank_fed_rates_per_cell() -> None:
    link = _one_link(_planning("flare"))
    rates = tank_fed_rates(
        [link],
        {(1, 1, 1): {7: FLARE_CO2E}, (1, 2, 2): {8: 0.0}},
        {},
        own_use=0.015,
        regas_rate=0.019,
    )
    assert set(rates) == {(1, 1, 1)}
    expected = E_CCGT + HR / 0.985 * (0.019 - FLARE_CO2E)
    assert rates[(1, 1, 1)][1] == pytest.approx(expected)


# ── CLI: the flare cell ─────────────────────────────────────────────────────

_KEY = {
    "scenario": [1],
    "stage": [1],
    "block": [1],
    "date_utc": [None],
    "hour": [None],
    "data_source": ["simulated"],
}


def _frame(uid_col: str, val_col: str, values: dict[int, float]) -> pd.DataFrame:
    n = len(values)
    return pd.DataFrame(
        {
            **{k: v * n for k, v in _KEY.items()},
            uid_col: list(values),
            val_col: list(values.values()),
        }
    )


def _flare_cell() -> tuple[Topology, Cells]:
    """Week 1 of the flare cell: solar 200 MW, CCGT 100 MW marginal."""

    def gen(uid: int, name: str, mc: float, rate: float, kind: str) -> Generator:
        return Generator(
            uid=uid,
            name=name,
            bus_uid=1,
            pmin=0.0,
            pmax=400.0 if name == "ccgt" else 300.0 if name == "coal" else 200.0,
            declared_MC=mc,
            kind=kind,
            emission_rate=rate,
        )

    topo = Topology(
        buses=[Bus(uid=1, name="b1")],
        generators=[
            gen(1, "ccgt", 3.0, E_CCGT, "thermal"),
            gen(2, "coal", 40.0, 0.95, "thermal"),
            gen(4, "solar", 0.0, 0.0, "profile"),
        ],
        lines=[],
    )
    cells = Cells(
        dispatch=_frame("gen_uid", "dispatch", {1: 100.0, 2: 0.0, 4: 200.0}),
        lmp=_frame("bus_uid", "lmp", {1: 3.0}),
        load=_frame("bus_uid", "load", {1: 300.0}),
    )
    return topo, cells


def _write_inputs(tmp_path: Path, tank_value: float) -> tuple[Path, Path]:
    planning = tmp_path / "case.json"
    planning.write_text(json.dumps(_planning("flare")), encoding="utf-8")
    output = tmp_path / "output"
    (output / "LngTerminal").mkdir(parents=True)
    pd.DataFrame(
        {"scenario": [1], "stage": [1], "block": [1], "uid": [7], "value": [tank_value]}
    ).to_parquet(output / "LngTerminal" / "energy_dual.parquet", index=False)
    return planning, output


def _run_cli(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, *extra: str
) -> pd.DataFrame:
    topo, cells = _flare_cell()
    monkeypatch.setattr(
        mu, "read_gtopt", lambda *_a, **_k: (topo, cells, GtoptLpDuals.empty())
    )
    monkeypatch.setattr(mu, "check_write_out_flags", lambda *_a, **_k: None)
    planning, output = _write_inputs(tmp_path, -1.1)
    dest = tmp_path / "mu"
    code = mu.cli(
        [
            "--input-kind",
            "gtopt-dir",
            "--mode",
            "simulated",
            "--planning",
            str(planning),
            "--output",
            str(output),
            "--out",
            str(dest),
            "-q",
            *extra,
        ]
    )
    assert code == EXIT_OK
    return pd.read_parquet(dest / "bus_emission_intensity_recipe.parquet")


def test_cli_flare_cell_negative_marginal_emissions(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Cost-run tank value −1.1 USD/m³ = −flare cost → λ = flare CO2e."""
    em = _run_cli(tmp_path, monkeypatch)
    row = em.iloc[0]
    expected = E_CCGT - HR * FLARE_CO2E  # −0.0610 tCO2e/MWh
    assert expected == pytest.approx(-0.0610, abs=1e-4)
    assert row["recomputed_emission_intensity"] == pytest.approx(expected)
    assert row["effective_emission_intensity_t_per_mwh"] == pytest.approx(expected)
    assert row["consequential_co2eq_t_per_mwh"] == pytest.approx(expected)


def test_cli_flare_cell_regas_terms(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    em = _run_cli(
        tmp_path,
        monkeypatch,
        "--lng-regas-own-use",
        "0.015",
        "--lng-regas-rate",
        "0.019",
    )
    expected = E_CCGT + HR / 0.985 * (0.019 - FLARE_CO2E)
    assert em.iloc[0]["effective_emission_intensity_t_per_mwh"] == pytest.approx(
        expected
    )


def test_cli_emissions_run_lambda(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """--lng-emission-value: λ = −emission_value_dual of an emissions run."""
    em_dir = tmp_path / "em_dual" / "LngTerminal"
    em_dir.mkdir(parents=True)
    pd.DataFrame(
        {
            "scenario": [1],
            "stage": [1],
            "block": [1],
            "uid": [7],
            "value": [-LNG_COMBUSTION_CO2],
        }
    ).to_parquet(em_dir / "emission_value_dual.parquet", index=False)
    em = _run_cli(
        tmp_path, monkeypatch, "--lng-emission-value", str(tmp_path / "em_dual")
    )
    # λ = +1.268 (the emissions run burns the extra m³ against solar): 0
    assert em.iloc[0]["recomputed_emission_intensity"] == pytest.approx(0.0, abs=1e-12)


def test_cli_no_tank_value_keeps_own_rate(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, caplog: pytest.LogCaptureFixture
) -> None:
    em = _run_cli(tmp_path, monkeypatch, "--lng-emission-value", str(tmp_path / "x"))
    assert em.iloc[0]["recomputed_emission_intensity"] == pytest.approx(E_CCGT)


def test_cli_unmatched_tank_value_keeps_own_rate(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    topo, cells = _flare_cell()
    monkeypatch.setattr(
        mu, "read_gtopt", lambda *_a, **_k: (topo, cells, GtoptLpDuals.empty())
    )
    monkeypatch.setattr(mu, "check_write_out_flags", lambda *_a, **_k: None)
    planning, output = _write_inputs(tmp_path, 77.7)
    dest = tmp_path / "mu"
    assert (
        mu.cli(
            [
                "--input-kind",
                "gtopt-dir",
                "--mode",
                "simulated",
                "--planning",
                str(planning),
                "--output",
                str(output),
                "--out",
                str(dest),
                "-q",
            ]
        )
        == EXIT_OK
    )
    em = pd.read_parquet(dest / "bus_emission_intensity_recipe.parquet")
    assert em.iloc[0]["recomputed_emission_intensity"] == pytest.approx(E_CCGT)


def test_lng_rates_of_cell_helpers() -> None:
    assert mu._lng_rates_of_cell(None, (1, 1, 1)) is None  # pylint: disable=protected-access
    rates = {(1, 1, 1): {1: 0.5}}
    assert mu._lng_rates_of_cell(rates, ("1", 1, 1)) == {1: 0.5}  # pylint: disable=protected-access
    assert mu._lng_rates_of_cell(rates, ("x", 1, 1)) is None  # pylint: disable=protected-access
