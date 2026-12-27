# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Battery simultaneous charge/discharge check, synthetic outputs."""

from __future__ import annotations

import copy
import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output._battery_simultaneity import (
    FIX_HINT,
    BatterySpec,
    compute_battery_simultaneity,
    format_simultaneity_lines,
    resolve_battery_specs,
)
from gtopt_check_output._checks import check_battery_simultaneity, run_all_checks
from gtopt_check_output.main import main, summary_dict

Row = tuple[int, int, int, int, float]

# B1 on bus b1 (eta 0.9 / 0.8 -> burn 1/0.8 - 0.9 = 0.35 MWh per MWh);
# B2 without its own bus, linked by a converter to generator G2 on b2.
_PLANNING: dict = {
    "simulation": {
        "block_array": [
            {"uid": 1, "duration": 1.0},
            {"uid": 2, "duration": 2.0},
        ]
    },
    "system": {
        "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
        "battery_array": [
            {
                "uid": 1,
                "name": "B1",
                "bus": "b1",
                "input_efficiency": 0.9,
                "output_efficiency": 0.8,
            },
            {"uid": 2, "name": "B2"},
        ],
        "generator_array": [
            {"uid": 7, "name": "G2", "bus": 2},
            {"uid": 8, "name": "G_nobus"},
            {"uid": 9, "bus": 1},
        ],
        "converter_array": [
            {"uid": 1, "name": "C2", "battery": "B2", "generator": "G2"},
            {"uid": 2, "name": "C3", "battery": "B3", "generator": "G_nobus"},
        ],
    },
}

BURN_B1 = 1.0 / 0.8 - 0.9

# B1: block 1 simultaneous 5 MW at a negative price; block 2 at a positive
# price (a tie), 2 MW over 2 h.  B2 (lossless): block 1 only charges.
_CHARGE = ((1, 1, 1, 1, 5.0), (1, 1, 2, 1, 2.0), (1, 1, 1, 2, 3.0))
_DISCHARGE = ((1, 1, 1, 1, 7.0), (1, 1, 2, 1, 4.0), (1, 1, 1, 2, 0.0))
_DUALS = ((1, 1, 1, 1, -20.0), (1, 1, 2, 1, 15.0), (1, 1, 1, 2, -5.0))


def _write(path: Path, rows: tuple[Row, ...], *, scene: int = 0) -> None:
    part = path.with_suffix(".parquet") / f"scene={scene}" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame = pd.DataFrame(
        list(rows), columns=["scenario", "stage", "block", "uid", "value"]
    )
    frame.to_parquet(part / "part.parquet", index=False)


def _results(
    tmp_path: Path,
    *,
    charge: tuple[Row, ...] | None = _CHARGE,
    discharge: tuple[Row, ...] | None = _DISCHARGE,
    duals: tuple[Row, ...] | None = _DUALS,
) -> Path:
    res = tmp_path / "results"
    res.mkdir(parents=True, exist_ok=True)
    if charge is not None:
        _write(res / "Battery" / "finp_sol", charge)
    if discharge is not None:
        _write(res / "Battery" / "fout_sol", discharge)
    if duals is not None:
        _write(res / "Bus" / "balance_dual", duals)
    return res


def test_resolve_battery_specs() -> None:
    specs = resolve_battery_specs(_PLANNING)
    assert specs[1] == BatterySpec(uid=1, name="B1", bus=1, eta_in=0.9, eta_out=0.8)
    assert specs[1].burn_factor == pytest.approx(BURN_B1)
    assert specs[2].bus == 2  # through converter C2 -> generator G2
    assert specs[2].burn_factor == 0.0
    planning = copy.deepcopy(_PLANNING)
    planning["system"]["battery_array"].append(
        {"uid": 3, "input_efficiency": "eff.parquet", "output_efficiency": 0.0}
    )
    spec3 = resolve_battery_specs(planning)[3]
    # Schedules / non-positive efficiencies fall back to 1; no bus found.
    assert (spec3.name, spec3.bus, spec3.eta_in, spec3.eta_out) == (
        "uid:3",
        None,
        1.0,
        1.0,
    )
    assert (
        BatterySpec(uid=9, name="Z", bus=None, eta_in=1.0, eta_out=0.0).burn_factor
        == 0.0
    )


