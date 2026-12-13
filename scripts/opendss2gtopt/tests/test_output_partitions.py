# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""opendss2gtopt result readers accept both ``output_partition`` layouts."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream
from opendss2gtopt import atd_study, bench_itdep, bench_tsodso

# capainst per stage, one phase per stage (stage values carry block 0)
_CELLS = {
    (0, 1): [(1, 1, 0, 5, 1.0)],
    (0, 2): [(1, 2, 0, 5, 2.0)],
    (0, 3): [(1, 3, 0, 5, 3.0), (1, 3, 0, 6, 9.0)],
}


def _write(root: Path, stem: str, layout: str, fmt: str) -> None:
    cells = {k: long_table(v) for k, v in _CELLS.items()}
    write_stream(root, stem, cells, layout=layout, fmt=fmt)


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_tsodso_stage_values(tmp_path: Path, layout: str, fmt: str) -> None:
    _write(tmp_path, "Line/capainst_sol", layout, fmt)
    # pylint: disable-next=protected-access
    assert bench_tsodso._stage_values(tmp_path, "Line", 5) == [1.0, 2.0, 3.0]
    # pylint: disable-next=protected-access
    assert bench_tsodso._stage_values(tmp_path, "Battery", 5) == [0.0, 0.0, 0.0]


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_itdep_by_uid(tmp_path: Path, layout: str, fmt: str) -> None:
    _write(tmp_path, "Generator/capainst_sol", layout, fmt)
    # pylint: disable-next=protected-access
    got = bench_itdep._by_uid(tmp_path, "Generator", "capainst_sol")
    assert got == {5: {0: 6.0}, 6: {0: 9.0}}
    # pylint: disable-next=protected-access
    assert not bench_itdep._by_uid(tmp_path, "Demand", "fail_sol")


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_atd_read_long(tmp_path: Path, layout: str, fmt: str) -> None:
    _write(tmp_path, "Line/capainst_sol", layout, fmt)
    got = atd_study.read_long(tmp_path, "Line", "capainst_sol")
    assert sorted(got[5]) == [(0, 1.0), (0, 2.0), (0, 3.0)]
    assert got[6] == [(0, 9.0)]
    assert not atd_study.read_long(tmp_path, "Line", "loss_sol")
