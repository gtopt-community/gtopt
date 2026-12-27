# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.bound_check."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.bound_check import (
    BlockResolver,
    BlockSched,
    StageBlocks,
    check_bounds,
    exceeds,
    stage_blocks,
)
from gtopt_shared.sanity_report import SanityReport, build_sanity_report

HIDDEN = (
    "Generator.pmin forces the unit on (hidden must-run); "
    "use Commitment.pmin for a conditional minimum"
)
FIXED_OFF = "Generator.pmin > 0 while the commitment is fixed off"


def _planning(**system: Any) -> dict[str, Any]:
    """Two chronological stages of two 1-h blocks (block uids 1..4)."""
    return {
        "options": {},
        "simulation": {
            "block_array": [{"uid": i, "duration": 1.0} for i in range(1, 5)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2, "chronological": True},
                {"uid": 2, "first_block": 2, "count_block": 2, "chronological": True},
            ],
        },
        "system": system,
    }


def _run(planning: dict[str, Any], case_dir: Path | None = None) -> SanityReport:
    report = SanityReport(case="t")
    check_bounds(report, planning, case_dir)
    return report


def _checks(report: SanityReport, category: str) -> dict[str, dict[str, Any]]:
    fnd = report.findings.get(category)
    if fnd is None:
        return {}
    return {f"{o['name']}|{o['check']}": o for o in fnd.offenders}


def _inv(report: SanityReport) -> dict[str, dict[str, Any]]:
    return _checks(report, "bound_inversion")


def _sus(report: SanityReport) -> dict[str, dict[str, Any]]:
    return _checks(report, "bound_suspect")


