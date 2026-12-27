# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Spill-below-vmax post-check: a large reservoir spilling while V < emax."""

from pathlib import Path

import pandas as pd
import pytest

from gtopt_check_output import _spill_below_vmax as sbv
from gtopt_check_output._checks import check_spill_below_vmax, run_all_checks

_PLANNING = {
    "simulation": {
        "block_array": [
            {"uid": 1, "duration": 10.0},
            {"uid": 2, "duration": 20.0},
            {"uid": 3, "duration": 5.0},
        ]
    },
    "system": {
        "reservoir_array": [
            {"uid": 1, "name": "BIG", "emax": 1000.0},
            {"uid": 2, "name": "SMALL", "emax": 10.0},
            {"uid": 3, "name": "SCHED", "emax": "emax"},
            {"uid": 4, "name": "NOEMAX"},
        ],
    },
}


def _write(results: Path, stem: str, frame: pd.DataFrame) -> None:
    part = results / f"{stem}.parquet" / "scene=0" / "phase=0"
    part.mkdir(parents=True, exist_ok=True)
    frame.to_parquet(part / "part.parquet", index=False)


def _results(tmp_path: Path, layout: str = "long") -> Path:
    res = tmp_path / "results"
    cols = ["scenario", "stage", "block", "uid", "value"]
    drain = [
        (1, 1, 1, 1, 50.0),  # BIG below emax: hit, 50·10·0.0036 = 1.8 hm³
        (1, 1, 2, 1, 30.0),  # BIG full (within ε): legitimate overflow
        (1, 1, 3, 1, 1e-6),  # BIG at zero spill: ignored
        (1, 1, 1, 2, 5.0),  # SMALL (emax < 50 hm³): not checked
    ]
    energy = [
        (1, 1, 1, 1, 900.0),
        (1, 1, 2, 1, 999.995),
        (1, 1, 3, 1, 500.0),
        (1, 1, 1, 2, 1.0),
    ]
    if layout == "long":
        _write(res, "Reservoir/drain_sol", pd.DataFrame(drain, columns=cols))
        _write(res, "Reservoir/energy_sol", pd.DataFrame(energy, columns=cols))
    else:

        def wide(rows: list[tuple]) -> pd.DataFrame:
            df = pd.DataFrame(rows, columns=cols)
            out = df.pivot_table(
                index=["scenario", "stage", "block"], columns="uid", values="value"
            )
            out.columns = [f"uid:{c}" for c in out.columns]
            return out.reset_index()

        _write(res, "Reservoir/drain_sol", wide(drain))
        _write(res, "Reservoir/energy_sol", wide(energy))
    return res


@pytest.mark.parametrize("layout", ["long", "wide"])
def test_detects_spill_below_emax_only_on_large(tmp_path: Path, layout: str) -> None:
    hits, skipped, reason = sbv.detect_spill_below_vmax(
        _results(tmp_path, layout), _PLANNING
    )
    assert reason is None
    assert skipped == ["SCHED"]
    assert len(hits) == 1
    hit = hits[0]
    assert (hit.reservoir, hit.stage, hit.block) == ("BIG", 1, 1)
    # Block 2 of the same stage is full: an intra-stage pulse.
    assert hit.kind == sbv.KIND_PULSE
    assert hit.spill == pytest.approx(50.0)
    assert hit.gap == pytest.approx(100.0)
    assert hit.spill_hm3 == pytest.approx(1.8)


def test_threshold_widens_the_scope(tmp_path: Path) -> None:
    hits, _, _ = sbv.detect_spill_below_vmax(
        _results(tmp_path), _PLANNING, large_emax=5.0
    )
    assert sorted(h.reservoir for h in hits) == ["BIG", "SMALL"]


def test_skip_reasons(tmp_path: Path) -> None:
    empty = {"system": {"reservoir_array": [{"uid": 2, "name": "S", "emax": 1.0}]}}
    assert sbv.detect_spill_below_vmax(tmp_path, empty)[2].startswith("no reservoir")
    reason = sbv.detect_spill_below_vmax(tmp_path, _PLANNING)[2]
    assert "drain_sol" in reason
    res = tmp_path / "r"
    _write(
        res,
        "Reservoir/drain_sol",
        pd.DataFrame(
            [(1, 1, 1, 1, 5.0)],
            columns=["scenario", "stage", "block", "uid", "value"],
        ),
    )
    assert "energy_sol" in sbv.detect_spill_below_vmax(res, _PLANNING)[2]


