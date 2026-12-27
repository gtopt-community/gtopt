# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cascade level discovery, level options, bounds and the all-levels run."""

from __future__ import annotations

import csv
import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output import _sealed
from gtopt_check_output._levels import (
    FINAL_LEVEL,
    Level,
    _num,
    check_aperture_repeats,
    check_level_bounds,
    compact_entry,
    compact_line,
    discover_levels,
    intermediate_levels,
    level_planning,
    own_level,
    level_report_path,
    read_cascade_levels,
    read_level_summary,
    write_levels_summary,
)
from gtopt_check_output.main import check_all_levels, check_level, main, run_analysis

_PLANNING: dict = {
    "options": {
        "model_options": {"use_kirchhoff": False, "demand_fail_cost": 1000},
        "cascade_options": {
            "level_array": [
                {"name": "coarse", "model_options": {"use_single_bus": True}},
                {"name": "fine", "model_options": {"use_kirchhoff": True}},
            ]
        },
    },
    "simulation": {"block_array": [{"uid": 1, "duration": 1.0}]},
    "system": {"bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}]},
}


def _duals(results: Path, value: float) -> None:
    part = results / "Bus" / "balance_dual.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    pd.DataFrame(
        [(1, 1, 1, 1, value), (1, 1, 1, 2, 10.0)],
        columns=["scenario", "stage", "block", "uid", "value"],
    ).to_parquet(part / "part.parquet", index=False)


def _level_summary(path: Path, idx: int, name: str, **extra) -> None:
    path.mkdir(parents=True, exist_ok=True)
    data = {
        "level": idx,
        "name": name,
        "iterations": 3,
        "lower_bound": 10.0,
        "upper_bound": 10.5,
        "gap": 0.05,
        "converged": True,
    }
    data.update(extra)
    (path / "level_summary.json").write_text(json.dumps(data), encoding="utf-8")


