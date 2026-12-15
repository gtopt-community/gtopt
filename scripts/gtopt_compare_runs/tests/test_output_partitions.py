# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_compare_runs discovers streams of both ``output_partition``
layouts (``_s<S>`` CSV shards of per_scene included)."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_compare_runs.reader import Run, simulation_from_data
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_streams_and_grid_layouts(tmp_path: Path, layout: str, fmt: str) -> None:
    cells = {
        (0, 1): long_table([(1, 1, 1, 4, 1.0), (1, 1, 2, 4, 2.0)]),
        (0, 2): long_table([(1, 2, 3, 4, 3.0)]),
    }
    write_stream(tmp_path, "Generator/generation_sol", cells, layout=layout, fmt=fmt)
    write_stream(tmp_path, "Bus/balance_dual", cells, layout=layout, fmt=fmt)
    (tmp_path / "Generator" / "notes.txt").write_text("x", encoding="utf-8")
    assert Run.load(tmp_path).streams() == [
        ("Bus", "balance_dual"),
        ("Generator", "generation_sol"),
    ]
    sim = simulation_from_data(tmp_path)
    assert [s["uid"] for s in sim["stage_array"]] == [1, 2]
    assert len(sim["block_array"]) == 3
