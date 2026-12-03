# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Seepage-floor post-check: efin held at the implied
seepage vmin with a nonzero seepage dual; under seepage_mode =
max_of_lines a seepage flow above the envelope."""

from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output import _seepage_floor as sf
from gtopt_check_output._checks import check_seepage_floor, run_all_checks

# q = −2 + 0.01·efin  →  hidden floor efin ≥ 200 hm³ (seepage "filt").
# Segments for "seg": selected at eini; segment 1 floor = 4/0.02 = 200.
_PLANNING = {
    "options": {"model_options": {"seepage_mode": "segment_at_start"}},
    "system": {
        "reservoir_array": [
            {"uid": 1, "name": "rsv"},
            {"uid": 2, "name": "rsv2"},
        ],
        "waterway_array": [
            {"uid": 10, "name": "ww", "fmin": 0.0},
            {"uid": 11, "name": "ww2", "fmin": "fmin_file"},
        ],
        "reservoir_seepage_array": [
            {
                "uid": 5,
                "name": "filt",
                "reservoir": "rsv",
                "waterway": 10,
                "slope": 0.01,
                "constant": -2.0,
            },
            {
                "uid": 6,
                "name": "seg",
                "reservoir": 2,
                "waterway": "ww2",
                "segments": [
                    {"volume": 0.0, "slope": 0.0, "constant": 0.0},
                    {"volume": 150.0, "slope": 0.02, "constant": -4.0},
                    {"volume": 900.0, "slope": 0.03, "constant": -4.0},
                ],
            },
            {
                "uid": 7,
                "name": "sched",
                "reservoir": 1,
                "waterway": 10,
                "slope": "slope",
                "constant": "constant",
            },
            {"uid": 8, "name": "orphan", "reservoir": 99, "waterway": 10},
        ],
    },
}


def _write(results: Path, stem: str, frame: pd.DataFrame) -> None:
    part = results / f"{stem}.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame.to_parquet(part / "part.parquet", index=False)


def _results(tmp_path: Path, layout: str = "long") -> Path:
    res = tmp_path / "results"
    # (scenario, stage): rsv at the floor in st1 (dual ≠ 0) and st2
    # (dual 0); above it in st3.  rsv2 starts in segment 1 at st1
    # (eini 500 → floor 200, efin 200, dual ≠ 0) and in segment 0 at st2.
    vols = [
        # scenario, stage, uid, eini, efin
        (1, 1, 1, 500.0, 200.0),
        (1, 2, 1, 200.0, 200.0),
        (1, 3, 1, 200.0, 350.0),
        (1, 1, 2, 500.0, 200.0),
        (1, 2, 2, 100.0, 50.0),
    ]
    duals = [
        # scenario, stage, block, uid, dual
        (1, 1, 1, 5, -3.5),
        (1, 1, 2, 5, -1.0),
        (1, 2, 1, 5, 0.0),
        (1, 3, 1, 5, 0.0),
        (1, 1, 1, 6, 2.0),
        (1, 2, 1, 6, 0.0),
    ]
    if layout == "long":
        _write(
            res,
            "Reservoir/eini_sol",
            pd.DataFrame(
                [(s, t, u, a) for s, t, u, a, _ in vols],
                columns=["scenario", "stage", "uid", "value"],
            ),
        )
        _write(
            res,
            "Reservoir/efin_sol",
            pd.DataFrame(
                [(s, t, u, b) for s, t, u, _, b in vols],
                columns=["scenario", "stage", "uid", "value"],
            ),
        )
        _write(
            res,
            "ReservoirSeepage/seepage_dual",
            pd.DataFrame(duals, columns=["scenario", "stage", "block", "uid", "value"]),
        )
        return res

    def wide(rows: list[tuple], uid_idx: int, val_idx: int, keys: int) -> pd.DataFrame:
        names = ["scenario", "stage", "block"][:keys]
        frame = pd.DataFrame(
            [(*r[:keys], f"uid:{r[uid_idx]}", r[val_idx]) for r in rows],
            columns=[*names, "col", "value"],
        )
        out = frame.pivot_table(index=names, columns="col", values="value")
        out.columns.name = None
        return out.reset_index()

    _write(res, "Reservoir/eini_sol", wide(vols, 2, 3, 2))
    _write(res, "Reservoir/efin_sol", wide(vols, 2, 4, 2))
    _write(res, "ReservoirSeepage/seepage_dual", wide(duals, 3, 4, 3))
    return res


@pytest.mark.parametrize("layout", ["long", "wide"])
def test_detects_binding_floor(tmp_path: Path, layout: str) -> None:
    hits, skipped = sf.detect_seepage_floor(_results(tmp_path, layout), _PLANNING)
    assert skipped is None
    got = {(h.seepage, h.stage) for h in hits}
    assert got == {("filt", 1), ("seg", 1)}
    filt = next(h for h in hits if h.seepage == "filt")
    assert filt.floor == pytest.approx(200.0)
    assert filt.dual == pytest.approx(3.5)
    assert filt.reservoir == "rsv"
    text = sf.format_hits(hits, top_n=1)
    assert "2 (scenario, stage) cell(s)" in text and "(+1 more)" in text


def test_check_finding_levels(tmp_path: Path) -> None:
    res = _results(tmp_path)
    found = check_seepage_floor(res, _PLANNING)
    assert len(found) == 1
    warn = found[0]
    assert warn.severity == "WARNING" and warn.check == "seepage_floor"
    # A floor that never binds (positive constant) → INFO.
    quiet = {
        "system": {
            **_PLANNING["system"],
            "reservoir_seepage_array": [
                {
                    "uid": 5,
                    "name": "filt",
                    "reservoir": 1,
                    "waterway": 10,
                    "slope": 0.01,
                    "constant": 1.0,
                },
                {
                    "uid": 6,
                    "name": "neg",
                    "reservoir": 2,
                    "waterway": 99,
                    "slope": -0.01,
                    "constant": 1.0,
                },
            ],
        }
    }
    found = check_seepage_floor(res, quiet)
    assert len(found) == 1
    info = found[0]
    assert info.severity == "INFO" and "no stage" in info.message


def test_skip_reasons(tmp_path: Path) -> None:
    empty = tmp_path / "empty"
    empty.mkdir()
    assert sf.detect_seepage_floor(empty, {"system": {}})[1] is not None
    assert "seepage duals" in (sf.detect_seepage_floor(empty, _PLANNING)[1] or "")
    _write(
        empty,
        "ReservoirSeepage/seepage_dual",
        pd.DataFrame({"scenario": [1], "stage": [1], "uid": [5], "value": [1.0]}),
    )
    assert "efin" in (sf.detect_seepage_floor(empty, _PLANNING)[1] or "")
    found = check_seepage_floor(empty, _PLANNING)
    assert len(found) == 1
    info = found[0]
    assert info.severity == "INFO" and info.message.startswith("skipped")
    orphan_only = {
        "system": {
            "reservoir_seepage_array": [
                {"uid": 8, "name": "o", "reservoir": 99, "waterway": 1}
            ]
        }
    }
    res = _results(tmp_path)
    assert "not found" in (sf.detect_seepage_floor(res, orphan_only)[1] or "")


def test_wide_missing_columns(tmp_path: Path) -> None:
    res = _results(tmp_path, "wide")
    ds = sf.open_dataset(res, "Reservoir/efin_sol")
    assert sf._long_frame(ds, {42}).empty  # pylint: disable=protected-access


def test_run_all_checks_includes_seepage_floor(tmp_path: Path) -> None:
    report = run_all_checks(_results(tmp_path), _PLANNING)
    assert any(f.check == "seepage_floor" for f in report.findings)


# ── max_of_lines ────────────────────────────────────────────

_MAX = {"options": {}, "system": _PLANNING["system"]}


def _with_flows(res: Path, flows: list[tuple]) -> Path:
    _write(
        res,
        "ReservoirSeepage/seepage_sol",
        pd.DataFrame(flows, columns=["scenario", "stage", "block", "uid", "value"]),
    )
    return res


def test_seepage_mode_and_envelope() -> None:
    assert sf.seepage_mode(_MAX) == "max_of_lines"
    assert sf.seepage_mode(_PLANNING) == "segment_at_start"
    segs = _PLANNING["system"]["reservoir_seepage_array"][1]["segments"]
    assert sf.envelope_at(segs, 200.0) == pytest.approx(2.0)
    assert sf.envelope_at(segs, 50.0) == pytest.approx(0.0)


def test_max_of_lines_skips_piecewise_floor(tmp_path: Path) -> None:
    hits, _ = sf.detect_seepage_floor(_results(tmp_path), _MAX)
    assert {h.seepage for h in hits} == {"filt"}  # scalar line keeps its floor


def test_slack_envelope_detected(tmp_path: Path) -> None:
    # "seg" (uid 6, reservoir 2): st1 efin 200 → envelope 2.0, flow 2.0
    # (tight); st2 efin 50 → envelope 0, flow 0.5 (slack).
    res = _with_flows(
        _results(tmp_path),
        [(1, 1, 1, 6, 2.0), (1, 1, 2, 6, 1.9), (1, 2, 1, 6, 0.5), (1, 1, 1, 5, 9.0)],
    )
    hits, skipped = sf.detect_seepage_slack(res, _MAX)
    assert skipped is None
    assert [(h.seepage, h.stage) for h in hits] == [("seg", 2)]
    assert hits[0].flow == pytest.approx(0.5)
    assert hits[0].envelope == pytest.approx(0.0)
    assert "not tight" in sf.format_slack_hits(hits)
    findings = check_seepage_floor(res, _MAX)
    assert [f.severity for f in findings] == ["WARNING", "WARNING"]
    assert "max_of_lines envelope not tight" in findings[1].message


def test_slack_tight_and_skips(tmp_path: Path) -> None:
    res = _with_flows(_results(tmp_path), [(1, 1, 1, 6, 2.0), (1, 9, 1, 6, 5.0)])
    assert not sf.detect_seepage_slack(res, _MAX)[0]
    findings = check_seepage_floor(res, _MAX)
    assert findings[-1].severity == "INFO" and "tight" in findings[-1].message
    assert "not max_of_lines" in (sf.detect_seepage_slack(res, _PLANNING)[1] or "")
    no_pw = {"system": {**_PLANNING["system"], "reservoir_seepage_array": []}}
    assert "no piecewise" in (sf.detect_seepage_slack(res, no_pw)[1] or "")
    bare = tmp_path / "bare"
    bare.mkdir()
    assert "no seepage flow" in (sf.detect_seepage_slack(bare, _MAX)[1] or "")
