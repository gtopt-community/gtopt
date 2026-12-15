# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of hydro-reduce / hydro-recover on small synthetic networks."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_reduce_network._hydro_recover import recover_hydro, save_recovery
from gtopt_reduce_network._hydro_reduce import (
    HydroReduceConfig,
    describe,
    load_mapping,
    reduce_hydro,
    save_mapping,
)
from gtopt_reduce_network.tests.hydro_cases import (
    chain_system,
    gen,
    junctions,
    planning,
    turbine,
    waterway,
)


def _by_name(plan: dict[str, Any], array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in plan["system"].get(array, [])}


def _full(**kw: Any) -> HydroReduceConfig:
    return HydroReduceConfig(pass_through=True, ror_series=True, **kw)


def test_full_chain_coupled() -> None:
    plan = planning(**chain_system())
    res = reduce_hydro(plan, _full())
    red = res.planning
    # J4 stays: its drain costs 0.5 and a turbine cannot carry a cost.
    assert sorted(_by_name(red, "junction_array")) == ["J4", "R"]
    assert sorted(_by_name(red, "turbine_array")) == ["T0"]
    t0 = _by_name(red, "turbine_array")["T0"]
    assert t0["junction_b"] == "J4"
    assert t0["capacity"] == 50.0  # min(60, 50) of T0 / T1
    assert "fcost" not in t0
    assert sorted(_by_name(red, "generator_array")) == ["T0", "T1", "T2"]
    ucs = red["system"]["user_constraint_array"]
    assert [u["name"] for u in ucs] == ["hydro_series:J2", "hydro_series:J3"]
    assert (
        "generator('T1').generation - 0.75 * generator('T0').generation = 0"
        == (ucs[0]["expression"])
    )
    assert "0.25 * generator('T0')" in ucs[1]["expression"]
    assert res.summary()["exact_actions"] == {"pass_through": 1, "ror_series": 2}
    assert not res.model_changes
    assert plan["system"]["junction_array"][1]["name"] == "J1"  # input intact
    assert len(describe(res.actions)) == 3
    # a free drain folds: T0 becomes the outflow of the system
    plan["system"]["junction_array"][-1].pop("drain_cost")
    res = reduce_hydro(plan, _full())
    assert sorted(_by_name(res.planning, "junction_array")) == ["R"]
    assert "junction_b" not in _by_name(res.planning, "turbine_array")["T0"]


def test_turbine_with_fcost_is_not_a_drain_keeper() -> None:
    plan = planning(**chain_system())
    plan["system"]["turbine_array"][2]["capacity"] = "cap_sched"
    res = reduce_hydro(plan, _full())
    # T2 has a scheduled capacity: J3 stays, J4's drain cannot fold into T2
    # because a turbine cannot carry the drain cost.
    names = sorted(_by_name(res.planning, "junction_array"))
    assert names == ["J3", "J4", "R"]
    assert {s["reason"] for s in res.skipped} == {"scheduled capacity"}


def test_merged_mode_single_bus() -> None:
    plan = planning(**chain_system(two_buses=False, pass_through=False))
    res = reduce_hydro(plan, _full(ror_mode="merged"))
    red = res.planning
    gens = _by_name(red, "generator_array")
    assert sorted(gens) == ["T0"]
    t0 = _by_name(red, "turbine_array")["T0"]
    assert t0["production_factor"] == pytest.approx(4.0)  # 2 + 1.5 + 0.5
    # q <= min(100/2, 70/1.5, 40/0.5) = 46.67 -> pmax = 4 * 46.67
    assert gens["T0"]["pmax"] == pytest.approx(4.0 * 70.0 / 1.5)
    assert gens["T0"]["gcost"] == 0.0


