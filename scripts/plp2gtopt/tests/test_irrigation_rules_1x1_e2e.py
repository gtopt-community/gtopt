# -*- coding: utf-8 -*-

"""End-to-end: each rule of the irrigation agreements in a very small case.

``plp_min_irrigation`` cut to one hydrology, one aperture and three to six
monthly stages, from the month where the rule acts.  Every test solves the
case with the rule on and off, or checks it against the data.
"""

from __future__ import annotations

import re
from collections.abc import Callable
from pathlib import Path

import pandas as pd
import pytest

from plp2gtopt.tests.test_irrigation_e2e import (  # pylint: disable=unused-import
    _TOL,
    _convert,
    _gtopt_fixture,  # noqa: F401
    _Results,
    _solve,
)
from plp2gtopt.tests.test_irrigation_offtake_requirement_e2e import _dry

pytestmark = pytest.mark.integration

#: Extraordinary reserve of Laguna del Maule [hm3] (1947 art. 6).
_RESERVE = 129.0
_IRRIGATION = ("maule_gasto_normal_riego", "maule_gasto_ordinario_riego")
#: First-year row -> row of the other years: 1947 table [%] and Res. 105 [m3/s].
_FIRST_YEAR = (
    ("40 20 0 0 0 30 70 80 70 65 63 47", "40 20 0 0 0 30 70 90 100 100 80 40"),
    (
        "80 40 40 40 40 60 140 160 140 130 110 80",
        "80 40 40 40 40 60 140 180 200 200 180 120",
    ),
)
_LAJA_ORDER = ("1o_reg", "2o_reg", "saltos")

Solve = Callable[..., _Results]


def _patch(
    first: int, lakes: dict[str, float], manual_year: bool = True
) -> Callable[[Path], None]:
    """Third of the inflow, stages from hydro month ``first``, start volumes [hm3].

    ``manual_year = False`` drops the first-year curves of the data, where the
    1947 table and the Res. 105 curve are the same.
    """
    dry = _dry(first)

    def patch(src: Path) -> None:
        dry(src)
        path = src / "plpcnfce.dat"
        text = path.read_text("latin-1")
        for name, volume in lakes.items():
            head, tail = text.split(f"'{name}'", 1)
            # Afluen, Inicial: the 6th and 7th numbers of the volume line
            tail, count = re.subn(
                r"((?:\s+[\d.]+){2}\s+\d+\s+\d+\s+\d+\s+[\d.]+\s+[\d.]+\s+)[\d.]+",
                lambda m, v=volume: f"{m[1]}{v / 1000.0:.7f}",
                tail,
                count=1,
            )
            assert count == 1, name
            text = head + f"'{name}'" + tail
        path.write_text(text, "latin-1")
        if not manual_year:
            path = src / "plpmaulen.dat"
            text = path.read_text("latin-1")
            for manual, normal in _FIRST_YEAR:
                assert text.count(manual) == 1
                text = text.replace(manual, normal)
            path.write_text(text, "latin-1")

    return patch


@pytest.fixture(scope="module", name="solve_1x1")
def _solve_1x1_fixture(gtopt, tmp_path_factory) -> Solve:
    done: dict[tuple, _Results] = {}

    def solve(
        first: int,
        stages: int,
        lakes: dict[str, float],
        *options: str,
        manual_year: bool = True,
    ) -> _Results:
        key = (first, stages, tuple(sorted(lakes.items())), options, manual_year)
        if key not in done:
            extra = [
                *("-y", "1", "-a", "1", "--last-stage", str(stages)),
                *("--maule-savings-agreement", "off"),
                *("--irrigation-sign-form", "balance_cost"),
            ]
            for option in options:
                extra += ["--irrigation-option", option]
            case = _convert(
                tmp_path_factory.mktemp("irr_1x1"),
                "both",
                method="sddp",
                patch=_patch(first, lakes, manual_year),
                extra=tuple(extra),
            )
            done[key] = _solve(gtopt, case)
        return done[key]

    return solve


def _flow(run: _Results, name: str) -> pd.Series:
    """Mean flow [m3/s] of a right by stage (one hydrology)."""
    return run.flow_right(name).droplevel("scenario")


def _volume(run: _Results, name: str) -> pd.Series:
    """Final volume [hm3] of a lake by stage (one hydrology)."""
    return run.reservoir_efin(name).droplevel("scenario")


def _curve(run: _Results) -> pd.Series:
    """Res. 105 curve [m3/s] by stage."""
    right = next(
        fr
        for fr in run.system["flow_right_array"]
        if fr["name"] == "maule_resolucion_105"
    )
    return pd.Series([row[0] for row in right["fmax"][: len(run.stages)]], run.stages)


