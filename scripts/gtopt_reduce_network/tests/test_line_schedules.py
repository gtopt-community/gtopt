# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for _line_schedules.py — per-line parquet schedule
aggregation under corridor reduction.

Each test builds a tiny synthetic case (≤3 stages, ≤2 corridors), writes
parquet files to a temp dir, calls ``aggregate_line_schedules``, and
asserts the per-rule physics.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow.parquet as pq
import pytest

from gtopt_reduce_network._aggregate import AggregatedLine
from gtopt_reduce_network._line_schedules import aggregate_line_schedules
from gtopt_shared.dataframe import to_wide_layout


# ─── Helpers ────────────────────────────────────────────────────────────


def _write_stage_parquet(
    path: Path, stages: list[int], cols: dict[int, list[float]], dtype: str = "float64"
) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame({"stage": np.asarray(stages, dtype=np.int32)})
    for uid, vals in cols.items():
        df[f"uid:{uid}"] = np.asarray(vals, dtype=dtype)
    df.to_parquet(path, index=False)


def _write_block_parquet(
    path: Path,
    stages: list[int],
    blocks: list[int],
    cols: dict[int, list[float]],
) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame(
        {
            "block": np.asarray(blocks, dtype=np.int32),
        }
    )
    for uid, vals in cols.items():
        df[f"uid:{uid}"] = np.asarray(vals, dtype="float64")
    df["stage"] = np.asarray(stages, dtype=np.int32)
    df.to_parquet(path, index=False)


def _read_parquet(path: Path) -> pd.DataFrame:
    """Read a reducer output (long layout on disk) back as wide ``uid:N``."""
    df = pq.read_table(path).to_pandas()
    assert {"uid", "value"} <= set(df.columns), f"{path.name} is not long"
    wide = to_wide_layout(df)
    assert wide is not None
    return wide


def _line(uid: int, **kwargs: Any) -> dict[str, Any]:
    base: dict[str, Any] = {
        "uid": uid,
        "bus_a": 1,
        "bus_b": 2,
        "tmax_ab": 100.0,
        "tmax_ba": 100.0,
        "reactance": 0.1,
        "resistance": 0.01,
        "voltage": 1.0,
        "active": 1,
    }
    base.update(kwargs)
    return base


def _eq(eq_uid: int, absorbed: list[int], **kwargs: Any) -> AggregatedLine:
    return AggregatedLine(
        uid=eq_uid,
        name=f"agg_{eq_uid}",
        bus_a_uid=1,
        bus_b_uid=2,
        reactance=kwargs.get("reactance", 0.05),
        resistance=kwargs.get("resistance", 0.005),
        tmax_ab=kwargs.get("tmax_ab", 200.0),
        tmax_ba=kwargs.get("tmax_ba", 200.0),
        absorbed=absorbed,
    )


def _simulation(n_stages: int, blocks_per_stage: int = 1) -> dict[str, Any]:
    n = n_stages * blocks_per_stage
    return {
        "block_array": [{"uid": b, "duration": 1} for b in range(1, n + 1)],
        "stage_array": [
            {
                "uid": s + 1,
                "first_block": s * blocks_per_stage,
                "count_block": blocks_per_stage,
            }
            for s in range(n_stages)
        ],
    }


# ─── Rule: active OR ────────────────────────────────────────────────────


