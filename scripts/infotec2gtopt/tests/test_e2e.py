# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic fixture -> gtopt JSON -> gtopt solve -> operating points -> AC.

Needs a gtopt binary that knows the AC bus fields (``shunt_q``; set
``GTOPT_BIN``) and pandapower for the AC step.
"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path

import pandas as pd
import pytest

from gtopt_shared.gtopt_binary import find_gtopt_binary
from infotec2gtopt import _oppoint as op
from infotec2gtopt._network import build_network
from infotec2gtopt._writer import write_all
from infotec2gtopt.tests.synthetic import raw_fixture


def _case(net_dir: Path, case_dir: Path) -> Path:
    case = json.loads((net_dir / "network.json").read_text(encoding="utf-8"))
    case["simulation"]["block_array"] = [
        {"uid": i + 1, "duration": 1} for i in range(4)
    ]
    case["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": 2},
        {"uid": 2, "first_block": 2, "count_block": 2},
    ]
    case["options"]["output_format"] = "csv"
    costs = {"PLANTA U1": 30.0, "CENTRO U1": 10.0, "PFV SUR": 0.0}
    for g in case["system"]["generator_array"]:
        g["gcost"] = costs.get(g["name"], 0.0)
    case["system"]["demand_array"] = [
        {
            "uid": 1,
            "name": "d_centro",
            "bus": "CENTRO 66",
            "lmax": [[80, 100], [120, 90]],
        },
        {"uid": 2, "name": "d_sur", "bus": "SUR 66", "lmax": [[40, 50], [60, 30]]},
    ]
    case_dir.mkdir(parents=True)
    path = case_dir / "case.json"
    path.write_text(json.dumps(case), encoding="utf-8")
    return path


@pytest.mark.integration
def test_synthetic_network_solves_and_runs_ac(tmp_path: Path) -> None:
    binary = os.environ.get("GTOPT_BIN") or find_gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    net = build_network(raw_fixture())
    net_dir = tmp_path / "net"
    names = [b.name for b in net.buses], [u.name for u in net.units]
    write_all(net, net_dir, match=names)
    case = _case(net_dir, tmp_path / "case")
    solver = os.environ.get("GTOPT_SOLVER", "")
    cmd = [binary, case.name, "--output-directory", "output"]
    if solver:
        cmd += ["--solver", solver]
    proc = subprocess.run(
        cmd, cwd=case.parent, capture_output=True, text=True, check=False
    )
    if proc.returncode and "Could not find member" in proc.stderr:
        pytest.skip("gtopt binary predates the AC bus fields (shunt_q)")
    assert proc.returncode == 0, proc.stderr[-2000:]
    rep = op.build(
        net_dir, case, case.parent / "output", tmp_path / "op", op.OpOptions()
    )
    assert not rep["unmatched_generators"] and not rep["unmatched_demand_buses"]
    inj = pd.read_parquet(tmp_path / "op" / "injections.parquet")
    assert set(inj.block) == {1, 2, 3, 4}
    # the DC dispatch balances its own losses
    tot = inj.groupby("block").p.sum()
    dc = pd.read_parquet(tmp_path / "op" / "blocks.parquet").set_index("block").dc_loss
    assert (tot - dc).abs().max() < 1e-4
    pytest.importorskip("pandapower")
    from infotec2gtopt._acflow import run  # noqa: PLC0415

    summ = run(tmp_path / "op", net_dir)
    assert summ["converged"] == 4
    assert 0.9 < summ["vmin"] and summ["vmax"] < 1.1
