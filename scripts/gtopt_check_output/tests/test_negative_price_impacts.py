# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro at a negative price and the negative-price impacts, synthetic
outputs (long layout, one hive partition)."""

from __future__ import annotations

from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output._checks import (
    check_hydro_negative_lmp,
    check_negative_lmp_impacts,
    run_all_checks,
)
from gtopt_check_output._hydro_negative_lmp import (
    HM3_PER_M3S_HOUR,
    compute_hydro_negative_lmp,
    format_hydro_lines,
    resolve_turbines,
)
from gtopt_check_output._neg_lmp_impacts import (
    _pockets_of_cell,
    compute_negative_lmp_impacts,
    format_impact_lines,
)
from gtopt_check_output.main import summary_dict

Row = tuple[int, int, int, int, float]

# b1 - b2 - b3 chain plus an isolated b4.  Hydro H1 (generator gh1 on b2)
# turbines from junction j1 (reservoir r1 on it) through waterway w1;
# H2 (generator gh2 on b4) names its junction directly.  gt (gcost 50) is
# a thermal unit on b2.
_PLANNING: dict = {
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 2.0}]
    },
    "system": {
        "bus_array": [{"uid": i, "name": f"b{i}"} for i in (1, 2, 3, 4)],
        "generator_array": [
            {"uid": 1, "name": "gh1", "bus": "b2", "gcost": 0.0},
            {"uid": 2, "name": "gh2", "bus": 4, "gcost": 0.0},
            {"uid": 3, "name": "gt", "bus": "b2", "gcost": 50.0},
            {"uid": 4, "name": "gx", "bus": "b9"},
        ],
        "line_array": [
            {
                "uid": 1,
                "name": "l12",
                "bus_a": "b1",
                "bus_b": "b2",
                "resistance": 0.01,
                "voltage": 1.0,
                "line_losses_mode": "piecewise",
                "loss_segments": 4,
                "tmax_ab": 100.0,
            },
            {"uid": 2, "name": "l23", "bus_a": "b2", "bus_b": "b3"},
        ],
        "junction_array": [{"uid": 1, "name": "j1"}, {"uid": 2, "name": "j2"}],
        "waterway_array": [{"uid": 1, "name": "w1", "junction_a": "j1"}],
        "reservoir_array": [{"uid": 5, "name": "r1", "junction": "j1"}],
        "turbine_array": [
            {"uid": 1, "name": "H1", "waterway": "w1", "generator": "gh1"},
            {"uid": 2, "name": "H2", "junction_a": 2, "generator": 2},
            {"uid": 3, "name": "Hx", "generator": "nope"},
        ],
    },
}

# Block 1: b1, b2 negative (one pocket), b4 negative (own pocket);
# block 2: all prices positive.
_DUALS: tuple[Row, ...] = (
    (1, 1, 1, 1, -5.0),
    (1, 1, 1, 2, -10.0),
    (1, 1, 1, 3, 20.0),
    (1, 1, 1, 4, -1.0),
    (1, 1, 2, 1, 30.0),
    (1, 1, 2, 2, 30.0),
    (1, 1, 2, 3, 30.0),
    (1, 1, 2, 4, 30.0),
)
_GEN: tuple[Row, ...] = (
    (1, 1, 1, 1, 40.0),
    (1, 1, 1, 2, 0.0),
    (1, 1, 1, 3, 10.0),
    (1, 1, 2, 1, 40.0),
)
_JDRAIN: tuple[Row, ...] = ((1, 1, 1, 2, 100.0),)
_RDRAIN: tuple[Row, ...] = ((1, 1, 1, 5, 50.0), (1, 1, 2, 5, 50.0))
_FLOW: tuple[Row, ...] = ((1, 1, 1, 1, 20.0), (1, 1, 2, 1, 20.0))
_LOSS: tuple[Row, ...] = ((1, 1, 1, 1, 10.0), (1, 1, 2, 1, 4.0))


def _write(results: Path, stem: str, rows: tuple[Row, ...]) -> None:
    part = results / f"{stem}.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame = pd.DataFrame(
        list(rows), columns=["scenario", "stage", "block", "uid", "value"]
    )
    frame.to_parquet(part / "part.parquet", index=False)


def _results(tmp_path: Path, *, losses: bool = True, duals=_DUALS) -> Path:
    results = tmp_path / "out"
    _write(results, "Bus/balance_dual", duals)
    _write(results, "Generator/generation_sol", _GEN)
    _write(results, "Junction/drain_sol", _JDRAIN)
    _write(results, "Reservoir/drain_sol", _RDRAIN)
    _write(results, "Line/flow_sol", _FLOW)
    if losses:
        _write(results, "Line/loss_sol", _LOSS)
    return results


def test_resolve_turbines() -> None:
    specs = resolve_turbines(_PLANNING)
    assert set(specs) == {1, 2}
    assert specs[1].bus == 2 and specs[1].junction == 1 and specs[1].generator == 1
    assert specs[2].bus == 4 and specs[2].junction == 2


def test_hydro_negative_lmp(tmp_path: Path) -> None:
    stats = compute_hydro_negative_lmp(_results(tmp_path), _PLANNING)
    assert stats["status"] == "WARN"
    assert stats["negative_price_cells"] == 2
    # H1: 40 MW x 1 h at b2 (-10); r1 drains 50 m3/s for 1 h.
    assert stats["generation_mwh"] == pytest.approx(40.0)
    top = {t["name"]: t for t in stats["top_turbines"]}
    assert top["H1"]["spill_hm3"] == pytest.approx(50.0 * HM3_PER_M3S_HOUR)
    assert top["H1"]["worst_lambda"] == pytest.approx(-10.0)
    # H2: off at b4 (-1) but j2 drains 100 m3/s.
    assert top["H2"]["generation_mwh"] == pytest.approx(0.0)
    assert top["H2"]["spill_hm3"] == pytest.approx(100.0 * HM3_PER_M3S_HOUR)
    assert stats["drains_available"] is True
    lines = format_hydro_lines(stats)
    assert lines[0].startswith("worst 2 turbine")
    assert "USD/MWh" in lines[1]


def test_hydro_ok_and_na(tmp_path: Path) -> None:
    positive = tuple((s, t, b, u, abs(v)) for s, t, b, u, v in _DUALS)
    stats = compute_hydro_negative_lmp(_results(tmp_path, duals=positive), _PLANNING)
    assert stats["status"] == "OK"
    assert not format_hydro_lines(stats)
    assert compute_hydro_negative_lmp(tmp_path, {})["status"] == "N/A"
    empty = tmp_path / "empty"
    empty.mkdir()
    assert compute_hydro_negative_lmp(empty, _PLANNING)["status"] == "N/A"


def test_hydro_negative_but_idle(tmp_path: Path) -> None:
    # b4 negative only: H2 is off and its junction does not drain.
    duals = ((1, 1, 1, 4, -1.0),)
    results = tmp_path / "out"
    _write(results, "Bus/balance_dual", duals)
    stats = compute_hydro_negative_lmp(results, _PLANNING)
    assert stats["status"] == "OK"
    assert "none generating or spilling" in stats["message"]
    assert stats["drains_available"] is False


def test_pockets_of_cell() -> None:
    adj = {1: {2}, 2: {1, 3}, 3: {2}}
    comps = sorted(_pockets_of_cell([1, 2, 4], adj))
    assert comps == [[1, 2], [4]]


def test_negative_lmp_impacts(tmp_path: Path) -> None:
    stats = compute_negative_lmp_impacts(_results(tmp_path), _PLANNING)
    assert stats["status"] == "WARN"
    assert stats["negative_cells"] == 3
    assert stats["pockets"] == 2
    assert stats["max_pocket_buses"] == 2
    # gt (gcost 50) produces 10 MW at -10: forced; gh1 (gcost 0) too.
    assert stats["forced_cells"] == 1
    assert stats["network_cells"] == 2
    forced = {g["name"]: g for g in stats["forced_generators"]}
    assert forced["gt"]["lost_usd"] == pytest.approx(60.0 * 10.0)
    assert forced["gh1"]["mwh"] == pytest.approx(40.0)
    assert stats["worst_pockets"][0]["driver"] == "forced injection"
    assert stats["worst_pockets"][0]["buses"] == ["b1", "b2"]
    # l12 has a negative end in block 1 only: loss 10; the 25 MW chords of
    # the model book up to 0.01*(400 + 25^2/4) for 20 MW.
    assert stats["loss_mwh"] == pytest.approx(10.0)
    assert stats["physical_loss_mwh"] == pytest.approx(5.5625)
    assert stats["excess_loss_mwh"] == pytest.approx(4.4375)
    text = "\n".join(format_impact_lines(stats))
    assert "worst pockets" in text and "forced injections" in text
    assert "excess 4.438" in text


def test_impacts_without_losses(tmp_path: Path) -> None:
    stats = compute_negative_lmp_impacts(_results(tmp_path, losses=False), _PLANNING)
    assert stats["losses_available"] is False
    assert stats["excess_loss_mwh"] is None
    assert "extras:Line" in stats["message"]


def test_impacts_ok_and_na(tmp_path: Path) -> None:
    positive = tuple((s, t, b, u, abs(v)) for s, t, b, u, v in _DUALS)
    stats = compute_negative_lmp_impacts(_results(tmp_path, duals=positive), _PLANNING)
    assert stats["status"] == "OK"
    assert not format_impact_lines(stats)
    empty = tmp_path / "empty"
    empty.mkdir()
    assert compute_negative_lmp_impacts(empty, _PLANNING)["status"] == "N/A"


def test_impacts_lossless_planning(tmp_path: Path) -> None:
    planning = {**_PLANNING, "system": {**_PLANNING["system"], "line_array": []}}
    stats = compute_negative_lmp_impacts(_results(tmp_path), planning)
    assert stats["message"].endswith("; no lossy line)")


def test_impacts_no_generation(tmp_path: Path) -> None:
    results = tmp_path / "out"
    _write(results, "Bus/balance_dual", _DUALS)
    stats = compute_negative_lmp_impacts(results, _PLANNING)
    assert stats["forced_cells"] == 0
    assert stats["forced_generators"] == []
    assert all(p["driver"] == "network" for p in stats["worst_pockets"])


def test_check_wrappers_and_run_all(tmp_path: Path) -> None:
    results = _results(tmp_path)
    findings, stats = check_hydro_negative_lmp(results, _PLANNING)
    assert findings[0].severity == "WARNING" and stats["status"] == "WARN"
    findings, stats = check_negative_lmp_impacts(results, _PLANNING)
    assert findings[0].severity == "WARNING" and len(findings) > 1
    cheap = run_all_checks(results, _PLANNING)
    assert "hydro_negative_lmp" in cheap.indicators
    assert "negative_lmp_impacts" not in cheap.indicators
    full = run_all_checks(results, _PLANNING, negative_lmp_impacts=True)
    assert full.indicators["negative_lmp_impacts"]["status"] == "WARN"
    summary = summary_dict(full)
    assert summary["hydro_negative_lmp"]["status"] == "WARN"
    assert summary["negative_lmp_impacts"]["pockets"] == 2
    off = run_all_checks(results, _PLANNING, hydro_negative_lmp=False)
    assert "hydro_negative_lmp" not in off.indicators


def test_spill_of_a_shared_junction_counts_once(tmp_path: Path) -> None:
    """Three units of one plant share the spill of their junction."""
    system = {
        **_PLANNING["system"],
        "turbine_array": [
            {"uid": i, "name": f"t{i}", "junction_a": "j2", "generator": g}
            for i, g in enumerate(("gh2", "gh1", "gt"), 1)
        ],
    }
    results = tmp_path / "out"
    _write(results, "Bus/balance_dual", ((1, 1, 1, 2, -5.0), (1, 1, 1, 4, -5.0)))
    _write(results, "Junction/drain_sol", ((1, 1, 1, 2, 100.0),))
    stats = compute_hydro_negative_lmp(results, {**_PLANNING, "system": system})
    assert stats["spill_hm3"] == pytest.approx(0.36)
    assert stats["spill_cells"] == 1


def _coal(gcost, **options) -> dict:
    return {
        "options": {"model_options": options},
        "simulation": _PLANNING["simulation"],
        "system": {
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "coal", "bus": "b1", "gcost": gcost, "pmin": 10}
            ],
        },
    }


def test_cost_of_a_forced_unit(tmp_path: Path) -> None:
    """The cost comes from srmc_sol, else from gcost in any of its forms;
    small margins count too, and without a network it is no network price."""
    results = tmp_path / "out"
    _write(results, "Bus/balance_dual", ((1, 1, 1, 1, -0.4),))
    _write(results, "Generator/generation_sol", ((1, 1, 1, 1, 10.0),))
    for gcost in (0.0, None, [[0.0, 0.0]]):
        stats = compute_negative_lmp_impacts(results, _coal(gcost))
        assert stats["forced_cells"] == 1
        assert stats["forced_lost_usd"] == pytest.approx(4.0)
    stats = compute_negative_lmp_impacts(results, _coal("gcost", use_single_bus=True))
    assert stats["forced_cells"] == 0
    assert stats["worst_pockets"][0]["driver"] == "other element"
    assert "set by another element" in stats["message"]
    pd.DataFrame({"block": [1], "uid:1": [30.0]}).to_parquet(
        results / "Generator" / "gcost.parquet", index=False
    )
    stats = compute_negative_lmp_impacts(results, _coal("gcost"))
    assert stats["forced_generators"][0]["gcost"] == pytest.approx(30.0)
    _write(results, "Generator/srmc_sol", ((1, 1, 1, 1, 45.0),))
    stats = compute_negative_lmp_impacts(results, _coal("gcost"))
    assert stats["forced_generators"][0]["gcost"] == pytest.approx(45.0)
    assert stats["forced_lost_usd"] == pytest.approx(454.0)