def test_active_or_across_disjoint_windows(tmp_path: Path) -> None:
    """3 originals; #1 active stages 0-1, #2 active stages 2-3, #3 always.
    Corridor active == 1 every stage (any covers it)."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2, 3, 4],
        cols={
            1: [1, 1, 0, 0],
            2: [0, 0, 1, 1],
            3: [1, 1, 1, 1],
        },
        dtype="int32",
    )
    field_to_stem = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2, 3])],
        original_line_array=[_line(1), _line(2), _line(3)],
    )
    assert "active" in field_to_stem
    df = _read_parquet(line_dir / "active_t.parquet")
    assert (df["uid:99"] == 1).all(), "Corridor must be active every stage"


def test_active_or_zero_when_all_inactive(tmp_path: Path) -> None:
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2, 3],
        cols={1: [1, 0, 1], 2: [0, 0, 1]},
        dtype="int32",
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[_line(1), _line(2)],
        simulation=_simulation(3),
    )
    df = _read_parquet(line_dir / "active_t.parquet")
    assert df["uid:99"].tolist() == [1, 0, 1]


# ─── Rule: tmax_ab gated-sum ───────────────────────────────────────────


def test_tmax_ab_gated_sum_with_maintenance(tmp_path: Path) -> None:
    """Two-line corridor; #2 out at stages 2-3 → tmax_ab(s≥2) = tmax_ab[1] only."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2, 3, 4],
        cols={1: [1, 1, 1, 1], 2: [1, 0, 0, 1]},
        dtype="int32",
    )
    # 8 blocks (2 per stage) — block index just incrementing, stage column 1,1,2,2,3,3,4,4
    _write_block_parquet(
        line_dir / "tmax_ab.parquet",
        stages=[1, 1, 2, 2, 3, 3, 4, 4],
        blocks=list(range(1, 9)),
        cols={
            1: [100.0] * 8,
            2: [50.0] * 8,
        },
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[_line(1), _line(2)],
        corridor_capacity="sum",  # the gating mechanics, not the rule
    )
    df = _read_parquet(line_dir / "tmax_ab_t.parquet")
    # stages 1, 4 → both active → 150; stages 2, 3 → only #1 → 100.
    assert df.sort_values("block")["uid:99"].tolist() == [
        150.0,
        150.0,  # stage 1, both active
        100.0,
        100.0,  # stage 2, #2 out
        100.0,
        100.0,  # stage 3, #2 out
        150.0,
        150.0,  # stage 4, both back
    ]


def test_tmax_ab_with_no_active_parquet_treats_all_active(tmp_path: Path) -> None:
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_block_parquet(
        line_dir / "tmax_ab.parquet",
        stages=[1, 1],
        blocks=[1, 2],
        cols={1: [40.0, 60.0], 2: [30.0, 70.0]},
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[_line(1), _line(2)],
        corridor_capacity="sum",  # the gating mechanics, not the rule
    )
    df = _read_parquet(line_dir / "tmax_ab_t.parquet")
    assert df.sort_values("block")["uid:99"].tolist() == [70.0, 130.0]


# ─── voltage is an input: X/V² of the equivalent ───────────────────────


def test_voltage_schedule_drives_reactance(tmp_path: Path) -> None:
    """Mixed kV + Ω originals: 48.4 Ω @ 220 kV and 250 Ω @ 500 kV are both
    x = X/V² = 1e-3.  Only ``voltage`` is scheduled; the equivalent gets a
    REACTANCE schedule in the V = 10 convention (X/100 = 5e-4, the parallel
    of the two) and no voltage schedule."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "voltage.parquet",
        stages=[1, 2],
        cols={1: [220.0, 220.0], 2: [500.0, 500.0]},
    )
    out = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[
            _line(1, voltage=220.0, reactance=48.4, resistance=0.0, tmax_ab=100.0),
            _line(2, voltage=500.0, reactance=250.0, resistance=0.0, tmax_ab=300.0),
        ],
    )
    assert out == {"reactance": "reactance_t"}
    assert not (line_dir / "voltage_t.parquet").exists()
    df = _read_parquet(line_dir / "reactance_t.parquet")
    x_over_v2 = [x / 10.0**2 for x in df["uid:99"].tolist()]
    assert x_over_v2 == [pytest.approx(5e-4), pytest.approx(5e-4)]


# ─── Rule: parallel-X in p.u. ──────────────────────────────────────────


def test_parallel_x_uniform_voltage(tmp_path: Path) -> None:
    """Two parallel lines V=1, X=10, X=10 → X_eq/V_eq² = 5 every stage
    (written as X_eq = 500 with the equivalent's V = 10)."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "reactance.parquet",
        stages=[1, 2],
        cols={1: [10.0, 10.0], 2: [10.0, 10.0]},
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[
            _line(1, reactance=10.0),
            _line(2, reactance=10.0),
        ],
    )
    df = _read_parquet(line_dir / "reactance_t.parquet")
    assert df["uid:99"].tolist() == [pytest.approx(500.0), pytest.approx(500.0)]


