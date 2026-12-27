# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Negative bus-dual (LMP) statistics of the output post-check."""

import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output import _negative_duals as nd
from gtopt_check_output._checks import check_negative_duals, run_all_checks
from gtopt_check_output.main import main, summary_dict

# block 1 lasts 1 h, block 2 lasts 3 h.
_PLANNING = {
    "system": {
        "bus_array": [
            {"uid": 1, "name": "b1"},
            {"uid": 2, "name": "b2"},
            {"uid": 3, "name": "b3"},
        ],
    },
    "simulation": {
        "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 3.0}],
    },
}
_NO_BLOCKS = {"system": _PLANNING["system"]}

# Rows are (scenario, stage, block).  b1 always positive; b2 negative in
# block 1 of both scenarios (2 h of 8 h = 25 %); b3 negative in s1/b2
# (3 h of its 5 valid hours = 60 %; one null cell).
_WIDE = {
    "scenario": [1, 1, 2, 2],
    "stage": [1, 1, 1, 1],
    "block": [1, 2, 1, 2],
    "uid:1": [10.0, 10.0, 10.0, 10.0],
    "uid:2": [-5.0, 10.0, -1.0, 10.0],
    "uid:3": [10.0, -2.0, 10.0, None],
}


def _write(results: Path, frame: pd.DataFrame) -> Path:
    part = results / "Bus" / "balance_dual.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame.to_parquet(part / "part.parquet", index=False)
    return results


def _wide(tmp_path: Path, data: dict | None = None) -> Path:
    return _write(tmp_path / "results", pd.DataFrame(data or _WIDE))


def _long(tmp_path: Path) -> Path:
    # Zero rows dropped: bus 3 only appears once.
    rows = [
        (1, 1, 1, 1, 10.0),
        (1, 1, 1, 2, -5.0),
        (1, 1, 2, 3, -2.0),
        (1, 1, 2, 1, 10.0),
    ]
    frame = pd.DataFrame(rows, columns=["scenario", "stage", "block", "uid", "value"])
    return _write(tmp_path / "results", frame)


def test_absent_dataset(tmp_path: Path) -> None:
    assert nd.compute_negative_dual_stats(tmp_path, _PLANNING) is None
    findings, ind = check_negative_duals(tmp_path, _PLANNING)
    assert ind["status"] == "N/A"
    assert len(findings) == 1
    assert findings[0].message.startswith("negative duals: n/a")


def test_all_null_dataset_is_empty(tmp_path: Path) -> None:
    res = _wide(tmp_path, {"block": [1], "uid:1": [None]})
    assert nd.compute_negative_dual_stats(res, _PLANNING) is None


def test_all_positive(tmp_path: Path) -> None:
    res = _wide(tmp_path, {**_WIDE, "uid:2": [1.0] * 4, "uid:3": [2.0] * 4})
    findings, ind = check_negative_duals(res, _PLANNING)
    assert ind["status"] == "OK"
    assert ind["neg_cells"] == 0
    assert ind["magnitude"] == {}
    assert ind["top_buses"] == []
    assert [f.severity for f in findings] == ["INFO"]
    assert "none below -0.01 $/MWh and the noise band" in findings[0].message
    # Detail lines of a clean run: only the two share lines.
    stats = nd.compute_negative_dual_stats(res, _PLANNING)
    assert stats is not None
    assert len(nd.format_negative_dual_lines(stats, top_n=5)) == 2


def test_tolerance_excludes_tiny_negatives(tmp_path: Path) -> None:
    res = _wide(tmp_path, {"block": [1, 2], "uid:1": [-1e-9, -1e-1]})
    stats = nd.compute_negative_dual_stats(res, _PLANNING)
    assert stats is not None
    assert stats["neg_cells"] == 1
    loose = nd.compute_negative_dual_stats(res, _PLANNING, tol=1.0)
    assert loose is not None
    assert loose["neg_cells"] == 0


