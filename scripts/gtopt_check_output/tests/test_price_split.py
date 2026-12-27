# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Negative prices by binding row (``_price_split``).

The network is a triangle of equal lines: 10 USD/MWh at b1, 100 at b3,
and the line b2 -> b3 at its limit.  One more MW at b2 needs 2 MW more at
b1 and 1 MW less at b3, so the price of b2 is ``2 x 10 - 100 = -80`` and
the dual of the limit is ``-270``.
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_check_output import _price_split as ps
from gtopt_check_output import _sealed
from gtopt_check_output import main as co_main

_PRICES = {1: 10.0, 2: -80.0, 3: 100.0}
_FLOWS = {1: 50.0, 2: 50.0, 3: 100.0}
_LOAD = {1: 90.0, 2: 1.0, 3: 200.0}


def _line(uid: int, bus_a: str, bus_b: str, **more: Any) -> dict:
    name = f"{bus_a}->{bus_b}"
    return {"uid": uid, "name": name, "bus_a": bus_a, "bus_b": bus_b, **more}


def _planning(**system: Any) -> dict:
    return {
        "options": {"model_options": {"use_kirchhoff": True}},
        "simulation": {"block_array": [{"uid": 1, "duration": 2.0}]},
        "system": {
            "bus_array": [{"uid": i, "name": f"b{i}"} for i in range(1, 6)],
            "generator_array": [
                {"uid": 1, "name": "g1", "bus": "b1"},
                {"uid": 2, "name": "g2", "bus": "b2"},
                {"uid": 9, "name": "nowhere"},
            ],
            "demand_array": [
                *({"uid": i, "name": f"d{i}", "bus": f"b{i}"} for i in (1, 2, 3)),
                {"uid": 9, "name": "nowhere"},
            ],
            "line_array": [
                _line(1, "b1", "b2", reactance=1.0),
                _line(2, "b2", "b3", reactance=1.0),
                _line(3, "b1", "b3", reactance=1.0),
            ],
            **system,
        },
    }


def _write(results: Path, stem: str, values: dict[int, float]) -> None:
    part = results / f"{stem}.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame = pd.DataFrame({"uid": list(values), "value": list(values.values())})
    frame.insert(0, "block", 1)
    frame.insert(0, "stage", 1)
    frame.insert(0, "scenario", 1)
    frame.to_parquet(part / "part.parquet", index=False)


def _results(
    tmp_path: Path, duals: dict[str, dict[int, float]], **more: dict[int, float]
) -> Path:
    res = tmp_path / "res"
    _write(res, "Bus/balance_dual", more.get("prices", _PRICES))
    _write(res, "Line/flow_sol", more.get("flows", _FLOWS))
    _write(res, "Demand/load_sol", {**_LOAD, 9: 1.0})
    _write(res, "Generator/generation_sol", {1: 150.0, 2: 3.0, 9: 1.0})
    for stem, values in duals.items():
        _write(res, stem, values)
    return res


def _cause(split: dict) -> tuple[str, str]:
    assert split["status"] == "OK"
    (cause,) = split["causes"]
    return cause["kind"], cause["element"]


def test_line_at_its_limit(tmp_path: Path) -> None:
    res = _results(tmp_path, {"Line/flow_cost": {1: 0.0, 2: -270.0, 77: -5.0}})
    split = ps.compute_price_split(res, _planning())
    assert _cause(split) == (ps.KIND_LINE, "b2->b3")
    cause = split["causes"][0]
    assert cause["bus_hours"] == 2.0
    assert cause["mwh"] == pytest.approx(6.0)
    assert cause["usd"] == pytest.approx(480.0)
    assert cause["min_at"] == {"bus": "b2", "scenario": 1, "stage": 1, "block": 1}
    assert split["residual"]["max"] == pytest.approx(0.0, abs=1e-9)
    lines = ps.format_split_lines(split)
    assert lines[0] == (
        "negative price cause: line limit b2->b3: 2.0 bus-hours, 6 MWh produced at "
        "these prices (-480 USD), min -80 USD/MWh at b2 s1/t1/b1 -> open or "
        "reinforce the line, or review its limit"
    )
    assert "residual p50" in lines[1] and "unexplained above 0.1 USD/MWh" in lines[1]