def _write(path: Path, rows: list[tuple[int, int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame(rows, columns=["stage", "block", "uid", "value"])
    if path.suffix == ".csv":
        df.to_csv(path, index=False)
    else:
        df.to_parquet(path, index=False)


# -- helpers ---------------------------------------------------------------


def test_exceeds_slack() -> None:
    assert exceeds(26.29, 25.0)
    assert not exceeds(25.0 + 1e-9, 25.0)
    assert not exceeds(1.0, 1.0)


def test_stage_blocks_active_and_open_count() -> None:
    planning = {
        "simulation": {
            "block_array": [{"uid": 1}, {"uid": 2, "duration": 2.0}, {"uid": 3}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 1, "active": 0},
                {"uid": 2, "first_block": 1},
            ],
        }
    }
    stages = stage_blocks(planning)
    assert [s.uid for s in stages] == [2]
    assert stages[0].blocks == [2, 3]
    assert stages[0].durations == [2.0, 1.0]
    assert not stages[0].chronological
    assert not stage_blocks({})


def test_block_sched_kinds() -> None:
    st = StageBlocks(uid=1, blocks=[1, 2])
    assert BlockSched().at(st, 0, 0) is None
    assert not BlockSched(kind="unknown").given
    grid = BlockSched(kind="grid", grid=[[1.0, None]])
    assert grid.at(st, 0, 0) == 1.0
    assert grid.at(st, 0, 1) is None
    assert grid.at(st, 0, 5) is None
    assert grid.at(st, 3, 0) is None
    per_stage = BlockSched(kind="grid", grid=[[7.0]], per_stage=True)
    assert per_stage.at(st, 0, 1) == 7.0
    nan = BlockSched(
        kind="file", cells={(1, 1): float("nan")}, has_stage=True, has_block=True
    )
    assert nan.at(st, 0, 0) is None
    assert nan.at(st, 0, 1) == 0.0  # sparse zero
    flat = BlockSched(kind="file", cells={(0, 0): 3.0})
    assert flat.at(st, 0, 1) == 3.0


def test_resolver_inline_and_unknown(tmp_path: Path) -> None:
    res = BlockResolver(tmp_path, [StageBlocks(uid=1, blocks=[1])])
    assert res.resolve("Generator", None, 1).kind == "unset"
    assert res.resolve("Generator", True, 1).scalar == 1.0
    assert res.resolve("Generator", float("nan"), 1).kind == "unknown"
    assert res.resolve("Generator", {"x": 1}, 1).kind == "unknown"
    vec = res.resolve("Generator", [1, 0], 1)
    assert vec.per_stage and vec.grid == [[1.0], [0.0]]
    missing = res.resolve("Generator", "nope", 1)
    assert missing.kind == "unknown" and missing.source == "file Generator/nope"
    # cached negative lookup
    assert res.resolve("Generator", "nope", 1).kind == "unknown"
    assert res.resolve("Generator", "nope", "named").kind == "unknown"


def test_resolver_tables(tmp_path: Path) -> None:
    _write(tmp_path / "Generator" / "pmax.parquet", [(1, 1, 5, 2.0)])
    _write(tmp_path / "Other" / "cap.csv", [(1, 1, 9, 4.0)])
    (tmp_path / "Generator" / "wide.csv").write_text("stage,block,uid:5\n1,1,3\n")
    (tmp_path / "Generator" / "scen.csv").write_text(
        "scenario,stage,block,uid,value\n1,1,1,5,3\n"
    )
    (tmp_path / "Generator" / "scen2.csv").write_text(
        "scenario,stage,block,uid,value\n1,1,1,5,3\n2,1,1,5,4\n"
    )
    (tmp_path / "Generator" / "bad.parquet").write_text("not parquet")
    (tmp_path / "Generator" / "flat.csv").write_text("uid,value\n5,6\n")
    res = BlockResolver(tmp_path, [StageBlocks(uid=1, blocks=[1, 2])], "csv")
    st = res.stages[0]
    pmax = res.resolve("Generator", "pmax", 5)
    assert pmax.kind == "file" and pmax.at(st, 0, 0) == 2.0
    assert pmax.at(st, 0, 1) == 0.0
    over = res.resolve("Generator", "Other@cap#9", 1)
    assert over.kind == "file" and over.at(st, 0, 0) == 4.0
    assert over.source == "file Other/cap"
    assert res.resolve("Generator", "pmax", 6).kind == "unknown"
    assert res.resolve("Generator", "wide", 5).kind == "unknown"
    # one scenario is read, as the LP does; two give two rows per cell
    assert res.resolve("Generator", "scen", 5).at(st, 0, 0) == 3.0
    assert res.resolve("Generator", "scen2", 5).kind == "unknown"
    assert res.resolve("Generator", "bad", 5).kind == "unknown"
    flat = res.resolve("Generator", "flat", 5)
    assert flat.at(st, 0, 1) == 6.0
    # '#' that is not a uid stays in the field name
    assert res.resolve("Generator", "x#y", 5).source == "file Generator/x#y"


def test_from_planning_without_case_dir() -> None:
    res = BlockResolver.from_planning(
        {"options": {"input_directory": "in", "input_format": "csv"}}, None
    )
    assert res.input_root == Path("in")
    assert res.input_format == "csv"


# -- checks ----------------------------------------------------------------


def test_generator_checks(tmp_path: Path) -> None:
    _write(
        tmp_path / "Generator" / "pmax.parquet",
        [(1, 1, 1, 240.0), (1, 2, 1, 240.0), (2, 3, 1, 0.0)],
    )
    planning = _planning(
        generator_array=[
            {
                "uid": 1,
                "name": "g_thermal_1",
                "capacity": 240.0,
                "pmin": 30.0,
                "pmax": "pmax",
            },
            {"uid": 2, "name": "soft", "pmin": 5, "pmax": 0, "pmin_fcost": 10},
            {"uid": 3, "name": "over", "capacity": 10, "pmax": 12},
            {"uid": 4, "name": "off", "pmin": 5, "pmax": 1, "active": 0},
            {
                "uid": 5,
                "name": "stage2_off",
                "pmin": 5,
                "pmax": [[9, 9], [1, 1]],
                "active": [1, 0],
            },
            {"uid": 6, "name": "exp", "capacity": 0, "expcap": 5, "pmin": 2},
            {"uid": 7, "name": "nothing"},
            {"uid": 8, "name": "zero_pmin", "pmin": 0, "pmax": 0},
        ]
    )
    report = _run(planning, tmp_path)
    inv = _inv(report)
    assert set(inv) == {"g_thermal_1|Generator.pmin > Generator.pmax"}
    item = inv["g_thermal_1|Generator.pmin > Generator.pmax"]
    assert item["blocks"] == 2
    assert "file Generator/pmax" in item["detail"]
    assert "stage 2 block 3" in item["detail"]
    assert set(_sus(report)) == {"over|Generator.pmax above Generator.capacity"}


def test_commitment_checks(tmp_path: Path) -> None:
    _write(tmp_path / "Commitment" / "fixed_status.csv", [(2, 4, 40, 1.0)])
    gens = [
        {"uid": 1765, "name": "ENAP", "capacity": 25.0},
        {"uid": 2, "name": "zero", "pmax": 0.0},
        {"uid": 3, "name": "big", "capacity": 100.0, "pmin": 30.0},
        {"uid": 4, "name": "nopmax"},
    ]
    commits = [
        {
            "uid": 316,
            "name": "uc_ENAP",
            "generator": 1765,
            "pmin": 26.29,
            "must_run": True,
            "initial_status": 1,
            "initial_power": 26.3,
        },
        {
            "uid": 40,
            "name": "uc_pinned",
            "generator": "ENAP",
            "pmin": 26.29,
            "fixed_status": "fixed_status",
        },
        {"uid": 41, "name": "uc_zero", "generator": 2, "must_run": True},
        {"uid": 42, "name": "uc_neg", "generator": 3, "initial_power": -1.0},
        {
            "uid": 43,
            "name": "uc_rd",
            "generator": 1765,
            "must_run": True,
            "initial_status": 1,
            "initial_power": 40.0,
            "ramp_down": 5.0,
        },
        {
            "uid": 44,
            "name": "uc_ramp",
            "generator": 3,
            "must_run": True,
            "initial_status": 1,
            "initial_power": 5.0,
            "ramp_up": 3.0,
            "pmin": 40,
        },
        {"uid": 45, "name": "uc_demand", "generator": 3, "demand": 1},
        {"uid": 46, "name": "uc_missing", "generator": 999},
        {"uid": 47, "name": "uc_nopmax", "generator": 4, "pmin": 3},
        {
            "uid": 48,
            "name": "uc_inactive",
            "generator": 1765,
            "pmin": 30,
            "must_run": True,
            "active": 0,
        },
        {
            "uid": 49,
            "name": "uc_cold",
            "generator": 3,
            "initial_status": 0,
            "ramp_up": 1.0,
        },
        {"uid": 50, "name": "uc_noramp", "generator": 3, "initial_status": 1},
    ]
    report = _run(_planning(generator_array=gens, commitment_array=commits), tmp_path)
    inv = _inv(report)
    sus = _sus(report)
    assert "uc_ENAP|Commitment.pmin > effective Generator pmax (forced on)" in inv
    assert (
        inv["uc_ENAP|Commitment.pmin > effective Generator pmax (forced on)"]["blocks"]
        == 4
    )
    assert "uc_pinned|Commitment.pmin > effective Generator pmax (forced on)" in inv
    assert (
        "stage 2 block 4"
        in inv["uc_pinned|Commitment.pmin > effective Generator pmax (forced on)"][
            "detail"
        ]
    )
    assert (
        "uc_pinned|Commitment.pmin > effective Generator pmax (unit cannot start)"
        in sus
    )
    assert "uc_zero|forced on with Generator pmax = 0" in sus
    assert "uc_neg|Commitment.initial_power < 0" in inv
    assert (
        "uc_rd|Commitment.initial_power above effective Generator pmax beyond Commitment.ramp_down"
        in inv
    )
    assert "uc_ENAP|Commitment.initial_power above effective Generator pmax" in sus
    assert "uc_ramp|block-1 floor out of Commitment.ramp_up reach" in sus
    assert "uc_ramp|Commitment.pmin > effective Generator pmax (forced on)" not in inv
    assert not any(
        k.startswith(
            (
                "uc_demand",
                "uc_missing",
                "uc_nopmax",
                "uc_inactive",
                "uc_cold",
                "uc_noramp",
            )
        )
        and "hidden must-run" not in k
        for k in {**inv, **sus}
    )
    # Generator.pmin 30 of 'big' on its committed units: hidden must-run
    assert "uc_cold|" + HIDDEN in sus


def test_commitment_on_inactive_generator_and_no_stage() -> None:
    planning = _planning(
        generator_array=[{"uid": 1, "name": "g", "pmax": 1.0, "active": 0}],
        commitment_array=[
            {"uid": 2, "name": "uc", "generator": 1, "pmin": 5, "must_run": True}
        ],
    )
    assert not _inv(_run(planning))
    planning["simulation"]["stage_array"] = []
    planning["system"]["commitment_array"][0]["initial_power"] = 9.0
    planning["system"]["generator_array"][0].pop("active")
    assert not _inv(_run(planning))


def test_demand_line_waterway_reserve() -> None:
    planning = _planning(
        demand_array=[
            {"uid": 1, "name": "d1", "lmax": [[10, 0], [10, 10]], "lmin": 12},
            {"uid": 2, "name": "d2", "lmax": 10},
            {"uid": 3, "name": "d3", "lmin": 1, "capacity": 5, "expcap": 1},
        ],
        line_array=[
            {
                "uid": 1,
                "name": "l1",
                "tmax_ab": 10,
                "tmax_ba": -20,
                "min_flow": 5,
                "max_flow": 3,
                "overload_min_rating": -1,
                "overload_max_rating": 2,
            },
            {"uid": 2, "name": "l2", "tmax_ab": 10, "tmax_ba": -20, "in_service": 0},
            {"uid": 3, "name": "l3"},
        ],
        waterway_array=[
            {"uid": 1, "name": "w1", "fmin": 10, "capacity": 8},
            {"uid": 2, "name": "w2", "fmin": 10, "fmax": 8, "fmin_fcost": 5},
            {"uid": 3, "name": "w3", "fmin": 0, "fmax": 8},
            {"uid": 4, "name": "w4"},
            {"uid": 5, "name": "w5", "fmin": 3},
        ],
        reserve_provision_array=[
            {
                "uid": 1,
                "name": "rp",
                "urmin": 10,
                "urmax": 5,
                "drmin": 1,
                "drmax": 5,
                "output_min": 60,
                "output_max": 35,
            },
            {"uid": 2, "name": "rp0"},
        ],
    )
    inv = _inv(_run(planning))
    assert inv["d1|Demand.lmin > Demand.lmax"]["blocks"] == 3
    assert "l1|-Line.tmax_ba > Line.tmax_ab" in inv
    assert "l1|Line.min_flow > Line.max_flow" in inv
    assert "l1|Line.min_overload_rating > Line.max_overload_rating" not in inv
    assert not any(k.startswith("l2") for k in inv)
    assert "w1|Waterway.fmin > Waterway.capacity" in inv
    assert not any(k.startswith(("w2", "w3", "w5")) for k in inv)
    assert "rp|ReserveProvision.urmin > ReserveProvision.urmax" in inv
    assert "rp|ReserveProvision.drmin > ReserveProvision.drmax" not in inv
    assert "rp|ReserveProvision.output_min > ReserveProvision.output_max" in inv


def test_storage_checks() -> None:
    planning = _planning(
        reservoir_array=[
            {
                "uid": 1,
                "name": "r1",
                "capacity": 100,
                "emin": [[10, 10], [10, 120]],
                "eini": 150,
                "efin": 110,
                "fmin": 5,
                "fmax": 1,
            },
            {
                "uid": 2,
                "name": "r2",
                "emin": 10,
                "eini": 5,
                "efin": 500,
                "efin_cost": 10,
                "emax": 100,
            },
        ],
        battery_array=[
            {
                "uid": 3,
                "name": "bess",
                "capacity": 50,
                "emin": 60,
                "pmin_charge": 4,
                "pmax_charge": 2,
                "pmin_discharge": 1,
                "pmax_discharge": 2,
            },
            {"uid": 4, "name": "bexp", "capacity": 50, "expcap": 10, "emin": 60},
        ],
    )
    report = _run(planning)
    inv, sus = _inv(report), _sus(report)
    assert "r1|Reservoir.emin > Reservoir.capacity" in inv
    assert "r1|Reservoir.eini > Reservoir.capacity" in sus
    assert "r1|Reservoir.efin > Reservoir.capacity" in inv
    assert "r1|Reservoir.fmin > Reservoir.fmax" in inv
    assert "r2|Reservoir.eini < Reservoir.emin" in sus
    assert "r2|Reservoir.efin > Reservoir.emax (soft efin)" in sus
    assert "bess|Battery.emin > Battery.capacity" in inv
    assert "bess|Battery.pmin_charge > Battery.pmax_charge" in inv
    assert "bess|Battery.pmin_discharge > Battery.pmax_discharge" not in inv
    assert not any(k.startswith("bexp") for k in inv)


def test_storage_without_stages() -> None:
    planning = _planning(
        reservoir_array=[
            {"uid": 1, "name": "r", "eini": 5, "emax": 1, "fmin": 2, "fmax": 1}
        ]
    )
    planning["simulation"]["stage_array"] = []
    assert not _inv(_run(planning))


def test_mode_off_skips() -> None:
    planning = _planning(
        generator_array=[{"uid": 1, "name": "g", "pmin": 5, "pmax": 1}]
    )
    planning["options"] = {"sanity_options": {"bound_check": "off"}}
    report = _run(planning)
    assert "bound_inversion" not in report.findings


def test_build_sanity_report_integration(tmp_path: Path) -> None:
    planning = _planning(
        bus_array=[{"uid": 1, "name": "b1"}],
        generator_array=[{"uid": 7, "name": "ENAP", "capacity": 25.0}],
        commitment_array=[
            {
                "uid": 1,
                "name": "uc_ENAP",
                "generator": 7,
                "pmin": 26.29,
                "must_run": True,
            }
        ],
    )
    (tmp_path / "case.json").write_text(json.dumps(planning))
    report = build_sanity_report(planning, tmp_path)
    flagged = report.flagged
    assert flagged["bound_inversion"].count == 1
    assert flagged["bound_inversion"].offenders[0]["kind"] == "Commitment"


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
def test_out_of_service_pattern_from_files(tmp_path: Path, fmt: str) -> None:
    _write(
        tmp_path / "Generator" / f"pmin.{fmt}",
        [(1, b, 3, 30.0) for b in (1, 2)] + [(2, b, 3, 30.0) for b in (3, 4)],
    )
    _write(tmp_path / "Generator" / f"pmax.{fmt}", [(1, 1, 3, 240.0), (1, 2, 3, 240.0)])
    planning = _planning(
        generator_array=[
            {"uid": 3, "name": "g_thermal_1", "pmin": "pmin", "pmax": "pmax"}
        ]
    )
    planning["options"] = {"input_format": fmt}
    inv = _inv(_run(planning, tmp_path))
    assert inv["g_thermal_1|Generator.pmin > Generator.pmax"]["blocks"] == 2


def test_generator_pmin_vs_commitment_pmin() -> None:
    """Generator.pmin (unconditional) and Commitment.pmin (pmin·u) apart."""
    gens = [
        {"uid": 1, "name": "g_hidden", "capacity": 25.0, "pmin": 10.0},
        {"uid": 2, "name": "g_off", "capacity": 25.0, "pmin": 10.0},
        {"uid": 3, "name": "g_both", "capacity": 25.0, "pmin": 30.0},
        {"uid": 4, "name": "g_soft", "capacity": 25.0, "pmin": 10.0, "pmin_fcost": 5.0},
    ]
    commits = [
        {"uid": 11, "name": "uc_hidden", "generator": 1, "pmin": 5.0},
        {
            "uid": 12,
            "name": "uc_off",
            "generator": 2,
            "fixed_status": [[1.0, 0.0], [-1.0, -1.0]],
        },
        {"uid": 13, "name": "uc_both", "generator": 3, "pmin": 26.29, "must_run": True},
        {"uid": 14, "name": "uc_soft", "generator": 4},
    ]
    report = _run(_planning(generator_array=gens, commitment_array=commits))
    inv, sus = _inv(report), _sus(report)
    assert sus["uc_hidden|" + HIDDEN]["blocks"] == 4
    assert (
        "Generator.pmin 10 [scalar] of 'g_hidden'"
        in (sus["uc_hidden|" + HIDDEN]["detail"])
    )
    off = inv["uc_off|" + FIXED_OFF]
    assert off["blocks"] == 1
    assert "stage 1 block 2" in off["detail"]
    assert "Commitment.fixed_status 0 [inline]" in off["detail"]
    assert sus["uc_off|" + HIDDEN]["blocks"] == 3
    assert "g_both|Generator.pmin > Generator.capacity" in inv
    both = inv["uc_both|Commitment.pmin > effective Generator pmax (forced on)"]
    assert "Commitment.pmin 26.29 [scalar]" in both["detail"]
    assert not any(k.startswith("uc_soft") for k in {**inv, **sus})


def test_hydro_generator_pmin_is_not_a_hidden_must_run() -> None:
    """A Turbine's generator carries Generator.pmin legitimately."""
    gens = [
        {"uid": 1, "name": "g_hydro", "capacity": 25.0, "pmin": 10.0},
        {"uid": 2, "name": "g_hydro2", "capacity": 25.0, "pmin": 30.0},
    ]
    commits = [
        {"uid": 11, "name": "uc_hydro", "generator": 1},
        {"uid": 12, "name": "uc_hydro2", "generator": "g_hydro2"},
    ]
    turbines = [
        {"uid": 1, "name": "t1", "generator": 1},
        {"uid": 2, "name": "t2", "generator": "g_hydro2"},
    ]
    report = _run(
        _planning(
            generator_array=gens, commitment_array=commits, turbine_array=turbines
        )
    )
    inv, sus = _inv(report), _sus(report)
    assert not any("hidden must-run" in k for k in sus)
    assert "g_hydro2|Generator.pmin > Generator.capacity" in inv
