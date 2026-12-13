# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_emission_dual reads storage duals of both ``output_partition``
layouts, every scene and phase."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_emission_dual import read_storage_duals
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_read_storage_duals_partitions(tmp_path: Path, layout: str, fmt: str) -> None:
    cells = {
        (1, 1): long_table([(1, 1, 1, 1, 0.1)]),
        (1, 2): long_table([(1, 2, 2, 1, 0.2)]),
        (2, 1): long_table([(2, 1, 1, 1, 0.3)]),
        (2, 2): long_table([(2, 2, 2, 1, 0.4)]),
    }
    write_stream(tmp_path, "Reservoir/water_value_dual", cells, layout=layout, fmt=fmt)
    df = read_storage_duals(tmp_path)["Reservoir"]
    assert list(df.columns) == ["scenario", "stage", "block", "uid", "value"]
    df = df.sort_values(["scenario", "stage"]).reset_index(drop=True)
    assert df["scenario"].tolist() == [1, 1, 2, 2]
    assert df["value"].tolist() == pytest.approx([0.1, 0.2, 0.3, 0.4])