@pytest.mark.parametrize(
    ("expression", "dual"),
    [
        ('line("b2->b3").flow <= 50', -270.0),
        ("2 * line('b2->b3').flow - 1 * generator('g1').generation <= 0", -135.0),
        ("50 >= line('2').flow", 270.0),
        ("- line('b2->b3').flow + 0.5*line('nope').flow >= -50", 270.0),
    ],
)
def test_user_constraint_on_a_flow(
    tmp_path: Path, expression: str, dual: float
) -> None:
    res = _results(tmp_path, {"UserConstraint/constraint_dual": {5: dual, 6: 3.0}})
    rows = [
        {"uid": 5, "name": "corridor", "expression": expression},
        {"uid": 6, "name": "other", "expression": "generator('g1').generation <= 1"},
    ]
    split = ps.compute_price_split(res, _planning(user_constraint_array=rows))
    assert _cause(split) == (ps.KIND_USER, "corridor")
    assert split["residual"]["max"] == pytest.approx(0.0, abs=1e-9)


@pytest.mark.parametrize(
    ("row", "dual"),
    [
        ({"lines": ["b2->b3"], "max_flow": 50}, -270.0),
        ({"lines": [2, "nope"], "coefficients": [-0.5, 1.0], "min_flow": -25}, 540.0),
        ({"lines": ["b2->b3"], "max_flow": 10, "penalty": 270.0}, -270.0),
    ],
)
def test_flowgate(tmp_path: Path, row: dict, dual: float) -> None:
    """The same limit as a flowgate gives the same split as a user
    constraint; the uids of the two classes do not mix."""
    duals = {
        "Flowgate/flow_dual": {5: dual, 6: 0.0},
        "UserConstraint/constraint_dual": {5: 0.0},
    }
    plan = _planning(
        flowgate_array=[
            {"uid": 5, "name": "gate", **row},
            {"uid": 6, "name": "empty", "lines": []},
        ],
        user_constraint_array=[
            {"uid": 5, "name": "corridor", "expression": "line('b1->b2').flow <= 9"}
        ],
    )
    split = ps.compute_price_split(_results(tmp_path, duals), plan)
    assert _cause(split) == (ps.KIND_FLOWGATE, "gate")
    assert split["residual"]["max"] == pytest.approx(0.0, abs=1e-9)
    assert "reinforce its lines" in ps.format_split_lines(split)[0]


@pytest.mark.parametrize("written", [True, False])
def test_overload_penalty(tmp_path: Path, written: bool) -> None:
    """The reduced cost of an overload is 0: a sparse output drops it."""
    duals = {"Line/overloadp_cost": {2: 0.0} if written else {3: 270.0}}
    duals["Line/overloadp_sol"] = {2: 7.0}
    plan = _planning()
    plan["system"]["line_array"][1]["overload_penalty"] = 270.0
    plan["system"]["line_array"][2]["overload_penalty"] = 270.0
    split = ps.compute_price_split(_results(tmp_path, duals), plan)
    assert _cause(split) == (ps.KIND_OVERLOAD, "b2->b3")


def test_dual_of_a_limit_row(tmp_path: Path) -> None:
    res = _results(tmp_path, {"Line/thermalp_dual": {2: 270.0}})
    assert _cause(ps.compute_price_split(res, _planning()))[0] == ps.KIND_LINE


def test_a_price_the_duals_do_not_give_is_unexplained(tmp_path: Path) -> None:
    res = _results(tmp_path, {"Line/flow_cost": {2: -120.0}})
    split = ps.compute_price_split(res, _planning())
    assert _cause(split) == (ps.KIND_UNEXPLAINED, "")
    assert split["residual"]["max"] > 1.0
    assert "unexplained: 2.0 bus-hours" in ps.format_split_lines(split)[0]
    # no binding row at all
    split = ps.compute_price_split(_results(tmp_path / "b", {}), _planning())
    assert _cause(split) == (ps.KIND_UNEXPLAINED, "")


def test_surplus_of_energy(tmp_path: Path) -> None:
    prices = {1: -5.0, 2: -5.0, 3: -5.0}
    res = _results(tmp_path, {}, prices=prices)
    split = ps.compute_price_split(res, _planning())
    assert _cause(split) == (ps.KIND_ENERGY, "system")
    single = _planning()
    single["options"]["model_options"]["use_single_bus"] = True
    assert _cause(ps.compute_price_split(res, single)) == (ps.KIND_ENERGY, "system")


@pytest.mark.parametrize(
    ("guard", "prices", "kind"),
    [
        (0.0, {1: -4.0, 2: -6.0}, (ps.KIND_ENERGY, "system")),
        (5.0, {1: -1.0, 2: 1.0}, (ps.KIND_LOSSES, "all lines")),
    ],
)
def test_marginal_losses(
    tmp_path: Path, guard: float, prices: dict[int, float], kind: tuple[str, str]
) -> None:
    """2 MW over ``0.1 f^2`` lose 0.4 MW per MW, half at each end, so
    ``p2 - p1 = 0.4 ((p1 + p2) / 2 + guard)``."""
    lines = [_line(1, "b1", "b2", reactance=1.0, resistance=0.1)]
    plan = _planning(line_array=lines)
    plan["options"]["model_options"]["loss_thermal_cost"] = guard
    res = _results(tmp_path, {}, prices=prices, flows={1: 2.0})
    _write(res, "Demand/load_sol", {1: 1.0, 2: 99.0})
    split = ps.compute_price_split(res, plan)
    causes = {(c["kind"], c["element"]) for c in split["causes"]}
    assert causes == {kind}
    assert split["residual"]["max"] == pytest.approx(0.0, abs=1e-9)