def test_merged_mode_skips_two_buses_and_extra_fields() -> None:
    plan = planning(**chain_system(pass_through=False))
    res = reduce_hydro(plan, _full(ror_mode="merged"))
    assert {s["reason"] for s in res.skipped} == {
        "generators on different buses (merged mode)"
    }
    plan = planning(**chain_system(two_buses=False, pass_through=False))
    plan["system"]["generator_array"][1]["emission_factor"] = 1.0
    res = reduce_hydro(plan, _full(ror_mode="merged"))
    assert any("generator fields" in s["reason"] for s in res.skipped)
    plan = planning(**chain_system(two_buses=False, pass_through=False))
    plan["system"]["generator_array"][1]["pmax"] = "pmax"
    res = reduce_hydro(plan, _full(ror_mode="merged"))
    assert any("scheduled generator pmax" in s["reason"] for s in res.skipped)
    plan = planning(**chain_system(two_buses=False, pass_through=False))
    plan["options"]["model_options"]["use_single_bus"] = True
    plan["system"]["generator_array"][1]["bus"] = "elsewhere"
    plan["system"]["generator_array"][0]["pmin"] = 10.0
    res = reduce_hydro(plan, _full(ror_mode="merged"))
    assert res.summary()["exact_actions"]["ror_series"] == 2
    assert _by_name(res.planning, "generator_array")["T0"]["pmin"] == pytest.approx(
        10.0 / 2.0 * 4.0
    )


@pytest.mark.parametrize(
    ("mutate", "reason"),
    [
        (lambda s: s["turbine_array"][1].update(drain=True), "drain turbine"),
        (
            lambda s: s["turbine_array"][1].update(production_factor="pf"),
            "scheduled production factor",
        ),
        (
            lambda s: s["turbine_array"][1].update(main_reservoir="R"),
            "head-dependent production factor",
        ),
        (lambda s: s["turbine_array"][1].update(travel_time=1.0), "travel time"),
        (
            lambda s: s["turbine_array"][1].update(regulation_volume=1.0),
            "regulation pond",
        ),
        (
            lambda s: s.setdefault("user_constraint_array", []).append(
                {"uid": 1, "name": "u", "expression": "turbine('T1').flow <= 3"}
            ),
            "user constraint",
        ),
        (
            lambda s: s.setdefault("user_constraint_array", []).append(
                {"uid": 1, "name": "u", "expression": 'generator("T1").generation <= 3'}
            ),
            "user constraint on the downstream generator",
        ),
        (
            lambda s: s.setdefault("reservoir_production_factor_array", []).append(
                {"uid": 1, "name": "rpf", "turbine": "T1", "reservoir": "R"}
            ),
            "head-dependent production factor",
        ),
        (
            lambda s: s["turbine_array"][1].update(generator="nope"),
            "generator by uid / missing",
        ),
    ],
)
def test_ror_series_blockers(mutate: Any, reason: str) -> None:
    plan = planning(**chain_system(pass_through=False))
    mutate(plan["system"])
    res = reduce_hydro(plan, HydroReduceConfig(ror_series=True))
    junctions_left = sorted(_by_name(res.planning, "junction_array"))
    assert "J2" in junctions_left
    assert any(s["reason"] == reason for s in res.skipped), res.skipped


def test_ror_series_protected_and_uc_junction() -> None:
    plan = planning(**chain_system(pass_through=False))
    res = reduce_hydro(
        plan, HydroReduceConfig(ror_series=True, protect=frozenset({"J2", "3"}))
    )
    assert sorted(_by_name(res.planning, "junction_array")) == ["J2", "J3", "J4", "R"]
    plan["system"]["user_constraint_array"] = [
        {"uid": 1, "name": "u", "expression": "junction('J2').drain <= 1"}
    ]
    res = reduce_hydro(plan, HydroReduceConfig(ror_series=True))
    assert "J2" in _by_name(res.planning, "junction_array")


