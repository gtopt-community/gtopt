# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily uc``: the weekly UC MIP sub-case from the SDDP cuts."""

from __future__ import annotations

import copy
import csv
import json
import sys
from pathlib import Path
from typing import Any

import pytest

from gtopt_cuts.manifest import manifest_path_for, new_manifest
from gtopt_daily import main as daily_main
from gtopt_daily import uc_week as uw
from run_gtopt import _stage as st

N_SCEN = 3


def _case() -> dict[str, Any]:
    """A two-phase cascade case: phase 0 one stage of 4 h, 3 hydrologies."""
    return {
        "options": {
            "method": "cascade",
            "input_directory": ".",
            "output_directory": "results",
            "model_options": {"use_single_bus": True, "battery_mode_binary": True},
            "sddp_options": {},
            "cascade_options": {
                "level_array": [
                    {
                        "uid": 1,
                        "name": "L0_lp",
                        "model_options": {
                            "continuous_phases": "all",
                            "skip_commitment": True,
                        },
                    },
                    {
                        "uid": 2,
                        "name": "L1_week1_mip",
                        "active": False,
                        "model_options": {"continuous_phases": "1:", "lossless": False},
                    },
                ]
            },
        },
        "simulation": {
            "block_array": [
                {"uid": i + 1, "duration": 1.0, "commitment_cell": i // 2}
                for i in range(4)
            ]
            + [{"uid": 5, "duration": 24.0}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 4},
                {"uid": 2, "first_block": 4, "count_block": 1},
            ],
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 1},
                {"uid": 2, "first_stage": 1, "count_stage": 1, "apertures": [51]},
            ],
            "scenario_array": [
                {"uid": 51 + i, "probability_factor": 1.0 / N_SCEN, "hydrology": 50 + i}
                for i in range(N_SCEN)
            ],
            "scene_array": [
                {"uid": i + 1, "first_scenario": i, "count_scenario": 1}
                for i in range(N_SCEN)
            ],
        },
        "system": {
            "name": "sys",
            "reservoir_array": [{"uid": 1, "name": "rsv", "eini": 20, "efin": 10.0}],
            "battery_array": [
                {"uid": 1, "name": "bat", "commitment": True, "mode_binary": True},
                {"uid": 2, "name": "bat2", "exclusive_charge_discharge": False},
            ],
            "line_array": [
                {"uid": 1, "name": "l1", "switchable": True},
                {"uid": 2, "name": "l2"},
            ],
            "commitment_array": [
                {"uid": 1, "name": "c1"},
                {"uid": 2, "name": "c2", "relax": True, "members": ["g1"]},
            ],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "GEN_BAT_bat",
                    "expression": '1 * battery("bat").discharge = 12.5',
                    "rhs": [1.0],
                },
                {
                    "uid": 2,
                    "name": "LOAD_BAT_bat",
                    "expression": '1*battery("bat").charge >= -1e-3',
                    "rhs": 0,
                },
                {
                    "uid": 3,
                    "name": "already_off",
                    "expression": '1 * battery("bat").charge <= 5',
                    "rhs": 0,
                    "active": False,
                },
                {
                    "uid": 4,
                    "name": "two_terms",
                    "expression": (
                        '1 * battery("bat").charge + 1 * battery("bat2").charge <= 5'
                    ),
                    "rhs": 0,
                },
                {
                    "uid": 5,
                    "name": "no_rhs",
                    "expression": '1 * battery("bat").charge <= 5',
                },
            ],
            "future_cost_array": [
                {"uid": 1, "name": "fcf", "cuts_file": "b.csv", "cut_scale": 1.0}
            ],
        },
    }


#: Phase-1 cuts of the three scenes (and one phase-2 cut).
CUTS = (
    "phase,iteration,scene,rhs,Reservoir:rsv\n"
    "1,1,1,100.0,-2.0\n"
    "1,1,2,90.0,-1.5\n"
    "1,1,3,80.0,-1.0\n"
    "2,1,1,50.0,-1.0\n"
)


def _manifest(path: Path, *, folded: bool, probs: list[float]) -> None:
    m = new_manifest()
    m["discount"]["probability_folded"] = folded
    m["scenarios"]["scenes"] = [
        {"uid": i + 1, "probability": p} for i, p in enumerate(probs)
    ]
    manifest_path_for(path).write_text(json.dumps(m), encoding="utf-8")


