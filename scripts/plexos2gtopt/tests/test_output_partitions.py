# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""compare_with_plexos reads gtopt results of both ``output_partition``
layouts (``_read_out_table``)."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream
from plexos2gtopt import compare_with_plexos as cwp


@pytest.mark.parametrize("layout", LAYOUTS)
def test_read_out_table_layouts(tmp_path: Path, layout: str) -> None:
    cells = {
        (0, 1): long_table([(1, 1, 1, 4, 10.0)]),
        (0, 2): long_table([(1, 2, 2, 4, 20.0), (1, 2, 2, 5, 5.0)]),
    }
    write_stream(tmp_path, "Generator/generation_sol", cells, layout=layout)
    path = tmp_path / "Generator" / "generation_sol.parquet"
    # pylint: disable-next=protected-access
    full = cwp._read_out_table(path).to_pandas()
    assert {"scene", "phase", "scenario", "stage", "block", "uid", "value"} <= set(
        full.columns
    )
    assert sorted(full["phase"].tolist()) == [1, 2, 2]
    # pylint: disable-next=protected-access
    part = cwp._read_out_table(path, columns=["block", "value"]).to_pandas()
    assert list(part.columns) == ["block", "value"]
    assert part["value"].sum() == pytest.approx(35.0)
    with pytest.raises(FileNotFoundError):
        # pylint: disable-next=protected-access
        cwp._read_out_table(tmp_path / "Generator" / "srmc_sol.parquet")