def test_some_negative_weighted(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_wide(tmp_path), _PLANNING)
    assert stats is not None
    assert stats["layout"] == "wide"
    assert stats["weighted"]
    assert stats["cells"] == 11
    assert stats["neg_cells"] == 3
    assert stats["pct_cells"] == pytest.approx(300 / 11)
    assert stats["hours"] == pytest.approx(21.0)
    assert stats["neg_hours"] == pytest.approx(5.0)
    assert stats["pct_hours"] == pytest.approx(500 / 21)
    assert (stats["buses"], stats["neg_buses"]) == (3, 2)
    assert stats["pct_buses"] == pytest.approx(200 / 3)
    assert (stats["time_cells"], stats["neg_time_cells"]) == (4, 3)
    assert stats["pct_time_cells"] == pytest.approx(75.0)
    # Time cells with a negative bus: s1b1 (1 h), s1b2 (3 h), s2b1 (1 h).
    assert stats["pct_time_hours"] == pytest.approx(62.5)
    mag = stats["magnitude"]
    assert mag["quantile_method"] == "exact"
    assert mag["min"] == pytest.approx(-5.0)
    assert mag["mean"] == pytest.approx(-8.0 / 3.0)
    assert mag["p50"] == pytest.approx(-2.0)
    assert mag["p95"] == pytest.approx(-4.7)


def test_unweighted_fallback(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_wide(tmp_path), _NO_BLOCKS)
    assert stats is not None
    assert not stats["weighted"]
    assert stats["hours"] == pytest.approx(11.0)
    assert stats["pct_hours"] == pytest.approx(stats["pct_cells"])
    lines = nd.format_negative_dual_lines(stats, top_n=10)
    assert "unweighted" in lines[0]
    sev, msg = nd.status_line(stats, 0.01)
    assert sev == "WARNING"
    assert "bus-blocks (unweighted)" in msg


def test_top_n_ordering_and_names(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_wide(tmp_path), _PLANNING)
    assert stats is not None
    top = stats["top_buses"]
    assert [b["name"] for b in top] == ["b3", "b2"]
    assert top[0]["pct_hours"] == pytest.approx(60.0)
    assert top[0]["min_dual"] == pytest.approx(-2.0)
    assert top[1]["pct_hours"] == pytest.approx(25.0)
    assert top[1]["min_dual"] == pytest.approx(-5.0)
    one = nd.compute_negative_dual_stats(_wide(tmp_path), _PLANNING, top_n=1)
    assert one is not None
    assert [b["uid"] for b in one["top_buses"]] == [3]
    # Without bus names the uid is used.
    anon = nd.compute_negative_dual_stats(_wide(tmp_path), {})
    assert anon is not None
    # Unweighted: b2 2/4 cells, b3 1/3.
    assert [b["name"] for b in anon["top_buses"]] == ["2", "3"]


def test_top_n_tie_broken_by_min_dual(tmp_path: Path) -> None:
    data = {"block": [1, 2], "uid:1": [-1.0, 5.0], "uid:2": [-9.0, 5.0]}
    stats = nd.compute_negative_dual_stats(_wide(tmp_path, data), _NO_BLOCKS)
    assert stats is not None
    assert [b["uid"] for b in stats["top_buses"]] == [2, 1]


def test_scenario_stage_breakdown(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_wide(tmp_path), _PLANNING)
    assert stats is not None
    assert stats["group_by"] == ["scenario", "stage"]
    groups = {tuple(g["key"]): g for g in stats["groups"]}
    assert groups[("1", "1")]["cells"] == 6
    assert groups[("1", "1")]["neg_cells"] == 2
    assert groups[("1", "1")]["pct_hours"] == pytest.approx(400 / 12)
    assert groups[("2", "1")]["cells"] == 5
    assert groups[("2", "1")]["pct_hours"] == pytest.approx(100 / 9)
    # Sorted by share, worst first.
    assert stats["groups"][0]["key"] == ["1", "1"]
    lines = nd.format_negative_dual_lines(stats, top_n=1)
    assert any(line.startswith("by scenario/stage") for line in lines)
    assert any("1 more scenario/stage group" in line for line in lines)


