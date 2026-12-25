# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Marginal emissions (LMEF) and LNG emission value λ of the cells.

The finite difference (scipy) is the reference; the dual rule
(``gtopt_marginal_units``) must reproduce it wherever it is defined.
Anchors at HR 0.3 m³/MWh: spot marginal 0.3804 + 0.3 × 0.00222 (regas
fugitive) tCO2e/MWh, coal 0.95, curtailed solar 0, flare surplus
−0.0610 (98 %) / −0.2989 (91 %), reroute national / global.
"""

from __future__ import annotations

import copy
import math

import pytest
from gtopt_marginal_units.lng import (
    LNG_COMBUSTION_CO2,
    Boundary,
    FlareFactors,
    plant_rate,
    regas_rate_of,
)

from gtopt_lng_econ.__main__ import main
from gtopt_lng_econ.cells import all_cells, cell
from gtopt_lng_econ.lp_ref import solve
from gtopt_lng_econ.marginal import (
    FLARE_91,
    emissions,
    finite_difference,
    lam_reading,
    marginal,
    mismatches,
    readme_lines,
    summary_table,
)

HR = 0.3
REGAS = regas_rate_of()  # 0.00222 tCO2e/m³
E_CCGT = plant_rate(HR) + HR * REGAS  # 0.38107 tCO2e/MWh
FLARE = FlareFactors().co2e
#: Tie cells: flare and boil-off at the same 1.1 USD/m³ (the finite
#: difference picks one of the tied outlets per block).
TIES = {"lng_econ_sddp_flare"}


def _m(name: str):
    return marginal(cell(name).case)


def test_anchor_spot_marginal() -> None:
    m = _m("lng_econ_spot_marginal")
    assert m.lmef["b1"] == pytest.approx([E_CCGT] * 3, abs=1e-6)
    assert E_CCGT == pytest.approx(0.3804 + 0.3 * 0.0022207, abs=1e-4)
    assert m.lam["gnl"] == pytest.approx([0.0] * 3, abs=1e-6)  # replaces spot
    assert m.unit["b1"] == ["ccgt"] * 3


def test_anchor_coal_and_ship() -> None:
    m = _m("lng_econ_short_diesel")
    assert m.lmef["b1"] == pytest.approx([0.95, 0.75, 0.95], abs=1e-6)
    assert m.dual["b1"] == pytest.approx([0.95, 0.75, 0.95], abs=1e-6)
    # one more m³ burnt in the CCGT displaces coal: (0.3804 − 0.95)/0.3
    assert m.lam["gnl"][2] == pytest.approx(
        (plant_rate(HR) - 0.95) / HR + REGAS, abs=1e-6
    )


def test_anchor_hard_curtailed_solar() -> None:
    m = _m("lng_econ_room_hard")
    assert m.lmef["b1"][0] == pytest.approx(0.0, abs=1e-6)
    assert m.unit["b1"][0] == "solar"
    assert m.lam["gnl"][0] == pytest.approx(LNG_COMBUSTION_CO2 + REGAS, abs=1e-6)


def test_anchor_flare_surplus() -> None:
    m = _m("lng_econ_room_flare")
    assert m.lmef["b1"][0] == pytest.approx(-0.0610, abs=1e-4)
    assert m.lmef["b1"][0] == pytest.approx(plant_rate(HR) - HR * FLARE, abs=1e-6)
    assert m.lmef_flare91["b1"][0] == pytest.approx(-0.2989, abs=1e-4)
    assert m.dual["b1"][0] == pytest.approx(m.lmef["b1"][0], abs=1e-6)
    assert m.unit["b1"][0] == "ccgt (up)"  # kink: solar meets the load
    assert m.lam["gnl"][0] == pytest.approx(FLARE + REGAS, abs=1e-6)
    assert FLARE_91.co2e == pytest.approx(2.26423, abs=1e-5)


def test_anchor_reroute_boundaries() -> None:
    m = _m("lng_econ_resale")
    assert m.lmef["b1"] == pytest.approx([E_CCGT] * 3, abs=1e-6)
    # global: the m³ burnt here is not burnt abroad
    assert m.lmef_global["b1"] == pytest.approx(
        [E_CCGT - HR * LNG_COMBUSTION_CO2] * 3, abs=1e-6
    )
    assert m.dual_global["b1"] == pytest.approx(m.lmef_global["b1"], abs=1e-6)
    assert m.lam_global["gnl"] == pytest.approx([LNG_COMBUSTION_CO2] * 3, abs=1e-6)


@pytest.mark.parametrize("c", all_cells(), ids=[c.name for c in all_cells()])
def test_dual_rule_matches_finite_difference(c) -> None:
    m = marginal(c.case)
    if m.status != "optimal":
        return
    tol = 1e-2 if c.name in TIES else 1e-3
    assert not mismatches(m, tol)
    defined = [v for vals in m.dual.values() for v in vals if v is not None]
    assert defined or c.name == "lng_econ_two_terminals"


def test_tie_cell_differs_at_tight_tolerance() -> None:
    assert mismatches(_m("lng_econ_sddp_flare"), 1e-3)


def test_emissions_accounting() -> None:
    case = cell("lng_econ_resale").case
    res = solve(case)
    nat = emissions(case, res)
    glob = emissions(case, res, boundary=Boundary.GLOBAL)
    t = case.terminals[0]
    rerouted = sum(x * d for x, d in zip(res.release[t.name], t.delivery))
    assert glob - nat == pytest.approx(LNG_COMBUSTION_CO2 * rerouted)
    flare_case = cell("lng_econ_room_flare").case
    fres = solve(flare_case)
    flared = sum(f * d for f, d in zip(fres.flare["gnl"], flare_case.durations))
    assert flared > 0
    assert emissions(flare_case, fres, flare=FLARE_91) - emissions(
        flare_case, fres
    ) == pytest.approx((FLARE_91.co2e - FLARE) * flared)


def test_twin_emits_nothing() -> None:
    twin = cell("lng_econ_hydro_twin").variants["reservoir"]
    res = solve(twin)
    assert emissions(twin, res) == pytest.approx(0.0, abs=1e-9)


def test_infeasible_and_readings() -> None:
    m = _m("lng_econ_room_hard_infeasible")
    assert m.status == "infeasible"
    assert not readme_lines(cell("lng_econ_room_hard_infeasible").case, m)
    case = cell("lng_econ_room_flare").case
    assert lam_reading(case, "gnl", FLARE + REGAS).startswith("flared")
    assert lam_reading(case, "gnl", LNG_COMBUSTION_CO2 + REGAS).startswith("burnt")
    assert lam_reading(case, "gnl", LNG_COMBUSTION_CO2).startswith("rerouted")
    assert lam_reading(case, "gnl", 0.0).startswith("replaces")
    assert "coal" in lam_reading(case, "gnl", (plant_rate(HR) - 0.95) / HR + REGAS)
    assert lam_reading(case, "gnl", 0.5).startswith("mixed")
    assert lam_reading(case, "gnl", math.nan) == "n/a"


def test_readme_and_summary() -> None:
    c = cell("lng_econ_room_flare")
    text = "\n".join(readme_lines(c.case, marginal(c.case)))
    assert "LMEF flare 91 %" in text and "-0.0610" in text
    table = summary_table([(c.name, c.case), ("x", cell("lng_econ_loss_hard").case)])
    assert "| lng_econ_room_flare | 0.00 |" in table
    assert "| x | infeasible | | |" in table


def test_cli_marginal(capsys: pytest.CaptureFixture[str]) -> None:
    assert main(["marginal"]) == 0
    assert "lng_econ_spot_marginal" in capsys.readouterr().out
    assert main(["marginal", "--cell", "lng_econ_room_flare"]) == 0
    assert capsys.readouterr().out.rstrip().endswith("OK")
    assert main(["marginal", "--cell", "lng_econ_sddp_flare"]) == 1


def test_probe_inflow_not_written() -> None:
    from gtopt_lng_econ.model import to_planning  # noqa: PLC0415

    case = copy.deepcopy(cell("lng_econ_room_flare").case)
    case.terminals[0].probe_inflow = {0: 1.0}
    assert "probe_inflow" not in str(to_planning(case))
    assert finite_difference(case).status == "optimal"


def test_methods_doc_table_is_current() -> None:
    """docs/methods/lng-economics.md carries the current summary table."""
    from pathlib import Path  # noqa: PLC0415

    doc = Path(__file__).resolve().parents[3] / "docs/methods/lng-economics.md"
    if not doc.exists():
        pytest.skip("not in a checkout")
    table = summary_table([(c.name, c.case) for c in all_cells()])
    assert table in doc.read_text(encoding="utf-8"), (
        "rerun: python -m gtopt_lng_econ marginal (paste into the doc)"
    )