@pytest.mark.parametrize(
    ("ww_extra", "left"),
    [
        ({"fmin": 1.0}, True),
        ({"lossfactor": 0.1}, True),
        ({"fcost": "sched"}, True),
        ({"travel_time": 2.0}, True),
        ({"fmin_fcost": 1.0}, True),
        ({"fmax": 30.0, "fcost": 0.2}, False),
    ],
)
def test_pass_through_waterway_conditions(ww_extra: dict[str, Any], left: bool) -> None:
    plan = planning(
        junction_array=junctions("A", "B", "C"),
        waterway_array=[
            waterway(1, "AB", "A", "B", fmax=40.0, fcost=1.0),
            waterway(2, "BC", "B", "C", **ww_extra),
        ],
    )
    res = reduce_hydro(plan, HydroReduceConfig(pass_through=True))
    names = _by_name(res.planning, "waterway_array")
    if left:
        # BC is not plain; AB is the keeper candidate the other way round but
        # it is not plain either (fcost is fine, fmax fine) -> AB folds into
        # BC only when BC can keep: lossy / travel keepers refuse.
        assert "B" in _by_name(res.planning, "junction_array") or "AB" not in names
    else:
        assert sorted(names) == ["AB"]
        assert names["AB"]["junction_b"] == "C"
        assert names["AB"]["fmax"] == 30.0
        assert names["AB"]["fcost"] == pytest.approx(1.2)


def test_pass_through_waterway_into_turbine() -> None:
    plan = planning(
        junction_array=junctions("A", "B", "C"),
        waterway_array=[waterway(1, "AB", "A", "B", fmax=40.0)],
        turbine_array=[turbine(1, "T", "B", "C", capacity=50.0)],
        generator_array=[gen(1, "T")],
    )
    res = reduce_hydro(plan, HydroReduceConfig(pass_through=True))
    tur = _by_name(res.planning, "turbine_array")["T"]
    assert tur["junction_a"] == "A" and tur["capacity"] == 40.0
    act = res.actions[0]
    assert act["removed"] == {
        "class": "Waterway",
        "name": "AB",
        "uid": 1,
        "column": "flow",
    }
    assert act["kept"]["class"] == "Turbine"


def test_pass_through_cost_not_moved_to_turbine() -> None:
    plan = planning(
        junction_array=junctions("A", "B", "C"),
        waterway_array=[waterway(1, "AB", "A", "B", fcost=1.0)],
        turbine_array=[turbine(1, "T", "B", "C")],
        generator_array=[gen(1, "T")],
    )
    res = reduce_hydro(plan, HydroReduceConfig(pass_through=True))
    assert not res.actions


def test_pass_through_drain_keeper_scheduled() -> None:
    plan = planning(
        junction_array=junctions("A", "B", drains=("B",)),
        waterway_array=[waterway(1, "AB", "A", "B", fmax="sched")],
    )
    plan["system"]["junction_array"][1]["drain_capacity"] = 5.0
    res = reduce_hydro(plan, HydroReduceConfig(pass_through=True))
    assert not res.actions  # scheduled bound cannot absorb the capacity
    plan["system"]["junction_array"][1]["drain_capacity"] = "sched"
    res = reduce_hydro(plan, HydroReduceConfig(pass_through=True))
    assert not res.actions
    plan["system"]["waterway_array"][0]["fmax"] = 9.0
    plan["system"]["junction_array"][1]["drain_capacity"] = 5.0
    res = reduce_hydro(plan, HydroReduceConfig(pass_through=True))
    ww = _by_name(res.planning, "waterway_array")["AB"]
    assert "junction_b" not in ww and ww["fmax"] == 5.0


def test_fix_direction_and_cut_arcs() -> None:
    plan = planning(
        junction_array=junctions("A", "B"),
        waterway_array=[
            waterway(1, "A_gen_1_2", "A", "B", fmin=[[-1.0, 2.0]]),
            waterway(2, "canal", "A", "B", fmin=-1.0),
            waterway(3, "A_ver", "A", "B", fmin="fmin_file"),
            waterway(4, "loop", "B", "A"),
        ],
    )
    res = reduce_hydro(plan, HydroReduceConfig(fix_direction=True, cut_arcs=("loop",)))
    wws = _by_name(res.planning, "waterway_array")
    assert wws["A_gen_1_2"]["fmin"] == [[0.0, 2.0]]
    assert wws["canal"]["fmin"] == -1.0  # not physically one-way: left alone
    assert "loop" not in wws
    kinds = sorted(c["kind"] for c in res.model_changes)
    assert kinds == ["cut_arc", "fix_direction"]
    assert res.skipped == [
        {
            "kind": "fix_direction",
            "waterway": "A_ver",
            "reason": "file-backed fmin not inspected",
        }
    ]
    with pytest.raises(ValueError, match="no such waterway"):
        reduce_hydro(plan, HydroReduceConfig(cut_arcs=("ghost",)))
    with pytest.raises(ValueError, match="ror_mode"):
        reduce_hydro(plan, HydroReduceConfig(ror_mode="bogus"))


