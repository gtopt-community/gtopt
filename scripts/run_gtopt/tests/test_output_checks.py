# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--output-checks``: the level watcher, the gtopt args it adds and the
all-levels post check (synthetic cascade outputs, no solver)."""

from __future__ import annotations

import argparse
import csv
import json
import logging
from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output import _sealed
from run_gtopt import _checks
from run_gtopt._checks import CheckResult, post_check_output
from run_gtopt._levelwatch import LevelWatcher
from run_gtopt.main import (
    FULL_WRITE_OUT_ARGS,
    LEVEL_OUTPUT_ARGS,
    _is_cascade,
    _planning_or_empty,
    make_level_watcher,
    make_parser,
    output_check_extra_args,
)

_PLANNING: dict = {
    "options": {
        "method": "cascade",
        "cascade_options": {
            "level_array": [{"name": "coarse"}, {"name": "fine"}],
        },
    },
    "simulation": {"block_array": [{"uid": 1, "duration": 1.0}]},
    "system": {"bus_array": [{"uid": 1, "name": "b1"}]},
}


def _duals(results: Path, value: float) -> None:
    part = results / "Bus" / "balance_dual.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    pd.DataFrame(
        [(1, 1, 1, 1, value)],
        columns=["scenario", "stage", "block", "uid", "value"],
    ).to_parquet(part / "part.parquet", index=False)


def _level(out: Path, idx: int, name: str, value: float) -> None:
    _duals(out / name, value)
    (out / name / "level_summary.json").write_text(
        json.dumps(
            {
                "level": idx,
                "name": name,
                "lower_bound": 1.0,
                "upper_bound": 1.0,
                "gap": 0.0,
                "converged": True,
            }
        ),
        encoding="utf-8",
    )


def _cascade(tmp_path: Path) -> Path:
    out = tmp_path / "out"
    out.mkdir()
    (out / "planning.json").write_text(json.dumps(_PLANNING), encoding="utf-8")
    _level(out, 0, "coarse", -4.0)
    _duals(out, -2.0)
    with (out / "cascade_levels.csv").open("w", encoding="utf-8", newline="") as fh:
        w = csv.writer(fh)
        w.writerow(["level", "name", "lower_bound", "upper_bound", "gap", "converged"])
        w.writerow([0, "coarse", 1, 1, 0, 1])
        w.writerow([1, "fine", 2, 2.5, 0.2, 0])
    return out


# ── gtopt args ────────────────────────────────────────────────────────


def test_is_cascade() -> None:
    assert _is_cascade({"method": "cascade"}, [])
    assert not _is_cascade({}, [])
    assert _is_cascade({}, ["--method", "cascade"])
    assert _is_cascade({}, ["--method=cascade"])
    assert _is_cascade({}, ["--set", "method=cascade"])
    assert not _is_cascade({"method": "cascade"}, ["-m", "sddp"])


def test_output_check_extra_args() -> None:
    assert not output_check_extra_args("off", [], _PLANNING)
    assert output_check_extra_args("cheap", [], _PLANNING) == LEVEL_OUTPUT_ARGS
    assert not output_check_extra_args("cheap", [], {})
    assert not output_check_extra_args("cheap", [], None)
    assert output_check_extra_args("full", [], {}) == FULL_WRITE_OUT_ARGS
    assert (
        output_check_extra_args("full", [], _PLANNING)
        == LEVEL_OUTPUT_ARGS + FULL_WRITE_OUT_ARGS
    )
    user = ["--set", "cascade_options.write_level_outputs=false", "--write-out", "sol"]
    assert not output_check_extra_args("full", user, _PLANNING)
    own = json.loads(json.dumps(_PLANNING))
    own["options"]["cascade_options"]["write_level_outputs"] = False
    own["options"]["write_out"] = "sol,dual"
    assert not output_check_extra_args("full", [], own)


def test_planning_or_empty(tmp_path: Path) -> None:
    assert _planning_or_empty(tmp_path) == {}
    bad = tmp_path / "bad.json"
    bad.write_text("{", encoding="utf-8")
    assert _planning_or_empty(bad) == {}
    lst = tmp_path / "list.json"
    lst.write_text("[]", encoding="utf-8")
    assert _planning_or_empty(lst) == {}
    good = tmp_path / "good.json"
    good.write_text(json.dumps(_PLANNING), encoding="utf-8")
    assert _planning_or_empty(good)["options"]["method"] == "cascade"


def test_parser_default() -> None:
    args = make_parser().parse_args(["case"])
    assert args.output_checks == "cheap"
    args = make_parser().parse_args(["case", "--output-checks", "full"])
    assert args.output_checks == "full"


def test_make_level_watcher(tmp_path: Path) -> None:
    args = argparse.Namespace(output_checks="off", check_workers=1, threads=None)
    assert make_level_watcher(args, tmp_path, [], {"check_output"}, []) is None
    args.output_checks = "full"
    assert make_level_watcher(args, tmp_path, [], set(), []) is None
    w = make_level_watcher(args, tmp_path, [], {"check_output"}, [])
    assert isinstance(w, LevelWatcher) and w.mode == "full"


# ── the watcher ───────────────────────────────────────────────────────


def test_watcher_scan(tmp_path: Path) -> None:
    out = _cascade(tmp_path)
    lines: list[str] = []
    w = LevelWatcher(out, [out / "planning.json"], emit=lines.append, workers=2)
    assert w.scan() == 1
    assert w.scan() == 0  # already checked
    assert "coarse" in w.results()
    assert lines and lines[0].startswith("output checks [coarse]")
    assert "min -4 USD/MWh" in lines[0]
    assert (out / "checks" / "coarse.json").is_file()


def test_watcher_thread(tmp_path: Path) -> None:
    out = tmp_path / "out"
    out.mkdir()
    (out / "planning.json").write_text(json.dumps(_PLANNING), encoding="utf-8")
    w = LevelWatcher(out, [out / "planning.json"], poll_seconds=0.01)
    w.start()
    w.start()  # idempotent
    _level(out, 0, "coarse", -1.0)
    w.stop()
    w.stop()  # idempotent
    assert set(w.results()) == {"coarse"}
    off = LevelWatcher(out, [], mode="off")
    off.start()
    assert off._thread is None  # pylint: disable=protected-access


def test_watcher_failure(tmp_path: Path, monkeypatch, caplog) -> None:
    out = _cascade(tmp_path)

    def _key(*_a, **_k):
        raise _sealed.KeyFileError("bad key")

    monkeypatch.setattr("gtopt_check_output.main.run_analysis", _key)
    w = LevelWatcher(out, [out / "planning.json"])
    with caplog.at_level(logging.WARNING):
        assert w.scan() == 0
    assert "bad key" in caplog.text
    assert w.results() == {} and "coarse" in w.done


# ── the post check ────────────────────────────────────────────────────


def test_post_check_output_all_levels(tmp_path: Path, capsys) -> None:
    out = _cascade(tmp_path)
    w = LevelWatcher(out, [out / "planning.json"], emit=lambda _l: None)
    w.scan()
    res = post_check_output(
        out, out / "planning.json", level_results=w.results(), output_checks="full"
    )
    capsys.readouterr()
    assert [line.split(" | ")[0] for line in res.summary["levels"]] == [
        "[coarse]",
        "[fine]",
    ]
    data = json.loads((out / "checks" / "summary.json").read_text("utf-8"))
    assert [e["name"] for e in data["levels"]] == ["coarse", "fine"]
    assert data["levels"][1]["level_bounds"]["status"] == "NOT_CONVERGED"
    assert data["levels"][1]["negative_lmp_impacts"]["status"] == "WARN"
    assert (out / "checks" / "fine.json").is_file()
    assert (out / "check_output_summary.json").is_file()
    lines = _checks.final_summary_lines([res])
    assert "output checks per level:" in lines
    assert lines[-1].startswith("levels: ")


def test_post_check_output_level_error(tmp_path: Path, monkeypatch) -> None:
    out = _cascade(tmp_path)
    import gtopt_check_output.main as co_main  # pylint: disable=import-outside-toplevel

    real = co_main.run_analysis

    def _flaky(results_dir, *a, **k):
        if results_dir.name == "coarse":
            raise ValueError("broken level")
        return real(results_dir, *a, **k)

    monkeypatch.setattr(co_main, "run_analysis", _flaky)
    res = post_check_output(out, out / "planning.json")
    assert any("check_output [coarse] failed" in w for w in res.warnings)


def test_post_check_output_off(tmp_path: Path, caplog) -> None:
    out = _cascade(tmp_path)
    with caplog.at_level(logging.WARNING):
        res = post_check_output(out, out / "planning.json", output_checks="off")
    assert not res.summary and not res.warnings
    assert "--output-checks off" in caplog.text
    assert not (out / "checks").exists()
    assert not (out / "check_output_summary.json").exists()


def test_post_check_output_non_cascade_no_checks_dir(tmp_path: Path) -> None:
    _duals(tmp_path, -1.0)
    plan = tmp_path / "planning.json"
    plan.write_text(json.dumps({"system": {"bus_array": [{"uid": 1}]}}), "utf-8")
    res = post_check_output(tmp_path, plan)
    assert "levels" not in res.summary
    assert not (tmp_path / "checks").exists()


def test_postflight_passes_mode(tmp_path: Path, monkeypatch) -> None:
    seen: list[dict] = []

    def _fake(**kw):
        seen.append(kw)
        return CheckResult(name="check_output", passed=True)

    monkeypatch.setitem(_checks._POST_CHECKS, "check_output", _fake)  # pylint: disable=protected-access
    _checks.run_postflight_checks(
        tmp_path,
        tmp_path / "p.json",
        enabled={"check_output"},
        output_checks="full",
        level_results={"a": 1},
    )
    _checks.run_postflight_checks(
        tmp_path,
        tmp_path / "p.json",
        enabled={"check_output"},
        workers=2,
        output_checks="off",
    )
    assert seen[0]["output_checks"] == "full" and seen[0]["level_results"] == {"a": 1}
    assert seen[1]["output_checks"] == "off"


@pytest.mark.parametrize("interactive", [False])
def test_run_gtopt_passes_watcher(monkeypatch, tmp_path: Path, interactive) -> None:
    from run_gtopt import _runner  # pylint: disable=import-outside-toplevel

    got: dict = {}
    monkeypatch.setattr(
        "run_gtopt._tui.is_interactive", lambda: interactive, raising=False
    )
    monkeypatch.setattr(
        _runner, "_run_batch", lambda *a: got.setdefault("batch", a) and 0
    )
    w = LevelWatcher(tmp_path, [])
    _runner.run_gtopt("/bin/true", tmp_path, watcher=w)
    assert got["batch"][-1] is w
