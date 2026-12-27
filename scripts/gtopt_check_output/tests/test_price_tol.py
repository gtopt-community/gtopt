# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Noise, small and negative prices (``_price_tol``)."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_check_output import _checks as ck
from gtopt_check_output._price_tol import MAX_BAND, PriceTol

#: One cell per block: noise, small, negative, positive.
_PRICES = [-1e-7, -0.004, -0.5, 20.0]


def _planning(**options: Any) -> dict:
    return {
        "options": options,
        "simulation": {
            "block_array": [{"uid": i, "duration": 2.0} for i in (1, 2, 3, 4)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 4, "discount_factor": 0.5}
            ],
        },
        "system": {"bus_array": [{"uid": 1, "name": "b1"}]},
    }


def _write(results: Path, prices: list[float], layout: str = "long") -> None:
    part = results / "Bus/balance_dual.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True)
    time = {"scenario": 1, "stage": 1, "block": range(1, len(prices) + 1)}
    data = {"uid:1": prices} if layout == "wide" else {"uid": 1, "value": prices}
    pd.DataFrame({**time, **data}).to_parquet(part / "part.parquet", index=False)


def _rows(**cols: Any) -> pd.DataFrame:
    return pd.DataFrame({"scenario": 1, "stage": 1, "block": 1, **cols}, index=[0])


@pytest.mark.parametrize("layout", ["long", "wide"])
def test_noise_and_small_prices_are_counted_apart(tmp_path: Path, layout: str) -> None:
    _write(tmp_path, _PRICES, layout)
    findings, ind = ck.check_negative_duals(tmp_path, _planning())
    assert findings[0].severity == "WARNING"
    assert "1 bus-block(s) at 1 bus(es); min LMP -0.5 $/MWh" in findings[0].message
    assert ind["neg_cells"] == 1
    small = ind["small_prices"]
    assert small["noise"] == {"cells": 1, "hours": 2.0, "min": -1e-7}
    assert small["small"] == {"cells": 1, "hours": 2.0, "min": -0.004}
    # 1e-9 x 1000 / (2 h x 0.5)
    assert small["band_min"] == small["band_max"] == pytest.approx(1e-6)
    (line,) = [f for f in findings if "not counted as negative" in f.message]
    assert line.severity == "INFO"
    assert "solver noise 1 bus-block(s) (min -1e-07 $/MWh)" in line.message
    assert "small real prices above -0.01 $/MWh 1 bus-block(s)" in line.message
    assert "optimal_eps 1e-09, the default, scale_objective 1000: 1e-06" in line.message


def test_only_small_prices_is_ok_but_printed(tmp_path: Path) -> None:
    _write(tmp_path, [-0.004, 3.0])
    findings, ind = ck.check_negative_duals(tmp_path, _planning())
    assert {f.severity for f in findings} == {"INFO"}
    assert ind["status"] == "OK" and ind["neg_cells"] == 0
    assert any("1 bus-block(s) (min -0.004 $/MWh)" in f.message for f in findings)
    aggregate, _ = ck.check_negative_duals(tmp_path, _planning(), aggregate_only=True)
    assert not any("-0.004" in f.message for f in aggregate)


def test_unknown_tolerance_is_said(tmp_path: Path) -> None:
    _write(tmp_path, [-1e-7, -0.02])
    plan = _planning(solver_options={"param_file": "solver.prm"})
    findings, ind = ck.check_negative_duals(tmp_path, plan)
    assert ind["small_prices"]["noise"]["cells"] == 0
    assert ind["small_prices"]["small"]["cells"] == 1
    assert ind["neg_cells"] == 1
    assert any(
        "noise band not known: optimal_eps set by a solver parameter file" in f.message
        for f in findings
    )


def test_a_loose_tolerance_makes_a_wide_band(tmp_path: Path) -> None:
    """1e-5 x 1000 / 1 = 0.01, and 0.04 for the scenario of weight 1/4."""
    _write(tmp_path, [-0.03])
    plan = _planning(solver_options={"optimal_eps": 1e-5})
    assert ck.check_negative_duals(tmp_path, plan)[1]["neg_cells"] == 1
    plan["simulation"]["scenario_array"] = [
        {"uid": 1, "probability_factor": 0.25},
        {"uid": 2, "probability_factor": 0.75},
    ]
    ind = ck.check_negative_duals(tmp_path, plan)[1]
    assert ind["neg_cells"] == 0
    assert ind["small_prices"]["noise"]["cells"] == 1


def test_fixed_limit_replaces_the_classes(tmp_path: Path) -> None:
    _write(tmp_path, _PRICES)
    findings, ind = ck.check_negative_duals(tmp_path, _planning(), tol=1e-3)
    assert ind["neg_cells"] == 2 and ind["small_prices"] is None
    assert "below -0.001 $/MWh" in findings[0].message


def test_options_and_discount() -> None:
    plan = _planning(
        solver_options={"optimal_eps": 1e-6, "param_file": "x"},
        monolithic_options={"solver_options": {"optimal_eps": 1e-8}},
        model_options={"scale_objective": 1.0},
        annual_discount_rate=0.1,
    )
    plan["simulation"]["stage_array"].append({"uid": 2, "first_block": 4})
    plan["simulation"]["block_array"][0]["duration"] = 8754.0
    tol = PriceTol(plan)
    assert tol.unit == pytest.approx(1e-8)
    plan["options"]["method"] = "sddp"
    tol = PriceTol(plan)
    assert tol.unit == pytest.approx(1e-6)
    # stage 2 starts after 8760 h: one year at 10 %
    band = tol.band(_rows(stage=2, block=2))
    assert band[0] == pytest.approx(1e-6 / 2.0 * 1.1)
    plan["simulation"]["annual_discount_rate"] = 0.0
    assert PriceTol(plan).band(_rows(stage=2, block=2))[0] == pytest.approx(5e-7)


def test_the_band_has_a_ceiling() -> None:
    tol = PriceTol(_planning(solver_options={"optimal_eps": 0.1}))
    assert tol.band(_rows())[0] == MAX_BAND
    prices = tol.clean(pd.DataFrame({"stage": 1, "block": 1, "value": [-0.09, -0.2]}))
    assert prices["value"].tolist() == [0.0, -0.2]