def _transport(**more: Any) -> dict:
    plan = _planning(line_array=[_line(1, "b1", "b2"), _line(2, "b2", "b3")], **more)
    plan["options"]["model_options"]["use_kirchhoff"] = False
    return plan


def test_area_behind_a_transport_line(tmp_path: Path) -> None:
    """No angle rows: b1 and b2 share a price, the line to b3 is full."""
    prices = {1: -4.0, 2: -4.0, 3: 50.0}
    flows = {1: 1.0, 2: 50.0}
    res = _results(tmp_path, {"Line/flow_cost": {2: -54.0}}, prices=prices, flows=flows)
    split = ps.compute_price_split(res, _transport())
    assert _cause(split) == (ps.KIND_LINE, "b2->b3")
    assert split["cells"] == 2
    # the same prices without a binding row: nothing is guessed
    res = _results(tmp_path / "b", {}, prices=prices, flows=flows)
    assert _cause(ps.compute_price_split(res, _transport())) == (
        ps.KIND_UNEXPLAINED,
        "",
    )


def test_island(tmp_path: Path) -> None:
    lines = [_line(1, "b1", "b2"), _line(2, "b4", "b5")]
    prices = {1: 9.0, 2: 9.0, 4: -1.0, 5: -1.0}
    res = _results(tmp_path, {}, prices=prices, flows={1: 1.0, 2: 1.0})
    split = ps.compute_price_split(res, _planning(line_array=lines))
    assert _cause(split) == (ps.KIND_ENERGY, "island of 2 bus(es)")


def test_areas_of_one_network(tmp_path: Path) -> None:
    """b4 hangs from a line at 0 MW (same price: in service), b5 from a
    direct-current line at its limit."""
    plan = _planning()
    plan["system"]["line_array"] += [
        _line(4, "b2", "b4", reactance=1.0),
        _line(5, "b1", "b5"),
        _line(6, "b3", "b4", reactance=1.0),
    ]
    prices = {**_PRICES, 4: -80.0, 5: -3.0}
    duals = {"Line/flow_cost": {2: -270.0, 5: 13.0}}
    res = _results(tmp_path, duals, prices=prices)
    split = ps.compute_price_split(res, plan)
    found = {(c["element"], c["cells"]) for c in split["causes"]}
    assert found == {("b2->b3", 2), ("b1->b5", 1)}


def test_area_with_angle_rows_behind_a_full_line(tmp_path: Path) -> None:
    lines = [
        _line(1, "b1", "b2", reactance=1.0),
        _line(2, "b2", "b3"),
        _line(3, "b3", "b4", reactance=1.0),
    ]
    prices = {1: 20.0, 2: 20.0, 3: -6.0, 4: -6.0}
    flows = {1: 1.0, 2: -30.0, 3: 1.0}
    plan = _planning(line_array=lines)
    plan["system"]["demand_array"] = [
        {"uid": 1, "bus": "b1"},
        {"uid": 2, "bus": "b2"},
        {"uid": 3, "bus": "b4"},
    ]
    res = _results(tmp_path, {"Line/flow_cost": {2: 26.0}}, prices=prices, flows=flows)
    _write(res, "Demand/load_sol", {1: 90.0, 2: 1.0, 3: 5.0})
    split = ps.compute_price_split(res, plan)
    assert _cause(split) == (ps.KIND_LINE, "b2->b3")


def test_not_available(tmp_path: Path) -> None:
    assert ps.compute_price_split(tmp_path, _planning())["status"] == "N/A"
    assert not ps.format_split_lines({"status": "N/A"})
    _write(tmp_path, "Bus/balance_dual", _PRICES)
    split = ps.compute_price_split(tmp_path, _planning())
    assert split["message"] == "Line/flow_sol not written"
    _write(tmp_path, "Bus/balance_dual", {1: 1.0})
    split = ps.compute_price_split(tmp_path, _planning())
    assert split["message"] == "no negative bus price"
    ctx = _sealed.SealedContext(
        results_dir=tmp_path, info=_sealed.ConfidentialInfo(confidential=True)
    )
    with _sealed.using(ctx):
        split = ps.compute_price_split(tmp_path, _planning())
    assert "confidential" in split["message"]


