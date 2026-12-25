# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the staged SDDP -> MIP runs (``run_gtopt/_stage.py``)."""

from __future__ import annotations

import gzip
import json
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from run_gtopt import _stage as st


def _case(method: str = "cascade") -> dict[str, Any]:
    opts: dict[str, Any] = {
        "method": method,
        "input_directory": ".",
        "output_directory": "results",
        "model_options": {"use_single_bus": True},
        "sddp_options": {},
    }
    if method == "cascade":
        opts["cascade_options"] = {
            "level_array": [
                {
                    "uid": 1,
                    "name": "L0_lp",
                    "model_options": {"continuous_phases": "all"},
                },
                {
                    "uid": 2,
                    "name": "L1_mip",
                    "model_options": {"continuous_phases": "1:", "demand_fail_cost": 9},
                },
            ]
        }
    elif method == "sddp":
        opts["model_options"]["continuous_phases"] = "1:"
    return {
        "options": opts,
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(6)],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2},
                {"uid": 2, "first_block": 2, "count_block": 2},
                {"uid": 3, "first_block": 4, "count_block": 2},
            ],
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 2, "apertures": []},
                {"uid": 2, "first_stage": 2, "count_stage": 1, "apertures": [1, 2]},
            ],
            "aperture_array": [{"uid": 1}, {"uid": 2}],
            "scene_array": [{"uid": 1, "first_scenario": 0, "count_scenario": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
        },
        "system": {
            "reservoir_array": [
                {"uid": 1, "name": "rsv", "efin": 10.0, "efin_cost": 5.0, "eini": 20}
            ],
            "battery_array": [{"uid": 1, "name": "bat", "efin": 1.0}],
            "future_cost_array": [{"uid": 1, "name": "fcf", "cuts_file": "b.csv"}],
            "name": "sys",
        },
    }


def _write_case(tmp_path: Path, data: dict[str, Any] | None = None) -> Path:
    path = tmp_path / "case.json"
    path.write_text(json.dumps(data or _case()), encoding="utf-8")
    return path


CUTS = (
    "phase,iteration,scene,rhs,Reservoir:rsv\n"
    "1,1,1,100.0,-2.0\n"
    "2,1,1,50.0,-1.0\n"
    "1,2,1,120.0,-3.0\n"
)


def _sddp_results(
    tmp_path: Path, case_json: Path, *, extra: dict[str, Any] | None = None
) -> Path:
    """A fake ``--stage sddp`` output directory with a recorded cut file."""
    res = tmp_path / "results_sddp"
    (res / "cuts").mkdir(parents=True, exist_ok=True)
    cut = res / "cuts" / st.CUT_CSV
    cut.write_text(CUTS, encoding="utf-8")
    payload = {
        "stage": "sddp",
        "case_sha256": st.sha256_file(case_json),
        "gtopt_rc": 0,
        "resumed": [],
        "sddp": {"levels": ["L0_lp"], "converged": True},
        "cuts": [{"path": "cuts/sddp_cuts.csv", "sha256": st.sha256_file(cut)}],
    }
    payload.update(extra or {})
    st.write_stage_manifest(res, payload)
    return res


# ---------------------------------------------------------------------------
# continuous_phases parsing
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("spec", "index", "expected"),
    [
        (None, 0, False),
        (True, 0, True),
        (False, 3, False),
        (2, 2, True),
        (2, 0, False),
        ([0, 1], 1, True),
        ("all", 5, True),
        ("*", 0, True),
        ("none", 0, False),
        ("", 0, False),
        ("1:", 0, False),
        ("1:", 4, True),
        (":2", 1, True),
        (":2", 2, False),
        ("0:1", 0, True),
        ("3", 3, True),
        ("0,4:", 4, True),
        ("0,4:", 2, False),
    ],
)
def test_phase_is_continuous(spec: Any, index: int, expected: bool) -> None:
    assert st.phase_is_continuous(spec, index) is expected


# ---------------------------------------------------------------------------
# --stage sddp
# ---------------------------------------------------------------------------


def test_sddp_case_keeps_leading_lp_levels() -> None:
    out, info = st.make_sddp_case(_case(), deterministic=True)
    levels = out["options"]["cascade_options"]["level_array"]
    assert [lv["name"] for lv in levels] == ["L0_lp"]
    assert info["levels"] == ["L0_lp"]
    assert info["levels_dropped"] == ["L1_mip"]
    assert out["options"]["integrity_options"]["cut_text_output"] is True
    assert out["options"]["output_directory"] == "results_sddp"
    assert out["options"]["solver_options"]["deterministic_parallel"] is True


def test_sddp_case_all_lp_levels_kept() -> None:
    data = _case()
    data["options"]["cascade_options"]["level_array"][1]["model_options"] = {
        "continuous_phases": "ALL"
    }
    out, info = st.make_sddp_case(data)
    assert len(out["options"]["cascade_options"]["level_array"]) == 2
    assert not info["levels_dropped"]
    assert "solver_options" not in out["options"]


