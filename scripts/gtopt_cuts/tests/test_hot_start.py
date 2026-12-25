# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hot-start splice role and the catalog-backed units."""

from __future__ import annotations

import json
import shutil
from pathlib import Path

import pytest

from gtopt_cuts import _cli
from gtopt_cuts.canonical import CutRow, CutTable, payload_sha256, read_cut_csv
from gtopt_cuts.manifest import parse_manifest
from gtopt_cuts.parquet_io import read_cut_file
from gtopt_cuts.splice import (
    SpliceError,
    SpliceOverrides,
    SpliceTarget,
    TargetPhase,
    apply_splice,
    discount_factor_at,
    is_identity,
    operations_json,
    plan_splice,
    target_from_planning,
)
from gtopt_cuts.units import UnitError, unit_conversion, validate_unit


@pytest.fixture(name="src")
def source(fixtures):
    table = read_cut_csv(fixtures / "splice_source.csv")
    manifest = parse_manifest(
        (fixtures / "splice_source.csv.manifest.json").read_text(encoding="utf-8")
    )
    return table, manifest


def _hot_overrides(expected) -> SpliceOverrides:
    return SpliceOverrides(
        phase_map=expected["hot_start_phase_map"],
        state_map=expected["hot_start_state_map"],
        target_currency=expected["hot_start_target_currency"],
    )


def test_target_phases(fixtures) -> None:
    t = target_from_planning(fixtures / "splice_target_hot.json")
    assert [(p.uid, p.start_hours, p.end_hours) for p in t.phases] == [
        (1, 0.0, 8760.0),
        (2, 8760.0, 17520.0),
        (3, 17520.0, 26280.0),
    ]
    # no phase_array: one default phase uid 0 over every stage
    d = target_from_planning(fixtures / "splice_target.json")
    assert [(p.uid, p.end_hours, p.num_stages) for p in d.phases] == [(0, 17520.0, 2)]


def test_target_phases_inactive(tmp_path: Path) -> None:
    doc = {
        "simulation": {
            "block_array": [{"duration": 10}, {"duration": 20}, {"duration": 30}],
            "stage_array": [
                {"first_block": 0, "count_block": 1},
                {"first_block": 1, "count_block": 1, "active": 0},
                {"first_block": 2, "count_block": 1},
            ],
            "phase_array": [
                {"uid": 5, "first_stage": 0, "count_stage": 2},
                {"uid": 6, "first_stage": 2, "active": False},
                {"uid": 7, "first_stage": 1, "count_stage": 1},
            ],
        }
    }
    p = tmp_path / "t.json"
    p.write_text(json.dumps(doc), encoding="utf-8")
    t = target_from_planning(p)
    # phase 5 keeps only its active stage; 6 is inactive; 7 has no active stage
    assert [(x.uid, x.start_hours, x.end_hours) for x in t.phases] == [(5, 0.0, 10.0)]


def test_hot_start_matches_fixture(src, fixtures, expected) -> None:
    table, manifest = src
    tgt = target_from_planning(fixtures / expected["hot_start_target"])
    plan = plan_splice(table, manifest, tgt, _hot_overrides(expected), role="hot_start")
    assert plan.hot_start and plan.select_phase is None
    assert plan.phase_map == {1: 1, 2: 3}
    assert plan.drop_phases == {3}
    want = {int(k): v for k, v in expected["hot_start_phase_time_factor"].items()}
    assert plan.phase_time_factor == want
    assert want[1] == discount_factor_at(0.08, 8760.0) / discount_factor_at(0.1, 8760.0)
    assert want[2] == discount_factor_at(0.08, 26280.0) / discount_factor_at(
        0.1, 17520.0
    )
    assert any("mismatch" in w for w in plan.warnings)
    assert any("discount rate changes" in w for w in plan.warnings)
    out = apply_splice(table, plan)
    assert payload_sha256(out) == expected["hot_start_payload_sha256"]
    assert sorted({r.phase for r in out.rows}) == [1, 3]
    ops_text = (fixtures / expected["hot_start_operations_file"]).read_text(
        encoding="utf-8"
    )
    assert operations_json(plan) == ops_text.strip()
    assert json.loads(operations_json(plan)) == json.loads(
        json.dumps(plan.operations())
    )
    assert not is_identity(plan)


