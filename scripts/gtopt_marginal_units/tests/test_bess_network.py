# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the BESS screen network context and bus matching."""

from __future__ import annotations

import numpy as np
import pandas as pd
import pytest

from gtopt_marginal_units import _bess_network as bn
from gtopt_marginal_units.tests.bess_fixtures import bus_prices, planning, write_output


def test_battery_capacity_by_bus_with_overlay():
    plan = planning(1)
    extra = [
        {"name": "new", "bus": "Alfa220", "pmax_discharge": 50.0, "emax": 200.0},
        {"name": "lost", "bus": "Nowhere"},
    ]
    cap = bn.battery_capacity_by_bus(plan, extra).set_index("uid")
    assert cap.loc[2, "bess_mw"] == pytest.approx(30.0)
    assert cap.loc[3, "bess_mwh"] == pytest.approx(10.0)
    assert cap.loc[1, "bess_mw"] == pytest.approx(50.0)
    empty = bn.battery_capacity_by_bus({"system": {}})
    assert empty.empty and list(empty.columns) == [
        "uid",
        "bess_mw",
        "bess_mwh",
        "n_bess",
    ]


def test_network_context_binding_and_saturation(tmp_path):
    plan = planning(1)
    out = write_output(tmp_path / "o", plan, bus_prices(1))
    ctx = bn.network_context(plan, out).set_index("uid")
    # line 1 at its 100 MW limit every other hour, line 2 at 50 MW always
    assert ctx.loc[1, "max_line_binding_share"] == pytest.approx(0.5)
    assert ctx.loc[2, "max_line_binding_share"] == pytest.approx(1.0)
    assert ctx.loc[2, "neighbours"] == 2
    assert ctx.loc[1, "bess_mw_nearby"] == pytest.approx(30.0)  # BAT_A one hop away
    assert ctx.loc[2, "bess_mw_at_bus"] == pytest.approx(30.0)
    assert np.isnan(ctx.loc[4, "max_line_binding_share"])  # no lines


def test_network_context_without_flows(tmp_path):
    plan = planning(1)
    ctx = bn.network_context(plan, None)
    assert ctx["max_line_binding_share"].isna().all()
    out = write_output(tmp_path / "nf", plan, bus_prices(1), flows=False)
    assert bn.network_context(plan, out)["max_line_binding_share"].isna().all()


def test_binding_share_wide_flowp_and_unknown_lines(tmp_path):
    plan = planning(1)
    (tmp_path / "Line").mkdir()
    pd.DataFrame(
        {"block": [1, 2], "uid:1": [100.0, 0.0], "uid:9": [1.0, 1.0]}
    ).to_parquet(tmp_path / "Line" / "flowp_sol.parquet")
    lines = pd.DataFrame(
        {"line": [1, 9], "a": [1, 1], "b": [2, 2], "tmax": [100.0, None]}
    )
    assert bn._binding_share(plan, tmp_path, lines, 0.98) == {1: pytest.approx(0.5)}
    only_unknown = lines.iloc[1:]
    assert bn._binding_share(plan, tmp_path, only_unknown, 0.98) == {}


@pytest.mark.parametrize(
    ("name", "key"),
    [
        ("PAzucar220", "pazucar"),
        ("P.AZUCAR______220", "pazucar"),
        ("NvaMaitencillo500", "nmaitencillo"),
        ("N.MAITENCILLO_500", "nmaitencillo"),
        ("Atacama220_BP1", "atacama"),
        ("Pichirropulli220AuxS", "pichirropulli"),
        ("Tuniche154_I", "tuniche"),
        ("Charrúa220", "charrua"),
        ("LO_AGUIRRE____500", "loaguirre"),
    ],
)
def test_substation_key(name, key):
    assert bn.substation_key(name) == key


def test_match_buses_rules():
    src = pd.DataFrame(
        {
            "bus": [
                "P.AZUCAR______220",
                "P.AZUCAR______110",
                "ANCOA_________500",
                "MAITENCILLO___220",
                "CHARRUA_______154",
            ],
            "kv": [220.0, 110.0, 500.0, 220.0, 154.0],
        }
    )
    tgt = pd.DataFrame(
        {
            "bus": [
                "PAzucar220",
                "Ancoa220",
                "Maitencilo220",
                "Charrua066",
                "Zzz220",
                "Foo",
            ],
            "name": [
                "PAzucar220",
                "Ancoa220",
                "Maitencilo220",
                "Charrua066",
                "Zzz220",
                "Foo",
            ],
            "kv": [220.0, 220.0, 220.0, np.nan, 220.0, np.nan],
        }
    )
    mp = bn.match_buses(src, tgt).set_index("target_bus")
    assert mp.loc["PAzucar220", "source_bus"] == "P.AZUCAR______220"
    assert mp.loc["PAzucar220", "method"] == "exact"
    assert mp.loc["Ancoa220", "method"] == "key_only"
    assert mp.loc["Maitencilo220", "method"] == "fuzzy"
    assert mp.loc["Charrua066", "method"] == "key_only"  # kV unknown
    assert mp.loc["Zzz220", "method"] == "none"
    assert mp.loc["Foo", "source_bus"] is None


def test_ref_uid_and_num():
    assert bn._ref_uid(True, {}) is None
    assert bn._ref_uid(3.5, {}) is None
    assert bn._num("x") is None and bn._num(2) == 2.0