def test_no_spill_runs_clean(tmp_path: Path) -> None:
    res = tmp_path / "r"
    cols = ["scenario", "stage", "block", "uid", "value"]
    _write(res, "Reservoir/drain_sol", pd.DataFrame([(1, 1, 1, 1, 0.0)], columns=cols))
    _write(
        res, "Reservoir/energy_sol", pd.DataFrame([(1, 1, 1, 1, 10.0)], columns=cols)
    )
    hits, _, reason = sbv.detect_spill_below_vmax(res, _PLANNING)
    assert not hits and reason is None
    findings, ind = check_spill_below_vmax(res, _PLANNING)
    assert findings[0].severity == "INFO"
    assert ind["hits"] == 0


def test_check_findings_and_format(tmp_path: Path) -> None:
    findings, ind = check_spill_below_vmax(_results(tmp_path), _PLANNING)
    assert findings[0].severity == "WARNING"
    assert "BIG 1 block(s) 1.8 hm³" in findings[0].message
    assert "V=900 < vmax=1000 hm³" in findings[0].message
    assert "pulse" in findings[0].message
    assert "SCHED" in findings[1].message
    assert ind["hits"] == 1
    assert (ind["pulses"], ind["fictitious"]) == (1, 0)
    assert ind["per_reservoir"][0]["reservoir"] == "BIG"
    rows = sbv.as_rows(sbv.detect_spill_below_vmax(_results(tmp_path), _PLANNING)[0])
    assert rows[0]["spill_hm3"] == pytest.approx(1.8)
    assert sbv.summarize([]).empty


def test_format_truncates() -> None:
    hits = [
        sbv.SpillBelowVmaxHit("R", 1, 1, b, 1.0, 1.0, 100.0, None) for b in range(7)
    ]
    assert "(+2 more)" in sbv.format_hits(hits)


def test_skip_finding(tmp_path: Path) -> None:
    findings, _ = check_spill_below_vmax(tmp_path, _PLANNING)
    assert findings[0].message.startswith("skipped:")


def test_run_all_checks_includes_spill_below_vmax(tmp_path: Path) -> None:
    report = run_all_checks(_results(tmp_path), _PLANNING)
    assert any(f.check == "spill_below_vmax" for f in report.findings)
    assert report.indicators["spill_below_vmax"]["hits"] == 1


def _frames(res: Path, drain: list[tuple], energy: list[tuple]) -> Path:
    cols = ["scenario", "stage", "block", "uid", "value"]
    _write(res, "Reservoir/drain_sol", pd.DataFrame(drain, columns=cols))
    _write(res, "Reservoir/energy_sol", pd.DataFrame(energy, columns=cols))
    return res


def test_fictitious_when_no_later_block_is_full(tmp_path: Path) -> None:
    # Stage 1: blocks 1-3; spill at block 3 (last) at V=900: nothing after
    # it is full -> fictitious.  Stage 2 (block 4): full at its end only
    # matters within the stage.
    planning = {
        "simulation": {
            "block_array": [{"uid": b, "duration": 1.0} for b in (1, 2, 3, 4)]
        },
        "system": {"reservoir_array": [{"uid": 1, "name": "BIG", "emax": 1000.0}]},
    }
    res = _frames(
        tmp_path / "r",
        [(1, 1, 1, 1, 0.0), (1, 1, 3, 1, 10.0), (1, 2, 4, 1, 0.0)],
        [
            (1, 1, 1, 1, 1000.0),
            (1, 1, 2, 1, 950.0),
            (1, 1, 3, 1, 900.0),
            (1, 2, 4, 1, 1000.0),
        ],
    )
    hits, _, _ = sbv.detect_spill_below_vmax(res, planning)
    assert [(h.block, h.kind) for h in hits] == [(3, sbv.KIND_FICTITIOUS)]
    findings, ind = check_spill_below_vmax(res, planning)
    assert "fictitious" in findings[0].message
    assert ind["fictitious"] == 1
    assert ind["per_reservoir_fictitious"][0]["reservoir"] == "BIG"
    assert sbv.as_rows(hits)[0]["kind"] == sbv.KIND_FICTITIOUS