def test_no_scenario_stage_columns(tmp_path: Path) -> None:
    data = {"block": [1, 2], "uid:1": [-1.0, 5.0]}
    stats = nd.compute_negative_dual_stats(_wide(tmp_path, data), _PLANNING)
    assert stats is not None
    assert stats["group_by"] == []
    assert stats["groups"] == []
    assert not any(
        line.startswith("by ") for line in nd.format_negative_dual_lines(stats, top_n=5)
    )


def test_no_block_column_unit_weights(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(
        _wide(tmp_path, {"uid:1": [-1.0, 5.0, 6.0]}), _PLANNING
    )
    assert stats is not None
    assert stats["hours"] == pytest.approx(3.0)
    assert stats["neg_hours"] == pytest.approx(1.0)


def test_histogram_quantiles(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_wide(tmp_path), _PLANNING, exact_cap=1)
    assert stats is not None
    mag = stats["magnitude"]
    assert mag["quantile_method"] == "histogram"
    # 20 bins per decade: geometric bin centre within ~6 % of the truth.
    assert mag["p50"] == pytest.approx(-2.0, rel=0.06)
    assert mag["p95"] == pytest.approx(-5.0, rel=0.06)
    assert mag["min"] == pytest.approx(-5.0)


def test_hist_quantile_clamps_to_last_bin() -> None:
    hist = nd.np.zeros(nd._N_BINS, nd.np.int64)  # pylint: disable=protected-access
    hist[-1] = 1
    q = nd._hist_quantile(hist, 1.0)  # pylint: disable=protected-access
    assert q > 1e8


def test_long_layout(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_long(tmp_path), _PLANNING)
    assert stats is not None
    assert stats["layout"] == "long"
    # 2 time cells seen x 3 buses (planning bus_array).
    assert stats["cells"] == 6
    assert stats["neg_cells"] == 2
    assert stats["hours"] == pytest.approx(12.0)
    assert stats["neg_hours"] == pytest.approx(4.0)
    assert (stats["time_cells"], stats["neg_time_cells"]) == (2, 2)
    assert [b["uid"] for b in stats["top_buses"]] == [3, 2]
    assert stats["top_buses"][0]["pct_hours"] == pytest.approx(75.0)
    (grp,) = stats["groups"]
    assert (grp["cells"], grp["neg_cells"]) == (6, 2)
    assert grp["pct_hours"] == pytest.approx(100 / 3)


def test_long_layout_without_scenario_stage(tmp_path: Path) -> None:
    frame = pd.DataFrame({"block": [1, 2], "uid": [1, 1], "value": [-1.0, 3.0]})
    stats = nd.compute_negative_dual_stats(
        _write(tmp_path / "results", frame), _NO_BLOCKS
    )
    assert stats is not None
    assert stats["groups"] == []
    # 2 time cells x 3 planning buses: 1 negative of 6.
    assert stats["pct_cells"] == pytest.approx(100 / 6)


def test_threshold_warning(tmp_path: Path) -> None:
    res = _wide(tmp_path)
    findings, ind = check_negative_duals(res, _PLANNING)
    assert ind["status"] == "WARN"
    assert ind["warn_share"] == 0.0
    assert findings[0].severity == "WARNING"
    msg = findings[0].message
    assert msg.startswith("negative duals: WARN (23.81%")
    # count, buses, the most negative LMP with its bus and time cell
    assert "3 bus-block(s) at 2 bus(es)" in msg
    assert "min LMP -5 $/MWh at b2 (uid 2) s1/t1/b1" in msg
    assert "threshold 0%" in msg
    # no line in the planning: the whole system has the surplus
    assert findings[1].message.startswith("negative price cause: energy surplus system")
    warn = [f for f in findings if f.severity == "WARNING"]
    texts = [f.message for f in findings]
    assert (
        "negative duals: top 2 bus(es): b3 60.00% (min -2), b2 25.00% (min -5)" in texts
    )
    assert any("loss_arbitrage" in t for t in texts)
    assert any(t.startswith("negative duals unattributed: 3") for t in texts)
    assert ind["attribution"]["classes"]["unattributed"]["cells"] == 3
    assert all(f.severity == "INFO" for f in findings[len(warn) :])

    findings, ind = check_negative_duals(res, _PLANNING, warn_share=0.5)
    assert ind["status"] == "OK"
    assert findings[0].severity == "INFO"
    assert "threshold 50%" in findings[0].message
    assert not any("loss_arbitrage" in f.message for f in findings)
    # below the threshold the A/B split is still reported, as INFO
    assert all(f.severity == "INFO" for f in findings)
    assert any(f.message.startswith("negative duals A (") for f in findings)


def test_default_warns_on_any_negative(tmp_path: Path) -> None:
    data = {"block": [1] * 1000, "uid:1": [-1.0] + [5.0] * 999}
    res = _wide(tmp_path, data)
    assert nd.DEFAULT_NEG_DUAL_WARN_SHARE == 0.0
    _, ind = check_negative_duals(res, _NO_BLOCKS)
    assert ind["status"] == "WARN"
    _, ind = check_negative_duals(res, _NO_BLOCKS, warn_share=0.0)
    assert ind["status"] == "WARN"
    # the old 1 % threshold stays reachable
    _, ind = check_negative_duals(
        res, _NO_BLOCKS, warn_share=nd.LEGACY_NEG_DUAL_WARN_SHARE
    )
    assert ind["status"] == "OK"


def test_is_warning() -> None:
    assert not nd.is_warning(None, 0.0)
    assert not nd.is_warning({"neg_cells": 0, "pct_hours": 0.0}, 0.0)
    assert nd.is_warning({"neg_cells": 1, "pct_hours": 0.0}, 0.0)
    assert not nd.is_warning({"neg_cells": 1, "pct_hours": 0.5}, 0.01)
    assert nd.is_warning({"neg_cells": 1, "pct_hours": 2.0}, 0.01)


def test_where_text_partial_and_missing() -> None:
    assert nd._where_text({}) == ""  # pylint: disable=protected-access
    at = {"uid": 4, "name": "b4", "scenario": None, "stage": None, "block": 7}
    text = nd._where_text({"min_at": at})  # pylint: disable=protected-access
    assert text == " at b4 (uid 4) b7"
    at = {"uid": 4, "name": "b4", "scenario": None, "stage": None, "block": None}
    text = nd._where_text({"min_at": at})  # pylint: disable=protected-access
    assert text == " at b4 (uid 4)"


def test_min_location_long_layout(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(_long(tmp_path), _PLANNING)
    assert stats is not None
    assert stats["magnitude"]["min_at"] == {
        "uid": 2,
        "name": "b2",
        "scenario": 1,
        "stage": 1,
        "block": 1,
    }


def test_min_location_without_time_columns(tmp_path: Path) -> None:
    stats = nd.compute_negative_dual_stats(
        _wide(tmp_path, {"uid:1": [3.0, -4.0]}), _PLANNING
    )
    assert stats is not None
    at = stats["magnitude"]["min_at"]
    assert (at["uid"], at["block"]) == (1, None)


def test_run_all_checks_new_and_legacy(tmp_path: Path) -> None:
    res = _wide(tmp_path)
    report = run_all_checks(res, _PLANNING)
    assert report.indicators["negative_duals"]["status"] == "WARN"
    text = [f.message for f in report.findings]
    assert not any("negative LMP values detected" in m for m in text)
    assert any(m.startswith("negative duals: WARN") for m in text)

    legacy = run_all_checks(res, _PLANNING, negative_dual_stats=False)
    assert "negative_duals" not in legacy.indicators
    text = [f.message for f in legacy.findings]
    assert any("3 negative LMP values detected" in m for m in text)
    assert not any(m.startswith("negative duals:") for m in text)


def test_summary_dict(tmp_path: Path) -> None:
    report = run_all_checks(_wide(tmp_path), _PLANNING)
    out = summary_dict(report)
    assert out["checks"]["negative_duals"] == "WARNING"
    assert out["negative_duals"]["top_buses"][0]["name"] == "b3"
    json.dumps(out)  # serialisable
    legacy = summary_dict(run_all_checks(tmp_path, {}, negative_dual_stats=False))
    assert "negative_duals" not in legacy
    assert legacy["checks"]["expected_files"] == "CRITICAL"


def _case(tmp_path: Path) -> Path:
    case = tmp_path / "case"
    _wide(case)
    (case / "case.json").write_text(json.dumps(_PLANNING))
    return case


def test_main_summary_json_and_options(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    case = _case(tmp_path)
    out = tmp_path / "summary.json"
    with pytest.raises(SystemExit):
        main([str(case), "--no-color", "--summary-json", str(out)])
    text = capsys.readouterr().out
    assert "--- negative_duals ---" in text
    assert "negative duals: WARN" in text
    data = json.loads(out.read_text(encoding="utf-8"))
    assert data["negative_duals"]["status"] == "WARN"
    assert data["negative_duals"]["warn_share"] == pytest.approx(0.0)
    assert data["negative_duals"]["attribution"]["status"] == "OK"

    with pytest.raises(SystemExit):
        main(
            [
                str(case),
                "--no-color",
                "--neg-dual-warn-pct",
                "50",
                "--neg-dual-top",
                "1",
                "--neg-dual-tol",
                "1e-3",
                "--summary-json",
                str(out),
            ]
        )
    data = json.loads(out.read_text(encoding="utf-8"))["negative_duals"]
    assert data["status"] == "OK"
    assert data["tol"] == pytest.approx(1e-3)
    assert len(data["top_buses"]) == 1


def test_main_legacy_flag(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    case = _case(tmp_path)
    with pytest.raises(SystemExit):
        main([str(case), "--no-color", "--no-neg-dual-stats"])
    text = capsys.readouterr().out
    assert "negative_duals" not in text
    assert "3 negative LMP values detected" in text


def test_main_warn_share_and_attribution_flags(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    case = _case(tmp_path)
    out = tmp_path / "summary.json"
    with pytest.raises(SystemExit):
        main(
            [
                str(case),
                "--no-color",
                "--neg-dual-warn-share",
                "0.5",
                "--no-neg-dual-attribution",
                "--summary-json",
                str(out),
            ]
        )
    data = json.loads(out.read_text(encoding="utf-8"))["negative_duals"]
    assert data["status"] == "OK"
    assert data["warn_share"] == pytest.approx(0.5)
    assert "attribution" not in data
    assert "negative duals A (" not in capsys.readouterr().out

    with pytest.raises(SystemExit):
        main([str(case), "--neg-dual-warn-share", "0.1", "--neg-dual-warn-pct", "1"])
    assert "not allowed with argument" in capsys.readouterr().err


def test_neg_dual_warn_share_resolution() -> None:
    from gtopt_check_output.main import (  # pylint: disable=import-outside-toplevel
        make_parser,
        neg_dual_warn_share,
    )

    parser = make_parser()
    assert neg_dual_warn_share(parser.parse_args([])) == 0.0
    assert neg_dual_warn_share(
        parser.parse_args(["--neg-dual-warn-pct", "1"])
    ) == pytest.approx(0.01)
    assert neg_dual_warn_share(
        parser.parse_args(["--neg-dual-warn-share", "0.02"])
    ) == pytest.approx(0.02)