def test_mapping_roundtrip(tmp_path: Path) -> None:
    res = reduce_hydro(planning(**chain_system()), _full())
    path = tmp_path / "m.json"
    save_mapping(res.mapping(), path)
    assert load_mapping(path)["actions"] == json.loads(json.dumps(res.actions))
    path.write_text(json.dumps({"version": 99}), encoding="utf-8")
    with pytest.raises(ValueError, match="version"):
        load_mapping(path)


# -- recovery -----------------------------------------------------------------


def _write_results(out: Path, frames: dict[str, dict[int, list[float]]]) -> None:
    for stem, cols in frames.items():
        cls, name = stem.split("/")
        (out / cls).mkdir(parents=True, exist_ok=True)
        rows = [
            {"scenario": 1, "stage": 1, "block": b + 1, "uid": uid, "value": v}
            for uid, vals in cols.items()
            for b, v in enumerate(vals)
        ]
        pd.DataFrame(rows).to_parquet(out / cls / f"{name}.parquet")


def test_recover_coupled(tmp_path: Path) -> None:
    plan = planning(**chain_system())
    plan["system"]["junction_array"][-1].pop("drain_cost")
    res = reduce_hydro(plan, _full())
    q = [10.0, 20.0]
    _write_results(
        tmp_path / "out",
        {
            "Turbine/flow_sol": {1: q},
            "Generator/generation_sol": {
                1: [2.0 * x for x in q],
                2: [1.5 * x for x in q],
                3: [0.5 * x for x in q],
            },
        },
    )
    rec = recover_hydro(res.mapping(), tmp_path / "out")
    assert rec.certificate["coupling_max_residual_mw"] == pytest.approx(0.0)
    vals = rec.values
    t2 = vals[(vals["name"] == "T2") & (vals["attribute"] == "flow")]
    assert list(t2["value"]) == q
    drain = vals[(vals["class"] == "Junction") & (vals["name"] == "J4")]
    assert list(drain["value"]) == q
    w1 = vals[vals["name"] == "W1"]
    assert list(w1["value"]) == q
    path = save_recovery(rec, tmp_path / "rec")
    assert path.exists()


def test_recover_merged(tmp_path: Path) -> None:
    plan = planning(**chain_system(two_buses=False, pass_through=False))
    res = reduce_hydro(plan, _full(ror_mode="merged"))
    _write_results(
        tmp_path / "out",
        {"Turbine/flow_sol": {1: [10.0]}, "Generator/generation_sol": {1: [40.0]}},
    )
    rec = recover_hydro(res.mapping(), tmp_path / "out")
    gen_rows = rec.values[rec.values["attribute"] == "generation"]
    got = dict(zip(gen_rows["name"], gen_rows["value"]))
    assert got == pytest.approx({"T0": 20.0, "T1": 15.0, "T2": 5.0})


def test_recover_errors(tmp_path: Path) -> None:
    res = reduce_hydro(planning(**chain_system()), _full())
    (tmp_path / "empty").mkdir()
    with pytest.raises(ValueError, match="no generation"):
        recover_hydro(res.mapping(), tmp_path / "empty")
    _write_results(tmp_path / "out", {"Generator/generation_sol": {1: [1.0]}})
    with pytest.raises(KeyError, match="Turbine uid 1"):
        recover_hydro(res.mapping(), tmp_path / "out")
    rec = recover_hydro({"version": 1, "actions": []}, tmp_path / "out")
    assert rec.values.empty
