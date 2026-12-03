# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_check_lp with several LP files: ``--workers 1`` vs a pool."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gtopt_check_lp import gtopt_check_lp as m
from gtopt_shared.parallel import WORKERS_ENV

_CASES = Path(__file__).resolve().parents[2] / "cases" / "lp_infeasible"
_FILES = [
    _CASES / "bad_bounds.lp",
    _CASES / "feasible_small.lp",
    _CASES / "my_small_bad.lp",
]


@pytest.fixture(autouse=True)
def _no_env(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.delenv(WORKERS_ENV, raising=False)


def _cli(argv: list[str], tmp_path: Path) -> int:
    conf = tmp_path / "check_lp.conf"
    return m.main(
        [*argv, "--analyze-only", "--no-color", "--no-ai", "--config", str(conf)]
    )


def test_several_files_parallel_equals_serial(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    outs = []
    for workers in ("1", "3"):
        capsys.readouterr()
        rc = _cli([*map(str, _FILES), "--quiet", "--workers", workers], tmp_path)
        outs.append((rc, capsys.readouterr().out))
    assert outs[0] == outs[1]
    text = outs[0][1]
    # Every report whole, in argument order.
    starts = [text.index(f"Analyzing: {p}") for p in _FILES]
    assert starts == sorted(starts)


def test_several_files_output_reports(tmp_path: Path) -> None:
    report = tmp_path / "r.txt"
    rc = _cli(
        [*map(str, _FILES[:2]), "--workers", "2", "--output", str(report)], tmp_path
    )
    assert rc == 0
    for p in _FILES[:2]:
        assert (tmp_path / f"r.{p.name}.txt").is_file()


def test_missing_file_exit_code_matches(tmp_path: Path) -> None:
    files = [str(_FILES[0]), str(tmp_path / "nope.lp")]
    assert _cli([*files, "--workers", "1"], tmp_path) == 1
    assert _cli([*files, "--workers", "2"], tmp_path) == 1


def test_single_file_path_unchanged(tmp_path: Path, monkeypatch) -> None:
    seen: list[Any] = []
    monkeypatch.setattr(m, "check_many", lambda *a, **k: seen.append(a) or 0)
    assert _cli([str(_FILES[0]), "--workers", "4"], tmp_path) == 0
    assert not seen


@pytest.mark.parametrize(
    ("codes", "want"),
    [([], 0), ([0, 0], 0), ([0, 3], 3), ([3, 1, 0], 1), ([0, 2], 2)],
)
def test_combine_exit_codes(codes: list[int], want: int) -> None:
    assert m.combine_exit_codes(codes) == want


def test_check_many_threads_split(monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[tuple[Path, dict]] = []

    def fake_ordered(tasks, workers, kind):
        assert kind == "process" and workers == 2
        out = []
        for t in tasks:
            calls.append((t.args[0], t.args[2]))
            out.append((3 if t.args[0].name == "b" else 0, f"o{t.args[0]}\n", ""))
        return out

    monkeypatch.setattr(m, "run_ordered", fake_ordered)
    monkeypatch.setattr(m, "detected_cores", lambda: 8)
    rc = m.check_many([Path("a"), Path("b")], 2, threads=0, quiet=True)
    assert rc == 3
    assert [c[1]["threads"] for c in calls] == [4, 4]
    rc = m.check_many([Path("a")], 2, threads=6)
    assert calls[-1][1]["threads"] == 6


def test_check_one_captured_restores_streams(capsys) -> None:
    code, out, err = m._check_one_captured(  # noqa: SLF001
        _FILES[0], False, {"analyze_only": True, "quiet": True}
    )
    assert code == 0
    assert "Analyzing:" in out
    assert err == ""
    assert capsys.readouterr().out == ""


def test_benchmark_several_files(tmp_path: Path, monkeypatch, capsys) -> None:
    monkeypatch.setattr(m, "run_benchmark", lambda p, timeout: {"p": str(p)})
    monkeypatch.setattr(
        m, "format_benchmark_table", lambda rep, use_color: f"T {rep['p']}"
    )
    rc = _cli([str(_FILES[0]), str(_FILES[1]), "--benchmark"], tmp_path)
    assert rc == 0
    out = capsys.readouterr().out
    assert out.index(f"T {_FILES[0]}") < out.index(f"T {_FILES[1]}")


def test_no_lp_file_prints_help(tmp_path: Path, capsys) -> None:
    conf = tmp_path / "c.conf"
    assert m.main(["--no-color", "--no-setup", "--config", str(conf)]) == 1
    assert "usage" in capsys.readouterr().out.lower()