def test_sddp_case_unnamed_level_names() -> None:
    data = _case()
    for lv in data["options"]["cascade_options"]["level_array"]:
        lv.pop("name")
    _, info = st.make_sddp_case(data)
    assert info["levels"] == ["level_0"]
    assert info["levels_dropped"] == ["level_1"]


def test_sddp_case_first_level_mip_is_an_error() -> None:
    data = _case()
    data["options"]["cascade_options"]["level_array"].reverse()
    with pytest.raises(st.StageError, match="first cascade level"):
        st.make_sddp_case(data)


def test_sddp_case_cascade_without_levels() -> None:
    data = _case()
    data["options"]["cascade_options"] = {}
    with pytest.raises(st.StageError, match="level_array"):
        st.make_sddp_case(data)


def test_sddp_case_plain_sddp_relaxes_all() -> None:
    out, info = st.make_sddp_case(_case("sddp"))
    assert out["options"]["model_options"]["continuous_phases"] == "all"
    assert info["continuous_phases_was"] == "1:"
    assert info["levels"] == ["sddp"]


def test_sddp_case_monolithic_is_an_error() -> None:
    with pytest.raises(st.StageError, match="sddp or cascade"):
        st.make_sddp_case(_case("monolithic"))


def test_sddp_case_does_not_mutate_input() -> None:
    data = _case()
    before = json.dumps(data, sort_keys=True)
    st.make_sddp_case(data)
    assert json.dumps(data, sort_keys=True) == before


# ---------------------------------------------------------------------------
# --stage mip
# ---------------------------------------------------------------------------


@pytest.mark.parametrize(
    ("mode", "extra", "warned"),
    [
        ("off", [], True),
        (None, [], True),
        ("preventive", [], False),
        ("off", ["--set", "model_options.contingency_mode=preventive"], False),
    ],
)
def test_mip_stage_warns_when_n1_is_off(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    mode: str | None,
    extra: list[str],
    warned: bool,
) -> None:
    """[regresión] The weekly MIP inherits ``contingency_mode`` off from the
    SDDP case: its contingencies were dropped without a word."""
    data = _case()
    data["system"]["contingency_array"] = [{"uid": 1, "name": "out_l1"}]
    if mode is not None:
        data["options"]["model_options"]["contingency_mode"] = mode
    case = _write_case(tmp_path, data)
    res = _sddp_results(tmp_path, case)

    def _transform(_cut: Path, _staged: Path, _phase: int, boundary: Path) -> int:
        boundary.write_text(CUTS, encoding="utf-8")
        return 0

    monkeypatch.setattr(st, "transform_boundary", _transform)
    run = st.prepare_stage(case, st.StageOptions(stage="mip", cuts_from=res), extra)
    assert any("N-1 security is off" in n for n in run.notes) is warned


def test_no_n1_warning_without_contingencies() -> None:
    assert not st.contingency_off_notes(_case())


def test_mip_case_first_phase_subcase(tmp_path: Path) -> None:
    out, info = st.make_mip_case(_case(), tmp_path / "b.csv", deterministic=True)
    opts = out["options"]
    assert opts["method"] == "monolithic"
    assert "cascade_options" not in opts
    # MIP level options overlay the top level ones, continuous_phases removed
    assert opts["model_options"] == {"use_single_bus": True, "demand_fail_cost": 9}
    assert opts["output_directory"] == "results_mip"
    assert opts["solver_options"]["deterministic_parallel"] is True
    sim = out["simulation"]
    assert [s["uid"] for s in sim["stage_array"]] == [1, 2]
    assert [b["uid"] for b in sim["block_array"]] == [1, 2, 3, 4]
    assert sim["phase_array"] == [{"uid": 1, "first_stage": 0, "count_stage": 2}]
    assert "aperture_array" not in sim
    fc = out["system"]["future_cost_array"]
    assert fc == [
        {
            "uid": 1,
            "name": st.BOUNDARY_NAME,
            "description": "phase-0 boundary cuts of the sddp stage",
            "cuts_file": str(tmp_path / "b.csv"),
            "sharing": "per_scene",
            "cut_splice": "off",
        }
    ]
    assert "efin" not in out["system"]["reservoir_array"][0]
    assert "efin_cost" not in out["system"]["reservoir_array"][0]
    assert "efin" not in out["system"]["battery_array"][0]
    assert info["phase_uid"] == 1
    assert info["phase0_integer"] is True
    assert info["future_cost_replaced"] == ["fcf"]
    assert sorted(info["horizon_end_fields_dropped"]) == [
        "battery:bat.efin",
        "reservoir:rsv.efin",
        "reservoir:rsv.efin_cost",
    ]
    assert (info["num_stages"], info["num_blocks"]) == (2, 4)