def test_hot_start_identity_and_scale(src) -> None:
    table, manifest = src
    tgt = SpliceTarget(
        annual_discount_rate=0.1,
        phases=[
            TargetPhase(1, 0.0, 8760.0),
            TargetPhase(2, 8760.0, 17520.0),
            TargetPhase(3, 17520.0, 43800.0),
        ],
    )
    manifest = json.loads(json.dumps(manifest))
    manifest["units"]["currency"] = "USD"
    for s in manifest["states"]:
        s["state"]["unit"] = "MWh" if s["class"] == "Battery" else "hm3"
        s["coefficient"]["unit"] = "USD/" + s["state"]["unit"]
        s["coefficient"]["scale"] = 1.0
    manifest["scenarios"]["scenes"] = []
    plan = plan_splice(table, manifest, tgt, SpliceOverrides(), role="hot_start")
    assert plan.phase_time_factor == {1: 1.0, 2: 1.0, 3: 1.0}
    assert is_identity(plan), plan.operations()
    assert operations_json(plan) == "[]"
    # identity map entries keep the identity; a manual scale is one op
    plan = plan_splice(
        table, manifest, tgt, SpliceOverrides(phase_map="1:1,2:2,3:3"), role="hot_start"
    )
    assert is_identity(plan)
    plan = plan_splice(
        table, manifest, tgt, SpliceOverrides(scale=2.0), role="hot_start"
    )
    assert operations_json(plan) == '[{"op": "scale", "factor": 2}]'
    out = apply_splice(table, plan)
    assert out.rows[0].rhs == 2.0 * table.rows[0].rhs
    assert [r.phase for r in out.rows] == [r.phase for r in table.rows]
    # dropping a phase is never the identity
    tgt.phases = tgt.phases[:2]
    plan = plan_splice(table, manifest, tgt, SpliceOverrides(), role="hot_start")
    assert plan.drop_phases == {3} and not is_identity(plan)
    assert any("no phase 3" in w for w in plan.warnings)


def test_hot_start_without_manifest(src) -> None:
    table, _ = src
    tgt = SpliceTarget(
        annual_discount_rate=0.05,
        phases=[TargetPhase(1, 0.0, 100.0), TargetPhase(2, 100.0, 200.0)],
    )
    with pytest.raises(SpliceError, match="source discount rate"):
        plan_splice(table, None, tgt, SpliceOverrides(), role="hot_start")
    ov = SpliceOverrides(source_discount_rate=0.05, pv_offset_hours=50.0)
    plan = plan_splice(table, None, tgt, ov, role="hot_start")
    # E_s defaults to E_t + offset: the factor is the PV re-reference only
    assert plan.phase_time_factor[1] == discount_factor_at(
        0.05, 100.0
    ) / discount_factor_at(0.05, 150.0)
    assert 3 in plan.drop_phases
    # not automatic: no time factors, phases still mapped / dropped
    plan = plan_splice(
        table,
        None,
        tgt,
        SpliceOverrides(phase_map="1:2"),
        automatic=False,
        role="hot_start",
    )
    assert not plan.phase_time_factor and plan.drop_phases == {2, 3}
    out = apply_splice(table, plan)
    assert [r.phase for r in out.rows] == [2]


def test_hot_start_errors(src) -> None:
    table, manifest = src
    tgt = SpliceTarget(phases=[TargetPhase(1, 0.0, 1.0)])
    with pytest.raises(SpliceError, match="unknown splice role"):
        plan_splice(table, manifest, tgt, SpliceOverrides(), role="nope")
    with pytest.raises(SpliceError, match="int:int"):
        plan_splice(
            table, manifest, tgt, SpliceOverrides(phase_map="a:1"), role="hot_start"
        )
    with pytest.raises(SpliceError, match="mapped twice"):
        plan_splice(
            table, manifest, tgt, SpliceOverrides(phase_map="1:1,1:2"), role="hot_start"
        )
    flat = CutTable(states=["x"], rows=[CutRow(rhs=1.0, coeffs=[1.0], scene=1)])
    with pytest.raises(SpliceError, match="phase column"):
        plan_splice(flat, None, tgt, SpliceOverrides(), role="hot_start")
    overrides = json.loads(json.dumps(manifest))
    overrides["discount"]["stage_discount_overrides"] = True
    for ph in overrides["horizon"]["phases"]:
        ph["discount_factor_end"] = 0.5
    plan = plan_splice(table, overrides, tgt, SpliceOverrides(), role="hot_start")
    # the recorded phase factors replace the annual-rate factor
    assert any("manifest phase table" in line for line in plan.log)
    assert not any("overrides stage discount" in w for w in plan.warnings)
    for p, f in plan.phase_time_factor.items():
        dst = plan.phase_map.get(p, p)
        e_t = next(tp.end_hours for tp in tgt.phases if tp.uid == dst)
        assert f == pytest.approx(
            discount_factor_at(tgt.annual_discount_rate, e_t) / 0.5
        )
    # an explicit source rate wins over the recorded factors
    plan = plan_splice(
        table,
        overrides,
        tgt,
        SpliceOverrides(source_discount_rate=0.1),
        role="hot_start",
    )
    assert not any("manifest phase table" in line for line in plan.log)
    for ph in overrides["horizon"]["phases"]:
        del ph["discount_factor_end"]
    plan = plan_splice(table, overrides, tgt, SpliceOverrides(), role="hot_start")
    assert any("overrides stage discount" in w for w in plan.warnings)