def test_negative_price_blocks_warn(tmp_path: Path) -> None:
    stats = compute_battery_simultaneity(_results(tmp_path), _PLANNING)
    assert stats["status"] == "WARN"
    assert stats["cells"] == 4  # 2 batteries x 2 blocks, missing rows are 0
    assert stats["flagged_cells"] == 2
    assert stats["negative_price_cells"] == 1
    # min(p_c, p_d): 5 MW x 1 h + 2 MW x 2 h.
    assert stats["cycled_mwh"] == pytest.approx(9.0)
    assert stats["burned_mwh"] == pytest.approx(9.0 * BURN_B1)
    (top,) = stats["top_batteries"]
    assert top["name"] == "B1" and top["bus"] == 1
    assert top["negative_price_burned_mwh"] == pytest.approx(5.0 * BURN_B1)
    assert top["worst_lambda"] == pytest.approx(-20.0)
    assert top["max_simultaneous_mw"] == pytest.approx(5.0)
    assert top["flagged_hours"] == pytest.approx(3.0)
    lines = format_simultaneity_lines(stats)
    assert "B1 (uid 1, bus 1): 2 block(s)" in lines[1]
    assert "lowest price -20" in lines[1]
    assert lines[-1] == FIX_HINT


def test_positive_price_ties(tmp_path: Path) -> None:
    duals = ((1, 1, 1, 1, 20.0), (1, 1, 2, 1, 15.0))
    stats = compute_battery_simultaneity(_results(tmp_path, duals=duals), _PLANNING)
    assert stats["status"] == "TIES"
    assert "none at a negative bus price" in stats["message"]
    assert stats["negative_price_cells"] == 0
    assert FIX_HINT not in format_simultaneity_lines(stats)


def test_without_duals(tmp_path: Path) -> None:
    stats = compute_battery_simultaneity(_results(tmp_path, duals=None), _PLANNING)
    assert stats["status"] == "TIES"
    assert stats["prices_available"] is False
    assert stats["negative_price_cells"] is None
    assert "Bus/balance_dual not written" in stats["message"]
    assert stats["top_batteries"][0]["worst_lambda"] is None
    assert "lowest price" not in format_simultaneity_lines(stats)[1]


def test_tolerance_and_ok(tmp_path: Path) -> None:
    res = _results(tmp_path)
    stats = compute_battery_simultaneity(res, _PLANNING, tol=10.0)
    assert stats["status"] == "OK"
    assert not format_simultaneity_lines(stats)
    exact = ((1, 1, 1, 1, 0.0), (1, 1, 2, 1, 0.0))
    stats = compute_battery_simultaneity(
        _results(tmp_path / "x", charge=exact), _PLANNING
    )
    assert stats["status"] == "OK"


def test_not_available(tmp_path: Path) -> None:
    planning = copy.deepcopy(_PLANNING)
    planning["system"]["battery_array"] = []
    stats = compute_battery_simultaneity(_results(tmp_path), planning)
    assert stats["status"] == "N/A" and "no battery" in stats["message"]
    assert not format_simultaneity_lines(stats)
    stats = compute_battery_simultaneity(
        _results(tmp_path / "a", discharge=None), _PLANNING
    )
    assert stats["status"] == "N/A"
    assert "Battery/fout_sol" in stats["message"]
    # Streams present but in different (scene, phase) partitions.
    res = tmp_path / "b" / "results"
    _write(res / "Battery" / "finp_sol", _CHARGE, scene=0)
    _write(res / "Battery" / "fout_sol", _DISCHARGE, scene=1)
    stats = compute_battery_simultaneity(res, _PLANNING)
    assert stats["status"] == "OK"
    # Streams of other batteries only.
    planning["system"]["battery_array"] = [{"uid": 77, "name": "other"}]
    wide = tmp_path / "w" / "results"
    for stem in ("finp_sol", "fout_sol"):
        part = wide / "Battery" / f"{stem}.parquet" / "scene=0" / "phase=0"
        part.mkdir(parents=True)
        pd.DataFrame(
            {"scenario": [1], "stage": [1], "block": [1], "uid:1": [1.0]}
        ).to_parquet(part / "part.parquet", index=False)
    stats = compute_battery_simultaneity(wide, planning)
    assert "no (battery, block) cell" in stats["message"]
    # Same partition, no common (scenario, stage, block, uid) row.
    stats = compute_battery_simultaneity(
        _results(tmp_path / "c", discharge=((1, 1, 9, 1, 1.0),)), _PLANNING
    )
    assert stats["status"] == "OK" and stats["cells"] == 2 * 3