def _setup(
    tmp_path: Path, *, folded: bool | None = None, data: dict[str, Any] | None = None
) -> tuple[Path, Path]:
    case_dir = tmp_path / "case"
    case_dir.mkdir(parents=True)
    case = case_dir / "daily_x.json"
    case.write_text(json.dumps(data or _case()), encoding="utf-8")
    res = tmp_path / "results"
    (res / "cuts").mkdir(parents=True)
    cut = res / "cuts" / st.CUT_CSV
    cut.write_text(CUTS, encoding="utf-8")
    if folded is not None:
        _manifest(cut, folded=folded, probs=[1.0 / N_SCEN] * N_SCEN)
    return case, res


# ---------------------------------------------------------------------------
# single steps
# ---------------------------------------------------------------------------


def test_select_hydrology_keeps_one_scenario_in_its_scene() -> None:
    data = _case()
    info = uw.select_hydrology(data, 51)
    sim = data["simulation"]
    assert sim["scenario_array"] == [
        {"uid": 52, "probability_factor": 1.0, "hydrology": 51}
    ]
    assert sim["scene_array"] == [{"uid": 2, "first_scenario": 0, "count_scenario": 1}]
    assert info == {
        "scenario_uid": 52,
        "scene_uid": 2,
        "hydrology": 51,
        "hydrology_default": False,
        "scenarios_dropped": 2,
    }


def test_select_hydrology_multi_scenario_scene_and_errors() -> None:
    data = _case()
    sim = data["simulation"]
    sim["scene_array"] = [{"uid": 7, "first_scenario": 1}]  # scenarios 52, 53
    assert uw.select_hydrology(copy.deepcopy(data), 52)["scene_uid"] == 7
    with pytest.raises(ValueError, match="belongs to no scene"):
        uw.select_hydrology(copy.deepcopy(data), 50)
    with pytest.raises(ValueError, match=r"hydrologies: \[50, 51, 52\]"):
        uw.select_hydrology(copy.deepcopy(data), 67)
    # no scene_array: one default scene over every scenario
    data2 = _case()
    del data2["simulation"]["scene_array"]
    assert uw.select_hydrology(data2, 50)["scene_uid"] == 1


def test_free_battery_schedules() -> None:
    system = _case()["system"]
    freed = uw.free_battery_schedules(system)
    assert freed == ["GEN_BAT_bat", "LOAD_BAT_bat"]
    active = {u["name"]: u.get("active", True) for u in system["user_constraint_array"]}
    assert active == {
        "GEN_BAT_bat": False,
        "LOAD_BAT_bat": False,
        "already_off": False,
        "two_terms": True,
        "no_rhs": True,
    }
    assert not uw.free_battery_schedules({})


def test_drop_storage_integers() -> None:
    data = _case()
    mo = data["options"]["model_options"]
    changed = uw.drop_storage_integers(data["system"], mo)
    assert changed == [
        "battery:bat.commitment",
        "battery:bat.mode_binary",
        "line:l1.switchable",
        "model_options.battery_mode_binary",
    ]
    assert mo["battery_mode_binary"] is False
    assert data["system"]["battery_array"][1]["exclusive_charge_discharge"] is False
    assert not uw.drop_storage_integers(data["system"], mo)  # idempotent


def test_derive_cut_scale(tmp_path: Path) -> None:
    cut = tmp_path / "c.csv"
    cut.write_text(CUTS, encoding="utf-8")
    scale, why = uw.derive_cut_scale(cut)
    assert scale is None and "no manifest" in why
    _manifest(cut, folded=False, probs=[1 / 18] * 18)
    assert uw.derive_cut_scale(cut) == (None, "cuts at unit probability (no cut_scale)")
    # an older gtopt (before cut schema v5): rows carry p = 1/18
    _manifest(cut, folded=True, probs=[1 / 18] * 18)
    scale, why = uw.derive_cut_scale(cut)
    assert scale == pytest.approx(18.0) and "1/p = 18" in why
    _manifest(cut, folded=True, probs=[1.0])
    assert uw.derive_cut_scale(cut)[0] is None
    _manifest(cut, folded=True, probs=[0.25, 0.75])
    with pytest.raises(ValueError, match="unequal scene probabilities"):
        uw.derive_cut_scale(cut)


