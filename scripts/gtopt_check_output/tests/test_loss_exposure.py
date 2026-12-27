# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Residual loss_thermal_cost exposure check, synthetic outputs."""

from __future__ import annotations

import copy
import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output._checks import check_loss_thermal_cost_exposure, run_all_checks
from gtopt_check_output._loss_exposure import (
    LOSS_NA,
    SOS2_LABEL,
    compute_loss_thermal_cost_exposure,
    format_exposure_lines,
    resolve_line_specs,
)
from gtopt_check_output.main import main, summary_dict

Row = tuple[int, int, int, int, float]

# L1 b1-b2 tangent_signed_flow (r = 0.01), L2 b2-b3 bidirectional
# (r = 0.01, secant allowance r*(100/4)^2/4 = 1.5625), L3 lossless.
_PLANNING: dict = {
    "options": {"model_options": {"loss_segments": 4}},
    "simulation": {
        "block_array": [
            {"uid": 1, "duration": 1.0},
            {"uid": 2, "duration": 3.0},
        ]
    },
    "system": {
        "bus_array": [
            {"uid": 1, "name": "b1"},
            {"uid": 2, "name": "b2"},
            {"uid": 3, "name": "b3"},
        ],
        "line_array": [
            {
                "uid": 1,
                "name": "L1",
                "bus_a": "b1",
                "bus_b": "b2",
                "resistance": 0.01,
                "voltage": 1.0,
                "line_losses_mode": "tangent_signed_flow",
                "tmax_ab": 100.0,
            },
            {
                "uid": 2,
                "name": "L2",
                "bus_a": 2,
                "bus_b": "b3",
                "resistance": 0.01,
                "voltage": 1.0,
                "line_losses_mode": "bidirectional",
                "tmax_ab": 100.0,
            },
            {"uid": 3, "name": "L3", "bus_a": 1, "bus_b": 3},
        ],
    },
}


def _write(path: Path, rows: list[Row], *, scene: int = 0) -> None:
    part = path.with_suffix(".parquet") / f"scene={scene}" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame = pd.DataFrame(rows, columns=["scenario", "stage", "block", "uid", "value"])
    frame.to_parquet(part / "part.parquet", index=False)


def _write_wide(path: Path, frame: pd.DataFrame) -> None:
    part = path.with_suffix(".parquet") / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame.to_parquet(part / "part.parquet", index=False)


def _results(
    tmp_path: Path,
    duals: list[Row],
    *,
    flow: list[Row] | None = None,
    loss: list[Row] | None = None,
    flown: list[Row] | None = None,
) -> Path:
    res = tmp_path / "results"
    _write(res / "Bus" / "balance_dual", duals)
    if flow is not None:
        _write(res / "Line" / "flow_sol", flow)
    if loss is not None:
        _write(res / "Line" / "loss_sol", loss)
    if flown is not None:
        _write(res / "Line" / "flown_sol", flown)
    return res


# Block 1: f(L1) = 10 → r f² = 1.0, booked 3.0 (fictitious 2 MW).
# Block 2: L1 idle (no flow row), booked 0.5 MW (idle-line loss).
_FLOW = [(1, 1, 1, 1, 10.0), (1, 1, 1, 2, 20.0), (1, 1, 2, 2, 20.0)]
_LOSS = [
    (1, 1, 1, 1, 3.0),
    (1, 1, 2, 1, 0.5),
    (1, 1, 1, 2, 4.0 + 1.0),  # r f² = 4, within secant allowance
    (1, 1, 2, 2, 4.0),
]


def test_resolve_line_specs_modes_eps_and_allowance() -> None:
    planning = copy.deepcopy(_PLANNING)
    lines = planning["system"]["line_array"]
    lines.append(
        {
            "uid": 4,
            "name": "L4",
            "bus_a": "b1",
            "bus_b": "b3",
            "resistance": 0.02,
            "line_losses_mode": "tangent_signed_flow",
            "loss_use_sos2": True,
            "loss_secant_segments": 2,
            "loss_thermal_cost": 7.0,
        }
    )
    lines.append({"uid": 5, "bus_a": 1, "bus_b": 2, "resistance": 0.01})
    lines.append(
        {
            "uid": 6,
            "bus_a": 1,
            "bus_b": 2,
            "resistance": 0.01,
            "line_losses_mode": "piecewise_direct",
        }
    )
    lines.append({"uid": 7, "bus_a": 1, "bus_b": 2, "use_line_losses": False})
    lines.append(
        {"uid": 8, "bus_a": 1, "bus_b": 2, "resistance": 0.01, "loss_segments": 0}
    )
    lines.append({"uid": 9, "bus_a": 1, "bus_b": 2, "lossfactor": 0.02})
    lines.append({"uid": 10, "bus_a": "nowhere", "bus_b": True, "resistance": 0.01})
    specs = resolve_line_specs(planning)
    assert set(specs) == {1, 2, 4, 5, 6, 9, 10}
    assert specs[1].mode == "tangent_signed_flow"
    assert specs[1].thermal_cost == pytest.approx(0.1)
    assert specs[1].allowance == 0.0
    assert specs[2].allowance == pytest.approx(0.01 * 25.0**2 / 4.0)
    assert specs[4].mode == SOS2_LABEL
    assert specs[4].thermal_cost == 7.0
    assert specs[5].mode == "adaptive"
    assert specs[6].thermal_cost == 0.0  # no loss column: unguarded
    assert specs[9].mode == "linear"
    assert specs[9].thermal_cost == 0.0
    assert specs[10].bus_a is None and specs[10].bus_b is None


