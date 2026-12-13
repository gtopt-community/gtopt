# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""ose2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from ose2gtopt.builder import BuildOptions
from ose2gtopt.main import main


def test_options_default() -> None:
    assert BuildOptions().spill_om_cost == pytest.approx(0.1)


@pytest.mark.parametrize(
    ("flags", "expected"), [([], 0.1), (["--spill-om-cost", "0"], 0.0)]
)
def test_generated_json(
    tmp_path: Path, flat_dir: Path, flags: list[str], expected: float
) -> None:
    out = tmp_path / "mini"
    rc = main(
        [
            "convert",
            str(flat_dir),
            "-o",
            str(out),
            "--last-stage",
            "2007-02",
            "--simulations",
            "1",
            "--method",
            "monolithic",
            *flags,
        ]
    )
    assert rc == 0
    plan = json.loads((out / "mini.json").read_text())
    assert plan["system"].get("reservoir_array")
    assert plan["options"]["model_options"]["spill_om_cost"] == pytest.approx(expected)