def test_parallel_x_handles_maintenance(tmp_path: Path) -> None:
    """3 originals, #2 out at stage 2 → X_eq(2) = parallel of {1,3} not {1,2,3}."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2, 3],
        cols={2: [1, 0, 1]},
        dtype="int32",
    )
    _write_stage_parquet(
        line_dir / "reactance.parquet",
        stages=[1, 2, 3],
        cols={1: [6.0] * 3, 2: [6.0] * 3, 3: [6.0] * 3},
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2, 3])],
        original_line_array=[
            _line(1, reactance=6.0),
            _line(2, reactance=6.0),
            _line(3, reactance=6.0),
        ],
        simulation=_simulation(3),
    )
    df = _read_parquet(line_dir / "reactance_t.parquet")
    # X/V² — stage 1, 3: 3 parallels of 6 → 2.0; stage 2: 2 parallels → 3.0
    # (the equivalent carries V = 10, so X_eq = 100 · X/V²)
    vals = [x / 100.0 for x in df["uid:99"].tolist()]
    assert vals[0] == pytest.approx(2.0)
    assert vals[1] == pytest.approx(3.0)
    assert vals[2] == pytest.approx(2.0)


# ─── Rule: resistance follows X (p.u.) ─────────────────────────────────


def test_resistance_follows_x_pu(tmp_path: Path) -> None:
    """Two equal parallels with V = 1, X = 10, R = 1 (MVA_base = 100):
      X_pu = 1000, R_pu = 100, X_pu_eq = 500,
      R_pu_eq = 500² · 2 · 100/1000² = 50.
    The equivalent carries V = 10, so R_eq = R_pu_eq = 50 and gtopt's
    R_eq/V² = 0.5 — the parallel loss coefficient of the originals' R/V² = 1.
    """
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "resistance.parquet",
        stages=[1, 2],
        cols={1: [1.0, 1.0], 2: [1.0, 1.0]},
    )
    _write_stage_parquet(
        line_dir / "reactance.parquet",
        stages=[1, 2],
        cols={1: [10.0, 10.0], 2: [10.0, 10.0]},
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[
            _line(1, reactance=10.0, resistance=1.0),
            _line(2, reactance=10.0, resistance=1.0),
        ],
    )
    df = _read_parquet(line_dir / "resistance_t.parquet")
    assert df["uid:99"].tolist() == [pytest.approx(50.0), pytest.approx(50.0)]


# ─── Unknown / unhandled fields warned and skipped ─────────────────────


def test_unhandled_field_logs_warning_and_skips(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    # lossfactor is in _UNHANDLED_FIELDS — should warn + skip.
    _write_stage_parquet(
        line_dir / "lossfactor.parquet",
        stages=[1, 2],
        cols={1: [0.01, 0.02]},
    )
    import logging

    with caplog.at_level(logging.WARNING):
        out = aggregate_line_schedules(
            case_dir=case_dir,
            input_directory=".",
            reduced_tag="t",
            aggregated_lines=[_eq(99, absorbed=[1])],
            original_line_array=[_line(1)],
        )
    assert "lossfactor" in caplog.text
    assert (line_dir / "lossfactor_t.parquet").exists() is False
    assert "lossfactor" not in out


def test_unknown_field_logs_warning_and_skips(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "completely_made_up_field.parquet",
        stages=[1],
        cols={1: [42.0]},
    )
    import logging

    with caplog.at_level(logging.WARNING):
        out = aggregate_line_schedules(
            case_dir=case_dir,
            input_directory=".",
            reduced_tag="t",
            aggregated_lines=[_eq(99, absorbed=[1])],
            original_line_array=[_line(1)],
        )
    assert "no aggregation rule" in caplog.text
    assert "completely_made_up_field" not in out


# ─── Empty / no-Line directory short-circuit ────────────────────────────


def test_no_line_dir_returns_empty(tmp_path: Path) -> None:
    out = aggregate_line_schedules(
        case_dir=tmp_path,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1])],
        original_line_array=[_line(1)],
    )
    assert not out


def test_empty_tag_short_circuits(tmp_path: Path) -> None:
    """reduced_tag='' is the off-switch for schedule aggregation."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1],
        cols={1: [1]},
        dtype="int32",
    )
    out = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="",
        aggregated_lines=[_eq(99, absorbed=[1])],
        original_line_array=[_line(1)],
    )
    assert not out
    assert not list(line_dir.glob("*_*.parquet"))


