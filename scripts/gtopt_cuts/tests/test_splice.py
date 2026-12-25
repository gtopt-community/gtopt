# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Splice arithmetic: the same hashes as the C++ test (shared fixture)."""

from __future__ import annotations

import json

import pytest

from gtopt_cuts.canonical import parse_cut_csv, payload_sha256, read_cut_csv
from gtopt_cuts.manifest import parse_manifest
from gtopt_cuts.splice import (
    SpliceError,
    SpliceOverrides,
    apply_splice,
    discount_factor_at,
    is_identity,
    parse_pair_list,
    plan_splice,
    target_from_planning,
)
from gtopt_cuts.units import UnitError, state_unit, unit_conversion


@pytest.fixture(name="src")
def source(fixtures):
    table = read_cut_csv(fixtures / "splice_source.csv")
    manifest = parse_manifest(
        (fixtures / "splice_source.csv.manifest.json").read_text(encoding="utf-8")
    )
    return table, manifest


def test_target_from_planning(fixtures):
    t = target_from_planning(fixtures / "splice_target.json")
    assert t.horizon_hours == 17520.0
    assert t.annual_discount_rate == 0.08
    assert t.scenes == [(1, 0.6), (2, 0.4)]
    assert [e.name for e in t.elements] == ["rsv1", "new_name", "rsv_unused", "bat1"]


def test_auto_matches_fixture(src, fixtures, expected):
    table, manifest = src
    tgt = target_from_planning(fixtures / "splice_target.json")
    plan = plan_splice(table, manifest, tgt, SpliceOverrides(target_currency="USD"))
    assert plan.select_phase == expected["splice_auto_select_phase"]
    assert plan.time_factor == expected["splice_auto_time_factor"]
    assert plan.time_factor == discount_factor_at(0.08, 17520.0) / discount_factor_at(
        0.1, 17520.0
    )
    assert plan.rhs_factor == 1000.0
    assert plan.unit_factor["Reservoir:new_name"] == 1.0e6
    assert len(plan.warnings) == 2
    out = apply_splice(table, plan)
    assert out.states == expected["splice_auto_states"]
    assert payload_sha256(out) == expected["splice_auto_payload_sha256"]
    ops = json.dumps(plan.operations())
    assert "select_phase" in ops and "rhs_rescale" in ops and "unit_rescale" in ops
    assert not is_identity(plan)


def test_manual_matches_fixture(src, fixtures, expected):
    table, manifest = src
    tgt = target_from_planning(fixtures / "splice_target.json")
    ov = SpliceOverrides(phase_map="3:1", scale=0.5, state_map="old_name:new_name")
    plan = plan_splice(table, manifest, tgt, ov)
    out = apply_splice(table, plan)
    assert payload_sha256(out) == expected["splice_manual_payload_sha256"]
    assert {"op": "scale", "factor": 0.5} in plan.operations()


def test_mismatch_missing_and_errors(src, fixtures):
    table, manifest = src
    tgt = target_from_planning(fixtures / "splice_target.json")
    tgt.horizon_hours = 20000.0
    plan = plan_splice(table, manifest, tgt, SpliceOverrides())
    assert any("mismatch" in w for w in plan.warnings)
    tgt2 = target_from_planning(fixtures / "splice_target.json")
    tgt2.elements = tgt2.elements[:-1]
    with pytest.raises(SpliceError):
        plan_splice(table, manifest, tgt2, SpliceOverrides(fail_on_missing_state=True))
    plan = plan_splice(table, manifest, tgt2, SpliceOverrides())
    assert any("no match" in w for w in plan.warnings)
    with pytest.raises(SpliceError):
        plan_splice(table, None, tgt2, SpliceOverrides())
    with pytest.raises(SpliceError):
        plan_splice(table, manifest, tgt2, SpliceOverrides(phase_map="1:1,2:2"))
    with pytest.raises(SpliceError):
        plan_splice(table, manifest, tgt2, SpliceOverrides(phase_map="9:1"))
    legacy = parse_cut_csv("iteration,scene,rhs,rsv1\n1,1,5,1\n")
    with pytest.raises(SpliceError):
        plan_splice(legacy, None, tgt2, SpliceOverrides(phase_map="1:1"))
    with pytest.raises(SpliceError, match="missing"):
        plan_splice(legacy, None, tgt2, SpliceOverrides())
    assert is_identity(plan_splice(legacy, None, tgt2, SpliceOverrides(), False))
    plan = plan_splice(legacy, None, tgt2, SpliceOverrides(source_discount_rate=0.08))
    assert plan.time_factor == 1.0
    bad = json.loads(json.dumps(manifest))
    bad["states"][0]["state"]["unit"] = "MWh"
    bad["states"][0]["coefficient"]["unit"] = "USD/MWh"
    with pytest.raises(SpliceError):
        plan_splice(table, bad, tgt2, SpliceOverrides())
    bad2 = json.loads(json.dumps(manifest))
    bad2["units"]["currency"] = "CLP"
    with pytest.raises(SpliceError):
        plan_splice(table, bad2, tgt2, SpliceOverrides(target_currency="USD"))