def _cascade_csv(out: Path, rows: list[dict]) -> None:
    with (out / "cascade_levels.csv").open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(fh, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def _cascade_run(tmp_path: Path) -> Path:
    out = tmp_path / "out"
    out.mkdir()
    (out / "planning.json").write_text(json.dumps(_PLANNING), encoding="utf-8")
    _level_summary(out / "coarse", 0, "coarse")
    _duals(out / "coarse", -7.0)
    _duals(out, -3.0)
    _cascade_csv(
        out,
        [
            {
                "level": 0,
                "name": "coarse",
                "lower_bound": 10,
                "upper_bound": 10.5,
                "gap": 0.05,
                "converged": 1,
                "iterations": 3,
            },
            {
                "level": 1,
                "name": "fine",
                "lower_bound": 12,
                "upper_bound": 11,
                "gap": -0.08,
                "converged": 1,
                "iterations": 2,
            },
        ],
    )
    return out


def test_num() -> None:
    assert _num(None) is None and _num("") is None
    assert _num("abc") is None and _num("inf") is None
    assert _num("1.5") == 1.5


def test_discover_non_cascade(tmp_path: Path) -> None:
    levels = discover_levels(tmp_path)
    assert [(lv.name, lv.final) for lv in levels] == [(FINAL_LEVEL, True)]
    assert levels[0].bounds == {}
    assert not intermediate_levels(tmp_path / "missing")


def test_discover_cascade(tmp_path: Path) -> None:
    out = _cascade_run(tmp_path)
    (out / "logs").mkdir()
    bad = out / "broken"
    bad.mkdir()
    (bad / "level_summary.json").write_text("{not json", encoding="utf-8")
    lst = out / "listy"
    lst.mkdir()
    (lst / "level_summary.json").write_text("[1]", encoding="utf-8")
    levels = discover_levels(out)
    assert [lv.name for lv in levels] == ["coarse", "fine"]
    assert levels[0].results_dir == out / "coarse" and not levels[0].final
    assert levels[1].results_dir == out and levels[1].final
    assert levels[1].bounds["gap"] == pytest.approx(-0.08)
    assert levels[1].bounds["converged"] is True
    assert read_level_summary(out / "nothing") is None


def test_final_output_of_a_cascade_uses_its_last_active_level(tmp_path: Path) -> None:
    # No cascade_levels.csv: the level cannot be read from the output.
    plan = json.loads(json.dumps(_PLANNING))
    plan["options"]["method"] = "cascade"
    final = own_level(tmp_path)
    assert final.name == FINAL_LEVEL and final.final
    got = level_planning(plan, final)["options"]["model_options"]
    assert got["use_kirchhoff"] is True
    plan["options"]["cascade_options"]["level_array"][1]["active"] = False
    got = level_planning(plan, final)["options"]["model_options"]
    assert got["use_kirchhoff"] is False
    # Not a cascade: the base options.
    plan["options"]["method"] = "monolithic"
    assert level_planning(plan, final) is plan


def test_standalone_analysis_uses_the_level_options(tmp_path: Path) -> None:
    out = _cascade_run(tmp_path)
    fine = run_analysis(out, out / "planning.json").planning
    assert fine["options"]["model_options"]["use_kirchhoff"] is True
    coarse = run_analysis(out / "coarse", out / "planning.json").planning
    assert coarse["options"]["model_options"]["use_kirchhoff"] is False


def test_level_with_its_own_system_file(tmp_path: Path, caplog) -> None:
    plan = json.loads(json.dumps(_PLANNING))
    row = plan["options"]["cascade_options"]["level_array"][0]
    row["system_file"] = "small.json"
    level = Level(0, "coarse", tmp_path, False)
    assert level_planning(plan, level, [tmp_path])["system"] is plan["system"]
    assert "not available" in caplog.text
    (tmp_path / "small.json").write_text(
        json.dumps({"system": {"bus_array": [{"uid": 9, "name": "only"}]}}),
        encoding="utf-8",
    )
    got = level_planning(plan, level, [tmp_path / "no", tmp_path])
    assert got["system"]["bus_array"][0]["name"] == "only"
    (tmp_path / "small.json").write_text("{broken", encoding="utf-8")
    assert level_planning(plan, level, [tmp_path])["system"] is plan["system"]
    assert "cannot read" in caplog.text


def test_discover_stopped_early(tmp_path: Path) -> None:
    out = tmp_path / "out"
    out.mkdir()
    _level_summary(out / "coarse", 0, "coarse", level="x")
    _cascade_csv(out, [{"level": 0, "name": "coarse", "gap": 0.1}])
    levels = discover_levels(out)
    assert [lv.name for lv in levels] == ["coarse", FINAL_LEVEL]
    assert levels[0].index == 0
    assert levels[1].bounds == {}
    assert levels[1].solved_as == "coarse"


def test_read_cascade_levels_unreadable(tmp_path: Path) -> None:
    (tmp_path / "cascade_levels.csv").mkdir()
    assert not read_cascade_levels(tmp_path)


def test_level_planning() -> None:
    coarse = level_planning(_PLANNING, Level(0, "coarse", Path("."), False))
    mopts = coarse["options"]["model_options"]
    assert mopts["use_single_bus"] is True and mopts["use_kirchhoff"] is False
    fine = level_planning(_PLANNING, Level(1, "fine", Path("."), True))
    mopts = fine["options"]["model_options"]
    assert mopts["use_single_bus"] is True and mopts["use_kirchhoff"] is True
    assert _PLANNING["options"]["model_options"]["use_kirchhoff"] is False
    by_index = level_planning(_PLANNING, Level(1, "level_1", Path("."), False))
    assert by_index["options"]["model_options"]["use_kirchhoff"] is True
    assert (
        level_planning(_PLANNING, Level(5, FINAL_LEVEL, Path("."), True)) is _PLANNING
    )
    base = json.loads(json.dumps(_PLANNING))
    base["options"]["cascade_options"]["model_options_inherit"] = "base"
    fine_base = level_planning(base, Level(1, "fine", Path("."), True))
    assert "use_single_bus" not in fine_base["options"]["model_options"]


def test_check_level_bounds() -> None:
    assert check_level_bounds(Level(0, "x", Path("."), True)) == ([], {})
    ok = Level(
        0,
        "a",
        Path("."),
        False,
        {"lower_bound": 1.0, "upper_bound": 1.0, "gap": 0.0, "converged": True},
    )
    findings, bounds = check_level_bounds(ok)
    assert bounds["status"] == "OK" and findings[0].severity == "INFO"
    neg = Level(
        0,
        "b",
        Path("."),
        False,
        {"lower_bound": 2.0, "upper_bound": 1.0, "gap": -0.5, "converged": True},
    )
    findings, bounds = check_level_bounds(neg)
    assert bounds["status"] == "LB_ABOVE_UB" and "LB > UB" in findings[0].message
    nc = Level(
        0,
        "c",
        Path("."),
        False,
        {"lower_bound": 1.0, "upper_bound": None, "gap": None, "converged": False},
    )
    findings, bounds = check_level_bounds(nc)
    assert bounds["status"] == "NOT_CONVERGED" and findings[0].severity == "WARNING"
    assert "UB n/a" in findings[0].message


def test_compact_and_paths(tmp_path: Path) -> None:
    lv = Level(2, "a/b c", tmp_path, False)
    assert level_report_path(tmp_path, lv).name == "a_b_c.json"
    assert (
        level_report_path(tmp_path, Level(0, "", tmp_path, False)).name == "level.json"
    )
    entry = compact_entry(
        lv,
        {
            "ok": True,
            "counts": {"CRITICAL": 0, "WARNING": 1},
            "checks": {"negative_duals": "WARNING", "x": "INFO"},
            "negative_duals": {
                "status": "WARN",
                "neg_cells": 4,
                "magnitude": {"min": -12.5},
            },
            "level_bounds": {"status": "OK", "gap": 0.01},
        },
    )
    assert entry["negative_duals"]["min"] == -12.5
    assert entry["warnings"] == ["negative_duals"]
    line = compact_line(entry)
    assert "negative LMP 4 bus-block(s), min -12.5 USD/MWh" in line
    assert "gap 0.01 (OK)" in line and "warn: negative_duals" in line
    bare = compact_line(compact_entry(lv, {}))
    assert bare.startswith("[a/b c]") and "0 critical" in bare
    nomin = compact_line({"name": "n", "negative_duals": {"neg_cells": 0}})
    assert "negative LMP 0 bus-block(s)" in nomin and "min" not in nomin
    path = write_levels_summary(tmp_path, [entry, {"ok": False}])
    data = json.loads(path.read_text(encoding="utf-8"))
    assert data["ok"] is False and len(data["levels"]) == 2


def test_check_all_levels(tmp_path: Path) -> None:
    out = _cascade_run(tmp_path)
    seen: list[str] = []
    results = check_all_levels(
        out, [out / "planning.json"], on_level=lambda r: seen.append(r.level.name)
    )
    assert seen == ["coarse", "fine"]
    coarse, fine = results[0], results[1]
    assert coarse.entry["negative_duals"]["min"] == pytest.approx(-7.0)
    assert fine.entry["negative_duals"]["min"] == pytest.approx(-3.0)
    assert fine.entry["level_bounds"]["status"] == "LB_ABOVE_UB"
    assert (out / "checks" / "coarse.json").is_file()
    assert (out / "checks" / "fine.json").is_file()
    summary = json.loads((out / "checks" / "summary.json").read_text("utf-8"))
    assert [e["name"] for e in summary["levels"]] == ["coarse", "fine"]
    report = json.loads((out / "checks" / "coarse.json").read_text("utf-8"))
    assert report["level_bounds"]["converged"] is True


def test_check_level_failure_is_recorded(tmp_path: Path, monkeypatch) -> None:
    out = _cascade_run(tmp_path)

    def _boom(*_a, **_k):
        raise RuntimeError("disk on fire")

    monkeypatch.setattr("gtopt_check_output.main.run_analysis", _boom)
    res = check_level(out, discover_levels(out)[0], [out / "planning.json"])
    assert res.analysis is None and "disk on fire" in res.entry["error"]

    def _key(*_a, **_k):
        raise _sealed.KeyFileError("bad key")

    monkeypatch.setattr("gtopt_check_output.main.run_analysis", _key)
    with pytest.raises(_sealed.KeyFileError):
        check_level(out, discover_levels(out)[0], [out / "planning.json"])


def test_main_all_levels(tmp_path: Path, capsys) -> None:
    out = _cascade_run(tmp_path)
    with pytest.raises(SystemExit) as exc:
        main(
            [
                "-r",
                str(out),
                "-j",
                str(out / "planning.json"),
                "--all-levels",
                "--full",
                "--no-color",
            ]
        )
    assert exc.value.code == 1  # synthetic output: expected_files critical
    text = capsys.readouterr().out
    assert "== level coarse" in text and "== output checks per level ==" in text
    assert "[fine]" in text
    with pytest.raises(SystemExit) as exc:
        main(
            [
                "-r",
                str(out),
                "-j",
                str(out / "planning.json"),
                "--all-levels",
                "--quiet",
            ]
        )
    assert exc.value.code == 1  # synthetic output: expected_files critical
    assert "== level" not in capsys.readouterr().out


def test_main_all_levels_bad_key(tmp_path: Path, monkeypatch, capsys) -> None:
    out = _cascade_run(tmp_path)

    def _key(*_a, **_k):
        raise _sealed.KeyFileError("bad key")

    monkeypatch.setattr("gtopt_check_output.main.run_analysis", _key)
    with pytest.raises(SystemExit) as exc:
        main(["-r", str(out), "-j", str(out / "planning.json"), "--all-levels"])
    assert exc.value.code == 2
    assert "bad key" in capsys.readouterr().err


def test_main_all_levels_ok(tmp_path: Path, monkeypatch) -> None:
    out = _cascade_run(tmp_path)
    monkeypatch.setattr(
        "gtopt_check_output.main.compact_entry",
        lambda level, summary: {"name": level.name, "ok": True},
    )
    with pytest.raises(SystemExit) as exc:
        main(
            [
                "-r",
                str(out),
                "-j",
                str(out / "planning.json"),
                "--all-levels",
                "--quiet",
            ]
        )
    assert exc.value.code == 0


def _repeats_level(tmp_path: Path, payload: object | None) -> Level:
    if payload is not None:
        (tmp_path / "aperture_repeats.json").write_text(
            payload if isinstance(payload, str) else json.dumps(payload),
            encoding="utf-8",
        )
    return Level(0, "sddp", tmp_path, True)


def test_check_aperture_repeats_without_a_file(tmp_path: Path) -> None:
    """gtopt writes the file only when a phase repeats: no file, no finding."""
    assert check_aperture_repeats(_repeats_level(tmp_path, None)) == ([], {})


def test_check_aperture_repeats_ignores_bad_or_empty_files(tmp_path: Path) -> None:
    assert check_aperture_repeats(_repeats_level(tmp_path, "{not json")) == ([], {})
    assert check_aperture_repeats(_repeats_level(tmp_path, {"phases": []})) == (
        [],
        {},
    )


def test_check_aperture_repeats_warns_and_names_the_phases(tmp_path: Path) -> None:
    payload = {
        "phases": [
            {
                "phase": 20,
                "listed": 18,
                "distinct": 12,
                "max_multiplicity": 4,
                "repeated": [51, 52],
            },
            {"phase": 21, "listed": 18, "distinct": 17, "max_multiplicity": 2},
        ],
        "collapsed": 0,
    }
    findings, indicator = check_aperture_repeats(_repeats_level(tmp_path, payload))
    assert len(findings) == 1
    assert findings[0].check == "aperture_repeats"
    assert findings[0].severity == "WARNING"
    assert "2 phase(s) with repeated apertures" in findings[0].message
    assert "phases 20, 21" in findings[0].message
    assert "largest group 4" in findings[0].message
    assert "modelling problem of the case" in findings[0].message
    assert "explicit probabilities instead of repeats" in findings[0].message
    assert indicator == {
        "status": "REPEATED",
        "phases": 2,
        "collapsed": 0,
        "max_multiplicity": 4,
    }


def test_check_aperture_repeats_collapsed_phases_get_a_stronger_line(
    tmp_path: Path,
) -> None:
    payload = {
        "phases": [
            {"phase": 3, "listed": 18, "distinct": 1, "max_multiplicity": 18},
            {"phase": 4, "listed": 18, "distinct": 9, "max_multiplicity": 2},
        ],
        "collapsed": 1,
    }
    findings, indicator = check_aperture_repeats(_repeats_level(tmp_path, payload))
    assert len(findings) == 2
    assert all(f.severity == "WARNING" for f in findings)
    assert "every aperture is the same hydrology (phases 3)" in findings[1].message
    assert "sees no uncertainty" in findings[1].message
    assert indicator["status"] == "COLLAPSED" and indicator["collapsed"] == 1


def test_check_aperture_repeats_truncates_long_phase_lists(tmp_path: Path) -> None:
    payload = {
        "phases": [
            {"phase": i, "listed": 3, "distinct": 2, "max_multiplicity": 2}
            for i in range(1, 16)
        ]
    }
    findings, indicator = check_aperture_repeats(_repeats_level(tmp_path, payload))
    assert "(+3 more)" in findings[0].message
    assert indicator["phases"] == 15
