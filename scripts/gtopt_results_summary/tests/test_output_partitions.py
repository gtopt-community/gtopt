# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The summary's directory reader is layout-agnostic."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_results_summary import summary
from gtopt_shared.testing.output_partitions import long_table, write_stream

CELLS = {
    (s, p): long_table(
        [(s, p, b, u, float(s * 10 + p + b + u)) for u in (1, 2) for b in (p, p + 10)]
    )
    for s in (1, 2)
    for p in (1, 2, 3)
}


def _rows(out: dict, key: str) -> list[tuple]:
    entry = out["outputs"][key]
    return sorted(tuple(r) for r in entry["data"])


@pytest.mark.parametrize(
    ("fmt", "codec"), [("parquet", None), ("csv", None), ("csv", "gzip")]
)
def test_read_output_dir_same_for_both_layouts(
    tmp_path: Path, fmt: str, codec: str | None
) -> None:
    old = tmp_path / "old"
    new = tmp_path / "new"
    write_stream(
        old, "Bus/balance_dual", CELLS, layout="per_phase", fmt=fmt, codec=codec
    )
    write_stream(
        new, "Bus/balance_dual", CELLS, layout="per_scene", fmt=fmt, codec=codec
    )
    a = summary._read_output_dir(old)  # pylint: disable=protected-access
    b = summary._read_output_dir(new)  # pylint: disable=protected-access
    assert list(a["outputs"]) == ["Bus/balance_dual"] == list(b["outputs"])
    assert (
        a["outputs"]["Bus/balance_dual"]["columns"]
        == b["outputs"]["Bus/balance_dual"]["columns"]
    )
    assert _rows(a, "Bus/balance_dual") == _rows(b, "Bus/balance_dual")


@pytest.mark.parametrize(
    ("parts", "key"),
    [
        (
            ["Bus", "balance_dual.parquet", "scene=1", "part.parquet"],
            "Bus/balance_dual",
        ),
        (["Bus", "balance_dual_s2.csv.zst"], "Bus/balance_dual"),
        (["Bus", "balance_dual_s2_p3.csv"], "Bus/balance_dual"),
        (["solution.json"], None),
    ],
)
def test_output_key(parts: list[str], key: str | None) -> None:
    assert summary._output_key(parts) == key  # pylint: disable=protected-access