def test_mip_case_keep_efin_sharing_and_param_file(tmp_path: Path) -> None:
    out, info = st.make_mip_case(
        _case(),
        tmp_path / "b.csv",
        keep_efin=True,
        cut_sharing="multicut",
        param_file=tmp_path / "cplex.prm",
    )
    assert out["system"]["reservoir_array"][0]["efin"] == 10.0
    assert not info["horizon_end_fields_dropped"]
    assert out["system"]["future_cost_array"][0]["sharing"] == "multicut"
    assert out["options"]["solver_options"]["param_file"] == str(tmp_path / "cplex.prm")


def test_mip_case_solver_options_follow_the_sddp_pass(tmp_path: Path) -> None:
    out, info = st.make_mip_case(_case(), tmp_path / "b.csv")
    assert out["options"]["solver_options"] == {"algorithm": "barrier"}
    assert info["solver_options_from"] == (
        "solver_options + SDDP pass default algorithm barrier"
    )
    data = _case()
    data["options"]["solver_options"] = {"algorithm": "dual", "threads": 2}
    out, info = st.make_mip_case(data, tmp_path / "b.csv")
    assert out["options"]["solver_options"] == {"algorithm": "dual", "threads": 2}
    assert info["solver_options_from"] == "solver_options"
    data["options"]["sddp_options"]["forward_solver_options"] = {
        "algorithm": "default",
        "crossover": "none",
    }
    out, info = st.make_mip_case(data, tmp_path / "b.csv")
    assert out["options"]["solver_options"] == {
        "algorithm": "barrier",
        "threads": 2,
        "crossover": "none",
    }
    assert info["solver_options_from"].startswith("sddp_options.forward_solver_options")


def test_solver_set_args() -> None:
    assert not st.solver_set_args({})
    opts = {
        "solver_options": {
            "algorithm": "dual",
            "presolve": False,
            "threads": 2,
            "crossover": "primal",
            "mip_gap": 0.01,  # optional field: the JSON carries it
        }
    }
    assert st.solver_set_args(opts) == [
        "--set",
        "solver_options.algorithm=dual",
        "--set",
        "solver_options.threads=2",
        "--set",
        "solver_options.presolve=false",
        "--set",
        "solver_options.crossover=primal",
    ]


def test_mip_case_solver_options_case_mode(tmp_path: Path) -> None:
    out, info = st.make_mip_case(_case(), tmp_path / "b.csv", solver_options="case")
    assert "solver_options" not in out["options"]
    assert info["solver_options_from"] == "case"
    with pytest.raises(st.StageError, match="solver options"):
        st.make_mip_case(_case(), tmp_path / "b.csv", solver_options="x")


def test_mip_case_boundary_mode_and_filter(tmp_path: Path) -> None:
    out, info = st.make_mip_case(
        _case(),
        tmp_path / "b.csv",
        boundary_mode="average",
        cut_filter="dominated",
    )
    fc = out["system"]["future_cost_array"][0]
    assert (fc["mode"], fc["cut_filter"]) == ("average", "dominated")
    assert (info["boundary_mode"], info["cut_filter"]) == ("average", "dominated")


def test_mip_case_boundary_settings_from_case(tmp_path: Path) -> None:
    data = _case()
    data["system"]["future_cost_array"][0].update(
        {"mode": "phi_expectation", "cut_filter": "dominated"}
    )
    out, _ = st.make_mip_case(
        data, tmp_path / "b.csv", boundary_mode="case", cut_filter="case"
    )
    fc = out["system"]["future_cost_array"][0]
    assert (fc["mode"], fc["cut_filter"]) == ("phi_expectation", "dominated")


def test_mip_case_boundary_from_case_without_values(tmp_path: Path) -> None:
    out, info = st.make_mip_case(
        _case(), tmp_path / "b.csv", boundary_mode="case", cut_filter="case"
    )
    fc = out["system"]["future_cost_array"][0]
    assert "mode" not in fc and "cut_filter" not in fc
    assert info["boundary_mode"] is None and info["cut_filter"] is None


def test_mip_case_bad_boundary_settings(tmp_path: Path) -> None:
    with pytest.raises(st.StageError, match="boundary mode"):
        st.make_mip_case(_case(), tmp_path / "b.csv", boundary_mode="bogus")
    with pytest.raises(st.StageError, match="cut filter"):
        st.make_mip_case(_case(), tmp_path / "b.csv", cut_filter="bogus")
    with pytest.raises(st.StageError, match="multicut"):
        st.make_mip_case(
            _case(), tmp_path / "b.csv", boundary_mode="average", cut_sharing="multicut"
        )


def test_mip_case_bad_sharing(tmp_path: Path) -> None:
    with pytest.raises(st.StageError, match="cut sharing"):
        st.make_mip_case(_case(), tmp_path / "b.csv", cut_sharing="bogus")


