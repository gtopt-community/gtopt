# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/check_itdep36.py (fake gtopt, synthetic summaries)."""

from __future__ import annotations

import argparse
import stat
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_itdep36 as ck  # pylint: disable=wrong-import-position

TOL = ck.Tolerances()


def _summ(variant: str) -> dict:
    paper = ck.bench_itdep.PAPER_TABLE_II[variant]
    built = [f"t{a}_{b}_c1" for a, b in sorted(ck.PAPER_CIRCUITS[variant])]
    built += ["w1=100.0MVA", "d4_41_r"]
    if variant == "dg":
        built += [f"{g}={v:.1f}MVA" for g, v in ck.PAPER_DG.items()]
    return {
        "table": {k: tuple(v) for k, v in paper.items()},
        "total": ck.bench_itdep.PAPER_TOTAL[variant],
        "built": built,
    }


def _fake_gtopt(tmp_path: Path, listing: str) -> Path:
    exe = tmp_path / "gtopt"
    exe.write_text(f"#!/bin/sh\nprintf '{listing}'\n", encoding="utf-8")
    exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
    return exe


@pytest.mark.parametrize("variant", ck.VARIANTS)
def test_check_passes_on_paper_values(variant: str) -> None:
    assert not ck.check(variant, "optimal", _summ(variant), TOL)


def test_check_reports_every_mismatch() -> None:
    summ = _summ("dg")
    summ["total"] *= 1.001
    summ["table"]["network_investment"] = (9.0, 0.059)
    summ["built"] = [b for b in summ["built"] if b not in ("t2_6_c1", "w54=3.0MVA")]
    errors = ck.check("dg", "infeasible", summ, TOL)
    text = "\n".join(errors)
    assert "status infeasible" in text
    assert "total" in text
    assert "network_investment T" in text
    assert "circuits" in text
    assert "w54 0.0 vs paper 3.0" in text
    assert len(errors) == 5


def test_built_helpers() -> None:
    built = ["t1_5_c1", "t1_5_c2", "t12_3_c1", "w1=188.5MVA", "d4_41_r", "td_x"]
    assert ck.built_circuits(built) == {(1, 5), (12, 3)}
    assert ck.built_sizes(built) == {"w1": 188.5}


def test_available_and_pick_solver(tmp_path: Path) -> None:
    exe = _fake_gtopt(
        tmp_path, "log\\nAvailable LP solvers:\\n  clp\\n  highs\\n\\nx\\n"
    )
    assert ck.available_solvers(exe) == {"clp", "highs"}
    assert ck.pick_solver(exe, None) == "highs"
    assert ck.pick_solver(exe, "cplex") == "cplex"
    none = tmp_path / "none"
    none.mkdir()
    with pytest.raises(ValueError, match="neither cplex nor highs"):
        ck.pick_solver(_fake_gtopt(none, "Available LP solvers:\\n  clp\\n"), None)


def test_run_variant_builds_solves_and_checks(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    calls: list[list[str]] = []

    def fake_run(cmd, check, cwd):  # pylint: disable=unused-argument
        calls.append(cmd)
        out = Path(cmd[3])
        out.mkdir(parents=True)
        (out / "solution.csv").write_text(
            "scene,phase,status,status_name,obj_value\n0,0,0,optimal,1\n",
            encoding="utf-8",
        )

    monkeypatch.setattr(ck.bench_itdep, "fetch", lambda data: data)
    monkeypatch.setattr(ck.bench_itdep, "parse", lambda path: "data")
    monkeypatch.setattr(ck.bench_itdep, "build", lambda data, dg: {"dg": dg})
    monkeypatch.setattr(ck.bench_itdep, "summarize", lambda case, out: _summ("dg"))
    monkeypatch.setattr(ck.subprocess, "run", fake_run)
    args = argparse.Namespace(
        data=None,
        work_dir=tmp_path,
        gtopt=Path("gtopt"),
        mip_gap=1e-5,
        threads=2,
        rel_tol=1e-4,
        item_tol=0.005,
        dg_tol=0.1,
    )
    assert not ck.run_variant(args, "dg", "cplex")
    assert (tmp_path / "itdep36_dg.json").read_text(encoding="utf-8")
    assert calls[0][4:6] == ["--solver", "cplex"]
    assert "solver_options.threads=2" in calls[0]


def test_main_pass_fail_and_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture
) -> None:
    monkeypatch.setattr(ck, "pick_solver", lambda gtopt, forced: "highs")
    seen: list[str] = []

    def ok(args, variant, solver):  # pylint: disable=unused-argument
        seen.append(variant)
        return []

    monkeypatch.setattr(ck, "run_variant", ok)
    base = ["--gtopt", "g", "--work-dir", str(tmp_path / "w")]
    assert ck.main(base) == 0
    assert seen == ["no_dg", "dg"]
    assert "PASS" in capsys.readouterr().out

    monkeypatch.setattr(ck, "run_variant", lambda a, v, s: [f"{v}: bad"])
    assert ck.main([*base, "--variant", "dg"]) == 1
    assert "FAIL: dg: bad" in capsys.readouterr().out

    def boom(args, variant, solver):
        raise ValueError("no data")

    monkeypatch.setattr(ck, "run_variant", boom)
    assert ck.main(base) == 2
    assert "ERROR: no data" in capsys.readouterr().err