def _hours(run: _Results) -> pd.Series:
    path = run.case.parent / "plp" / "plpeta.dat"
    found = re.findall(r"^\s+\d{3}\s+\d{3}\s+\d{3}\s+F\s+(\d+)", path.read_text(), re.M)
    return pd.Series([float(h) for h in found[: len(run.stages)]], run.stages)


def test_full_lake_delivers_the_whole_right(solve_1x1):
    """Water above the reserve and right left: the delivery is the curve."""
    run = solve_1x1(11, 3, {"LMAULE": 900.0})
    delivered = _flow(run, "maule_resolucion_105")
    curve = _curve(run)
    assert list(curve[:2]) == [110.0, 80.0]
    assert list(delivered[:2]) == pytest.approx(list(curve[:2]), abs=_TOL)


def test_lake_covers_the_res105_curve(solve_1x1):
    """March: the curve asks 120 m3/s and the 1947 table only 80."""
    case = (12, 1, {"LMAULE": 900.0})
    covered = solve_1x1(*case, manual_year=False)
    table = solve_1x1(*case, "maule_lake_supply=convenio_1947", manual_year=False)
    assert list(_curve(covered)) == [120.0]
    got = [_flow(run, "maule_res105_exigible").iloc[0] for run in (covered, table)]
    assert got[0] == pytest.approx(120.0, abs=_TOL)
    assert got[1] < got[0] - 10.0


@pytest.mark.parametrize("first", [7, 11, 12])
def test_lake_above_twice_its_inflow_is_feasible(solve_1x1, first):
    """The outlet has no capacity in the data: the inflow must not bound it."""
    run = solve_1x1(first, 3, {"LMAULE": 400.0})
    release = sum(_flow(run, name) for name in _IRRIGATION)
    assert release.max() > 30.0  # twice the peak inflow of this case


@pytest.mark.parametrize("model", ["agreement", "plp"])
def test_optimal_in_both_models(solve_1x1, model):
    offtake = "available" if model == "agreement" else "priced"
    run = solve_1x1(7, 3, {"LMAULE": 400.0}, f"offtake_requirement={offtake}")
    status = pd.read_csv(run.root / "solution.csv")
    assert (status["status_name"] == "optimal").all(), status
    required = _flow(run, "maule_res105_exigible")
    assert (required > 1.0).all() if model == "agreement" else (required == 0.0).all()


def test_extraordinary_reserve_is_not_used(solve_1x1):
    """The lake stops at 129 hm3 and the delivery falls with it."""
    run = solve_1x1(7, 3, {"LMAULE": 400.0})
    volume = _volume(run, "LMAULE")
    assert volume.min() == pytest.approx(_RESERVE, abs=0.1)
    delivered = _flow(run, "maule_resolucion_105")
    assert (delivered < _curve(run) - 1.0).all()


def test_ordinary_reserve_is_shared_80_20(solve_1x1):
    """Between 129 and 581 hm3 the electric use never passes 20 %."""
    run = solve_1x1(7, 3, {"LMAULE": 400.0})
    irrigation = _flow(run, "maule_gasto_ordinario_riego")
    electric = _flow(run, "maule_gasto_ordinario_elec")
    hours = _hours(run)
    used = (electric * hours).cumsum()
    total = ((electric + irrigation) * hours).cumsum()
    assert irrigation.max() > 1.0
    assert (used <= 0.2 * total + 1.0).all()
    assert _flow(run, "maule_gasto_normal_riego").max() == pytest.approx(0.0, abs=_TOL)


def test_no_irrigation_release_in_winter(solve_1x1):
    """June to August: the river alone serves the Res. 105 flow."""
    run = solve_1x1(3, 3, {"LMAULE": 900.0})
    for name in _IRRIGATION:
        assert _flow(run, name).max() == pytest.approx(0.0, abs=_TOL), name
    delivered = _flow(run, "maule_resolucion_105")
    assert (delivered > 1.0).all()
    assert (delivered < _curve(run) - 1.0).all()


def test_season_right_is_a_limit(solve_1x1):
    """A lake at 1400 hm3 still stops at the 800 hm3 of the season."""
    run = solve_1x1(10, 3, {"LMAULE": 1400.0})
    release = sum(_flow(run, name) for name in _IRRIGATION)
    used = 133.406 + (release * _hours(run) * 0.0036).sum()
    assert used == pytest.approx(800.0, abs=0.5)
    delivered = _flow(run, "maule_resolucion_105")
    assert delivered.iloc[2] < _curve(run).iloc[2] - 1.0
    assert _volume(run, "LMAULE").min() > 581.0