def test_apply_solver_options_defaults() -> None:
    opts: dict[str, Any] = {"solver_options": {"algorithm": "dual", "presolve": True}}
    args = uw.apply_solver_options(opts, uw.UcSolverOptions())
    so = opts["solver_options"]
    assert so == {
        "algorithm": "barrier",
        "presolve": True,
        "threads": 18,
        "mip_lp_algorithm": "barrier",
        "mip_gap": 0.01,
        "optimal_eps": 1e-6,
        "feasible_eps": 1e-6,
        "mip_polish_crossover": "none",
    }
    assert opts["monolithic_options"]["mip_start"] == {
        "enabled": True,
        "relax": {"solver_options": {"crossover": "none"}},
        "dive": {"polish_vertex": False},
    }
    assert args[:3] == ["--solver", "cplex", "--mip-start"]
    sets = [args[i + 1] for i, a in enumerate(args) if a == "--set"]
    assert sets == [
        "solver_options.algorithm=barrier",
        "solver_options.threads=18",
        "solver_options.presolve=true",
        "solver_options.mip_lp_algorithm=barrier",
        "solver_options.mip_gap=0.01",
        "solver_options.optimal_eps=1e-06",
        "solver_options.feasible_eps=1e-06",
        "solver_options.mip_polish_crossover=none",
        "monolithic_options.mip_start.relax.solver_options.crossover=none",
        "monolithic_options.mip_start.dive.polish_vertex=false",
    ]


def test_apply_solver_options_overrides() -> None:
    opts: dict[str, Any] = {}
    so = uw.UcSolverOptions(
        solver="highs", threads=4, mip_start=False, relax_crossover="auto"
    )
    args = uw.apply_solver_options(opts, so)
    assert args[:2] == ["--solver", "highs"] and "--mip-start" not in args
    assert opts["monolithic_options"]["mip_start"]["enabled"] is False
    assert "solver_options.threads=4" in args


def test_apply_solver_options_polish_crossover_unset() -> None:
    """``polish_crossover = ""`` keeps the case's crossover (option unset)."""
    opts: dict[str, Any] = {}
    args = uw.apply_solver_options(opts, uw.UcSolverOptions(polish_crossover=""))
    assert "mip_polish_crossover" not in opts["solver_options"]
    assert not any("mip_polish_crossover" in a for a in args)


def test_apply_solver_options_polish_crossover_value() -> None:
    opts: dict[str, Any] = {}
    args = uw.apply_solver_options(opts, uw.UcSolverOptions(polish_crossover="primal"))
    assert opts["solver_options"]["mip_polish_crossover"] == "primal"
    assert "solver_options.mip_polish_crossover=primal" in args


def test_uc_summary() -> None:
    data = _case()
    assert uw.uc_summary(data) == {
        "stages": 2,
        "blocks": 5,
        "commitment_cells": 2,
        "commitments": 2,
        "commitments_with_members": 1,
        "commitments_integer": 1,
        "battery_integer": 1,
    }
    assert uw.uc_summary({})["blocks"] == 0


# ---------------------------------------------------------------------------
# prepare_uc_week
# ---------------------------------------------------------------------------


