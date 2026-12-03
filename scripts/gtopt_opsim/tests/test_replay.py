# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Replay of recorded series from files and streams."""

from __future__ import annotations

import gzip
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_opsim.replay import ReplayError, ReplaySource, write_replay_csv

ROWS = [
    (0.0, "demand", "d", 100.0),
    (0.0, "renewable", "pv", 0.0),
    (60.0, "demand", "d", 160.0),
    (60.0, "renewable", "pv", 30.0),
    (120.0, "demand", "d", 100.0),
    (120.0, "renewable", "pv", 60.0),
]


def test_csv_linear_and_hold(tmp_path: Path) -> None:
    path = write_replay_csv(tmp_path / "r.csv", ROWS)
    src = ReplaySource.from_path(path)
    assert src.value("demand", "d", 0.0) == 100.0
    assert src.value("demand", "d", 30.0) == pytest.approx(130.0)
    assert src.value("renewable", "pv", 90.0) == pytest.approx(45.0)
    assert src.value("demand", "d", 500.0) == 100.0  # held after the end
    hold = ReplaySource.from_path(path, interpolation="hold")
    assert hold.value("demand", "d", 59.0) == 100.0
    assert hold.value("demand", "d", 60.0) == 160.0


def test_gzip_minutes_and_alias(tmp_path: Path) -> None:
    path = tmp_path / "r.csv.gz"
    with gzip.open(path, "wt", encoding="utf-8") as fh:
        fh.write(
            "minute,kind,name,value\n0,demand,d,10\n1,gen_avail,pv,4\n2,demand,d,30\n"
        )
    src = ReplaySource.from_path(path, time_unit="min")
    assert src.value("demand", "d", 60.0) == pytest.approx(20.0)
    assert src.value("renewable", "pv", 60.0) == 4.0


def test_parquet(tmp_path: Path) -> None:
    path = tmp_path / "r.parquet"
    table = pa.table(
        {
            "time_s": [r[0] for r in ROWS],
            "kind": [r[1] for r in ROWS],
            "name": [r[2] for r in ROWS],
            "value": [r[3] for r in ROWS],
        }
    )
    pq.write_table(table, path)
    src = ReplaySource.from_path(path)
    assert src.value("demand", "d", 90.0) == pytest.approx(130.0)


def test_stream_reads_lazily() -> None:
    consumed: list[str] = []

    def lines():
        for line in ["time_s,kind,name,value\n"] + [
            f"{t},{k},{n},{v}\n" for t, k, n, v in ROWS
        ]:
            consumed.append(line)
            yield line

    src = ReplaySource.from_lines(lines())
    assert src.value("demand", "d", 10.0) == pytest.approx(110.0)
    assert len(consumed) < 1 + len(ROWS)  # did not read to the end
    for t in range(0, 200, 5):  # long monotone walk keeps memory bounded
        src.value("demand", "d", float(t))
    assert src.value("renewable", "pv", 200.0) == 60.0


def test_duplicate_time_overwrites() -> None:
    src = ReplaySource.from_lines(
        ["time_s,kind,name,value", "0,demand,d,1", "0,demand,d,2", "10,demand,d,2"]
    )
    assert src.value("demand", "d", 0.0) == 2.0


@pytest.mark.parametrize(
    ("lines", "match"),
    [
        (["time_s,kind,name,value", "0,wind,d,1"], "unknown kind"),
        (["time_s,kind,name,value", "x,demand,d,1"], "bad row"),
        (["time_s,kind,name,value", "0,demand,d,nan"], "non-finite"),
        (["minute,kind,name,value", "0,demand,d,1"], "bad row"),
        (["time_s,kind,name,value", "5,demand,d,1", "1,demand,d,1"], "time-sorted"),
        (["time_s,kind,name,value", "0,demand,x,1"], "no demand series"),
    ],
)
def test_errors(lines: list[str], match: str) -> None:
    src = ReplaySource.from_lines(lines)
    with pytest.raises(ReplayError, match=match):
        src.value("demand", "d", 10.0)


def test_missing_file(tmp_path: Path) -> None:
    with pytest.raises(ReplayError, match="no such"):
        ReplaySource.from_path(tmp_path / "none.csv")