def test_state_map_drop_and_duplicates(src, fixtures):
    table, manifest = src
    tgt = target_from_planning(fixtures / "splice_target.json")
    plan = plan_splice(
        table,
        manifest,
        tgt,
        SpliceOverrides(phase_map="1:1", state_map="Battery:bat1="),
    )
    assert plan.drops == ["Battery:bat1"]
    assert "Battery:bat1" not in apply_splice(table, plan).states
    plan = plan_splice(
        table, None, tgt, SpliceOverrides(phase_map="1:1", state_map="bat1:"), False
    )
    assert plan.drops == ["Battery:bat1"]
    with pytest.raises(SpliceError):
        plan_splice(
            table,
            None,
            tgt,
            SpliceOverrides(phase_map="1:1", state_map="old_name:rsv1"),
            False,
        )


def test_pairs_and_units():
    assert parse_pair_list("Reservoir:A:Reservoir:B, X=Y ; Z:") == [
        ("Reservoir:A", "Reservoir:B"),
        ("X", "Y"),
        ("Z", ""),
    ]
    with pytest.raises(SpliceError):
        parse_pair_list("nocolon")
    assert unit_conversion("dam3", "hm3") == pytest.approx(1e-3)
    assert unit_conversion("kUSD/MWh", "USD/MWh") == pytest.approx(1e3)
    for a, b in (("KWh", "MWh"), ("hm3", "MWh"), ("USD", "CLP"), ("USD/hm3", "USD")):
        with pytest.raises(UnitError):
            unit_conversion(a, b)
    assert state_unit("Battery") == "MWh"
    assert state_unit("Reservoir") == "hm3"
    assert state_unit("LngTerminal") == "unknown"
    assert state_unit("Reservoir", "x") == "unknown"


def _with_scenes(manifest, scenes, folded=True):
    m = json.loads(json.dumps(manifest))
    m["scenarios"]["scenes"] = [{"uid": u, "probability": p} for u, p in scenes]
    m["discount"]["probability_folded"] = folded
    return m


@pytest.mark.parametrize(
    "target_scenes",
    [
        [(1, 0.6), (2, 0.4)],
        [(u, 1.0 / 18.0) for u in range(1, 19)],
        [(1, 1.0)],
        [],
    ],
    ids=["2_scenes", "18_scenes", "1_scene", "no_scenes"],
)
def test_folded_scene_factor_divides_source_probability(src, fixtures, target_scenes):
    """Folded cuts go to UNIT probability: factor 1/p_src, target-independent.

    The target weight is applied by gtopt at load, so a 25-, 18- or
    1-scene target gets the very same spliced file (2026-12-19).
    """
    table, manifest = src
    m = _with_scenes(manifest, [(1, 0.25), (2, 0.75)])
    tgt = target_from_planning(fixtures / "splice_target.json")
    tgt.scenes = target_scenes
    plan = plan_splice(table, m, tgt, SpliceOverrides(target_currency="USD"))
    assert plan.scene_factor == pytest.approx({1: 4.0, 2: 4.0 / 3.0})
    out = apply_splice(table, plan)
    by_scene = {r.scene: r.rhs for r in out.rows}
    # phase 2 rows only: scene 1 rhs 800, scene 2 rhs 900 (kUSD -> USD x1000)
    tf = plan.time_factor
    assert by_scene[1] == pytest.approx(800.0 * 4.0 * tf * 1000.0)
    assert by_scene[2] == pytest.approx(900.0 * (4.0 / 3.0) * tf * 1000.0)
    ops = plan.operations()
    shift = next(o for o in ops if o["op"] == "discount_shift")
    assert shift["scene_factor"] == pytest.approx({"1": 4.0, "2": 4.0 / 3.0})


def test_unfolded_manifest_has_no_scene_factor(src, fixtures):
    """Unfolded cuts (PLP, PLEXOS, gtopt cut schema v5) pass unweighted."""
    table, manifest = src
    m = _with_scenes(manifest, [(1, 0.25), (2, 0.75)], folded=False)
    tgt = target_from_planning(fixtures / "splice_target.json")
    plan = plan_splice(table, m, tgt, SpliceOverrides(target_currency="USD"))
    assert not plan.scene_factor
    assert all(
        "scene_factor" not in o or not o["scene_factor"] for o in plan.operations()
    )


def test_scene_factor_skips_unit_and_zero_probability(src, fixtures):
    """p = 1 needs no factor; p = 0 cannot be divided out (left as is)."""
    table, manifest = src
    m = _with_scenes(manifest, [(1, 1.0), (2, 0.0)])
    tgt = target_from_planning(fixtures / "splice_target.json")
    plan = plan_splice(table, m, tgt, SpliceOverrides(target_currency="USD"))
    assert not plan.scene_factor


def test_manual_scale_disables_scene_factor(src, fixtures):
    """An explicit ``scale`` replaces the automatic probability factor."""
    table, manifest = src
    m = _with_scenes(manifest, [(1, 0.25), (2, 0.75)])
    tgt = target_from_planning(fixtures / "splice_target.json")
    plan = plan_splice(table, m, tgt, SpliceOverrides(scale=0.5))
    assert not plan.scene_factor