def test_resolve_mode_global_switches() -> None:
    base = {"bus_a": 1, "bus_b": 2, "resistance": 0.01, "loss_segments": 4}
    off = {
        "options": {"model_options": {"use_line_losses": False}},
        "system": {
            "line_array": [
                {"uid": 1, **base},
                {"uid": 2, **base, "use_line_losses": True},
            ]
        },
    }
    specs = resolve_line_specs(off)
    assert set(specs) == {2}
    assert specs[2].mode == "adaptive"
    none_mode = copy.deepcopy(off)
    none_mode["options"]["model_options"] = {
        "line_losses_mode": "none",
        "loss_thermal_cost": 0.5,
    }
    specs = resolve_line_specs(none_mode)
    assert set(specs) == {2}
    assert specs[2].mode == "adaptive"
    assert specs[2].thermal_cost == 0.5
    tsf = copy.deepcopy(off)
    tsf["options"]["model_options"] = {"line_losses_mode": "tangent_signed_flow"}
    specs = resolve_line_specs(tsf)
    assert specs[1].mode == specs[2].mode == "tangent_signed_flow"


def test_exposed_negative_lmp_is_flagged_with_realised_loss(tmp_path: Path) -> None:
    """ε = 0.1 < ½|Σλ| with a negative LMP → exposed; booked loss above
    r f² there → realised (WARN)."""
    duals = [
        (1, 1, 1, 1, -30.0),  # L1 block 1: Σλ = -30 + 10 = -20 → exposed
        (1, 1, 1, 2, 10.0),
        (1, 1, 1, 3, 12.0),  # L2 block 1: Σλ = 22, no negative → safe
        (1, 1, 2, 1, -1.0),  # L1 block 2: Σλ = -1 → ½·1 > 0.1 → exposed
        (1, 1, 2, 3, -50.0),  # L2 block 2: Σλ = -50 → exposed
    ]
    res = _results(tmp_path, duals, flow=_FLOW, loss=_LOSS)
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "WARN"
    assert stats["cells"] == 4
    assert stats["hours"] == pytest.approx(8.0)
    assert stats["exposed_cells"] == 3
    assert stats["exposed_hours"] == pytest.approx(1.0 + 3.0 + 3.0)
    assert stats["pct_hours"] == pytest.approx(100.0 * 7.0 / 8.0)
    real = stats["realised"]
    assert real["available"]
    assert real["cells"] == 2  # L1 both blocks; L2 within its allowance
    assert real["idle_cells"] == 1
    assert real["excess_mwh"] == pytest.approx(2.0 * 1.0 + 0.5 * 3.0)
    assert not stats["phantom"]["available"]
    by_mode = {r["mode"]: r for r in stats["by_mode"]}
    assert by_mode["tangent_signed_flow"]["exposed_cells"] == 2
    assert by_mode["bidirectional"]["exposed_cells"] == 1
    assert by_mode["bidirectional"]["realised_cells"] == 0
    worst = stats["top_lines"][0]
    assert worst["name"] == "L1"
    assert worst["worst_pair_sum"] == pytest.approx(-20.0)
    assert worst["thermal_cost_needed"] == pytest.approx(10.0)
    findings, indicator = check_loss_thermal_cost_exposure(res, _PLANNING)
    assert indicator is not None
    assert findings[0].severity == "WARNING"
    assert findings[0].message.startswith("loss thermal cost exposure: WARN")
    text = "\n".join(f.message for f in findings)
    assert "tangent_signed_flow" in text
    assert "phantom bidirectional flow: not available" in text
    assert "extras:Line" in text