def test_sparse_outputs_that_never_overlap(tmp_path: Path) -> None:
    """Sparse streams drop the zeros: charging in one block (or partition)
    and discharging in another is a battery that works well, not a missing
    output."""
    res = tmp_path / "results"
    _write(res / "Battery" / "finp_sol", ((1, 1, 1, 1, 5.0),), scene=0)
    _write(res / "Battery" / "fout_sol", ((2, 1, 2, 1, 4.0),), scene=1)
    for workers in (1, 2):
        stats = compute_battery_simultaneity(res, _PLANNING, workers=workers)
        assert stats["status"] == "OK"
        assert stats["cells"] == 4


def test_wide_layout_and_unknown_uid(tmp_path: Path) -> None:
    """Wide ``uid:N`` outputs; a uid absent from the planning is ignored."""
    res = tmp_path / "results"
    for stem, b1, b9 in (
        ("Battery/finp_sol", 5.0, 9.0),
        ("Battery/fout_sol", 7.0, 9.0),
        ("Bus/balance_dual", -1.0, 0.0),
    ):
        part = (res / stem).with_suffix(".parquet") / "scene=0" / "phase=0"
        part.mkdir(parents=True, exist_ok=True)
        pd.DataFrame(
            {"scenario": [1], "stage": [1], "block": [1], "uid:1": [b1], "uid:9": [b9]}
        ).to_parquet(part / "part.parquet", index=False)
    stats = compute_battery_simultaneity(res, _PLANNING)
    assert stats["status"] == "WARN"
    assert stats["flagged_cells"] == 1
    # No column of a planning battery: it neither charges nor discharges.
    planning = copy.deepcopy(_PLANNING)
    planning["system"]["battery_array"] = [{"uid": 5, "name": "B5", "bus": 1}]
    stats = compute_battery_simultaneity(res, planning)
    assert stats["status"] == "OK"


def test_duals_in_another_partition(tmp_path: Path) -> None:
    """Prices of another (scene, phase) are not joined: lambda = 0."""
    res = _results(tmp_path, duals=None)
    _write(res / "Bus" / "balance_dual", _DUALS, scene=1)
    stats = compute_battery_simultaneity(res, _PLANNING)
    assert stats["status"] == "TIES"
    assert stats["prices_available"] is True
    assert stats["top_batteries"][0]["worst_lambda"] == 0.0


def test_check_run_all_and_cli(tmp_path: Path) -> None:
    res = _results(tmp_path)
    findings, stats = check_battery_simultaneity(res, _PLANNING)
    assert findings[0].severity == "WARNING"
    assert all(f.severity == "INFO" for f in findings[1:])
    assert stats["status"] == "WARN"

    report = run_all_checks(res, _PLANNING)
    assert report.indicators["battery_simultaneity"]["status"] == "WARN"
    assert summary_dict(report)["battery_simultaneity"]["flagged_cells"] == 2
    off = run_all_checks(res, _PLANNING, battery_simultaneity=False)
    assert "battery_simultaneity" not in off.indicators
    loose = run_all_checks(res, _PLANNING, battery_simultaneity_tol=100.0)
    assert loose.indicators["battery_simultaneity"]["status"] == "OK"

    case = tmp_path / "case.json"
    case.write_text(json.dumps(_PLANNING), encoding="utf-8")
    out = tmp_path / "summary.json"
    args = ["-r", str(res), "-j", str(case), "--no-color", "--summary-json", str(out)]
    with pytest.raises(SystemExit):
        main(args)
    assert json.loads(out.read_text())["battery_simultaneity"]["status"] == "WARN"
    with pytest.raises(SystemExit):
        main([*args, "--battery-simultaneity-tol", "100"])
    assert json.loads(out.read_text())["battery_simultaneity"]["status"] == "OK"
    with pytest.raises(SystemExit):
        main([*args, "--no-battery-simultaneity"])
    assert "battery_simultaneity" not in json.loads(out.read_text())
