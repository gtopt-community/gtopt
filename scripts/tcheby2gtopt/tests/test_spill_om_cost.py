# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""tcheby2gtopt writes ``model_options.spill_om_cost`` (default 0.1 USD/hm3)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from tcheby2gtopt.convert import ConvertOptions, convert
from tcheby2gtopt.main import main
from tcheby2gtopt.tcheby_db import read_simulation, read_system
from tcheby2gtopt.timegrid import TimeGrid


@pytest.mark.parametrize("mode", ["block", "point"])
@pytest.mark.parametrize("value", [None, 0.0, 0.5])
def test_convert_model_options(
    caso1emb_dbs: tuple[Path, Path], mode: str, value: float | None
) -> None:
    sys_db, sim_db = caso1emb_dbs
    sim = read_simulation(sim_db)
    sysm = read_system(sys_db, sim.time_zero, name="caso1emb")
    opts = ConvertOptions() if value is None else ConvertOptions(spill_om_cost=value)
    planning = convert(sysm, TimeGrid(mode, sim.stages, nodes=24), sim, opts).planning
    assert planning["system"]["reservoir_array"]
    mo = planning["options"]["model_options"]
    assert mo["spill_om_cost"] == pytest.approx(0.1 if value is None else value)


@pytest.mark.parametrize(
    ("flags", "expected"), [([], 0.1), (["--spill-om-cost", "0"], 0.0)]
)
def test_cli_flag(
    reszone_db: Path, tmp_path: Path, flags: list[str], expected: float
) -> None:
    rc = main(
        [
            "convert",
            str(reszone_db),
            "--name",
            "rz",
            "--out-dir",
            str(tmp_path),
            "--hours",
            "24",
            *flags,
        ]
    )
    assert rc == 0
    for mode in ("block", "point"):
        plan = json.loads((tmp_path / f"rz_{mode}.json").read_text())
        mo = plan["options"]["model_options"]
        assert mo["spill_om_cost"] == pytest.approx(expected)
