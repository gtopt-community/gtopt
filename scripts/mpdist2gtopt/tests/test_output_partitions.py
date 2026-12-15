# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""mpdist2gtopt.run reads both ``output_partition`` layouts."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream
from mpdist2gtopt.run import _values  # pylint: disable=protected-access


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_values_layouts(tmp_path: Path, layout: str, fmt: str) -> None:
    rows = [(1, 1, 1, 3, 1.5), (1, 1, 1, 7, -2.0)]
    write_stream(
        tmp_path, "Line/flow_sol", {(0, 0): long_table(rows)}, layout=layout, fmt=fmt
    )
    assert _values(tmp_path, "Line", "flow_sol") == {3: 1.5, 7: -2.0}
    assert not _values(tmp_path, "Line", "switch_sol")