def _seepage_planning(outlet_fmax: float | None, drain: bool = False) -> dict:
    way = {"uid": 8, "name": "FILT_gen", "junction_a": "FILT", "junction_b": "X"}
    if outlet_fmax is not None:
        way["fmax"] = outlet_fmax
    return {
        "simulation": {"block_array": [{"uid": 1, "duration": 1.0}]},
        "system": {
            "reservoir_array": [
                {"uid": 6, "name": "CIP", "junction": "CIP", "emax": 176.91392}
            ],
            "junction_array": [
                {"uid": 6, "name": "CIP"},
                {"uid": 7, "name": "FILT", "drain": drain},
            ],
            "waterway_array": [
                {
                    "uid": 78,
                    "name": "filt_CIP",
                    "junction_a": "CIP",
                    "junction_b": "FILT",
                },
                way,
            ],
            "reservoir_seepage_array": [
                {
                    "uid": 6,
                    "reservoir": "CIP",
                    "waterway": "filt_CIP",
                    "segments": [
                        {"volume": 0, "slope": 0, "constant": 0},
                        {"volume": 4.716, "slope": 1.337199, "constant": -6.30623048},
                        {"volume": 13, "slope": 0.037851, "constant": 10.58481},
                        {"volume": 98, "slope": 0.074571, "constant": 6.98653},
                    ],
                }
            ],
        },
    }


def _vmax(planning: dict) -> float:
    system = planning["system"]
    rsv = system["reservoir_array"][0]
    return sbv.seepage_vmax(system, rsv, rsv["emax"])


def test_seepage_outlet_caps_the_effective_vmax() -> None:
    # CIPRESES: filtration 20.1 m3/s into Ojos de Agua caps V at 175.852 hm3.
    assert _vmax(_seepage_planning(20.1)) == pytest.approx((20.1 - 6.98653) / 0.074571)
    # No cap: unbounded outlet, a drain on the seepage junction, or an
    # outlet that carries the whole curve.
    for plan in (
        _seepage_planning(None),
        _seepage_planning(20.1, drain=True),
        _seepage_planning(50.0),
    ):
        assert _vmax(plan) == pytest.approx(176.91392)


def test_spill_at_the_seepage_cap_is_not_a_hit(tmp_path: Path) -> None:
    planning = _seepage_planning(20.1)
    res = _frames(tmp_path / "r", [(1, 1, 1, 6, 25.5)], [(1, 1, 1, 6, 175.852)])
    hits, _, reason = sbv.detect_spill_below_vmax(res, planning)
    assert reason is None and not hits


def test_junction_drain_and_spill_waterways_count(tmp_path: Path) -> None:
    planning = {
        "simulation": {"block_array": [{"uid": 1, "duration": 10.0}]},
        "system": {
            "reservoir_array": [
                {"uid": 1, "name": "BIG", "junction": "J", "emax": 1000.0}
            ],
            "junction_array": [{"uid": 5, "name": "J", "drain": True}],
            "waterway_array": [
                {"uid": 9, "name": "BIG_ver_1_2", "junction_a": "J", "junction_b": "K"},
                {
                    "uid": 10,
                    "name": "BIG_gen_1_2",
                    "junction_a": "J",
                    "junction_b": "K",
                },
            ],
        },
    }
    cols = ["scenario", "stage", "block", "uid", "value"]
    res = _frames(tmp_path / "r", [(1, 1, 1, 1, 0.0)], [(1, 1, 1, 1, 500.0)])
    _write(res, "Junction/drain_sol", pd.DataFrame([(1, 1, 1, 5, 3.0)], columns=cols))
    _write(
        res,
        "Waterway/flow_sol",
        pd.DataFrame([(1, 1, 1, 9, 4.0), (1, 1, 1, 10, 100.0)], columns=cols),
    )
    hits, _, _ = sbv.detect_spill_below_vmax(res, planning)
    assert len(hits) == 1
    assert hits[0].spill == pytest.approx(7.0)  # drain 3 + _ver_ 4, not gen
    assert hits[0].kind == sbv.KIND_FICTITIOUS


def test_seepage_cap_edge_cases() -> None:
    plan = _seepage_planning(20.1)
    system = plan["system"]
    # A turbine leaving the seepage junction: capacity unknown, no cap.
    system["turbine_array"] = [{"uid": 1, "name": "T", "junction_a": "FILT"}]
    assert _vmax(plan) == pytest.approx(176.91392)
    del system["turbine_array"]
    # Seepage on another reservoir, or naming a missing waterway: no cap.
    system["reservoir_seepage_array"][0]["waterway"] = "nope"
    assert _vmax(plan) == pytest.approx(176.91392)
    system["reservoir_seepage_array"][0]["reservoir"] = "OTHER"
    assert _vmax(plan) == pytest.approx(176.91392)
    # No outlet at all from the seepage junction: no cap.
    assert sbv._outlet_capacity({"waterway_array": []}, "FILT") is None