def test_safe_case_is_not_flagged(tmp_path: Path) -> None:
    """Negative LMPs with ε ≥ ½|Σλ|, or a positive sum with all
    non-negative prices → OK."""
    planning = copy.deepcopy(_PLANNING)
    planning["options"]["model_options"]["loss_thermal_cost"] = 20.0
    duals = [
        (1, 1, 1, 1, -30.0),  # Σλ = -20, ½·20 = 10 ≤ ε = 20
        (1, 1, 1, 2, 10.0),
        (1, 1, 1, 3, 5.0),
        (1, 1, 2, 1, 40.0),
        (1, 1, 2, 2, 30.0),
    ]
    res = _results(tmp_path, duals, flow=_FLOW, loss=_LOSS)
    stats = compute_loss_thermal_cost_exposure(res, planning)
    assert stats["status"] == "OK"
    assert stats["exposed_cells"] == 0
    assert stats["top_lines"] == []
    assert not format_exposure_lines(stats)
    (finding,) = check_loss_thermal_cost_exposure(res, planning)[0][:1]
    assert finding.severity == "INFO"
    assert "OK" in finding.message


def test_positive_pair_with_one_negative_end_is_safe(tmp_path: Path) -> None:
    """-1 and +99 USD/MWh: a fictitious loss costs 49 USD/MWh."""
    duals = [(1, 1, 1, 1, -1.0), (1, 1, 1, 2, 99.0)]
    stats = compute_loss_thermal_cost_exposure(
        _results(tmp_path, duals, flow=_FLOW, loss=_LOSS), _PLANNING
    )
    assert stats["status"] == "OK"


def test_lossless_run_has_no_exposure(tmp_path: Path) -> None:
    """``lossless`` wins over the loss mode of the lines."""
    planning = copy.deepcopy(_PLANNING)
    planning["options"]["model_options"]["lossless"] = True
    res = _results(tmp_path, [(1, 1, 1, 1, -30.0)], flow=_FLOW, loss=_LOSS)
    stats = compute_loss_thermal_cost_exposure(res, planning)
    assert "no lossy line" in stats["message"]


def test_exposed_without_realised_loss(tmp_path: Path) -> None:
    duals = [(1, 1, 2, 3, -50.0)]  # only L2 block 2, clean secant loss
    res = _results(tmp_path, duals, flow=_FLOW, loss=_LOSS)
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "EXPOSED"
    assert "no fictitious loss realised" in stats["message"]
    assert stats["exposed_cells"] == 1


def test_sos2_lambda_form_is_never_exposed(tmp_path: Path) -> None:
    planning = copy.deepcopy(_PLANNING)
    planning["options"]["model_options"].update(
        {"loss_use_sos2": True, "loss_secant_segments": 2}
    )
    planning["system"]["line_array"] = planning["system"]["line_array"][:1]
    res = _results(tmp_path, [(1, 1, 1, 1, -30.0)], flow=_FLOW, loss=_LOSS)
    stats = compute_loss_thermal_cost_exposure(res, planning)
    assert stats["status"] == "OK"
    assert stats["by_mode"][0]["mode"] == SOS2_LABEL


def test_phantom_bidirectional_flow(tmp_path: Path) -> None:
    duals = [(1, 1, 1, 3, -50.0)]  # L2 block 1 exposed
    flown = [(1, 1, 1, 2, 5.0)]  # flow_p = 25, flow_n = 5
    res = _results(tmp_path, duals, flow=_FLOW, loss=_LOSS, flown=flown)
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["phantom"] == {"available": True, "cells": 1}
    assert stats["status"] == "WARN"
    assert stats["top_lines"][0]["phantom_cells"] == 1
    lines = format_exposure_lines(stats)
    assert "phantom bidirectional flow: 1 cell(s)" in lines


def test_missing_loss_reports_not_available(tmp_path: Path) -> None:
    res = _results(tmp_path, [(1, 1, 1, 1, -30.0)], flow=_FLOW)
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "EXPOSED"
    assert stats["realised"] == {
        "available": False,
        "cells": None,
        "excess_mwh": None,
        "idle_cells": None,
    }
    assert "realised loss not available" in stats["message"]
    assert LOSS_NA in format_exposure_lines(stats)


@pytest.mark.parametrize("missing", ["Bus/balance_dual", "Line/flow_sol"])
def test_missing_columns_report_not_available(tmp_path: Path, missing: str) -> None:
    res = _results(tmp_path, [(1, 1, 1, 1, -30.0)], flow=_FLOW, loss=_LOSS)
    target = res / (missing + ".parquet")
    for path in sorted(target.rglob("*"), reverse=True):
        if path.is_file():
            path.unlink()
        else:
            path.rmdir()
    target.rmdir()
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "N/A"
    assert stats["message"].startswith("loss thermal cost exposure: not available")
    assert missing in stats["message"]
    assert "--write-out" in stats["message"]
    findings, _ = check_loss_thermal_cost_exposure(res, _PLANNING)
    assert [f.severity for f in findings] == ["INFO"]