def test_mip_case_monolithic_is_an_error(tmp_path: Path) -> None:
    with pytest.raises(st.StageError, match="sddp or cascade"):
        st.make_mip_case(_case("monolithic"), tmp_path / "b.csv")


def test_mip_case_plain_sddp_phase0_integer(tmp_path: Path) -> None:
    out, info = st.make_mip_case(_case("sddp"), tmp_path / "b.csv")
    assert "continuous_phases" not in out["options"]["model_options"]
    assert info["phase0_integer"] is True


def test_mip_case_relaxed_phase0_stays_lp(tmp_path: Path) -> None:
    data = _case("sddp")
    data["options"]["model_options"]["continuous_phases"] = "all"
    out, info = st.make_mip_case(data, tmp_path / "b.csv")
    assert out["options"]["model_options"]["continuous_phases"] == "all"
    assert info["phase0_integer"] is False


def test_mip_case_all_lp_cascade_uses_last_level(tmp_path: Path) -> None:
    data = _case()
    data["options"]["cascade_options"]["level_array"][1]["model_options"] = {
        "continuous_phases": "all",
        "demand_fail_cost": 7,
    }
    out, _ = st.make_mip_case(data, tmp_path / "b.csv")
    assert out["options"]["model_options"]["demand_fail_cost"] == 7


def test_mip_case_cascade_without_levels(tmp_path: Path) -> None:
    data = _case()
    data["options"]["cascade_options"] = {"level_array": []}
    out, _ = st.make_mip_case(data, tmp_path / "b.csv")
    assert out["options"]["model_options"] == {"use_single_bus": True}


def test_mip_case_ignores_non_dict_elements(tmp_path: Path) -> None:
    data = _case()
    data["system"]["odd_array"] = [3, "x"]
    out, _ = st.make_mip_case(data, tmp_path / "b.csv")
    assert out["system"]["odd_array"] == [3, "x"]


def test_first_phase_simulation_rebases_blocks() -> None:
    sim = _case()["simulation"]
    sim["phase_array"] = [{"uid": 7, "first_stage": 1, "count_stage": 2}]
    out, uid = st.first_phase_simulation(sim)
    assert uid == 7
    assert [s["first_block"] for s in out["stage_array"]] == [0, 2]
    assert [b["uid"] for b in out["block_array"]] == [3, 4, 5, 6]


def test_first_phase_simulation_errors() -> None:
    with pytest.raises(st.StageError, match="phase_array"):
        st.first_phase_simulation({"stage_array": []})
    with pytest.raises(st.StageError, match="no stages"):
        st.first_phase_simulation(
            {"phase_array": [{"uid": 1, "first_stage": 5}], "stage_array": []}
        )


# ---------------------------------------------------------------------------
# MIP cplex prm
# ---------------------------------------------------------------------------


def test_mip_param_file_drops_lp_pins(tmp_path: Path) -> None:
    (tmp_path / "solvers").mkdir()
    (tmp_path / "solvers" / "cplex.prm").write_text(
        "CPLEX Parameter File Version 22.1.1.0\n"
        "CPXPARAM_Threads 4\n"
        "# --- plp2gtopt iterative (sddp/cascade) LP overrides ---\n"
        "CPXPARAM_LPMethod                               2\n"
        "CPXPARAM_Advance                                1\n"
        "CPXPARAM_Preprocessing_Presolve                 0\n",
        encoding="utf-8",
    )
    out = st.mip_param_file(tmp_path, ".", tmp_path / "mip" / "cplex.prm")
    assert out == tmp_path / "mip" / "cplex.prm"
    text = out.read_text(encoding="utf-8")
    assert "CPXPARAM_Threads 4" in text
    for gone in ("LPMethod", "Advance", "Presolve", "plp2gtopt iterative"):
        assert gone not in text


def test_mip_param_file_none_without_pins_or_file(tmp_path: Path) -> None:
    assert st.mip_param_file(tmp_path, ".", tmp_path / "x.prm") is None
    (tmp_path / "solvers").mkdir()
    (tmp_path / "solvers" / "cplex.prm").write_text(
        "CPXPARAM_MIP_Tolerances_MIPGap 0.01\n", encoding="utf-8"
    )
    assert st.mip_param_file(tmp_path, ".", tmp_path / "x.prm") is None
    assert not (tmp_path / "x.prm").exists()


# ---------------------------------------------------------------------------
# resume detection
# ---------------------------------------------------------------------------


def test_resumed_sddp_reasons() -> None:
    assert not st.resumed_sddp({}, [])
    assert not st.resumed_sddp({"sddp_options": {"cut_recovery_mode": "none"}}, [])
    opts = {"sddp_options": {"cut_recovery_mode": "keep"}}
    assert st.resumed_sddp(opts, []) == ["sddp_options.cut_recovery_mode = keep"]
    extra = [
        "--hot-start",
        "--recover=false",
        "--recover=true",
        "--set",
        "sddp_options.cut_recovery_mode=append",
        "--set",
        "sddp_options.cut_recovery_mode=none",
    ]
    assert st.resumed_sddp({}, extra) == [
        "gtopt --hot-start",
        "gtopt --recover=true",
        "--set sddp_options.cut_recovery_mode=append",
    ]