def test_typed_spill_waterway_and_wide_without_block(tmp_path: Path) -> None:
    assert sbv._is_spill_way({"name": "x", "type": "spill"})
    assert not sbv._is_spill_way({"name": "x_gen_1_2"})
    planning = {
        "system": {"reservoir_array": [{"uid": 1, "name": "BIG", "emax": 1000.0}]}
    }
    cols = ["scenario", "stage", "uid", "value"]
    res = tmp_path / "r"
    _write(res, "Reservoir/drain_sol", pd.DataFrame([(1, 1, 1, 5.0)], columns=cols))
    _write(res, "Reservoir/energy_sol", pd.DataFrame([(1, 1, 1, 10.0)], columns=cols))
    hits, _, _ = sbv.detect_spill_below_vmax(res, planning)
    assert [(h.block, h.kind, h.spill_hm3) for h in hits] == [
        (0, sbv.KIND_FICTITIOUS, None)
    ]


def test_emax_schedule_is_read_per_block(tmp_path: Path) -> None:
    """Full at the 800 hm3 of block 1, not at the 1000 hm3 of block 2."""
    planning = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 1.0}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
        },
        "system": {
            "reservoir_array": [{"uid": 1, "name": "BIG", "emax": [[800.0, 1000.0]]}]
        },
    }
    res = _frames(
        tmp_path / "r",
        [(1, 1, 1, 1, 9.0), (1, 1, 2, 1, 9.0)],
        [(1, 1, 1, 1, 800.0), (1, 1, 2, 1, 800.0)],
    )
    (hit,) = sbv.detect_spill_below_vmax(res, planning)[0]
    assert (hit.block, hit.emax) == (2, 1000.0)


def test_spill_waterway_without_reservoir_drains(tmp_path: Path) -> None:
    """The spill of a reservoir may only be in a waterway."""
    planning = {
        "system": {
            "reservoir_array": [
                {"uid": 1, "name": "BIG", "junction": "J", "emax": 1000.0}
            ],
            "waterway_array": [{"uid": 9, "name": "BIG_ver_1_2", "junction_a": "J"}],
        },
    }
    cols = ["scenario", "stage", "block", "uid", "value"]
    for stem, uid, value in (
        ("Reservoir/energy_sol", 1, 500.0),
        ("Waterway/flow_sol", 9, 30.0),
    ):
        _write(tmp_path, stem, pd.DataFrame([(1, 1, 1, uid, value)], columns=cols))
    (hit,) = sbv.detect_spill_below_vmax(tmp_path, planning)[0]
    assert hit.spill == pytest.approx(30.0)


@pytest.mark.parametrize(
    ("limit", "kinds"),
    [
        ({"applies_to": "net_rise", "period": "block"}, ["fictitious", "rise"]),
        ({"applies_to": "net_rise", "period": "day"}, ["rise", "rise"]),
        ({"applies_to": "net_drawdown"}, ["fictitious", "fictitious"]),
    ],
)
def test_limit_on_the_rise_is_named(
    tmp_path: Path, limit: dict, kinds: list[str]
) -> None:
    """A binding limit on the rise of the volume makes the spill (the row of
    a day is written at its last block)."""
    res = _frames(
        tmp_path / "r",
        [(1, 1, 1, 1, 20.0), (1, 1, 2, 1, 20.0)],
        [(1, 1, 1, 1, 500.0), (1, 1, 2, 1, 510.0)],
    )
    cols = ["scenario", "stage", "block", "uid", "value"]
    dual = pd.DataFrame([(1, 1, 1, 9, 0.0), (1, 1, 2, 9, -3.0)], columns=cols)
    _write(res, "ReservoirDischargeLimit/dvol_dual", dual)
    plan = {**_PLANNING, "system": dict(_PLANNING["system"])}
    plan["system"]["reservoir_discharge_limit_array"] = [
        {"uid": 9, "reservoir": "BIG", **limit},
        {"uid": 10, "reservoir": "other", "applies_to": "net_rise"},
    ]
    hits, _, _ = sbv.detect_spill_below_vmax(res, plan)
    assert [h.kind for h in sorted(hits, key=lambda h: h.block)] == kinds
    findings, ind = check_spill_below_vmax(res, plan)
    assert ind["rise_limited"] == kinds.count("rise")
    assert any("limit on the rise" in f.message for f in findings) == ("rise" in kinds)
