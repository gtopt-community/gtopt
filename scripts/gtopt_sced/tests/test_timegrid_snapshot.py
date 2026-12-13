# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Interval grid, resampling and the replay adapter."""

from __future__ import annotations

import gzip
from pathlib import Path

import numpy as np
import pytest

from gtopt_shared.committed_csv import zstd_compress
from gtopt_sced.snapshot import SnapshotStream, Snapshot
from gtopt_sced.timegrid import (
    VALID_MINUTES,
    IntervalGrid,
    block_index_at,
    check_interval_minutes,
    resample,
)


def test_valid_minutes_are_the_divisors_of_60() -> None:
    assert VALID_MINUTES == (1, 2, 3, 4, 5, 6, 10, 12, 15, 20, 30, 60)
    for m in VALID_MINUTES:
        assert check_interval_minutes(m) == m
    for bad in (0, 7, 45, 90, 2.5):
        with pytest.raises(ValueError, match="divide 60"):
            check_interval_minutes(bad)  # type: ignore[arg-type]


def test_grid_times() -> None:
    g = IntervalGrid(start_minute=360, minutes=5, count=3)
    assert g.dt_hours == pytest.approx(5 / 60)
    assert g.starts_hours() == pytest.approx([6.0, 6 + 5 / 60, 6 + 10 / 60])
    assert g.mids_hours()[0] == pytest.approx(6 + 2.5 / 60)
    with pytest.raises(ValueError, match="at least one"):
        IntervalGrid(0, 5, 0)


def test_block_index_clamps() -> None:
    idx = block_index_at([1.0, 1.0, 2.0], np.array([-1.0, 0.5, 1.0, 3.9, 9.0]))
    assert idx.tolist() == [0, 0, 1, 2, 2]


@pytest.mark.parametrize("minutes", [1, 5, 15, 60])
def test_step_resample_keeps_hourly_energy(minutes: int) -> None:
    hourly = [10.0, 30.0, 20.0]
    n = 3 * 60 // minutes
    vals = resample(hourly, [1.0] * 3, IntervalGrid(0, minutes, n), "step")
    energy = vals.reshape(3, -1).sum(axis=1) * minutes / 60
    assert energy == pytest.approx(hourly)


def test_linear_resample_interpolates_between_mid_points() -> None:
    vals = resample([0.0, 60.0], [1.0, 1.0], IntervalGrid(0, 15, 8), "linear")
    # Mid points 0.125 .. 1.875 h; flat before 0.5 h and after 1.5 h.
    assert vals[0] == pytest.approx(0.0)
    assert vals[3] == pytest.approx(60.0 * (0.875 - 0.5))
    assert vals[-1] == pytest.approx(60.0)


def test_resample_errors() -> None:
    with pytest.raises(ValueError, match="differ in length"):
        resample([1.0], [1.0, 1.0], IntervalGrid(0, 5, 1))
    with pytest.raises(ValueError, match="unknown resample mode"):
        resample([1.0], [1.0], IntervalGrid(0, 5, 1), "cubic")


def _write(path: Path, text: str) -> Path:
    path.write_text(text, encoding="utf-8")
    return path


def test_replay_adapter_groups_by_minute(tmp_path: Path) -> None:
    f = _write(
        tmp_path / "r.csv",
        "minute,kind,name,value\n"
        "5,demand,d1,10\n0,demand,d1,8\n0,gen_avail,pv,3\n"
        "0,ace,a1,-2\n0,ace,a2,1\n0,status,g1,1\n0,gen_mw,g1,7\n",
    )
    rep = SnapshotStream(f)
    assert rep.minutes() == [0.0, 5.0]
    snap = rep.at(0)
    assert snap is not None
    assert snap.demand == {"d1": 8.0}
    assert snap.gen_avail == {"pv": 3.0}
    assert snap.total_ace() == pytest.approx(-1.0)
    assert snap.status == {"g1": 1.0}
    assert snap.gen_mw == {"g1": 7.0}
    assert rep.at(1) is None
    assert [s.minute for s in rep.snapshots()] == [0.0, 5.0]
    assert Snapshot(3.0).total_ace() == 0.0


def test_replay_adapter_gzip(tmp_path: Path) -> None:
    f = tmp_path / "r.csv.gz"
    with gzip.open(f, "wt", encoding="utf-8") as fh:
        fh.write("minute,kind,name,value\n1,demand,d,2\n")
    snap = SnapshotStream(f).at(1)
    assert snap is not None and snap.demand == {"d": 2.0}


@pytest.mark.parametrize(
    ("text", "match"),
    [
        ("minute,kind,name\n", "missing columns"),
        ("minute,kind,name,value\n0,breaker,x,1\n", "unknown kind"),
        ("minute,kind,name,value\n0,demand,x,nan\n", "non-finite"),
    ],
)
def test_replay_adapter_rejects_bad_input(
    tmp_path: Path, text: str, match: str
) -> None:
    with pytest.raises(ValueError, match=match):
        SnapshotStream(_write(tmp_path / "bad.csv", text))


def test_variable_granularity_grid() -> None:
    g = IntervalGrid(60, 5, 12, far_minutes=15, far_count=4)
    assert g.total == 16
    assert g.span_hours() == pytest.approx(2.0)
    assert g.starts_hours()[12] == pytest.approx(2.0)
    assert g.mids_hours()[-1] == pytest.approx(2.0 + 45 / 60 + 7.5 / 60)
    vals = resample([1.0, 2.0, 3.0], [1.0, 1.0, 1.0], g, "step")
    assert vals.tolist() == [2.0] * 12 + [3.0] * 4
    with pytest.raises(ValueError, match="far_minutes"):
        IntervalGrid(0, 5, 1, far_count=2)
    with pytest.raises(ValueError, match=">= 0"):
        IntervalGrid(0, 5, 1, far_count=-1)
    with pytest.raises(ValueError, match="divide 60"):
        IntervalGrid(0, 5, 1, far_minutes=7, far_count=1)


def test_replay_adapter_zstd(tmp_path: Path) -> None:
    """A committed stream >= 4 KiB is .csv.zst; x.csv resolves to it."""
    text = "minute,kind,name,value\n0,demand,d1,10\n1,demand,d1,11\n"
    (tmp_path / "r.csv.zst").write_bytes(zstd_compress(text.encode()))
    for name in ("r.csv.zst", "r.csv"):
        stream = SnapshotStream(tmp_path / name)
        assert [s.minute for s in stream.snapshots()] == [0.0, 1.0]