def test_la_invernada_does_not_store_in_a_deficit(solve_1x1):
    """1947 art. 8: its volume never rises while the irrigation is short."""
    run = solve_1x1(7, 3, {"LMAULE": 200.0, "CIPRESES": 150.0})
    volume = [150.0, *_volume(run, "CIPRESES")]
    assert (_flow(run, "maule_resolucion_105") < _curve(run) - 1.0).all()
    assert all(b <= a + 0.1 for a, b in zip(volume, volume[1:]))


def test_price_of_the_undelivered_flow_moves_water(solve_1x1):
    """The hard rows stay; the price adds deliveries they do not ask for."""
    lakes = {"LMAULE": 200.0, "CIPRESES": 100.0}
    free = solve_1x1(4, 6, lakes)
    priced = solve_1x1(4, 6, lakes, "maule_undelivered=data")
    hours = _hours(free)
    for run in (free, priced):
        delivered = _flow(run, "maule_resolucion_105")
        required = _flow(run, "maule_res105_exigible")
        assert (delivered >= required - _TOL).all()
    volume = [
        (_flow(run, "maule_resolucion_105") * hours * 0.0036).sum()
        for run in (free, priced)
    ]
    assert volume[1] > volume[0] + 10.0


def test_reserve_keeps_water_in_la_invernada_without_a_price(solve_1x1):
    """The hard form of the same: from hydro month 4 (July) to December."""
    lakes = {"LMAULE": 200.0, "CIPRESES": 100.0}
    free = solve_1x1(4, 6, lakes)
    kept = solve_1x1(4, 6, lakes, "maule_undelivered=reserve")
    right = next(
        fr
        for fr in kept.system["flow_right_array"]
        if fr["name"] == "maule_resolucion_105"
    )
    assert right["fcost"] == pytest.approx(0.0036) and "uvalue" not in right
    hours = _hours(kept)
    delivered = _flow(kept, "maule_resolucion_105")
    assert (delivered >= _flow(kept, "maule_res105_exigible") - _TOL).all()
    # Kept from July to September, delivered in October, when it runs out.
    more = _volume(kept, "CIPRESES") - _volume(free, "CIPRESES")
    assert (more.iloc[:3] > 10.0).all()
    extra = (delivered - _flow(free, "maule_resolucion_105")) * hours * 0.0036
    assert extra.iloc[3] > 10.0


def test_the_tiebreak_never_delivers_less(solve_1x1):
    """1 USD/hm3 against no cost at all: only ties change."""
    lakes = {"LMAULE": 900.0, "CIPRESES": 100.0}
    free = solve_1x1(8, 3, lakes, "maule_undelivered_price_usd_hm3=0")
    tie = solve_1x1(8, 3, lakes)
    volume = [
        (_flow(run, "maule_resolucion_105") * _hours(run) * 0.0036).sum()
        for run in (free, tie)
    ]
    assert volume[1] >= volume[0] - 0.1


def test_a_high_lake_needs_no_reserve(solve_1x1):
    """Laguna del Maule gives the irrigation: La Invernada stays free."""
    lakes = {"LMAULE": 1400.0, "CIPRESES": 100.0}
    free = solve_1x1(12, 2, lakes)
    kept = solve_1x1(12, 2, lakes, "maule_undelivered=reserve")
    reserve = pd.read_parquet(
        kept.root / "OperationTable" / "v_reserva_sol.parquet"
    ).value
    assert len(reserve) and (reserve == 0.0).all()
    right = "maule_resolucion_105"
    assert _flow(kept, right).tolist() == pytest.approx(
        _flow(free, right).tolist(), abs=0.5
    )


def test_laja_second_irrigators_need_a_high_lake(solve_1x1):
    """The delivery follows the volume of the lake at the start of the season."""
    high = solve_1x1(9, 3, {"ELTORO": 2500.0})
    low = solve_1x1(9, 3, {"ELTORO": 20.0})

    def total(run: _Results, share: str) -> float:
        names = [
            fr["name"]
            for fr in run.system["flow_right_array"]
            if fr["name"].endswith(f"_{share}")
        ]
        assert names, share
        return sum(_flow(run, name).sum() for name in names)

    first, second = _LAJA_ORDER[:2]
    assert total(high, second) > 1.0
    assert total(low, second) < total(high, second) - 1.0
    assert total(low, first) <= total(high, first) + _TOL