def test_prepare_uc_week_defaults(tmp_path: Path) -> None:
    case, res = _setup(tmp_path, folded=False)
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=51))
    assert run.staged_json == case.parent / "uc_week.json"
    out = json.loads(run.staged_json.read_text(encoding="utf-8"))
    o = out["options"]
    assert o["method"] == "monolithic" and "cascade_options" not in o
    mo = o["model_options"]
    assert mo["skip_commitment"] is False and mo["lossless"] is False
    assert "continuous_phases" not in mo
    assert mo["battery_mode_binary"] is False
    assert o["output_directory"] == str(run.uc_dir / "results_lossy")
    sim = out["simulation"]
    assert len(sim["stage_array"]) == 1 and len(sim["block_array"]) == 4
    assert [s["uid"] for s in sim["scenario_array"]] == [52]
    fc = out["system"]["future_cost_array"]
    assert fc == [
        {
            "uid": 1,
            "name": "stage_boundary",
            "description": "phase-0 boundary cuts of the sddp stage",
            "cuts_file": str(run.uc_dir / "boundary_cuts.csv"),
            "sharing": "shared",
            "cut_splice": "off",
            "mode": "combined",
            "cut_filter": "dominated",
        }
    ]
    # every scene's phase-1 cut, scene column kept (combined ignores it)
    with open(run.uc_dir / "boundary_cuts.csv", encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert [r["scene"] for r in rows] == ["1", "2", "3"]
    # efin dropped, battery program freed, no battery / line binaries
    sysd = out["system"]
    assert "efin" not in sysd["reservoir_array"][0]
    assert sysd["user_constraint_array"][0]["active"] is False
    assert sysd["line_array"][0]["switchable"] is False
    info = json.loads((run.uc_dir / "uc_info.json").read_text(encoding="utf-8"))
    assert info["hydrology"]["scene_uid"] == 2
    assert info["cut_scale"]["value"] is None
    assert info["battery_programs_freed"] == ["GEN_BAT_bat", "LOAD_BAT_bat"]
    assert info["summary"]["battery_integer"] == 0
    assert any("not guarded" in n for n in info["notes"])
    args = (run.uc_dir / "gtopt_args.txt").read_text(encoding="utf-8").split("\n")
    assert args[:3] == ["--solver", "cplex", "--mip-start"]
    assert list(run.variants) == ["lossy"]
    assert run.variants["lossy"][0] == str(run.staged_json)
    assert run.variants["lossy"][-3:] == [
        "model_options.lossless=false",
        "--set",
        f"output_directory={run.uc_dir / 'results_lossy'}",
    ]


def test_prepare_uc_week_old_behaviour_reachable(tmp_path: Path) -> None:
    case, res = _setup(tmp_path, folded=True)
    opts = uw.UcWeekOptions(
        hydrology=50,
        tag="old",
        losses="both",
        boundary_mode="separated",
        cut_filter="none",
        battery_schedules="keep",
        storage_integers="keep",
    )
    run = uw.prepare_uc_week(case, res, opts)
    out = json.loads(run.staged_json.read_text(encoding="utf-8"))
    fc = out["system"]["future_cost_array"][0]
    assert fc["mode"] == "separated" and fc["sharing"] == "per_scene"
    assert fc["cut_scale"] == pytest.approx(3.0)  # 1/p of the folded file
    assert out["system"]["user_constraint_array"][0].get("active", True) is True
    assert out["system"]["battery_array"][0]["commitment"] is True
    assert out["options"]["model_options"]["lossless"] is False
    assert list(run.variants) == ["lossy", "lossless"]
    assert "model_options.lossless=true" in run.variants["lossless"]
    # explicit cut scale wins; 1.0 writes nothing
    run = uw.prepare_uc_week(
        case, res, uw.UcWeekOptions(hydrology=50, losses="lossless", cut_scale=1.0)
    )
    out = json.loads(run.staged_json.read_text(encoding="utf-8"))
    assert "cut_scale" not in out["system"]["future_cost_array"][0]
    assert out["options"]["model_options"]["lossless"] is True
    assert run.info["cut_scale"]["why"] == "--uc-cut-scale given"


def test_prepare_uc_week_cplex_prm_and_given_cut_file(tmp_path: Path) -> None:
    case, res = _setup(tmp_path)
    solvers = case.parent / "solvers"
    solvers.mkdir()
    (solvers / "cplex.prm").write_text(
        "CPXPARAM_LPMethod 2\nCPXPARAM_MIP_Tolerances_MIPGap 0.01\n", encoding="utf-8"
    )
    other = tmp_path / "mine.csv"
    other.write_text(CUTS, encoding="utf-8")
    run = uw.prepare_uc_week(
        case, tmp_path / "nowhere", uw.UcWeekOptions(hydrology=52, cuts=other)
    )
    out = json.loads(run.staged_json.read_text(encoding="utf-8"))
    prm = out["options"]["solver_options"]["param_file"]
    assert prm == str(run.uc_dir / "cplex.prm")
    assert "LPMethod" not in Path(prm).read_text(encoding="utf-8")
    assert run.info["notes"] == [f"cut file given: {other}"]
    with pytest.raises(FileNotFoundError, match="--uc-cuts"):
        uw.prepare_uc_week(
            case, res, uw.UcWeekOptions(hydrology=52, cuts=tmp_path / "missing.csv")
        )


def test_prepare_uc_week_stage_manifest_guard(tmp_path: Path) -> None:
    case, res = _setup(tmp_path)
    cut = res / "cuts" / st.CUT_CSV
    st.write_stage_manifest(
        res,
        {
            "stage": "sddp",
            "case_sha256": "other",
            "cuts": [{"path": "cuts/sddp_cuts.csv", "sha256": st.sha256_file(cut)}],
        },
    )
    with pytest.raises(ValueError, match="another case"):
        uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50))
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, force=True))
    assert any("--force" in n for n in run.info["notes"])


