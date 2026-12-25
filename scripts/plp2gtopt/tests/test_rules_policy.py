# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hard-first hydro rules of plp2gtopt (``--rules-mode``).

Synthetic case: 2 stages x 2 blocks of 1000 h, fcr = 0.001 (1 m3/s over
a block = 1 hm3); reservoir R --turbine G--> J; natural inflow at R is
10 m3/s in hydrology 1 and 2 m3/s in hydrology 2, 1 m3/s joins at J.
"""

from __future__ import annotations

import json
import subprocess
import sys
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared import output_reader
from plp2gtopt.main import build_options, make_parser
from plp2gtopt.rules_policy import (
    PMIN_CLASSES,
    REPORT_FILE,
    RulesPolicy,
    apply_cost_eps,
    apply_rules_policy,
)

_MIN = Path(__file__).resolve().parents[2] / "cases" / "plp_min_1bus"


def _write(root: Path, cls: str, stem: str, df: pd.DataFrame) -> None:
    (root / cls).mkdir(parents=True, exist_ok=True)
    df.to_parquet(root / cls / f"{stem}.parquet")


def _planning(root: Path, **res_kw: Any) -> dict[str, Any]:
    rows = []
    for s, q_r in enumerate((10.0, 2.0)):
        for b in range(4):
            rows.append((s + 1, b // 2 + 1, b + 1, 1, q_r))
            rows.append((s + 1, b // 2 + 1, b + 1, 2, 1.0))
    _write(
        root,
        "Flow",
        "discharge",
        pd.DataFrame(rows, columns=["scenario", "stage", "block", "uid", "value"]),
    )
    reservoir = {
        "uid": 1,
        "name": "R",
        "junction": "R",
        "eini": 0.0,
        "emax": 100.0,
        "flow_conversion_rate": 0.001,
    }
    reservoir.update(res_kw)
    return {
        "options": {"model_options": {}},
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 1000.0} for b in range(4)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2},
                {"uid": 2, "first_block": 2, "count_block": 2},
            ],
            "scenario_array": [{"uid": 1}, {"uid": 2}],
        },
        "system": {
            "junction_array": [{"name": "R"}, {"name": "J"}],
            "turbine_array": [
                {
                    "name": "G",
                    "generator": "G",
                    "junction_a": "R",
                    "junction_b": "J",
                    "production_factor": 2.0,
                }
            ],
            "generator_array": [],
            "reservoir_array": [reservoir],
            "flow_right_array": [],
            "flow_array": [
                {"uid": 1, "junction": "R", "discharge": "discharge"},
                {"uid": 2, "junction": "J", "discharge": "discharge"},
            ],
        },
    }


def _run(planning: dict[str, Any], root: Path, **opts: Any) -> list[dict[str, Any]]:
    return apply_rules_policy(planning, {"output_dir": root, **opts})


def _by_kind(report: list[dict[str, Any]], kind: str) -> dict[str, Any]:
    return next(r for r in report if r["kind"] == kind)


def test_legacy_is_a_noop(tmp_path: Path) -> None:
    planning = _planning(tmp_path)
    planning["system"]["generator_array"] = [
        {"uid": 5, "name": "G", "pmin": 1.0, "pmin_fcost": 200.0}
    ]
    assert not _run(planning, tmp_path, rules_mode="legacy")
    assert planning["system"]["generator_array"][0]["pmin_fcost"] == 200.0
    assert not (tmp_path / REPORT_FILE).exists()


def test_unknown_mode_raises(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="unknown rules_mode"):
        _run(_planning(tmp_path), tmp_path, rules_mode="soft")


def test_no_blocks_no_report(tmp_path: Path) -> None:
    assert not _run({"system": {}}, tmp_path)


def test_cost_eps() -> None:
    mo: dict[str, Any] = {"loss_thermal_cost": 0.0}
    apply_cost_eps(mo, "hard_first")
    assert mo == {"loss_thermal_cost": 0.0, "battery_cost_eps": 0.1}
    legacy: dict[str, Any] = {}
    apply_cost_eps(legacy, "legacy")
    assert not legacy


def test_hydro_pmin_hard_when_deliverable(tmp_path: Path) -> None:
    planning = _planning(tmp_path, eini=10.0)
    gen = {"uid": 5, "name": "G", "pmin": 4.0, "pmin_fcost": 200.0}
    planning["system"]["generator_array"] = [gen]
    report = _run(planning, tmp_path)
    assert "pmin_fcost" not in gen and gen["pmin"] == 4.0
    entry = _by_kind(report, "hydro_pmin")
    assert entry["action"] == "hard" and entry["unit"] == "MW"
    saved = json.loads((tmp_path / REPORT_FILE).read_text(encoding="utf-8"))
    assert saved["rules_mode"] == "hard_first"
    assert saved["infeasible_rules"] == "adjust"


@pytest.mark.parametrize("mode", ["adjust", "split"])
def test_hydro_pmin_clipped(tmp_path: Path, mode: str) -> None:
    # 10 MW / pf 2 = 5 m3/s at R; hydrology 2 brings 2 m3/s, no storage.
    planning = _planning(tmp_path)
    gen = {"uid": 5, "name": "G", "pmin": 10.0, "pmin_fcost": 200.0}
    planning["system"]["generator_array"] = [gen]
    report = _run(planning, tmp_path, infeasible_rules=mode)
    assert gen["pmin"] == "pmin_rules" and "pmin_fcost" not in gen
    df = pd.read_parquet(tmp_path / "Generator" / "pmin_rules.parquet")
    assert df["value"].tolist() == pytest.approx([4.0] * 4)
    entry = _by_kind(report, "hydro_pmin")
    assert entry["action"] == "adjusted"
    assert entry["max_gap"] == pytest.approx(6.0)
    assert entry["worst_scenarios"] == [2]
    assert entry["clipped"][0] == {
        "at": 0,
        "rule": 10.0,
        "deliverable": 4.0,
        "scenario": 2,
    }
    assert ("note" in entry) is (mode == "split")


def test_hydro_pmin_without_scalar_pf(tmp_path: Path) -> None:
    planning = _planning(tmp_path)
    planning["system"]["turbine_array"][0]["production_factor"] = "pf"
    gen = {"uid": 5, "name": "G", "pmin": 10.0, "pmin_fcost": 200.0}
    other = {"uid": 6, "name": "H", "pmin": 1.0}
    planning["system"]["generator_array"] = ["bogus", gen, other]
    report = _run(planning, tmp_path)
    assert "pmin_fcost" not in gen and gen["pmin"] == 10.0
    assert "not screened" in _by_kind(report, "hydro_pmin")["note"]


def _fmin_right(root: Path, value: float) -> dict[str, Any]:
    name = "W_fmin_as_flow_right"
    rows = [(b // 2 + 1, b + 1, 9, value) for b in range(4)]
    _write(
        root,
        "FlowRight",
        name,
        pd.DataFrame(rows, columns=["stage", "block", "uid", "value"]),
    )
    return {
        "uid": 9,
        "name": name,
        "junction_a": "J",
        "direction": -1,
        "target": name,
        "fcost": 25200.0,
    }


def _with_waterway(planning: dict[str, Any]) -> dict[str, Any]:
    planning["system"]["waterway_array"] = [
        {"uid": 7, "name": "W", "junction_a": "R", "junction_b": "J", "fmin": 0.0}
    ]
    return planning


def test_waterway_fmin_hard(tmp_path: Path) -> None:
    planning = _with_waterway(_planning(tmp_path))
    fr = _fmin_right(tmp_path, 2.0)
    planning["system"]["flow_right_array"] = [fr]
    report = _run(planning, tmp_path)
    # back on the waterway (a forced consumptive FlowRight would take
    # the minimum flow out of the river); the FlowRight is gone
    assert not planning["system"]["flow_right_array"]
    ww = planning["system"]["waterway_array"][0]
    assert ww["fmin"] == "fmin_rules"
    df = pd.read_parquet(tmp_path / "Waterway" / "fmin_rules.parquet")
    assert df["uid"].tolist() == [7] * 4
    assert df["value"].tolist() == pytest.approx([2.0] * 4)
    entry = _by_kind(report, "waterway_fmin")
    assert entry["action"] == "hard" and entry["element"] == "W"


@pytest.mark.parametrize("mode", ["adjust", "split"])
def test_waterway_fmin_adjusted(tmp_path: Path, mode: str) -> None:
    planning = _with_waterway(_planning(tmp_path))
    fr = _fmin_right(tmp_path, 5.0)
    planning["system"]["flow_right_array"] = [fr]
    report = _run(planning, tmp_path, infeasible_rules=mode)
    df = pd.read_parquet(tmp_path / "Waterway" / "fmin_rules.parquet")
    # screened at the waterway's upstream junction R: 2 m3/s, no storage
    assert df["value"].tolist() == pytest.approx([2.0] * 4)
    entry = _by_kind(report, "waterway_fmin")
    assert entry["action"] == "adjusted"
    assert ("split has no two-level form" in entry["note"]) is (mode == "split")


def test_waterway_fmin_without_waterway(tmp_path: Path) -> None:
    planning = _planning(tmp_path)
    fr = _fmin_right(tmp_path, 2.0)
    planning["system"]["flow_right_array"] = [fr]
    report = _run(planning, tmp_path)
    assert planning["system"]["flow_right_array"] == [fr] and "fcost" in fr
    assert _by_kind(report, "waterway_fmin")["action"] == "kept_soft"


def _classified(root: Path, name: str, **res_kw: Any) -> dict[str, Any]:
    """Case of _planning with G renamed to a classified PLP plant."""
    planning = _planning(root, **res_kw)
    turbine = planning["system"]["turbine_array"][0]
    turbine.update(name=name, generator=name)
    planning["system"]["generator_array"] = [
        {"uid": 5, "name": name, "pmin": 4.0, "pmin_fcost": 200.0}
    ]
    return planning


def test_pmin_classes() -> None:
    classes = {name: cls for name, (cls, _) in PMIN_CLASSES.items()}
    assert classes["PALMUCHO"] == "ecological_flow"
    assert classes["ANTUCO"] == classes["ANGOSTURA"] == "cen_operating_min"
    assert {n for n, c in classes.items() if c == "disguised_min_flow"} == {
        "PANGUE",
        "PILMAIQUEN",
        "MACHICURA",
        "ABANICO",
    }
    assert all(evidence for _, evidence in PMIN_CLASSES.values())


def test_pmin_as_min_flow_counts_spill(tmp_path: Path) -> None:
    planning = _classified(
        tmp_path, "PANGUE", eini=10.0, spill_junction="J", spillway_cost=0.0
    )
    planning["system"]["waterway_array"] = [
        {"uid": 7, "name": "PANGUE_ver", "junction_a": "R", "junction_b": "J"},
        {"uid": 8, "name": "other", "junction_a": "R", "junction_b": "X"},
    ]
    planning["system"]["user_constraint_array"] = [{"uid": 9600, "name": "u"}]
    report = _run(planning, tmp_path)
    gen = planning["system"]["generator_array"][0]
    assert gen["pmin"] == 0.0 and "pmin_fcost" not in gen
    uc = planning["system"]["user_constraint_array"][-1]
    assert uc["name"] == "PANGUE_min_flow" and uc["uid"] == 9601
    assert uc["expression"] == (
        "turbine('PANGUE').flow + waterway('PANGUE_ver').flow"
        " + reservoir('R').drain >= 0"
    )
    assert uc["rhs"] == "pmin_min_flow" and uc["constraint_type"] == "raw"
    df = pd.read_parquet(tmp_path / "UserConstraint" / "pmin_min_flow.parquet")
    assert df["uid"].tolist() == [9601] * 4
    assert df["value"].tolist() == pytest.approx([2.0] * 4)  # 4 MW / pf 2
    entry = _by_kind(report, "hydro_min_flow")
    assert entry["action"] == "hard" and entry["unit"] == "m3/s"
    assert entry["pmin_class"] == "disguised_min_flow" and entry["evidence"]


def test_pmin_min_flow_no_spill_elsewhere(tmp_path: Path) -> None:
    # the reservoir spills to the sink / another branch: not counted
    planning = _classified(tmp_path, "PALMUCHO", spill_junction="SINK")
    planning["system"]["generator_array"][0]["pmin"] = 10.0
    report = _run(planning, tmp_path, infeasible_rules="split")
    uc = planning["system"]["user_constraint_array"][0]
    assert uc["uid"] == 9500
    assert uc["expression"] == "turbine('PALMUCHO').flow >= 0"
    df = pd.read_parquet(tmp_path / "UserConstraint" / "pmin_min_flow.parquet")
    assert df["value"].tolist() == pytest.approx([2.0] * 4)  # 5 -> 2 m3/s
    entry = _by_kind(report, "hydro_min_flow")
    assert entry["action"] == "adjusted" and "two-level" in entry["note"]
    assert entry["pmin_class"] == "ecological_flow"


def test_pmin_min_flow_waterway_turbine(tmp_path: Path) -> None:
    planning = _classified(tmp_path, "ABANICO", eini=10.0)
    turbine = planning["system"]["turbine_array"][0]
    for key in ("junction_a", "junction_b"):
        turbine.pop(key)
    turbine["waterway"] = "ABANICO_gen"
    planning["system"]["waterway_array"] = [
        {"uid": 7, "name": "ABANICO_gen", "junction_a": "R", "junction_b": "J"},
        {"uid": 8, "name": "ABANICO_ver", "junction_a": "R", "junction_b": "J"},
    ]
    _run(planning, tmp_path)
    uc = planning["system"]["user_constraint_array"][0]
    assert uc["expression"] == (
        "waterway('ABANICO_gen').flow + waterway('ABANICO_ver').flow >= 0"
    )


@pytest.mark.parametrize("name", ["ANTUCO", "PANGUE"])
def test_pmin_kept_as_pmin(tmp_path: Path, name: str) -> None:
    # operating minimum, or --pmin-min-flow off: a hard generator pmin
    planning = _classified(tmp_path, name, eini=10.0)
    report = _run(planning, tmp_path, pmin_min_flow="off")
    assert planning["system"]["generator_array"][0]["pmin"] == 4.0
    assert "user_constraint_array" not in planning["system"]
    entry = _by_kind(report, "hydro_pmin")
    assert entry["pmin_class"] == PMIN_CLASSES[name][0]
    saved = json.loads((tmp_path / REPORT_FILE).read_text(encoding="utf-8"))
    assert saved["pmin_min_flow"] == "off"


def test_inert_flow_right_cost_dropped(tmp_path: Path) -> None:
    planning = _planning(tmp_path)
    inert = {"uid": 3, "name": "D_irrigation_right", "fmin": 0.0, "fcost": 1.0}
    other = {"uid": 4, "name": "plain", "fmin": 1.0, "fcost": 1.0}
    planning["system"]["flow_right_array"] = ["bogus", inert, other]
    report = _run(planning, tmp_path)
    assert "fcost" not in inert and other["fcost"] == 1.0
    assert _by_kind(report, "flow_right_fcost")["action"] == "dropped_inert"


def _soft_floor(root: Path, values: list[float]) -> None:
    _write(
        root,
        "Reservoir",
        "soft_emin",
        pd.DataFrame({"stage": [1, 2], "uid": [1, 1], "value": values}),
    )


@pytest.mark.parametrize("mode", ["adjust", "split"])
@pytest.mark.parametrize("values", [[3.0, 10.0], [3.0, 5.0]])
def test_soft_emin_stays_soft(tmp_path: Path, mode: str, values: list[float]) -> None:
    """plpminembh (``soft_emin``) is PLP's ``vmh`` slack: never a hard floor.

    Whether or not the level is reachable, and in every
    ``--infeasible-rules`` mode, it stays a priced end-of-stage soft row
    and never reaches ``emin_rules``.
    """
    _soft_floor(tmp_path, values)
    planning = _planning(tmp_path, soft_emin="soft_emin", soft_emin_cost=10.0)
    res = planning["system"]["reservoir_array"][0]
    report = _run(planning, tmp_path, infeasible_rules=mode)
    assert res["soft_emin"] == "soft_emin" and res["soft_emin_cost"] == 10.0
    assert "emin" not in res
    assert not (tmp_path / "Reservoir" / "emin_rules.parquet").exists()
    entry = _by_kind(report, "soft_emin")
    assert entry["action"] == "kept_soft"
    assert entry["note"] == "plpminembh slack (stage end)"


def test_soft_emin_with_hard_emin_screens_only_hard(tmp_path: Path) -> None:
    """A hard emin next to a soft_emin: only the hard schedule is screened."""
    _soft_floor(tmp_path, [9.0, 9.0])
    planning = _planning(
        tmp_path, emin=[6.0, 6.0], soft_emin="soft_emin", soft_emin_cost=10.0
    )
    res = planning["system"]["reservoir_array"][0]
    report = _run(planning, tmp_path)
    assert res["emin"] == "emin_rules"
    df = pd.read_parquet(tmp_path / "Reservoir" / "emin_rules.parquet")
    # The clipped HARD emin (6 hm³ → deliverable), never the soft 9 hm³.
    assert max(df["value"].tolist()) <= 6.0
    assert res["soft_emin"] == "soft_emin" and res["soft_emin_cost"] == 10.0
    assert _by_kind(report, "emin")["action"] == "adjusted"
    assert _by_kind(report, "soft_emin")["action"] == "kept_soft"


def test_soft_storage_bounds_keeps_soft(tmp_path: Path) -> None:
    _soft_floor(tmp_path, [3.0, 10.0])
    planning = _planning(tmp_path, soft_emin="soft_emin", soft_emin_cost=10.0)
    res = planning["system"]["reservoir_array"][0]
    report = _run(planning, tmp_path, soft_storage_bounds=True)
    assert res["soft_emin_cost"] == 10.0 and "emin" not in res
    assert _by_kind(report, "soft_emin")["action"] == "kept_soft"


def test_hard_emin_screened(tmp_path: Path) -> None:
    planning = _planning(tmp_path, emin=[6.0, 6.0])
    res = planning["system"]["reservoir_array"][0]
    report = _run(planning, tmp_path)
    assert res["emin"] == "emin_rules"
    assert _by_kind(report, "emin")["max_gap"] == pytest.approx(2.0)
    reachable = _planning(tmp_path, emin=[0.0, 1.0])
    assert not _run(reachable, tmp_path)


def test_emin_reacts_to_downstream_floor(tmp_path: Path) -> None:
    # 2 m3/s turbined for G's pmin (4 MW / pf 2) leaves R only the
    # surplus of hydrology 2's 2 m3/s inflow: nothing to store.
    planning = _planning(tmp_path, emin=[0.0, 1.0])
    planning["system"]["generator_array"] = [
        {"uid": 5, "name": "G", "pmin": 4.0, "pmin_fcost": 200.0}
    ]
    report = _run(planning, tmp_path)
    assert _by_kind(report, "emin")["clipped"][0]["deliverable"] == pytest.approx(0.0)


@pytest.mark.parametrize("mode", ["adjust", "split"])
def test_efin(tmp_path: Path, mode: str) -> None:
    planning = _planning(tmp_path, efin=12.0)
    res = planning["system"]["reservoir_array"][0]
    report = _run(planning, tmp_path, infeasible_rules=mode)
    assert res["efin"] == pytest.approx(8.0)
    entry = _by_kind(report, "efin")
    assert entry["action"] == "adjusted"
    assert ("note" in entry) is (mode == "split")
    ok = _planning(tmp_path, efin=5.0)
    assert _by_kind(_run(ok, tmp_path), "efin")["action"] == "hard"
    soft = _planning(tmp_path, efin=12.0, efin_cost=100.0)
    soft_report = _run(soft, tmp_path)
    assert [r["action"] for r in soft_report] == ["soft"]
    assert soft["system"]["reservoir_array"][0]["efin"] == pytest.approx(12.0)


def test_policy_writes_compressed_tables(tmp_path: Path) -> None:
    planning = _planning(tmp_path, emin=[6.0, 6.0])
    policy = RulesPolicy(planning, {"output_dir": tmp_path, "compression": "zstd"})
    assert policy.run()
    assert (tmp_path / "Reservoir" / "emin_rules.parquet").exists()


def test_cli_defaults_and_legacy_profile(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", str(_MIN)])
    opts = build_options(make_parser().parse_args([str(_MIN)]))
    assert opts["rules_mode"] == "hard_first"
    assert opts["infeasible_rules"] == "adjust"
    assert opts["rule_split_cost"] == pytest.approx(0.1)
    assert opts["pmin_min_flow"] == "on"
    assert "battery_cost_eps" not in opts["model_options"]

    argv = [str(_MIN), "--legacy-profile", "cen", "--battery-cost-eps", "0.2"]
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    opts = build_options(make_parser().parse_args(argv))
    assert opts["rules_mode"] == "legacy"
    assert opts["model_options"]["battery_cost_eps"] == pytest.approx(0.2)

    argv = [str(_MIN), "--legacy-profile", "cen", "--rules-mode", "hard_first"]
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    opts = build_options(make_parser().parse_args(argv))
    assert opts["rules_mode"] == "hard_first"


def _hydro_e2e_case() -> dict[str, Any]:
    """Full reservoir PANGUE whose turbine is out (pmax 0), PLP pmin 4 MW."""
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "input_directory": ".",
            "model_options": {"demand_fail_cost": 1000},
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}, {"uid": 2, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "min_flow_e2e",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "PANGUE",
                    "bus": 1,
                    "pmax": 0.0,
                    "pmin": 4.0,
                    "pmin_fcost": 200.0,
                    "gcost": 0.0,
                    "capacity": 100.0,
                },
                {
                    "uid": 2,
                    "name": "THERMAL",
                    "bus": 1,
                    "pmax": 100.0,
                    "gcost": 50.0,
                    "capacity": 100.0,
                },
            ],
            "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": 10.0}],
            "junction_array": [
                {"uid": 1, "name": "PANGUE"},
                {"uid": 2, "name": "J", "drain": True},
            ],
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "PANGUE",
                    "junction": "PANGUE",
                    "spill_junction": "J",
                    "spillway_cost": 0.0,
                    "eini": 1.0,
                    "emax": 1.0,
                }
            ],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "PANGUE",
                    "generator": "PANGUE",
                    "junction_a": "PANGUE",
                    "junction_b": "J",
                    "production_factor": 2.0,
                }
            ],
            "flow_array": [
                {"uid": 1, "name": "q", "junction": "PANGUE", "discharge": 10.0}
            ],
        },
    }


def test_e2e_min_flow_served_by_spill(tmp_path: Path, gtopt_bin: str) -> None:
    """gtopt builds and solves <gen>_min_flow; spill serves the river.

    The turbine is out (pmax 0): the PLP pmin forced through the turbine
    is infeasible, the minimum flow on turbine + spill is not.
    """
    case = _hydro_e2e_case()
    _run(case, tmp_path)
    assert case["system"]["generator_array"][0]["pmin"] == 0.0
    (tmp_path / "case.json").write_text(json.dumps(case), encoding="utf-8")
    res = subprocess.run(
        ["bash", "-c", f'ulimit -c unlimited; exec "{gtopt_bin}" case.json'],
        cwd=tmp_path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout + res.stderr
    drain = output_reader.read_stream_pandas(tmp_path / "output", "Reservoir/drain_sol")
    assert drain is not None
    assert drain["value"].min() >= 2.0 - 1e-6  # 4 MW / pf 2 through the spillway


def _all_classified(root: Path) -> dict[str, Any]:
    """Every plant of PMIN_CLASSES on its own branch R_<name> -> J."""
    planning = _planning(root, eini=50.0)
    sy = planning["system"]
    sy["turbine_array"] = []
    sy["generator_array"] = []
    for i, name in enumerate(PMIN_CLASSES):
        sy["turbine_array"].append(
            {
                "name": name,
                "generator": name,
                "junction_a": "R",
                "junction_b": "J",
                "production_factor": 2.0,
            }
        )
        gen: dict[str, Any] = {"uid": 10 + i, "name": name, "pmin": 0.2}
        if i % 2 == 0:
            gen["pmin_fcost"] = 200.0  # soft pmin; the others are hard
        sy["generator_array"].append(gen)
    return planning


def test_no_disguised_pmin_left(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """Proof: every hydro pmin left in the output is an operating minimum."""
    planning = _all_classified(tmp_path)
    with caplog.at_level("INFO", logger="plp2gtopt.rules_policy"):
        report = _run(planning, tmp_path)
    left = {
        g["name"]
        for g in planning["system"]["generator_array"]
        if g.get("pmin") not in (None, 0, 0.0)
    }
    assert left == {"ANTUCO", "ANGOSTURA"}
    assert all(PMIN_CLASSES[n][0] == "cen_operating_min" for n in left)
    assert all("pmin_fcost" not in g for g in planning["system"]["generator_array"])
    summary = _by_kind(report, "hydro_pmin_summary")
    assert summary["min_flows"] == sorted(
        ["PALMUCHO", "PANGUE", "PILMAIQUEN", "MACHICURA", "ABANICO"]
    )
    assert summary["operating_minimums"] == ["ANGOSTURA", "ANTUCO"]
    assert summary["disguised_left_as_pmin"] == []
    assert summary["unclassified"] == []
    assert "5 minimum flow(s)" in caplog.text
    assert "0 disguised minimum flow(s) left as pmin" in caplog.text
    names = {u["name"] for u in planning["system"]["user_constraint_array"]}
    assert names == {f"{n}_min_flow" for n in summary["min_flows"]}


def test_disguised_and_unclassified_warned(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    planning = _all_classified(tmp_path)
    planning["system"]["turbine_array"].append(
        {
            "name": "NEW",
            "generator": "NEW",
            "junction_a": "R",
            "junction_b": "J",
            "production_factor": 2.0,
        }
    )
    planning["system"]["generator_array"].append(
        {"uid": 99, "name": "NEW", "pmin": 0.2}
    )
    with caplog.at_level("WARNING", logger="plp2gtopt.rules_policy"):
        report = _run(planning, tmp_path, pmin_min_flow="off")
    summary = _by_kind(report, "hydro_pmin_summary")
    assert len(summary["disguised_left_as_pmin"]) == 5
    assert summary["unclassified"] == ["NEW"]
    assert "left as a generator pmin" in caplog.text
    assert "unclassified plant(s) ['NEW']" in caplog.text


def test_zero_pmin_schedule_skipped(tmp_path: Path) -> None:
    planning = _planning(tmp_path)
    planning["system"]["generator_array"] = [
        {"uid": 5, "name": "G", "pmin": [0.0, 0.0], "pmin_fcost": 1.0}
    ]
    report = _run(planning, tmp_path)
    assert planning["system"]["generator_array"][0]["pmin"] == [0.0, 0.0]
    assert not any(r["kind"].startswith("hydro") for r in report)
