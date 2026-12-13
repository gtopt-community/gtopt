# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""GtoptResults (exporters' reader) is layout-agnostic."""

from __future__ import annotations

from pathlib import Path

import numpy as np
import pytest

from gtopt_shared.case_reader import Stage, TimeGrid
from gtopt_shared.results_reader import GtoptResults, find_stream
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream

GRID = TimeGrid(
    scenario_uids=(1, 2),
    probabilities=(0.5, 0.5),
    hydrologies=(None, None),
    stages=(
        Stage(uid=1, first_block=0, count_block=2),
        Stage(uid=2, first_block=2, count_block=2),
    ),
    block_uids=(1, 2, 3, 4),
    durations=(1.0, 1.0, 1.0, 1.0),
)

# One scene per scenario, one phase per stage.
CELLS = {
    (s, p): long_table([(s, p, b, 5, float(10 * s + b)) for b in (2 * p - 1, 2 * p)])
    for s in (1, 2)
    for p in (1, 2)
}


@pytest.mark.parametrize("layout", LAYOUTS)
@pytest.mark.parametrize(
    ("fmt", "codec"), [("parquet", None), ("csv", None), ("csv", "zstd")]
)
def test_block_of_same_for_every_layout(
    tmp_path: Path, layout: str, fmt: str, codec: str | None
) -> None:
    write_stream(
        tmp_path, "Generator/generation_sol", CELLS, layout=layout, fmt=fmt, codec=codec
    )
    res = GtoptResults(tmp_path, GRID)
    got = res.block_of("Generator", "generation_sol", 5)
    want = np.array([[11, 12, 13, 14], [21, 22, 23, 24]], dtype=float)
    np.testing.assert_allclose(got, want)
    assert find_stream(tmp_path / "Generator", "generation_sol")
    assert not find_stream(tmp_path / "Generator", "nothing_sol")