# ---------------------------------------------------------------------------
# cut files, manifests, guard
# ---------------------------------------------------------------------------


def test_find_cut_file_levels(tmp_path: Path) -> None:
    res = tmp_path / "res"
    (res / "cuts" / "L0").mkdir(parents=True)
    with pytest.raises(st.StageError, match="cut_text_output"):
        st.find_cut_file(res)
    (res / "cuts" / st.CUT_CSV).write_text(CUTS, encoding="utf-8")
    (res / "cuts" / "L0" / st.CUT_CSV).write_text(CUTS, encoding="utf-8")
    assert st.find_cut_file(res) == res / "cuts" / st.CUT_CSV
    assert st.find_cut_file(res, "L0") == res / "cuts" / "L0" / st.CUT_CSV
    with pytest.raises(st.StageError, match="level 'L1'"):
        st.find_cut_file(res, "L1")
    st.write_stage_manifest(res, {"stage": "sddp", "sddp": {"levels": ["L0", "L1"]}})
    assert st.find_cut_file(res, "L1") == res / "cuts" / st.CUT_CSV


def test_stage_manifest_roundtrip_and_bad_files(tmp_path: Path) -> None:
    assert st.read_stage_manifest(tmp_path) is None
    path = st.write_stage_manifest(tmp_path / "r", {"stage": "sddp"})
    doc = st.read_stage_manifest(tmp_path / "r")
    assert doc is not None
    assert doc["format"] == st.STAGE_MANIFEST_FORMAT
    assert doc["stage"] == "sddp"
    path.write_text("{not json", encoding="utf-8")
    assert st.read_stage_manifest(tmp_path / "r") is None
    path.write_text("[1]", encoding="utf-8")
    assert st.read_stage_manifest(tmp_path / "r") is None


