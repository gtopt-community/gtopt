# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for opendss2gtopt.reduce (series reduction)."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from opendss2gtopt import main as main_mod
from opendss2gtopt.dss_parser import DssParser
from opendss2gtopt.feeders import synthetic_feeder_dss
from opendss2gtopt.network import (
    NetBranch,
    NetBus,
    NetInjection,
    Network,
    build_network,
)
from opendss2gtopt.reduce import reduce_series

DATA = Path(__file__).parent / "data"


def _chain() -> Network:
    net = Network(name="c", source_bus="s", source_pu=1.0, source_kv=12.47)
    for b in ("s", "m1", "m2", "e", "t"):
        net.buses[b] = NetBus(name=b, kv=12.47)
    net.branches = [
        NetBranch("l1", "line", "s", "m1", 12.47, 0.1, 0.2, 3, 5.0, length_m=100),
        NetBranch("l2", "line", "m2", "m1", 12.47, 0.2, 0.3, 3, 4.0, length_m=50),
        NetBranch("l3", "line", "m2", "e", 12.47, 0.3, 0.1, 3, None, charging_mvar=0.1),
        NetBranch("x1", "transformer", "e", "t", 4.16, 0.01, 0.05, 3, 2.0),
    ]
    net.loads = [NetInjection("d", "load", "e", 1.0, 0.3)]
    return net


def test_chain_merges_to_one_section() -> None:
    net = _chain()
    assert reduce_series(net) == 2
    assert set(net.buses) == {"s", "e", "t"}
    lines = [b for b in net.branches if b.kind == "line"]
    assert len(lines) == 1
    ln = lines[0]
    assert {ln.bus_a, ln.bus_b} == {"s", "e"}
    assert ln.r == pytest.approx(0.6) and ln.x == pytest.approx(0.6)
    assert ln.rating_mva == pytest.approx(4.0)
    assert ln.length_m == pytest.approx(150.0)
    assert ln.charging_mvar == pytest.approx(0.1)
    assert sorted(ln.members) == ["l1", "l2", "l3"]
    # the transformer stays
    assert any(b.kind == "transformer" for b in net.branches)


def test_attached_buses_stay() -> None:
    net = _chain()
    net.loads.append(NetInjection("d2", "load", "m1", 0.1, 0.0))
    assert reduce_series(net) == 1
    assert "m1" in net.buses and "m2" not in net.buses


def test_synthetic_feeder_and_cli(tmp_path: Path) -> None:
    net = build_network(DssParser().parse_text(synthetic_feeder_dss(200, seed=3)))
    n0 = len(net.buses)
    removed = reduce_series(net)
    assert removed > 0 and len(net.buses) == n0 - removed
    assert len(net.branches) == len(net.buses) - 1  # still a tree
    out = tmp_path / "r"
    with pytest.raises(SystemExit) as exc:
        main_mod.main(
            [str(DATA / "tiny_feeder.dss"), "-o", str(out), "--reduce-series"]
        )
    assert exc.value.code in (0, None)
    assert json.loads((out / "tiny.json").read_text())["system"]["bus_array"]
