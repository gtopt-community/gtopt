# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gridrecon2gtopt.validate reads both ``output_partition`` layouts."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gridrecon2gtopt.validate import energy_summary
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream


def _planning() -> dict[str, Any]:
    return {
        "simulation": {
            "block_array": [{"uid": 1, "duration": 2.0}, {"uid": 2, "duration": 3.0}]
        },
        "system": {
            "generator_array": [{"uid": 1, "name": "c1_solar"}],
            "bus_array": [{"uid": 1, "name": "sub1"}],
        },
    }


@pytest.mark.parametrize("fmt", ["csv", "parquet"])
@pytest.mark.parametrize("layout", LAYOUTS)
def test_energy_summary_layouts(tmp_path: Path, layout: str, fmt: str) -> None:
    streams = {
        "Demand/load_sol": [(1, 1, 1, 1, 10.0), (1, 1, 2, 1, 20.0)],
        "Demand/fail_sol": [(1, 1, 2, 1, 1.0)],
        "Generator/generation_sol": [(1, 1, 1, 1, 11.0), (1, 1, 2, 1, 19.5)],
        "Line/loss_sol": [(1, 1, 1, 1, 0.5)],
        "Bus/vac_sol": [(1, 1, 1, 1, 0.98), (1, 1, 2, 1, 1.02)],
        "Bus/balance_dual": [(1, 1, 1, 1, 40.0), (1, 1, 2, 1, 50.0)],
    }
    for stem, rows in streams.items():
        write_stream(tmp_path, stem, {(0, 0): long_table(rows)}, layout=layout, fmt=fmt)
    out = energy_summary(_planning(), tmp_path, ["sub1"])
    assert out["served_mwh"] == pytest.approx(10 * 2 + 20 * 3)
    assert out["curtailed_mwh"] == pytest.approx(3.0)
    assert out["generation_mwh_by_technology"] == {"solar": pytest.approx(80.5)}
    assert out["loss_lp_mwh"] == pytest.approx(1.0)
    assert out["loss_ac_mwh"] is None
    assert out["peak_block"] == 2
    assert out["v_ac_min"] == pytest.approx(0.98)
    assert out["mean_price_by_substation"]["sub1"] == pytest.approx(46.0)