def test_more_causes_than_listed(tmp_path: Path) -> None:
    res = _results(tmp_path, {"Line/flow_cost": {2: -270.0}})
    split = ps.compute_price_split(res, _planning())
    split["causes"] *= 3
    assert "2 more, 4.0 bus-hours" in ps.format_split_lines(split, 1)[1]


# ---------------------------------------------------------------------------
# one finding for the fictitious losses
# ---------------------------------------------------------------------------


def _cascade(tmp_path: Path, lossless_price: float) -> tuple[Path, dict]:
    """Lossless level ``full`` and, on top, the lossy final level, whose
    line b2->b3 books 5 MW at the prices -80 / -20."""
    plan = _planning()
    for line in plan["system"]["line_array"]:
        line["resistance"] = 1e-6
    plan["options"].update(
        method="cascade",
        cascade_options={
            "level_array": [
                {"name": "bus", "model_options": {"use_single_bus": True}},
                {
                    "name": "full",
                    "model_options": {"use_single_bus": False, "lossless": True},
                },
                {"name": "lossy", "model_options": {"lossless": False}},
            ]
        },
    )
    out = tmp_path / "res"
    duals = {"Line/flow_cost": {2: -270.0}, "Line/loss_sol": {2: 5.0}}
    _results(tmp_path, duals, prices={1: 10.0, 2: -80.0, 3: -20.0})
    (tmp_path / "level").mkdir()
    prices = {**_PRICES, 2: lossless_price}
    _results(tmp_path / "level", {"Line/flow_cost": {2: -270.0}}, prices=prices)
    (tmp_path / "level" / "res").rename(out / "full")
    (out / "full" / "level_summary.json").write_text(
        json.dumps({"level": 1, "name": "full"}), encoding="utf-8"
    )
    (out / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    return out, plan


def test_one_finding_for_the_losses(tmp_path: Path) -> None:
    out, _ = _cascade(tmp_path, -80.0)
    report = co_main.run_analysis(out, out / "planning.json").report
    warns = [
        f for f in report.findings if f.severity == "WARNING" and "loss" in f.check
    ]
    assert [f.check for f in warns] == ["fictitious_losses"]
    text = warns[0].message
    assert text.startswith("fictitious losses: 10.0 MWh on 1 line(s), paid 500 USD")
    assert "worst line b2->b3 10.0 MWh" in text
    assert text.endswith(
        "main cause of the negative prices: line limit b2->b3 (100 % of the "
        "negative bus-hours), read from the lossless level full"
    )
    # the detail of the three checks stays
    assert {"loss_arbitrage", "loss_thermal_cost", "loss_thermal_cost_exposure"} <= {
        f.check for f in report.findings
    }
    summary = co_main.summary_dict(report)
    assert summary["fictitious_losses"]["usd"] == pytest.approx(499.75)


def test_losses_not_available_without_prices(tmp_path: Path) -> None:
    """No price output (a run that stopped) is not "none"."""
    out, _ = _cascade(tmp_path, 40.0)
    (out / "Bus").rename(tmp_path / "Bus")
    report = co_main.run_analysis(out, out / "planning.json").report
    losses = report.indicators["fictitious_losses"]
    assert (losses["status"], losses["usd"]) == ("WARN", None)
    assert "cost not known (Bus/balance_dual not written)" in losses["message"]
    (out / "Line" / "loss_sol.parquet").rename(tmp_path / "loss_sol")
    report = co_main.run_analysis(out, out / "planning.json").report
    losses = report.indicators["fictitious_losses"]
    assert losses["status"] == "N/A"
    assert losses["message"] == (
        "fictitious losses: not available (Bus/balance_dual not written)"
    )


def test_lossless_level_without_negative_prices(tmp_path: Path) -> None:
    out, plan = _cascade(tmp_path, 40.0)
    report = co_main.run_analysis(out, out / "planning.json").report
    message = report.indicators["fictitious_losses"]["message"]
    assert message.endswith("the losses: no negative price in the lossless level full")
    # that level is judged alone: no finding, no other level
    report = co_main.run_analysis(out / "full", out / "planning.json").report
    assert report.indicators["fictitious_losses"]["status"] == "OK"
    # without its outputs the cause is that of the level itself
    for stem in ("Bus", "Line"):
        (out / "full" / stem).rename(out / f"old_{stem}")
    report = co_main.run_analysis(out, out / "planning.json").report
    assert "read from" not in report.indicators["fictitious_losses"]["message"]
    # no lossless level in the run
    lossy = copy.deepcopy(plan)
    lossy["options"]["cascade_options"]["level_array"][1]["model_options"] = {}
    (out / "planning.json").write_text(json.dumps(lossy), encoding="utf-8")
    report = co_main.run_analysis(out, out / "planning.json").report
    assert "read from" not in report.indicators["fictitious_losses"]["message"]