@pytest.mark.parametrize(
    ("field", "value", "match"),
    [
        ("losses", "half", "--uc-losses"),
        ("boundary_mode", "x", "--uc-boundary-mode"),
        ("cut_filter", "x", "--uc-cut-filter"),
        ("battery_schedules", "x", "--uc-battery-schedules"),
        ("storage_integers", "x", "--uc-storage-integers"),
        ("cut_scale", -1.0, "must be > 0"),
    ],
)
def test_prepare_uc_week_rejects_bad_options(
    tmp_path: Path, field: str, value: Any, match: str
) -> None:
    case, res = _setup(tmp_path)
    opts = uw.UcWeekOptions(hydrology=51)
    setattr(opts, field, value)
    with pytest.raises(ValueError, match=match):
        uw.prepare_uc_week(case, res, opts)


def test_prepare_uc_week_errors(tmp_path: Path) -> None:
    case, res = _setup(tmp_path)
    with pytest.raises(ValueError, match="sddp_cuts.csv not found"):
        uw.prepare_uc_week(case, tmp_path / "empty", uw.UcWeekOptions(hydrology=50))
    bad = tmp_path / "list.json"
    bad.write_text("[]", encoding="utf-8")
    with pytest.raises(ValueError, match="not a planning JSON"):
        uw.prepare_uc_week(bad, res, uw.UcWeekOptions(hydrology=50))
    mono = _case()
    mono["options"]["method"] = "monolithic"
    case2, res2 = _setup(tmp_path / "m", data=mono)
    with pytest.raises(ValueError, match="sddp or cascade"):
        uw.prepare_uc_week(case2, res2, uw.UcWeekOptions(hydrology=50))
    # no cut of phase 1: the transform fails
    (res / "cuts" / st.CUT_CSV).write_text(
        "phase,iteration,scene,rhs,Reservoir:rsv\n2,1,1,1.0,-1.0\n", encoding="utf-8"
    )
    with pytest.raises(ValueError, match="transform"):
        uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50))


def test_transform_rc_nonzero(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    case, res = _setup(tmp_path)
    monkeypatch.setattr(uw, "transform_boundary", lambda *a: 3)
    with pytest.raises(ValueError, match="rc 3"):
        uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50))


# ---------------------------------------------------------------------------
# run + CLI
# ---------------------------------------------------------------------------


def _fake_gtopt(tmp_path: Path, rc: int) -> str:
    """A python script standing in for gtopt: records argv, cwd and env."""
    exe = tmp_path / f"fake_gtopt_{rc}.py"
    exe.write_text(
        f"#!{sys.executable}\n"
        "import json, os, sys\n"
        "with open(os.environ['FAKE_LOG'], 'a', encoding='utf-8') as fh:\n"
        "    fh.write(json.dumps({'argv': sys.argv[1:], 'cwd': os.getcwd(),\n"
        "        'threads': os.environ.get('GTOPT_TEST_THREADS')}) + '\\n')\n"
        "print('solved')\n"
        f"sys.exit({rc})\n",
        encoding="utf-8",
    )
    exe.chmod(0o755)
    return str(exe)


def _calls(path: Path) -> list[dict[str, Any]]:
    return [json.loads(x) for x in path.read_text(encoding="utf-8").splitlines()]


def test_run_uc_week_both_variants(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    case, res = _setup(tmp_path)
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, losses="both"))
    log = tmp_path / "calls.jsonl"
    monkeypatch.setenv("FAKE_LOG", str(log))
    monkeypatch.delenv("GTOPT_TEST_THREADS", raising=False)
    codes = uw.run_uc_week(run, _fake_gtopt(tmp_path, 0), ["--x"], threads=18)
    assert codes == {"lossy": 0, "lossless": 0}
    calls = _calls(log)
    assert [c["cwd"] for c in calls] == [str(case.parent)] * 2
    assert [c["threads"] for c in calls] == ["18", "18"]
    assert calls[1]["argv"][-1] == "--x"
    assert (run.uc_dir / "log_lossless.txt").read_text(encoding="utf-8") == "solved\n"
    # a failing run stops the loop; an existing core cap is kept
    log.unlink()
    monkeypatch.setenv("GTOPT_TEST_THREADS", "4")
    codes = uw.run_uc_week(run, _fake_gtopt(tmp_path, 5), threads=18)
    assert codes == {"lossy": 5}
    assert _calls(log)[0]["threads"] == "4"


