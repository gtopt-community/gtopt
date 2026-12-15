# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_daily result readers work on every output layout."""

from __future__ import annotations

from pathlib import Path

import pyarrow.parquet as pq
import pytest

from gtopt_daily import compare
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream


def _write(root: Path, layout: str, fmt: str) -> None:
    efin = {
        (s, p): long_table([(s, p, 0, 7, float(100 * s + p))])
        for s in (1, 2)
        for p in (1, 2)
    }
    alpha = {
        (s, p): long_table([(s, p, 0, 0, float(1000 * s + p))])
        for s in (1, 2)
        for p in (1, 2)
    }
    write_stream(root, "Reservoir/efin_sol", efin, layout=layout, fmt=fmt)
    write_stream(root, "FutureCost/alpha_sol", alpha, layout=layout, fmt=fmt)


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize("fmt", ["parquet", "csv"])
def test_end_volumes_and_alpha(tmp_path: Path, layout: str, fmt: str) -> None:
    _write(tmp_path, layout, fmt)
    vols = compare.end_volumes(tmp_path, last_stage=2).sort_values("scene")
    assert vols["scene"].tolist() == [1, 2]
    assert vols["value"].tolist() == pytest.approx([102.0, 202.0])
    alpha = compare.alpha_at(tmp_path, 2)
    assert alpha is not None
    assert alpha.sort_values("scene")["value"].tolist() == pytest.approx(
        [1002.0, 2002.0]
    )


def test_flat_file_falls_back_to_scenario(tmp_path: Path) -> None:
    (tmp_path / "Reservoir").mkdir()
    pq.write_table(
        long_table([(3, 2, 0, 7, 5.0)]), tmp_path / "Reservoir" / "efin_sol.parquet"
    )
    vols = compare.end_volumes(tmp_path, last_stage=2)
    assert vols["scene"].tolist() == [3]
    assert compare.alpha_at(tmp_path, 1) is None
    (tmp_path / "FutureCost").mkdir()
    pq.write_table(
        long_table([(3, 1, 0, 0, 9.0)]), tmp_path / "FutureCost" / "alpha_sol.parquet"
    )
    alpha = compare.alpha_at(tmp_path, 1)
    assert alpha is not None and alpha["value"].tolist() == [9.0]
