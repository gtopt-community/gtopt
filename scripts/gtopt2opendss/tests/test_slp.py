# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the AC sequential-LP loop (gtopt2opendss.slp).

The AC engine and the gtopt runs are faked, so the loop logic (plan
fixing, correction terms, convergence) is checked without
``opendssdirect`` or the gtopt binary; ``test_slp_e2e.py`` runs the real
pipeline when both are present.
"""

from __future__ import annotations

import json
import math
import stat
import sys
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from gtopt2opendss import ac, slp
from gtopt2opendss import main as main_mod
from gtopt2opendss.tests.test_ac import fake_engine


def _write(path: Path, rows: list[tuple[int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    body = "\n".join(f"1,1,{b},{u},{v}" for u, b, v in rows)
    path.write_text('"scenario","stage","block","uid","value"\n' + body + "\n")


def _write_stage(path: Path, rows: list[tuple[int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    body = "\n".join(f"1,1,{u},{v}" for u, v in rows)
    path.write_text('"scenario","stage","uid","value"\n' + body + "\n")


def _feeder(n_blocks: int = 2) -> dict[str, Any]:
    """Slack s -> a -> b, a candidate parallel line, a reconductoring
    alternative, a regulator, a switch, a capacitor and a BESS."""
    return {
        "options": {"model_options": {"network_model": "lindistflow"}},
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(n_blocks)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": n_blocks}],
        },
        "system": {
            "name": "f",
            "bus_array": [
                {"uid": 1, "name": "s", "voltage": 10, "reference_theta": 0},
                {"uid": 2, "name": "a", "voltage": 10, "vmin_pu": 0.95},
                {"uid": 3, "name": "b", "voltage": 10, "vmin_pu": 0.95},
            ],
            "generator_array": [{"uid": 1, "name": "src", "bus": 1, "pmax": 99}],
            "demand_array": [
                {
                    "uid": 1,
                    "name": "d",
                    "bus": 3,
                    "lmax": [[1.0, 2.0][:n_blocks]],
                    "power_factor": 0.9,
                }
            ],
            "line_array": [
                {
                    "uid": 1,
                    "name": "l1",
                    "bus_a": 1,
                    "bus_b": 2,
                    "voltage": 10,
                    "resistance": 1.0,
                    "reactance": 2.0,
                    "tmax_ab": 5,
                },
                {
                    "uid": 2,
                    "name": "l2",
                    "bus_a": "a",
                    "bus_b": "b",
                    "resistance": 0.5,
                    "reactance": 1.0,
                    "tmax_ab": 5,
                    "line_losses_mode": "piecewise",
                },
                {
                    "uid": 3,
                    "name": "l1_x2",
                    "bus_a": 1,
                    "bus_b": 2,
                    "voltage": 10,
                    "resistance": 1.0,
                    "reactance": 2.0,
                    "type": "candidate",
                    "capacity": 0.0,
                    "expcap": 5,
                    "expmod": 1,
                    "integer_expmod": True,
                    "annual_capcost": 10,
                },
                {
                    "uid": 4,
                    "name": "l2_rc",
                    "bus_a": "a",
                    "bus_b": "b",
                    "resistance": 0.25,
                    "reactance": 0.5,
                    "type": "candidate",
                    "replaces": "l2",
                    "capacity": 0.0,
                    "expcap": 6,
                    "expmod": 1,
                    "integer_expmod": True,
                },
                {
                    "uid": 5,
                    "name": "l2_reg",
                    "bus_a": "a",
                    "bus_b": "b",
                    "resistance": 0.5,
                    "reactance": 1.0,
                    "type": "candidate",
                    "replaces": 2,
                    "tap_ratio_min": 0.9,
                    "tap_ratio_max": 1.1,
                    "tap_steps": 32,
                    "capacity": 0.0,
                    "expcap": 5,
                    "expmod": 1,
                },
                {
                    "uid": 6,
                    "name": "tie",
                    "bus_a": 1,
                    "bus_b": 3,
                    "resistance": 3.0,
                    "reactance": 3.0,
                    "tmax_ab": 2,
                    "switchable": True,
                },
                {
                    "uid": 7,
                    "name": "tie2",
                    "bus_a": 1,
                    "bus_b": 3,
                    "resistance": 3.0,
                    "reactance": 3.0,
                    "tmax_ab": 2,
                    "switchable": True,
                },
            ],
            "capacitor_array": [
                {
                    "uid": 1,
                    "name": "cap_b",
                    "bus": 3,
                    "q_step": 0.3,
                    "switched": True,
                    "integer_steps": True,
                    "capacity": 0.0,
                    "expcap": 0.3,
                    "expmod": 4,
                    "integer_expmod": True,
                },
                {"uid": 2, "name": "cap_a", "bus": "a", "capacity": 0.2},
            ],
            "battery_array": [
                {
                    "uid": 1,
                    "name": "bess",
                    "bus": 3,
                    "capacity": 0.0,
                    "expcap": 1,
                    "expmod": 4,
                    "integer_expmod": True,
                }
            ],
        },
    }


def _results(out: Path) -> Path:
    _write_stage(
        out / "Line" / "capainst_sol_s0_p0.csv", [(3, 0.0), (4, 6.0), (5, 0.0)]
    )
    _write_stage(out / "Capacitor" / "capainst_sol_s0_p0.csv", [(1, 0.6)])
    _write_stage(out / "Battery" / "capainst_sol_s0_p0.csv", [(1, 0.0)])
    _write_stage(out / "Line" / "switch_sol_s0_p0.csv", [(6, 1.0), (7, 0.0)])
    out.joinpath("solution.csv").write_text('"obj_value","status"\n123.5,0\n')
    return out


# ── options / small helpers ──────────────────────────────────────────


def test_options_validate() -> None:
    slp.SlpOptions().validate()
    for bad in (
        {"loss_mode": "x"},
        {"operational": "x"},
        {"damping": 0.0},
        {"damping": 1.5},
        {"max_iter": -1},
    ):
        with pytest.raises(ValueError):
            slp.SlpOptions(**bad).validate()  # type: ignore[arg-type]


def test_read_objective(tmp_path: Path) -> None:
    _results(tmp_path)
    assert slp.read_objective(tmp_path) == pytest.approx(123.5)


def test_has_integers() -> None:
    p = _feeder()
    assert slp.has_integers(p)
    sys_ = p["system"]
    for arr in ("battery_array", "capacitor_array"):
        sys_[arr] = []
    sys_["line_array"] = sys_["line_array"][:2]
    assert not slp.has_integers(p)
    sys_["capacitor_array"] = [{"name": "c", "switched": True}]
    assert slp.has_integers(p)
    sys_["capacitor_array"] = []
    sys_["line_array"][0]["switchable"] = True
    assert slp.has_integers(p)


def test_select_blocks() -> None:
    p = _feeder()
    assert slp.select_blocks(p, "all") == [0, 1]
    assert slp.select_blocks(p, "peak") == [1]
    assert slp.select_blocks(p, [1, 0, 1]) == [0, 1]
    with pytest.raises(ValueError):
        slp.select_blocks(p, "x")
    with pytest.raises(ValueError):
        slp.select_blocks(p, [2])
    assert slp.block_loads(p) == [1.0, 2.0]


def test_slack_names() -> None:
    p = _feeder()
    assert slp._slack_names(p) == {"s"}  # pylint: disable=protected-access
    p["system"]["bus_array"][0].pop("reference_theta")
    assert slp._slack_names(p) == {"s"}  # pylint: disable=protected-access
    p["system"]["bus_array"][1]["reference_voltage"] = 1.0
    assert slp._slack_names(p) == {"a"}  # pylint: disable=protected-access


# ── plan fixing ──────────────────────────────────────────────────────


def test_built_plan(tmp_path: Path) -> None:
    p = _feeder()
    plan = slp.built_plan(p, _results(tmp_path))
    assert plan == {
        "l1_x2": 0.0,
        "l2_rc": 6.0,
        "l2_reg": 0.0,
        "bess": 0.0,
        "cap_b": 0.6,
        "switch:tie": 1,
        "switch:tie2": 0,
    }


def test_built_plan_without_outputs(tmp_path: Path) -> None:
    p = _feeder()
    tmp_path.joinpath("solution.csv").write_text("obj_value\n1\n")
    plan = slp.built_plan(p, tmp_path)
    assert plan["l2_rc"] == 0.0 and "switch:tie" not in plan


def test_fix_plan_relax() -> None:
    p = _feeder()
    plan = {"l2_rc": 6.0, "cap_b": 0.6, "switch:tie": 1, "switch:tie2": 0}
    fixed = slp.fix_plan(p, plan)
    lines = {ln["name"]: ln for ln in fixed["system"]["line_array"]}
    # unbuilt candidates and the replaced line are gone, the open tie too
    assert set(lines) == {"l1", "l2_rc", "tie"}
    rc = lines["l2_rc"]
    assert rc["capacity"] == 6.0 and rc["tmax_ab"] == rc["tmax_ba"] == 6.0
    assert "expcap" not in rc and "replaces" not in rc and rc["type"] == "line"
    assert "switchable" not in lines["tie"]
    caps = {c["name"]: c for c in fixed["system"]["capacitor_array"]}
    assert caps["cap_b"]["capacity"] == 0.6 and caps["cap_b"]["integer_steps"] is False
    assert "expmod" not in caps["cap_b"]
    assert fixed["system"]["battery_array"] == []
    # the input is untouched
    assert len(p["system"]["line_array"]) == 7


def test_fix_plan_keep_operational() -> None:
    p = _feeder()
    plan = {"l2_reg": 5.0, "switch:tie": 1, "switch:tie2": 0}
    fixed = slp.fix_plan(p, plan, operational="keep")
    lines = {ln["name"]: ln for ln in fixed["system"]["line_array"]}
    assert set(lines) == {"l1", "l2_reg", "tie", "tie2"}  # replaced by uid 2
    assert lines["l2_reg"]["tap_steps"] == 32
    assert lines["tie"]["switchable"] and lines["tie2"]["switchable"]
    caps = {c["name"]: c for c in fixed["system"]["capacitor_array"]}
    assert "cap_b" not in caps


def test_plan_differs() -> None:
    assert not slp._plan_differs({"a": 1.0}, {"a": 1.0, "b": 0.0})  # pylint: disable=protected-access
    assert slp._plan_differs({"a": 1.0}, {"a": 0.5})  # pylint: disable=protected-access


# ── correction terms ─────────────────────────────────────────────────


def _block_ac(block: int, branches: dict[str, ac.BranchFlow], vpu: dict[str, float]):
    sol = ac.AcSolution(converged=True, vpu=vpu, branches=branches)
    return slp.BlockAc(block, sol, {}, 0.01, 0.005, "b")


def _fixed() -> dict[str, Any]:
    p = slp.fix_plan(_feeder(), {"l2_rc": 6.0, "cap_b": 0.6, "switch:tie": 0})
    return p


def test_compute_corrections_forward_and_reverse() -> None:
    p = _fixed()
    acs = [
        _block_ac(
            1,
            {
                "line.l1": ac.BranchFlow(p_a=2.1, q_a=1.0, isq=0.04),
                "transformer.l2_rc": ac.BranchFlow(p_a=-0.5, q_a=0.1, isq=0.01),
            },
            {"s": 1.0, "a": 0.98, "b": 0.96},
        )
    ]
    corr = slp.compute_corrections(p, acs, n_blocks=2, options=slp.SlpOptions())
    l1 = corr.line["l1"]
    # forward flow: offset +|z|²ℓ/V², losses at bus b
    assert l1["ldf_drop_offset"][1] == pytest.approx(5.0 * 0.04 / 100.0)
    assert l1["ldf_ploss_b"][1] == pytest.approx(0.04)
    assert l1["ldf_qloss_b"][1] == pytest.approx(0.08)
    assert l1["ldf_ploss_a"][1] == 0.0
    # block 0 has no AC solution: block 1 scaled by (1/2)²
    assert l1["ldf_ploss_b"][0] == pytest.approx(0.01)
    # reverse flow on l2_rc (voltage from bus b): offset −, losses at a
    rc = corr.line["l2_rc"]
    assert rc["ldf_drop_offset"][1] == pytest.approx(-(0.0625 + 0.25) * 0.01 / 100.0)
    assert rc["ldf_ploss_a"][1] == pytest.approx(0.0025)
    assert rc["ldf_qloss_a"][1] == pytest.approx(0.005)
    assert "tie" not in corr.line  # not in the AC circuit
    assert corr.capacitor_vsq["cap_b"] == pytest.approx([0.9216, 0.9216])
    assert corr.capacitor_vsq["cap_a"] == pytest.approx([0.9604, 0.9604])


def test_compute_corrections_options() -> None:
    p = _fixed()
    acs = [
        _block_ac(0, {"line.l1": ac.BranchFlow(1.0, 0.5, 0.04)}, {"a": 0.98}),
        _block_ac(1, {"line.l1": ac.BranchFlow(2.0, 1.0, 0.16)}, {"a": 0.97}),
    ]
    opts = slp.SlpOptions(
        loss_mode="model", q_loss=False, drop_offset=False, capacitor_vsq=True
    )
    corr = slp.compute_corrections(
        p, acs, n_blocks=2, options=opts, model_loss={"l1": [0.03, 0.1]}
    )
    l1 = corr.line["l1"]
    assert l1["ldf_ploss_b"] == pytest.approx([0.01, 0.06])
    assert l1["ldf_qloss_b"] == [0.0, 0.0]
    assert l1["ldf_drop_offset"] == [0.0, 0.0]
    # a capacitor whose bus has no AC voltage gets no term
    assert "cap_b" not in corr.capacitor_vsq
    assert corr.capacitor_vsq["cap_a"] == pytest.approx([0.9604, 0.9409])
    with pytest.raises(ValueError):
        slp.compute_corrections(p, [], n_blocks=2, options=opts)


def test_compute_corrections_damping_and_zero_load() -> None:
    p = _fixed()
    p["system"]["demand_array"][0]["lmax"] = [[0.0, 0.0]]
    acs = [_block_ac(1, {"line.l1": ac.BranchFlow(1.0, 0.0, 0.04)}, {"a": 1.0})]
    first = slp.compute_corrections(
        p, acs, n_blocks=2, options=slp.SlpOptions(capacitor_vsq=False)
    )
    assert first.line["l1"]["ldf_ploss_b"] == pytest.approx([0.04, 0.04])
    acs2 = [_block_ac(1, {"line.l1": ac.BranchFlow(1.0, 0.0, 0.08)}, {"a": 0.9})]
    damped = slp.compute_corrections(
        p,
        acs2,
        n_blocks=2,
        options=slp.SlpOptions(damping=0.5),
        previous=first,
    )
    assert damped.line["l1"]["ldf_ploss_b"] == pytest.approx([0.06, 0.06])
    # no previous capacitor term: the new one is taken as is
    assert damped.capacitor_vsq["cap_a"] == pytest.approx([0.81, 0.81])
    again = slp.compute_corrections(
        p,
        acs2,
        n_blocks=2,
        options=slp.SlpOptions(damping=0.5),
        previous=damped,
    )
    assert again.capacitor_vsq["cap_a"] == pytest.approx([0.81, 0.81])
    # a line new in this iteration is damped against zero
    fresh = slp.Corrections()
    out = slp.compute_corrections(
        p, acs2, n_blocks=2, options=slp.SlpOptions(damping=0.5), previous=fresh
    )
    assert out.line["l1"]["ldf_ploss_b"] == pytest.approx([0.04, 0.04])


def test_line_params_fall_back_to_bus_voltage() -> None:
    p = _fixed()
    by_uid = {1: "s", 2: "a", 3: "b"}
    kv = {"s": 10.0, "a": 10.0, "b": 12.0}
    l2 = {"bus_b": 3, "resistance": 1, "reactance": 2}
    assert slp._line_params(l2, kv, by_uid) == (1.0, 2.0, 12.0)  # pylint: disable=protected-access
    assert slp._line_params({"bus_b": "b"}, kv, by_uid) == (0.0, 0.0, 12.0)  # pylint: disable=protected-access
    assert p


def test_apply_corrections() -> None:
    p = _fixed()
    p["options"]["model_options"]["use_line_losses"] = True
    p["system"]["line_array"][0]["ldf_ploss_a"] = [[9.0, 9.0]]  # stale term
    corr = slp.Corrections(
        line={
            "l1": {
                "ldf_drop_offset": [0.001, 0.002],
                "ldf_ploss_a": [0.0, 0.0],
                "ldf_ploss_b": [0.1, 0.2],
                "ldf_qloss_a": [0.0, 0.0],
                "ldf_qloss_b": [0.0, 0.0],
            }
        },
        capacitor_vsq={"cap_a": [0.95, 0.94]},
    )
    out = slp.apply_corrections(p, corr)
    l1 = out["system"]["line_array"][0]
    assert l1["ldf_drop_offset"] == [[0.001, 0.002]]
    assert l1["ldf_ploss_b"] == [[0.1, 0.2]]
    assert "ldf_ploss_a" not in l1 and "ldf_qloss_b" not in l1
    caps = {c["name"]: c for c in out["system"]["capacitor_array"]}
    assert caps["cap_a"]["ldf_vsq"] == [[0.95, 0.94]]
    assert "ldf_vsq" not in caps["cap_b"]
    mo = out["options"]["model_options"]
    assert mo["line_losses_mode"] == "none" and "use_line_losses" not in mo
    lines = {ln["name"]: ln for ln in out["system"]["line_array"]}
    assert "line_losses_mode" not in lines["l2_rc"]
    kept = slp.apply_corrections(p, corr, loss_mode="model")
    assert "line_losses_mode" not in kept["options"]["model_options"]


def test_tb_sched_per_stage() -> None:
    p = _feeder()
    p["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": 1},
        {"uid": 2, "first_block": 1, "count_block": 1},
    ]
    assert slp._tb_sched(p, [1.0, 2.0]) == [[1.0], [2.0]]  # pylint: disable=protected-access


def test_model_losses(tmp_path: Path) -> None:
    p = _fixed()
    assert not slp._model_losses(p, None)  # pylint: disable=protected-access
    assert not slp._model_losses(p, tmp_path)  # pylint: disable=protected-access
    _write(tmp_path / "Line" / "loss_sol_s0_p0.csv", [(1, 1, 0.1), (1, 2, 0.3)])
    got = slp._model_losses(p, tmp_path)  # pylint: disable=protected-access
    assert got["l1"] == pytest.approx([0.1, 0.3])


# ── the loop with fakes ──────────────────────────────────────────────


class FakeRuns:
    """A SolveFn whose objective and AC gap follow a script."""

    def __init__(self, tmp: Path, objs: list[float], dvs: list[float]) -> None:
        self.tmp = tmp
        self.objs = objs
        self.dvs = dvs
        self.calls: list[tuple[str, dict[str, Any]]] = []

    def __call__(self, planning: dict[str, Any], tag: str) -> slp.SolveResult:
        self.calls.append((tag, planning))
        if tag == "fixed_ref":
            return slp.SolveResult(ok=True, obj=100.0, out=self.tmp)
        k = int(tag[2:])
        return slp.SolveResult(ok=True, obj=self.objs[k], out=self.tmp, seconds=0.1)

    def ac(self, planning: dict[str, Any], out: Path, blocks, **_: Any):
        k = sum(1 for t, _ in self.calls if t != "fixed_ref") - 1
        dv = self.dvs[k]
        branches = {"line.l1": ac.BranchFlow(1.0, 0.5, 0.04)}
        return [
            slp.BlockAc(
                b,
                ac.AcSolution(converged=True, vpu={"a": 0.97}, branches=branches),
                {"a": 0.97 + dv},
                dv,
                dv / 2,
                "a",
            )
            for b in blocks
        ]


def _patch(monkeypatch: pytest.MonkeyPatch, runs: FakeRuns, plan: dict[str, float]):
    monkeypatch.setattr(slp, "ac_check", runs.ac)
    monkeypatch.setattr(slp, "built_plan", lambda *_: dict(plan))


def test_run_slp_fixes_the_plan(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    runs = FakeRuns(tmp_path, [150.0, 151.0, 151.001], [0.02, 0.001, 5e-5])
    _patch(
        monkeypatch,
        runs,
        {"l2_rc": 6.0, "cap_b": 0.6, "switch:tie": 0, "switch:tie2": 0},
    )
    seen: list[int] = []
    res = slp.run_slp(
        _feeder(), runs, slp.SlpOptions(), on_iteration=lambda r: seen.append(r.k)
    )
    assert res.converged and seen == [0, 1, 2]
    tags = [t for t, _ in runs.calls]
    assert tags == ["it0", "fixed_ref", "it1", "it2"]
    # iterations 1.. run the fixed plan (an LP) with the AC terms
    pl1 = runs.calls[2][1]
    names = {ln["name"] for ln in pl1["system"]["line_array"]}
    assert names == {"l1", "l2_rc"}
    l1 = next(ln for ln in pl1["system"]["line_array"] if ln["name"] == "l1")
    assert l1["ldf_ploss_b"] == [[0.04, 0.04]]
    assert pl1["options"]["model_options"]["line_losses_mode"] == "none"
    # the objective carries the MIP's investment cost (150 - 100)
    assert [r.obj for r in res.iterations] == pytest.approx([150.0, 201.0, 201.001])
    assert not res.plan_changed
    assert res.to_json()["converged"]
    assert res.out == tmp_path


def test_run_slp_converges_at_zero(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    runs = FakeRuns(tmp_path, [10.0], [5e-5])
    _patch(monkeypatch, runs, {})
    res = slp.run_slp(_feeder(), runs, slp.SlpOptions(blocks="peak"))
    assert res.converged and len(res.iterations) == 1


def test_run_slp_max_iter_and_resolve(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    runs = FakeRuns(tmp_path, [10.0, 12.0, 14.0], [0.02, 0.01, 0.005])
    _patch(monkeypatch, runs, {"l2_rc": 6.0})
    res = slp.run_slp(
        _feeder(), runs, slp.SlpOptions(max_iter=2, resolve_mip=True, damping=0.5)
    )
    assert not res.converged and len(res.iterations) == 3
    assert "fixed_ref" not in [t for t, _ in runs.calls]
    # MIP re-solved: the candidates stay in the planning
    assert len(runs.calls[1][1]["system"]["line_array"]) == 7
    # a converged voltage with a moving objective is not converged
    runs2 = FakeRuns(tmp_path, [10.0, 12.0], [0.02, 1e-6])
    _patch(monkeypatch, runs2, {})
    res2 = slp.run_slp(_feeder(), runs2, slp.SlpOptions(max_iter=1))
    assert not res2.converged


def test_run_slp_failure(tmp_path: Path) -> None:
    def fail(_: dict[str, Any], __: str) -> slp.SolveResult:
        return slp.SolveResult(ok=False, message="boom")

    with pytest.raises(RuntimeError, match="boom"):
        slp.run_slp(_feeder(), fail)


def test_run_slp_fixed_ref_failure(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    runs = FakeRuns(tmp_path, [150.0, 151.0], [0.02, 5e-5])
    orig = runs.__call__

    def solve(planning: dict[str, Any], tag: str) -> slp.SolveResult:
        if tag == "fixed_ref":
            runs.calls.append((tag, planning))
            return slp.SolveResult(ok=False)
        return orig(planning, tag)

    _patch(monkeypatch, runs, {})
    res = slp.run_slp(_feeder(), solve, slp.SlpOptions(max_iter=1))
    assert res.iterations[1].obj == pytest.approx(151.0)


# ── gtopt runner, AC check, branch collection ────────────────────────


def _fake_gtopt(tmp: Path, rc: int = 0) -> Path:
    exe = tmp / "fake_gtopt.py"
    exe.write_text(
        f"#!{sys.executable}\n"
        "import sys, pathlib\n"
        "out = pathlib.Path(sys.argv[sys.argv.index('-d') + 1])\n"
        "out.mkdir(parents=True, exist_ok=True)\n"
        "(out / 'solution.csv').write_text('obj_value\\n42.0\\n')\n"
        f"print('fake run'); sys.exit({rc})\n"
    )
    exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
    return exe


def test_gtopt_solver(tmp_path: Path) -> None:
    solve = slp.gtopt_solver(_fake_gtopt(tmp_path), tmp_path / "w", ["--x"])
    res = solve({"system": {}}, "it0")
    assert res.ok
    assert math.isclose(res.obj, 42.0, rel_tol=1e-9)
    assert (tmp_path / "w" / "it0" / "case.json").is_file()
    assert "fake run" in (tmp_path / "w" / "it0" / "log.txt").read_text()
    (tmp_path / "b").mkdir()
    bad = slp.gtopt_solver(_fake_gtopt(tmp_path / "b", rc=3), tmp_path / "w")
    res = bad({"system": {}}, "it1")
    assert not res.ok and "fake run" in res.message


def _engine_with_branches() -> SimpleNamespace:
    eng = fake_engine()
    state = {"name": ""}
    elems = {
        "Line.l1": (3, 3, [100.0, 0.0] * 3 + [90.0, -30.0] * 3, [700.0, 300.0] * 3),
        "Transformer.t1": (4, 3, [10.0, 0.0] * 8, [-50.0, -10.0] * 8),
        "Load.d": (3, 3, [0.0] * 6, [0.0] * 6),
    }

    def cur() -> tuple[int, int, list[float], list[float]]:
        return elems[state["name"]]

    eng.Circuit.AllElementNames = lambda: list(elems)
    eng.Circuit.SetActiveElement = lambda n: state.__setitem__("name", n)
    eng.CktElement = SimpleNamespace(
        NumConductors=lambda: cur()[0],
        NumPhases=lambda: cur()[1],
        Currents=lambda: cur()[2],
        Powers=lambda: cur()[3],
    )
    return eng


def test_branch_collection() -> None:
    sol = ac.solve_text("Clear\n", _engine_with_branches())
    assert set(sol.branches) == {"line.l1", "transformer.t1"}
    l1 = sol.branches["line.l1"]
    assert l1.p_a == pytest.approx(2.1) and l1.q_a == pytest.approx(0.9)
    assert l1.isq == pytest.approx(3 * (90.0**2 + 30.0**2) / 1e6)
    t1 = sol.branches["transformer.t1"]
    assert t1.p_a == pytest.approx(-0.15) and t1.isq == pytest.approx(3e-4)
    assert not ac.solve_text("Clear\n", fake_engine()).branches


def test_ac_check(tmp_path: Path) -> None:
    p = _fixed()
    _write(
        tmp_path / "Bus" / "vsq_sol_s0_p0.csv",
        [(1, 1, 1.0), (2, 1, 0.96), (3, 1, 0.9409)],
    )
    got = slp.ac_check(p, tmp_path, [0], engine=fake_engine())
    assert len(got) == 1 and got[0].worst_bus == "a"
    assert got[0].max_dv == pytest.approx(math.sqrt(0.96) - 0.97)
    empty = tmp_path / "empty"
    empty.mkdir()
    got = slp.ac_check(p, empty, [0], engine=fake_engine())
    assert math.isnan(got[0].max_dv)


# ── CLI ──────────────────────────────────────────────────────────────


def _cli(argv: list[str]) -> int:
    with pytest.raises(SystemExit) as exc:
        main_mod.main(argv)
    return int(exc.value.code or 0)


def test_cli_slp(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys) -> None:
    case = tmp_path / "case.json"
    case.write_text(json.dumps(_feeder()))
    captured: dict[str, Any] = {}

    def fake_run(planning, solve, opts, *, engine, on_iteration):
        captured["opts"] = opts
        rec = slp.IterationRecord(0, 1.0, 1e-5, 1e-6, "b", 0, 0.97, True, 0.1, 0.1)
        on_iteration(rec)
        return slp.SlpResult(True, [rec], planning, None, {}, {})

    monkeypatch.setattr(slp, "run_slp", fake_run)
    monkeypatch.setattr(ac, "load_engine", fake_engine)
    out, rep = tmp_path / "o.json", tmp_path / "r.json"
    rc = _cli(
        [
            "slp",
            str(case),
            "-w",
            str(tmp_path / "w"),
            "--gtopt",
            "gt",
            "--solver",
            "cplex",
            "--mip-gap",
            "1e-4",
            "--blocks",
            "1,3",
            "--loss-mode",
            "model",
            "--no-q-loss",
            "--no-drop-offset",
            "--no-capacitor-vsq",
            "--damping",
            "0.7",
            "--resolve-mip",
            "--operational",
            "keep",
            "-o",
            str(out),
            "--report",
            str(rep),
        ]
    )
    assert rc == 0
    o = captured["opts"]
    assert o.blocks == [0, 2] and o.loss_mode == "model" and not o.q_loss
    assert not o.drop_offset and not o.capacitor_vsq and o.damping == 0.7
    assert o.resolve_mip and o.operational == "keep"
    assert json.loads(out.read_text())["system"]["name"] == "f"
    assert json.loads(rep.read_text())["converged"]
    text = capsys.readouterr().out
    assert "it 0:" in text and "converged after 0" in text


def test_cli_slp_errors(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    case = tmp_path / "case.json"
    case.write_text(json.dumps(_feeder()))
    w = ["-w", str(tmp_path / "w")]
    assert _cli(["slp", str(tmp_path / "missing.json"), *w]) == 1
    monkeypatch.delenv("GTOPT_BIN", raising=False)
    monkeypatch.setattr("shutil.which", lambda _: None)
    assert _cli(["slp", str(case), *w]) == 1

    def missing():
        raise ImportError("no engine")

    monkeypatch.setattr(ac, "load_engine", missing)
    assert _cli(["slp", str(case), *w, "--gtopt", "gt"]) == 1
    monkeypatch.setattr(ac, "load_engine", fake_engine)

    def boom(*_: Any, **__: Any):
        raise RuntimeError("gtopt failed")

    monkeypatch.setattr(slp, "run_slp", boom)
    assert _cli(["slp", str(case), *w, "--gtopt", "gt", "--blocks", "peak"]) == 1

    def not_conv(planning, *_: Any, **__: Any):
        return slp.SlpResult(False, [], planning, None, {}, {"x": 1.0})

    monkeypatch.setattr(slp, "run_slp", not_conv)
    assert _cli(["slp", str(case), *w, "--gtopt", "gt"]) == 2