def test_check_cuts_ok(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(tmp_path, case)
    cut, man, warnings = st.check_cuts_from(res, st.sha256_file(case), None)
    assert cut == res / "cuts" / st.CUT_CSV
    assert man is not None and man["stage"] == "sddp"
    assert not warnings


def test_check_cuts_sha_mismatch_and_force(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(tmp_path, case)
    with open(res / "cuts" / st.CUT_CSV, "a", encoding="utf-8") as fh:
        fh.write("1,3,1,1.0,-1.0\n")
    sha = st.sha256_file(case)
    with pytest.raises(st.StageError, match="sha256 mismatch"):
        st.check_cuts_from(res, sha, None)
    _, _, warnings = st.check_cuts_from(res, sha, None, force=True)
    assert any("--force" in w and "sha256 mismatch" in w for w in warnings)


def test_check_cuts_other_case(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(tmp_path, case)
    with pytest.raises(st.StageError, match="another case"):
        st.check_cuts_from(res, "0" * 64, None)


def test_check_cuts_unrecorded_failed_and_unconverged(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(
        tmp_path,
        case,
        extra={"cuts": [], "gtopt_rc": 3, "sddp": {"converged": False}},
    )
    sha = st.sha256_file(case)
    with pytest.raises(st.StageError) as exc:
        st.check_cuts_from(res, sha, None)
    assert "not recorded" in str(exc.value)
    assert "rc 3" in str(exc.value)
    _, _, warnings = st.check_cuts_from(res, sha, None, force=True)
    assert "the sddp stage did not report convergence" in warnings


def test_check_cuts_resumed_guard(tmp_path: Path) -> None:
    # resumed with hot_start_cuts_persist = false (or a manifest that does
    # not record it): the cut file misses the loaded cuts
    case = _write_case(tmp_path)
    for extra in (
        {"resumed": ["gtopt --hot-start"], "resumed_cuts_persist": False},
        {"resumed": ["gtopt --hot-start"]},
    ):
        res = _sddp_results(tmp_path, case, extra=extra)
        sha = st.sha256_file(case)
        with pytest.raises(st.StageError, match="--allow-resumed-cuts"):
            st.check_cuts_from(res, sha, None)
        _, _, warnings = st.check_cuts_from(res, sha, None, allow_resumed=True)
        assert any("hot_start_cuts_persist = false" in w for w in warnings)


def test_check_cuts_resumed_persisted_is_accepted(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(
        tmp_path,
        case,
        extra={"resumed": ["gtopt --hot-start"], "resumed_cuts_persist": True},
    )
    _, _, warnings = st.check_cuts_from(res, st.sha256_file(case), None)
    assert not any("resumed" in w for w in warnings)


def test_resumed_sddp_set_equals_form() -> None:
    assert st.resumed_sddp(
        {},
        [
            "--set=sddp_options.cut_recovery_mode=replace",
            "--set=sddp_options.cut_recovery_mode=none",
            "--set",  # dangling: ignored
        ],
    ) == ["--set sddp_options.cut_recovery_mode=replace"]


def test_hot_start_cuts_persist() -> None:
    assert st.hot_start_cuts_persist({}, [])
    assert not st.hot_start_cuts_persist(
        {"sddp_options": {"hot_start_cuts_persist": False}}, []
    )
    level_off = {
        "cascade_options": {
            "level_array": [{"sddp_options": {"hot_start_cuts_persist": "false"}}]
        }
    }
    assert not st.hot_start_cuts_persist(level_off, [])
    assert not st.hot_start_cuts_persist(
        {}, ["--set", "sddp_options.hot_start_cuts_persist=false"]
    )
    # the last --set wins over the case
    assert st.hot_start_cuts_persist(
        level_off, ["--set=sddp_options.hot_start_cuts_persist=true"]
    )


def test_check_cuts_no_manifest_or_wrong_stage(tmp_path: Path) -> None:
    res = tmp_path / "res"
    (res / "cuts").mkdir(parents=True)
    (res / "cuts" / st.CUT_CSV).write_text(CUTS, encoding="utf-8")
    with pytest.raises(st.StageError, match="not an sddp stage"):
        st.check_cuts_from(res, "x", None)
    cut, man, warnings = st.check_cuts_from(res, "x", None, force=True)
    assert cut.is_file() and man is None and len(warnings) == 1
    st.write_stage_manifest(res, {"stage": "mip"})
    with pytest.raises(st.StageError, match="'mip' stage"):
        st.check_cuts_from(res, "x", None)


def test_transform_boundary_selects_phase(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(tmp_path, case)
    out = tmp_path / "boundary.csv"
    rc = st.transform_boundary(res / "cuts" / st.CUT_CSV, case, 1, out)
    assert rc == 0
    rows = out.read_text(encoding="utf-8").splitlines()
    assert rows[0].startswith("iteration,scene,rhs,")
    assert len(rows) == 3  # the two phase-1 cuts


def test_transform_boundary_error(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(tmp_path, case)
    with pytest.raises(st.StageError, match="transform"):
        st.transform_boundary(res / "cuts" / st.CUT_CSV, case, 9, tmp_path / "b.csv")


# ---------------------------------------------------------------------------
# prepare_stage
# ---------------------------------------------------------------------------


def test_prepare_sddp_stage(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    run = st.prepare_stage(case, st.StageOptions(stage="sddp"), ["--hot-start"])
    assert run.staged_json == tmp_path / "case.stage_sddp.json"
    staged = json.loads(run.staged_json.read_text(encoding="utf-8"))
    assert len(staged["options"]["cascade_options"]["level_array"]) == 1
    assert run.info["resumed"] == ["gtopt --hot-start"]
    assert run.info["resumed_cuts_persist"] is True
    assert any("loaded cuts are kept" in n for n in run.notes)
    off = st.prepare_stage(
        case,
        st.StageOptions(stage="sddp"),
        ["--hot-start", "--set", "sddp_options.hot_start_cuts_persist=false"],
    )
    assert off.info["resumed_cuts_persist"] is False
    assert any("--allow-resumed-cuts" in n for n in off.notes)
    assert run.info["case_sha256"] == st.sha256_file(case)


def test_prepare_sddp_stage_compressed_case(tmp_path: Path) -> None:
    # a case stored as <name>.json.gz: read decompressed, staged JSON plain
    case = tmp_path / "case.json.gz"
    with gzip.open(case, "wt", encoding="utf-8") as fh:
        json.dump(_case(), fh)
    run = st.prepare_stage(case, st.StageOptions(stage="sddp"), [])
    assert run.staged_json == tmp_path / "case.stage_sddp.json"
    staged = json.loads(run.staged_json.read_text(encoding="utf-8"))
    assert staged["options"]["output_directory"] == "results_sddp"
    assert run.info["case_sha256"] == st.sha256_file(case)


def test_prepare_mip_stage(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    _sddp_results(tmp_path, case)
    (tmp_path / "solvers").mkdir()
    (tmp_path / "solvers" / "cplex.prm").write_text(
        "CPXPARAM_LPMethod 2\nCPXPARAM_Threads 2\n", encoding="utf-8"
    )
    run = st.prepare_stage(
        case, st.StageOptions(stage="mip", solver="cplex", deterministic=True), []
    )
    staged = json.loads(run.staged_json.read_text(encoding="utf-8"))
    fc = staged["system"]["future_cost_array"][0]
    assert Path(fc["cuts_file"]).is_file()
    assert run.info["boundary_sha256"] == st.sha256_file(Path(fc["cuts_file"]))
    assert run.info["cut_sha256"] == st.sha256_file(
        tmp_path / "results_sddp" / "cuts" / st.CUT_CSV
    )
    assert run.info["sddp_manifest_sha256"]
    assert run.gtopt_args == ["--set", "solver_options.algorithm=barrier"]
    assert run.info["gtopt_args"] == run.gtopt_args
    prm = staged["options"]["solver_options"]["param_file"]
    assert "LPMethod" not in Path(prm).read_text(encoding="utf-8")
    assert any("MIP cplex prm" in n for n in run.notes)


def test_prepare_mip_stage_highs_keeps_case_prm(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = _sddp_results(tmp_path, case)
    run = st.prepare_stage(
        case, st.StageOptions(stage="mip", cuts_from=res, solver="highs"), []
    )
    staged = json.loads(run.staged_json.read_text(encoding="utf-8"))
    assert "param_file" not in staged["options"].get("solver_options", {})
    case_mode = st.prepare_stage(
        case,
        st.StageOptions(stage="mip", cuts_from=res, mip_solver_options="case"),
        [],
    )
    assert not case_mode.gtopt_args


def test_prepare_mip_stage_without_manifest_force(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    res = tmp_path / "other"
    (res / "cuts").mkdir(parents=True)
    (res / "cuts" / st.CUT_CSV).write_text(CUTS, encoding="utf-8")
    run = st.prepare_stage(
        case, st.StageOptions(stage="mip", cuts_from=res, force=True), []
    )
    assert run.info["sddp_manifest_sha256"] is None
    assert run.info["guard_warnings"]


def test_prepare_mip_transform_rc(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    case = _write_case(tmp_path)
    _sddp_results(tmp_path, case)
    monkeypatch.setattr(st, "transform_boundary", lambda *_a: 1)
    with pytest.raises(st.StageError, match="rc 1"):
        st.prepare_stage(case, st.StageOptions(stage="mip"), [])


def test_prepare_unknown_stage_and_bad_json(tmp_path: Path) -> None:
    case = _write_case(tmp_path)
    with pytest.raises(st.StageError, match="unknown stage"):
        st.prepare_stage(case, st.StageOptions(stage="nope"), [])
    bad = tmp_path / "bad.json"
    bad.write_text("[]", encoding="utf-8")
    with pytest.raises(st.StageError, match="not a planning JSON"):
        st.prepare_stage(bad, st.StageOptions(stage="sddp"), [])
    with pytest.raises(st.StageError, match="cannot read"):
        st.prepare_stage(tmp_path / "missing.json", st.StageOptions(stage="sddp"), [])


# ---------------------------------------------------------------------------
# reports
# ---------------------------------------------------------------------------

DROP_LOG = (
    "[w] SDDP Aperture [i18 s4 p2]: 6 of 33 apertures dropped (6 timed out at "
    "the 30.0s aperture_timeout); 18.2% lost\n"
    "[w] SDDP Aperture [i19 s4 p30]: 15 of 33 apertures dropped (0 timed out at "
    "the 30.0s aperture_timeout); 45.5% lost\n"
    "[w] SDDP Aperture [i18 s4 p2 a68]: timed out (30.0s), treating as infeasible\n"
)


def _long_table(path: Path, rows: list[tuple[int, int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    pq.write_table(
        pa.table(
            {
                "scene": [r[0] for r in rows],
                "stage": [r[1] for r in rows],
                "uid": [r[2] for r in rows],
                "value": [r[3] for r in rows],
            }
        ),
        path,
    )


def test_aperture_drops_split(tmp_path: Path) -> None:
    (tmp_path / "logs").mkdir()
    (tmp_path / "logs" / "gtopt_1.log").write_text(DROP_LOG, encoding="utf-8")
    d = st.aperture_drops(tmp_path)
    assert (d["events"], d["dropped"], d["timeout"], d["genuine"]) == (2, 21, 6, 15)
    assert d["worst_genuine"] == ["i19 s4 p30 15/33"]


def test_reservoir_trajectory_and_negative_lmps(tmp_path: Path) -> None:
    assert st.reservoir_trajectory(tmp_path) == []
    assert not st.negative_lmps(tmp_path)
    _long_table(
        tmp_path / "Reservoir" / "efin_sol.parquet",
        [(1, 1, 1, 10.0), (2, 1, 1, 20.0), (1, 2, 1, 5.0)],
    )
    traj = st.reservoir_trajectory(tmp_path)
    assert traj[0] == {
        "reservoir": 1,
        "stage": 1,
        "min": 10.0,
        "mean": 15.0,
        "max": 20.0,
    }
    _long_table(
        tmp_path / "Bus" / "balance_dual.parquet",
        [(1, 1, 1, -3.0), (1, 1, 2, 4.0), (1, 2, 2, 1.0)],
    )
    neg = st.negative_lmps(tmp_path)
    assert neg == {"values": 3, "negative": 1, "buses_with_negative": [1], "min": -3.0}


def test_long_table_unreadable_or_wrong_shape(tmp_path: Path) -> None:
    path = tmp_path / "Reservoir" / "efin_sol.parquet"
    path.parent.mkdir(parents=True)
    path.write_text("not parquet", encoding="utf-8")
    assert st.reservoir_trajectory(tmp_path) == []
    pq.write_table(pa.table({"a": [1]}), path)
    assert st.reservoir_trajectory(tmp_path) == []


def test_scene_objectives(tmp_path: Path) -> None:
    assert not st.scene_objectives(tmp_path)
    (tmp_path / "solution.csv").write_text(
        "scene,phase,obj_value\n1,1,10.5\n1,2,1.5\n2,1,3\n3,1,bad\n",
        encoding="utf-8",
    )
    # [regresión] 1.5 is the future cost already inside the 10.5 of phase 1
    assert st.scene_objectives(tmp_path) == {"1": 10.5, "2": 3.0}
    # the phases of a monolithic run hold their own cost only
    (tmp_path / "planning.json").write_text('{"options": {}}', encoding="utf-8")
    assert st.scene_objectives(tmp_path) == {"1": 12.0, "2": 3.0}


def _run(tmp_path: Path, stage: str) -> st.StageRun:
    case = _write_case(tmp_path)
    staged = tmp_path / f"case.stage_{stage}.json"
    staged.write_text("{}", encoding="utf-8")
    return st.StageRun(
        stage=stage,
        case_json=case,
        staged_json=staged,
        output_directory=st.STAGE_OUTPUT[stage],
        info={"case_sha256": "abc", "sddp": {"levels": ["L0_lp"]}},
        notes=["a note"],
    )


def test_finish_sddp_stage(tmp_path: Path) -> None:
    run = _run(tmp_path, "sddp")
    res = tmp_path / "results_sddp"
    (res / "cuts" / "L0_lp").mkdir(parents=True)
    (res / "cuts" / st.CUT_CSV).write_text(CUTS, encoding="utf-8")
    (res / "cuts" / "L0_lp" / st.CUT_CSV).write_text(CUTS, encoding="utf-8")
    (res / "cuts" / "cascade_progress.json").write_text(
        json.dumps(
            {
                "levels": [
                    {"name": "L0_lp", "status": "done", "converged": True, "iters": 7}
                ]
            }
        ),
        encoding="utf-8",
    )
    (res / "solver_status.json").write_text(
        json.dumps(
            {
                "status": "converged",
                "converged": True,
                "iteration": 7,
                "lower_bound": 1.0,
                "upper_bound": 1.0,
                "gap": 0.0,
                "aperture_summary": {"solves": 3},
            }
        ),
        encoding="utf-8",
    )
    (res / "logs").mkdir()
    (res / "logs" / "gtopt_1.log").write_text(DROP_LOG, encoding="utf-8")
    _long_table(res / "Reservoir" / "efin_sol.parquet", [(1, 1, 1, 10.0)])
    doc = st.finish_stage(run, res, 0)
    assert [c["path"] for c in doc["cuts"]] == [
        "cuts/L0_lp/sddp_cuts.csv",
        "cuts/sddp_cuts.csv",
    ]
    assert doc["cuts"][1]["level"] is None
    assert doc["cuts"][0]["num_cuts"] == 3
    assert doc["sddp"]["converged"] is True
    man = st.read_stage_manifest(res)
    assert man is not None and man["staged_json_sha256"]
    report = (res / st.STAGE_REPORT).read_text(encoding="utf-8")
    for text in (
        "## Levels",
        "| L0_lp | done | True | 7 |",
        "## Cut files",
        "6 timed out, 15 genuine",
        "genuine drops at i19 s4 p30",
        "## Reservoir end-of-stage volume",
        "note: a note",
    ):
        assert text in report


def test_finish_mip_stage(tmp_path: Path) -> None:
    run = _run(tmp_path, "mip")
    run.info.update({"cut_file": "/c.csv", "cut_sha256": "1", "boundary_file": "/b"})
    run.staged_json.unlink()
    res = tmp_path / "results_mip"
    res.mkdir()
    (res / "solution.csv").write_text("scene,obj_value\n1,42\n", encoding="utf-8")
    _long_table(res / "Bus" / "balance_dual.parquet", [(1, 1, 3, -1.0)])
    doc = st.finish_stage(run, res, 1)
    assert doc["staged_json_sha256"] is None
    assert doc["objective"] == {"1": 42.0}
    report = (res / st.STAGE_REPORT).read_text(encoding="utf-8")
    assert "objective scene 1: 42" in report
    assert "## Negative LMPs" in report
    assert "buses: 3" in report
    assert "cuts: `/c.csv`" in report