# ─── Degenerate (column-less) schedules ─────────────────────────────────


def test_columnless_schedules_are_skipped(tmp_path: Path) -> None:
    """Regression: plp2gtopt writes column-less ``Line/{active,tmax_ab,
    tmax_ba}.parquet`` when ``plpmanli.dat`` has no maintenance.  They used
    to crash the stage-block aggregation with ``KeyError: 'stage'``."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    line_dir.mkdir(parents=True)
    for stem in ("active", "tmax_ab", "tmax_ba"):
        pd.DataFrame().to_parquet(line_dir / f"{stem}.parquet")
    out = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[_line(1), _line(2)],
    )
    assert not out
    assert not list(line_dir.glob("*_t.parquet"))


def test_columnless_active_with_real_tmax_ab(tmp_path: Path) -> None:
    """A column-less active schedule is ignored; tmax_ab still aggregates."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    line_dir.mkdir(parents=True)
    pd.DataFrame().to_parquet(line_dir / "active.parquet")
    _write_block_parquet(
        line_dir / "tmax_ab.parquet",
        stages=[1, 1],
        blocks=[1, 2],
        cols={1: [50.0, 60.0]},
    )
    out = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[_line(1), _line(2)],
        corridor_capacity="sum",  # the gating mechanics, not the rule
    )
    assert out == {"tmax_ab": "tmax_ab_t", "tmax_ba": "tmax_ba_t"}
    df = _read_parquet(line_dir / "tmax_ab_t.parquet")
    assert df["uid:99"].tolist() == pytest.approx([150.0, 160.0])
    # tmax_ba is not scheduled: the JSON scalars, summed per row
    df = _read_parquet(line_dir / "tmax_ba_t.parquet")
    assert df["uid:99"].tolist() == pytest.approx([200.0, 200.0])


