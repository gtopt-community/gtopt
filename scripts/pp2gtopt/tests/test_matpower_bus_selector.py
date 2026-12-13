# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``load@bus:<n>`` addresses MATPOWER bus *n* of a ``.m`` network.

Regression: ``from_mpc`` networks carry no bus names, so ``<n>`` fell
back to the pandapower index, which is the MATPOWER number - 1 there:
``load@bus:3`` landed on MATPOWER bus 4, and a number with no matching
index was silently dropped.
"""

from __future__ import annotations

import json
import logging
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

pytest.importorskip("pandapower")
pytest.importorskip("matpowercaseframes")

# pylint: disable=wrong-import-position
from pp2gtopt.convert import load_network
from pp2gtopt.main import main
from pp2gtopt.profiles import (
    MPC_BUS_COLUMN,
    ProfileError,
    ProfileSpec,
    _bus_lookup,
    resolve_profiles,
)

# Buses 1, 3, 4, 7: pandapower indices 0, 2, 3, 6.  Index 3 is bus 4
# and index 6 is bus 7, so an index lookup of "3" / "6" finds a bus.
_CASE_M = """function mpc = sparse4
mpc.version = '2';
mpc.baseMVA = 100;
mpc.bus = [
\t1\t3\t0\t0\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
\t3\t1\t50\t5\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
\t4\t1\t60\t6\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
\t7\t1\t80\t8\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
];
mpc.gen = [
\t1\t100\t0\t300\t-300\t1\t100\t1\t400\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0\t0;
];
mpc.branch = [
\t1\t3\t0.01\t0.1\t0\t250\t250\t250\t0\t0\t1\t-360\t360;
\t3\t4\t0.01\t0.1\t0\t250\t250\t250\t0\t0\t1\t-360\t360;
\t4\t7\t0.01\t0.1\t0\t250\t250\t250\t0\t0\t1\t-360\t360;
\t7\t1\t0.01\t0.1\t0\t250\t250\t250\t0\t0\t1\t-360\t360;
];
mpc.gencost = [
\t2\t0\t0\t2\t20\t0;
];
"""


@pytest.fixture(name="case_m")
def fixture_case_m(tmp_path: Path) -> Path:
    path = tmp_path / "sparse4.m"
    path.write_text(_CASE_M, encoding="utf-8")
    return path


def _load_bus_number(net, idx: int) -> int:
    return int(net.bus.loc[int(net.load.loc[idx, "bus"]), MPC_BUS_COLUMN])


def test_loader_keeps_matpower_numbers(case_m: Path) -> None:
    net = load_network(case_m)
    assert net.bus.index.tolist() == [0, 2, 3, 6]
    assert net.bus[MPC_BUS_COLUMN].tolist() == [1, 3, 4, 7]
    lookup, key = _bus_lookup(net)
    assert key == "mpc_bus"
    assert lookup == {"1": 0, "3": 2, "4": 3, "7": 6}


def test_load_at_bus_is_the_matpower_number(case_m: Path) -> None:
    net = load_network(case_m)
    wide = pd.DataFrame({"load@bus:3": [10.0, 20.0], "load@bus:7": [1.0, 2.0]})
    res = resolve_profiles(net, wide, ProfileSpec())
    hit = {_load_bus_number(net, idx): mw.tolist() for idx, mw in res.load_mw.items()}
    assert hit == {3: [10.0, 20.0], 7: [1.0, 2.0]}  # not buses 4 / none


def test_index_form_stays_explicit(case_m: Path) -> None:
    net = load_network(case_m)
    res = resolve_profiles(
        net, pd.DataFrame({"load@bus_index:3": [5.0]}), ProfileSpec()
    )
    assert [_load_bus_number(net, idx) for idx in res.load_mw] == [4]


def test_unknown_bus_number_raises(case_m: Path) -> None:
    net = load_network(case_m)
    # bus 6 does not exist (pandapower index 6 is MATPOWER bus 7)
    wide = pd.DataFrame({"load@bus:3": [10.0], "load@bus:6": [1.0]})
    with pytest.raises(ProfileError, match=r"load@bus:6"):
        resolve_profiles(net, wide, ProfileSpec())
    res = resolve_profiles(net, wide, ProfileSpec(), allow_unmatched=True)
    assert res.unmatched_columns == ["load@bus:6"]


def test_names_still_match_when_numbers_win(case_m: Path) -> None:
    net = load_network(case_m)
    net.bus["name"] = ["slack", "B3", "3", "B7"]  # "3" clashes with bus 3
    lookup, key = _bus_lookup(net)
    assert key == "mpc_bus"
    assert lookup["B7"] == 6
    assert lookup["3"] == 2  # the MATPOWER number wins over the name


def test_unnamed_non_matpower_net_warns_index(caplog) -> None:
    import pandapower as pp  # noqa: PLC0415  pylint: disable=import-outside-toplevel

    net = pp.create_empty_network()
    for _ in range(3):
        pp.create_bus(net, vn_kv=110.0)
    pp.create_load(net, 2, p_mw=10.0)
    assert _bus_lookup(net)[1] == "index"
    with caplog.at_level(logging.WARNING):
        res = resolve_profiles(
            net,
            pd.DataFrame({"load@bus:2": [4.0], "load@bus:x": [1.0]}),
            ProfileSpec(),
            allow_unmatched=True,
        )
    assert list(res.load_mw) == [0]
    assert caplog.text.count("pandapower bus INDEX") == 1


def test_cli_matpower_profile_lands_on_bus_number(case_m: Path, tmp_path: Path) -> None:
    prof = tmp_path / "prof.csv"
    pd.DataFrame(
        {"hour": [0, 1], "load@bus:3": [11.0, 22.0], "load@bus:4": [33.0, 44.0]}
    ).to_csv(prof, index=False)
    out = tmp_path / "out" / "c.json"
    argv = ["--matpower", str(case_m), "--profiles", str(prof), "-o", str(out)]
    assert main([*argv, "--no-check"]) == 0
    data = json.loads(out.read_text(encoding="utf-8"))
    bus_of = {d["uid"]: d["bus"] for d in data["system"]["demand_array"]}
    lmax = pd.read_parquet(next(out.parent.rglob("Demand/lmax.parquet")))
    by_bus = {
        bus_of[int(uid)]: grp.sort_values("block")["value"].to_numpy()
        for uid, grp in lmax.groupby("uid")
    }
    np.testing.assert_allclose(by_bus[3], [11.0, 22.0])
    np.testing.assert_allclose(by_bus[4], [33.0, 44.0])
    bad = tmp_path / "bad.csv"
    pd.DataFrame({"hour": [0], "load@bus:5": [1.0]}).to_csv(bad, index=False)
    argv = ["--matpower", str(case_m), "--profiles", str(bad), "-o", str(out)]
    assert main([*argv, "--no-check"]) != 0
