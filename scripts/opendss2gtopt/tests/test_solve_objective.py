"""A one-load feeder solves to the hand-computed import cost.

Feeder: the source bus, one 3-phase line, a 1000 kW load, no DER.  The
whole load is imported at ``import_cost`` = 50 $/MWh for the single
one-hour snapshot block, so the objective is 50 x 1 MW x 1 h = 50.
Losses are switched off so the hand value is exact.  Skips without a
gtopt binary (``GTOPT_BIN``).
"""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from opendss2gtopt.convert import build_planning
from opendss2gtopt.dss_parser import parse_dss
from opendss2gtopt.network import build_network

_DSS = """\
Clear
New Circuit.one basekv=12.47 pu=1.0 phases=3 bus1=src
New Line.l1 bus1=src bus2=b1 phases=3 r1=0.1 x1=0.3 units=km length=1
New Load.d1 bus1=b1 phases=3 kV=12.47 kW=1000 pf=1.0
Set VoltageBases=[12.47]
CalcVoltageBases
Solve
"""


@pytest.mark.integration
@pytest.mark.parametrize("import_cost", [50.0, 80.0])
def test_one_load_feeder_objective(tmp_path: Path, import_cost: float) -> None:
    gtopt = gtopt_binary()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    dss = tmp_path / "one.dss"
    dss.write_text(_DSS, encoding="utf-8")
    planning = build_planning(build_network(parse_dss(dss)), import_cost=import_cost)
    demands = planning["system"]["demand_array"]
    assert len(demands) == 1
    assert len(planning["simulation"]["block_array"]) == 1
    case_json = tmp_path / "one.json"
    case_json.write_text(json.dumps(planning), encoding="utf-8")
    cost = solve_cost(
        gtopt,
        case_json,
        tmp_path / "out",
        sets=("model_options.line_losses_mode=none",),
    )
    assert cost == pytest.approx(import_cost * 1.0, rel=1e-6)