def test_no_lossy_line_is_not_available(tmp_path: Path) -> None:
    planning = copy.deepcopy(_PLANNING)
    planning["system"]["line_array"] = planning["system"]["line_array"][2:]
    res = _results(tmp_path, [(1, 1, 1, 1, -30.0)], flow=_FLOW)
    stats = compute_loss_thermal_cost_exposure(res, planning)
    assert stats["status"] == "N/A"
    assert "no lossy line" in stats["message"]


def test_no_matching_partition_is_not_available(tmp_path: Path) -> None:
    res = tmp_path / "results"
    _write(res / "Bus" / "balance_dual", [(1, 1, 1, 1, -30.0)], scene=1)
    _write(res / "Line" / "flow_sol", _FLOW, scene=0)
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "N/A"
    assert "no (line, block) cell" in stats["message"]


def test_wide_layout_and_unweighted(tmp_path: Path) -> None:
    planning = copy.deepcopy(_PLANNING)
    del planning["simulation"]
    res = tmp_path / "results"
    _write_wide(
        res / "Bus" / "balance_dual",
        pd.DataFrame(
            {
                "scenario": [1, 1],
                "stage": [1, 1],
                "block": [1, 2],
                "uid:1": [-30.0, 5.0],
                "uid:2": [10.0, 5.0],
                "uid:3": [1.0, 1.0],
                "uid:99": [-1e6, -1e6],
            }
        ),
    )
    _write_wide(
        res / "Line" / "flow_sol",
        pd.DataFrame({"block": [1, 2], "uid:1": [10.0, 10.0], "uid:2": [0.0, 0.0]}),
    )
    _write_wide(
        res / "Line" / "loss_sol",
        pd.DataFrame({"block": [1, 2], "uid:1": [1.0, 1.0], "uid:2": [0.0, 0.0]}),
    )
    stats = compute_loss_thermal_cost_exposure(res, planning)
    assert not stats["weighted"]
    assert stats["status"] == "EXPOSED"
    assert stats["exposed_cells"] == 1
    assert "line-blocks (unweighted)" in stats["message"]


def test_wide_without_line_columns(tmp_path: Path) -> None:
    res = tmp_path / "results"
    _write(res / "Bus" / "balance_dual", [(1, 1, 1, 1, -30.0)])
    _write_wide(res / "Line" / "flow_sol", pd.DataFrame({"block": [1], "uid:77": [1]}))
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "N/A"


def test_csv_shards_are_matched(tmp_path: Path) -> None:
    res = tmp_path / "results"
    for stem, rows in (
        ("Bus/balance_dual", [(1, 1, 1, 1, -30.0)]),
        ("Line/flow_sol", _FLOW),
        ("Line/loss_sol", _LOSS),
    ):
        path = res / f"{stem}_s0_p0.csv"
        path.parent.mkdir(parents=True, exist_ok=True)
        pd.DataFrame(
            rows, columns=["scenario", "stage", "block", "uid", "value"]
        ).to_csv(path, index=False)
    stats = compute_loss_thermal_cost_exposure(res, _PLANNING)
    assert stats["status"] == "WARN"
    assert stats["exposed_cells"] == 1


def test_run_all_checks_and_cli_summary(tmp_path: Path) -> None:
    res = _results(tmp_path, [(1, 1, 1, 1, -30.0)], flow=_FLOW, loss=_LOSS)
    report = run_all_checks(res, _PLANNING)
    assert report.indicators["loss_thermal_cost_exposure"]["status"] == "WARN"
    assert summary_dict(report)["loss_thermal_cost_exposure"]["exposed_cells"] == 1
    off = run_all_checks(res, _PLANNING, loss_thermal_cost_exposure=False)
    assert "loss_thermal_cost_exposure" not in off.indicators

    case = tmp_path / "case.json"
    case.write_text(json.dumps(_PLANNING), encoding="utf-8")
    out = tmp_path / "summary.json"
    args = ["-r", str(res), "-j", str(case), "--no-color", "--summary-json", str(out)]
    with pytest.raises(SystemExit):
        main(args)
    assert json.loads(out.read_text())["loss_thermal_cost_exposure"]["status"] == "WARN"
    with pytest.raises(SystemExit):
        main([*args, "--no-loss-thermal-cost-exposure"])
    assert "loss_thermal_cost_exposure" not in json.loads(out.read_text())