def test_dc_equivalent_gets_active_and_tmax_not_impedance(tmp_path: Path) -> None:
    """A DC equivalent keeps its originals' commissioning (``active``) and
    capacity (``tmax``) schedules, but no reactance / resistance column:
    gtopt models it without impedance."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2],
        cols={1: [0, 1], 2: [1, 1], 3: [1, 1]},
        dtype="int32",
    )
    _write_stage_parquet(
        line_dir / "voltage.parquet",
        stages=[1, 2],
        cols={2: [220.0, 220.0], 3: [220.0, 220.0]},
    )
    _write_block_parquet(
        line_dir / "tmax_ab.parquet",
        stages=[1, 2],
        blocks=[1, 2],
        cols={1: [100.0, 100.0], 2: [50.0, 50.0], 3: [50.0, 50.0]},
    )
    dc = _eq(98, absorbed=[1], reactance=None)
    dc.is_dc = True
    out = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[dc, _eq(99, absorbed=[2, 3])],
        original_line_array=[
            _line(1, reactance=None),
            _line(2, voltage=220.0),
            _line(3, voltage=220.0),
        ],
    )
    assert out == {
        "active": "active_t",
        "reactance": "reactance_t",
        "resistance": "resistance_t",
        "tmax_ab": "tmax_ab_t",
        "tmax_ba": "tmax_ba_t",  # emitted with tmax_ab (orientation, gating)
    }
    active = _read_parquet(line_dir / "active_t.parquet")
    assert active["uid:98"].tolist() == [0, 1]  # commissioned in stage 2
    tmax = _read_parquet(line_dir / "tmax_ab_t.parquet")
    assert tmax["uid:98"].tolist() == [pytest.approx(0.0), pytest.approx(100.0)]
    for field in ("reactance", "resistance"):
        z = _read_parquet(line_dir / f"{field}_t.parquet")
        assert "uid:98" not in z.columns and "uid:99" in z.columns


def test_dc_only_corridors_emit_no_impedance_table(tmp_path: Path) -> None:
    """All equivalents DC: a scheduled voltage yields no reactance file."""
    case_dir = tmp_path / "case"
    _write_stage_parquet(
        case_dir / "Line" / "voltage.parquet", stages=[1], cols={1: [220.0]}
    )
    dc = _eq(98, absorbed=[1], reactance=None)
    dc.is_dc = True
    out = aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[dc],
        original_line_array=[_line(1, reactance=None)],
    )
    assert not out


# ─── an unlimited member (no tmax) makes the equivalent unlimited ──────


def test_unlimited_member_drops_the_equivalent_limit(tmp_path: Path) -> None:
    """#2 has no tmax (unlimited): corridor 99 gets no column, 98 keeps it."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2],
        cols={1: [1, 0], 2: [1, 1], 3: [1, 1]},
        dtype="int32",
    )
    _write_block_parquet(
        line_dir / "tmax_ab.parquet",
        stages=[1, 2],
        blocks=[1, 2],
        cols={1: [40.0, 60.0], 3: [10.0, 20.0]},
    )
    unlimited = _line(2)
    del unlimited["tmax_ab"]
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2]), _eq(98, absorbed=[1, 3])],
        original_line_array=[_line(1), unlimited, _line(3)],
        corridor_capacity="sum",  # the gating mechanics, not the rule
    )
    df = _read_parquet(line_dir / "tmax_ab_t.parquet")
    assert "uid:99" not in df.columns
    # stage 2: #1 inactive -> only #3 (no nan from inf x 0 either)
    assert df.sort_values("block")["uid:98"].tolist() == [50.0, 20.0]


def test_outputs_are_long_layout(tmp_path: Path) -> None:
    """gtopt rejects wide input tables: every ``<field>_<tag>.parquet``
    is written long ``[<index cols>, uid, value]`` with the equivalent
    uid (regression: the reducer wrote wide ``uid:N`` columns and the
    reduced case failed to load hist20 L2)."""
    case_dir = tmp_path / "case"
    line_dir = case_dir / "Line"
    line_dir.mkdir(parents=True)
    _write_stage_parquet(
        line_dir / "active.parquet",
        stages=[1, 2],
        cols={1: [1, 0], 2: [0, 1]},
        dtype="int32",
    )
    aggregate_line_schedules(
        case_dir=case_dir,
        input_directory=".",
        reduced_tag="t",
        aggregated_lines=[_eq(99, absorbed=[1, 2])],
        original_line_array=[_line(1), _line(2)],
    )
    raw = pq.read_table(line_dir / "active_t.parquet").to_pandas()
    assert list(raw.columns) == ["stage", "uid", "value"]
    assert raw["uid"].tolist() == [99, 99]
    assert raw.sort_values("stage")["value"].tolist() == [1, 1]