def test_cli_uc_prepare_and_run(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture
) -> None:
    case, res = _setup(tmp_path, folded=True)
    argv = [
        "uc",
        str(case.parent),
        "--sddp-results",
        str(res),
        "--uc-hydrology",
        "51",
        "--uc-threads",
        "6",
        "--uc-polish-vertex",
        "--no-uc-mip-start",
        "--uc-cut-scale",
        "2",
    ]
    assert daily_main.main(argv) == 0
    text = capsys.readouterr().out
    assert "staged:" in text and "run lossy: gtopt" in text
    assert "cut scale: 2.0 (--uc-cut-scale given)" in text
    out = json.loads((case.parent / "uc_week.json").read_text(encoding="utf-8"))
    ms = out["options"]["monolithic_options"]["mip_start"]
    assert ms["enabled"] is False and ms["dive"]["polish_vertex"] is True
    assert out["options"]["solver_options"]["threads"] == 6
    log = tmp_path / "calls.jsonl"
    monkeypatch.setenv("FAKE_LOG", str(log))
    monkeypatch.delenv("GTOPT_TEST_THREADS", raising=False)
    fake = _fake_gtopt(tmp_path, 0)
    rc = daily_main.main(
        [*argv, "--run", "--gtopt", fake, "--", "--set", "solver_options.log_level=1"]
    )
    assert rc == 0
    call = _calls(log)[0]
    assert call["threads"] == "6"
    assert call["argv"][-2:] == ["--set", "solver_options.log_level=1"]
    assert "lossy: rc 0" in capsys.readouterr().out
    assert daily_main.main([*argv, "--run", "--gtopt", _fake_gtopt(tmp_path, 7)]) == 7
    # a bad hydrology is a clean CLI error
    bad = [*argv[:5], "99"]
    assert daily_main.main(bad) == 2
    assert "no scenario with that hydrology" in capsys.readouterr().err


def test_cli_uc_defaults() -> None:
    args = daily_main.build_parser().parse_args(
        ["uc", "c", "--sddp-results", "r", "--uc-hydrology", "67"]
    )
    opts = daily_main.uc_options(args)
    assert opts == uw.UcWeekOptions(hydrology=67)
    assert opts.solver == uw.UcSolverOptions()


def test_cuts_of_the_last_cascade_level(tmp_path: Path) -> None:
    """A cascade run straight through gtopt: cuts/<level>/sddp_cuts.csv."""
    case, res = _setup(tmp_path)
    cut = res / "cuts" / st.CUT_CSV
    data = _case()
    assert uw.last_level_with_cuts(res, data) is None
    assert uw.last_level_with_cuts(res, {}) is None
    (res / "cuts" / "L0_lp").mkdir()
    cut.rename(res / "cuts" / "L0_lp" / st.CUT_CSV)
    assert uw.last_level_with_cuts(res, data) == "L0_lp"
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50))
    assert run.info["cut_file"] == str(res / "cuts" / "L0_lp" / st.CUT_CSV)
    assert "cuts of the last cascade level with cuts: L0_lp" in run.info["notes"]
    # --level picks it explicitly (no note)
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=50, level="L0_lp"))
    assert len(run.info["notes"]) == 1


def test_select_hydrology_default_is_the_last() -> None:
    """No hydrology given: the last (highest) one, closest to the PCP data."""
    data = _case()
    info = uw.select_hydrology(data)
    assert info["hydrology"] == 52 and info["hydrology_default"] is True
    assert info["scenario_uid"] == 53 and info["scene_uid"] == 3
    bare = _case()
    for sc in bare["simulation"]["scenario_array"]:
        del sc["hydrology"]
    with pytest.raises(ValueError, match="no 'hydrology' number"):
        uw.select_hydrology(bare)


def test_cli_uc_hydrology_default_none() -> None:
    args = daily_main.build_parser().parse_args(["uc", "c", "--sddp-results", "r"])
    assert daily_main.uc_options(args).hydrology is None


def test_prepare_uc_week_without_mip_level_keeps_integers(tmp_path: Path) -> None:
    """Every cascade level relaxes all phases (the daily drops its MIP level):
    the UC week must still be integer, never the LP relaxation."""
    case, res = _setup(tmp_path, folded=False)
    data = json.loads(case.read_text(encoding="utf-8"))
    levels = data["options"]["cascade_options"]["level_array"]
    data["options"]["cascade_options"]["level_array"] = levels[:1]
    case.write_text(json.dumps(data), encoding="utf-8")
    run = uw.prepare_uc_week(case, res, uw.UcWeekOptions(hydrology=51))
    out = json.loads(run.staged_json.read_text(encoding="utf-8"))
    assert "continuous_phases" not in out["options"]["model_options"]
    assert run.info["continuous_phases_dropped"] == "all"