def test_cli_transform_hot_start(tmp_path: Path, fixtures, expected) -> None:
    for name in ("splice_source.csv", "splice_source.csv.manifest.json"):
        shutil.copy(fixtures / name, tmp_path / name)
    out = tmp_path / "hot.parquet"
    args = [
        "transform",
        str(tmp_path / "splice_source.csv"),
        "-o",
        str(out),
        "--auto",
        "--target",
        str(fixtures / expected["hot_start_target"]),
        "--role",
        "hot-start",
        "--phase-map",
        expected["hot_start_phase_map"],
        "--state-map",
        expected["hot_start_state_map"],
        "--target-currency",
        expected["hot_start_target_currency"],
    ]
    assert _cli.main(args) == 0
    assert payload_sha256(read_cut_file(out)) == expected["hot_start_payload_sha256"]
    out_csv = tmp_path / "hot.csv"
    args[3] = str(out_csv)
    assert _cli.main(args) == 0
    assert payload_sha256(read_cut_csv(out_csv)) == expected["hot_start_payload_sha256"]
    m = parse_manifest((tmp_path / "hot.csv.manifest.json").read_text(encoding="utf-8"))
    assert m["origin"] == "transform"
    assert m["discount"]["annual_discount_rate"] == 0.08
    assert m["discount"]["probability_folded"] is False  # unit probability now
    assert [p["uid"] for p in m["horizon"]["phases"]] == [1, 2, 3]
    ops = m["transform"]["operations"]
    assert ops[0] == {"op": "map_phase", "from": 2, "to": 3}


def test_units_through_catalog() -> None:
    assert unit_conversion("CMD", "hm3") == 0.0864
    assert unit_conversion("USD/CMD", "USD/hm3") == pytest.approx(1.0 / 0.0864)
    assert unit_conversion("kUSD", "USD") == 1000.0
    assert unit_conversion("hm3", "Mm3") == 1.0
    for a, b in (
        ("KWh", "MWh"),
        ("kwh", "MWh"),
        ("CLP", "USD"),
        ("USD/hm3", "CLP/hm3"),
        ("hm3", "MWh"),
        ("nosuch", "hm3"),
    ):
        with pytest.raises(UnitError):
            unit_conversion(a, b)
    validate_unit("unknown")
    validate_unit("USD/hm3")
    validate_unit("CLP")
    for bad in ("KWh", "Hm3", "$", "usd"):
        with pytest.raises(UnitError):
            validate_unit(bad)  # case variants / deprecated aliases: strict


def test_verify_flags_non_catalog_units(tmp_path: Path, fixtures) -> None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.emit import write_cut_file

    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.manifest import new_manifest, state_entry

    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.verify import verify_cut_file

    table = read_cut_csv(fixtures / "basic.csv")
    m = new_manifest(
        currency="usd",
        states=[state_entry("Battery:bat1", "Battery", "bat1", unit="KWh")],
    )
    csv = write_cut_file(table, m, tmp_path / "u.csv", quiet_unsigned=True)
    r = verify_cut_file(csv, [])
    assert r.payload_ok
    units = [p for p in r.problems if "catalog unit" in p]
    assert len(units) == 3  # currency, state unit, coefficient unit
