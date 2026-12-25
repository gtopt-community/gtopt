# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Native replacements of PLEXOS user constraints (:mod:`._uc_native`).

Ramp rows → ``Plant`` / ``Commitment`` ramps, ``CRCA`` charge rows →
``Battery.charge_source``, never-binding caps dropped; writer fields; and
one end-to-end conversion of the ``native_reserve`` mini bundle with the
rows injected.
"""

from __future__ import annotations

import dataclasses
import json
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt import _uc_native as N
from plexos2gtopt import plexos2gtopt as p2g
from plexos2gtopt.entities import (
    BatterySpec,
    BundleSpec,
    CommitmentSpec,
    GeneratorSpec,
    PlantSpec,
    PlexosCase,
    UserConstraintSpec,
)
from plexos2gtopt.gtopt_writer import build_battery_array, build_plant_array
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"

ANGOSTURA = (
    '1 * generator("U1").generation - 1 * generator("U1").generation_prev'
    ' + 1 * generator("U2").generation - 1 * generator("U2").generation_prev'
    ' + 1 * generator("U3").generation - 1 * generator("U3").generation_prev'
    " <= 330"
)


def _uc(name: str, expr: str, **kw: Any) -> UserConstraintSpec:
    return UserConstraintSpec(name=name, expression=expr, **kw)


def _gen(name: str, pmax: float = 100.0, **kw: Any) -> GeneratorSpec:
    return GeneratorSpec(object_id=1, name=name, bus_name="N1", pmax=pmax, **kw)


def _case(**kw: Any) -> PlexosCase:
    return PlexosCase(bundle=BundleSpec(), **kw)


# --------------------------------------------------------------------------
# parse_linear
# --------------------------------------------------------------------------


def test_parse_linear_terms_and_rhs() -> None:
    row = N.parse_linear(ANGOSTURA)
    assert row is not None
    assert row.op == "<=" and row.rhs == 330.0
    assert row.terms[("generator", "U1", "generation")] == 1.0
    assert row.terms[("generator", "U3", "generation_prev")] == -1.0
    two = N.parse_linear(
        "-3.5e1 * battery('B').charge + generator(\"G\").generation == -2"
    )
    assert two is not None and two.op == "="
    assert two.terms == {
        ("battery", "B", "charge"): -35.0,
        ("generator", "G", "generation"): 1.0,
    }
    merged = N.parse_linear(
        'generator("G").generation + 2 * generator("G").generation >= .5'
    )
    assert merged is not None and merged.terms == {
        ("generator", "G", "generation"): 3.0
    }


@pytest.mark.parametrize(
    "expr",
    [
        'generator("G").generation <= x',  # non-numeric rhs
        'generator("G").generation <= 1 <= 2',  # two operators
        'generator("G").generation <= 1, for(block in {1})',  # block filter
        "0 <= 1",  # no term
        'generator("G").generation generator("H").generation <= 1',  # no sign
        'max(generator("G").generation) <= 1',  # function
        "<= 1",
        "   <= 1",
    ],
)
def test_parse_linear_rejects(expr: str) -> None:
    assert N.parse_linear(expr) is None


# --------------------------------------------------------------------------
# classify_ramp
# --------------------------------------------------------------------------


def test_classify_ramp_plant_sum() -> None:
    r = N.classify_ramp(_uc("ANGOSTURAmaxramp", ANGOSTURA))
    assert r is not None
    assert r.units == ("U1", "U2", "U3")
    assert r.direction == "up" and r.values == (330.0,)


@pytest.mark.parametrize(
    ("expr", "direction", "value"),
    [
        (
            '2 * generator("G").generation - 2 * generator("G").generation_prev <= 60',
            "up",
            30.0,
        ),
        (
            'generator("G").generation - generator("G").generation_prev >= -40',
            "down",
            40.0,
        ),
        (
            '-1 * generator("G").generation + 1 * generator("G").generation_prev <= 25',
            "down",
            25.0,
        ),
        (
            '-2 * generator("G").generation + 2 * generator("G").generation_prev >= -50',
            "up",
            25.0,
        ),
    ],
)
def test_classify_ramp_signs(expr: str, direction: str, value: float) -> None:
    r = N.classify_ramp(_uc("R", expr))
    assert r is not None
    assert (r.direction, r.values) == (direction, (value,))


def test_classify_ramp_profile() -> None:
    prof = (60.0,) * 9 + (0.0,) * 6 + (60.0,) * 9
    r = N.classify_ramp(
        _uc(
            "PANGUEramp",
            '1 * generator("P2").generation - 1 * generator("P2").generation_prev <= 0',
            rhs_profile=prof,
        )
    )
    assert r is not None and r.values == prof
    flat = N.classify_ramp(
        _uc(
            "F",
            'generator("P2").generation - generator("P2").generation_prev <= 0',
            rhs_profile=(5.0, 5.0),
        )
    )
    assert flat is not None and flat.values == (5.0,)


@pytest.mark.parametrize(
    ("expr", "kw"),
    [
        # decision-variable activation (MACHICURArampdownact)
        (
            '-95 * decision_variable("D").value + 1 * generator("M1").generation'
            ' - 1 * generator("M1").generation_prev <= 0',
            {},
        ),
        ('generator("G").generation - generator("G").generation_prev = 0', {}),
        ('generator("G").generation - generator("G").generation_prev <= -5', {}),
        ('generator("G").generation - 2 * generator("G").generation_prev <= 5', {}),
        (
            'generator("G").generation - generator("G").generation_prev'
            ' + 2 * generator("H").generation - 2 * generator("H").generation_prev <= 5',
            {},
        ),
        ('generator("G").generation - generator("H").generation_prev <= 5', {}),
        ('generator("G").generation <= 5', {}),
        ('generator("G").pmax - generator("G").generation_prev <= 5', {}),
        ('generator("G").generation - generator("G").generation <= 5', {}),
        ('0 * generator("G").generation - 0 * generator("G").generation_prev <= 5', {}),
        (
            'generator("G").generation - generator("G").generation_prev <= 5',
            {"penalty": 1e4},
        ),
        (
            'generator("G").generation - generator("G").generation_prev <= 5',
            {"active": False},
        ),
        (
            'generator("G").generation - generator("G").generation_prev <= 5',
            {"daily_sum": True},
        ),
        (
            'generator("G").generation - generator("G").generation_prev <= 5',
            {"penalty_mode": "soft"},
        ),
        (
            'generator("G").generation - generator("G").generation_prev <= 5',
            {"scope": "stage"},
        ),
        (
            'generator("G").generation - generator("G").generation_prev <= 5',
            {"family": "reserve"},
        ),
        ("bad", {}),
    ],
)
def test_classify_ramp_keeps_other_rows(expr: str, kw: dict[str, Any]) -> None:
    assert N.classify_ramp(_uc("R", expr, **kw)) is None


def test_classify_ramp_security_name_kept() -> None:
    expr = 'generator("G").generation - generator("G").generation_prev <= 5'
    assert N.classify_ramp(_uc("SD_2026_ramp", expr)) is None


# --------------------------------------------------------------------------
# promote_native_ramps
# --------------------------------------------------------------------------


def test_promote_plant_ramp_new_plant_both_directions() -> None:
    down = (
        'generator("U1").generation_prev - generator("U1").generation'
        ' + generator("U2").generation_prev - generator("U2").generation'
        ' + generator("U3").generation_prev - generator("U3").generation <= 200'
    )
    keep = _uc("OTHER", 'generator("U1").generation <= 5')
    case = _case(
        user_constraints=(
            _uc("ANGOSTURAmaxramp", ANGOSTURA),
            _uc("ANG_down", down),
            keep,
        ),
        plants=(PlantSpec(name="ANGOSTURAmaxramp", generator_names=("X", "Y")),),
    )
    report = N.NativeReport()
    out = N.promote_native_ramps(case, report)
    assert out.user_constraints == (keep,)
    plant = out.plants[1]
    assert plant.name == "ANGOSTURAmaxramp_ramp"  # unique against the existing one
    assert plant.generator_names == ("U1", "U2", "U3")
    assert (plant.ramp_up, plant.ramp_down) == (330.0, 200.0)
    assert [r["target"] for r in report.ramps] == [
        "Plant(ANGOSTURAmaxramp_ramp).ramp_up",
        "Plant(ANGOSTURAmaxramp_ramp).ramp_down",
    ]
    assert report.ramps[0]["limit_mw_per_h"] == 330.0


def test_promote_reuses_existing_plant_and_tightens() -> None:
    plant = PlantSpec(
        name="FAM", generator_names=("U3", "U2", "U1"), pmax=500.0, ramp_up=300.0
    )
    out = N.promote_native_ramps(
        _case(user_constraints=(_uc("ANG", ANGOSTURA),), plants=(plant,))
    )
    assert len(out.plants) == 1
    assert out.plants[0].ramp_up == 300.0  # min(300, 330)
    assert out.plants[0].pmax == 500.0


def test_promote_single_unit_with_ramp_commitment() -> None:
    cmt = CommitmentSpec(generator_name="P2", ramp_up=100.0)
    prof = (60.0,) * 3 + (0.0,) * 2
    uc = _uc(
        "PANGUEramp",
        'generator("P2").generation - generator("P2").generation_prev <= 0',
        rhs_profile=prof,
    )
    report = N.NativeReport()
    out = N.promote_native_ramps(
        _case(user_constraints=(uc,), commitments=(cmt,)), report
    )
    assert not out.user_constraints and not out.plants
    assert out.commitments[0].ramp_up_profile == prof
    assert report.ramps[0]["target"] == "Commitment(P2).ramp_up"
    assert report.ramps[0]["limit_mw_per_h"] == list(prof)


def test_promote_single_unit_commitment_scalar_down() -> None:
    cmt = CommitmentSpec(generator_name="G", ramp_up=10.0, ramp_down=80.0)
    uc = _uc("R", 'generator("G").generation_prev - generator("G").generation <= 50')
    out = N.promote_native_ramps(_case(user_constraints=(uc,), commitments=(cmt,)))
    assert out.commitments[0].ramp_down == 50.0
    assert out.commitments[0].ramp_down_profile == ()


def test_promote_single_unit_commitment_without_ramp_goes_to_plant() -> None:
    """A cost-free relaxed commitment must not turn binary for a ramp."""
    cmt = CommitmentSpec(generator_name="G")
    uc = _uc(
        "Gramp", 'generator("G").generation - generator("G").generation_prev <= 40'
    )
    out = N.promote_native_ramps(_case(user_constraints=(uc,), commitments=(cmt,)))
    assert out.commitments == (cmt,)
    assert [(p.name, p.generator_names, p.ramp_up) for p in out.plants] == [
        ("Gramp", ("G",), 40.0)
    ]


def test_promote_commitment_zero_or_clash_falls_back_to_plant() -> None:
    """A limit the CommitmentSpec cannot hold goes to a one-member Plant."""
    cmt = CommitmentSpec(
        generator_name="G", ramp_up=10.0, ramp_up_profile=(5.0, 6.0, 7.0)
    )
    zero = _uc("Z", 'generator("G").generation - generator("G").generation_prev <= 0')
    clash = _uc(
        "C",
        'generator("G").generation - generator("G").generation_prev <= 0',
        rhs_profile=(1.0, 2.0),
    )
    report = N.NativeReport()
    out = N.promote_native_ramps(
        _case(user_constraints=(zero, clash), commitments=(cmt,)), report
    )
    # zero: min with the profile is a constant 0, "unset" on a CommitmentSpec;
    # clash: 2 hours against 3 cannot merge on the commitment
    assert out.commitments == (cmt,)
    assert not out.user_constraints
    assert [(p.name, p.generator_names, p.ramp_up) for p in out.plants] == [
        ("Z", ("G",), 0.0)
    ]
    assert [r["target"] for r in report.ramps] == ["Plant(Z).ramp_up"] * 2


def test_promote_plant_length_clash_keeps_row() -> None:
    plant = PlantSpec(
        name="P", generator_names=("A", "B"), ramp_up_profile=(1.0, 2.0, 3.0)
    )
    expr = (
        'generator("A").generation - generator("A").generation_prev'
        ' + generator("B").generation - generator("B").generation_prev <= 0'
    )
    uc = _uc("R", expr, rhs_profile=(4.0, 5.0))
    out = N.promote_native_ramps(_case(user_constraints=(uc,), plants=(plant,)))
    assert out.user_constraints == (uc,)
    assert out.plants == (plant,)


def test_promote_nothing_returns_same_case() -> None:
    case = _case(user_constraints=(_uc("X", 'generator("G").generation <= 5'),))
    assert N.promote_native_ramps(case) is case


def test_set_plant_ramp_profile_merge() -> None:
    plant = PlantSpec(name="P", ramp_down=50.0)
    merged = N._set_plant_ramp(plant, "down", (60.0, 40.0))  # noqa: SLF001
    assert merged is not None
    assert merged.ramp_down is None and merged.ramp_down_profile == (50.0, 40.0)


# --------------------------------------------------------------------------
# charge sources
# --------------------------------------------------------------------------


@pytest.mark.parametrize(
    "expr",
    [
        '-1 * generator("COYA_FV").generation + 1 * battery("BAT_COYA_FV").charge <= 0',
        '1 * battery("BAT_COYA_FV").charge - 1 * generator("COYA_FV").generation <= 0',
        '2 * generator("COYA_FV").generation - 2 * battery("BAT_COYA_FV").charge >= 0',
    ],
)
def test_classify_charge_source(expr: str) -> None:
    assert N.classify_charge_source(_uc("CRCA_BAT_COYA_FV", expr)) == (
        "BAT_COYA_FV",
        "COYA_FV",
    )


@pytest.mark.parametrize(
    ("expr", "kw"),
    [
        # two batteries on one plant (CRCA_BAT_ALFALFAL_VR1)
        (
            '-1 * generator("ALFALFAL").generation + 1 * battery("VR1").charge'
            ' + 1 * battery("VR2").charge <= 0',
            {},
        ),
        ('1 * generator("G").generation + 1 * battery("B").charge <= 200', {}),
        ('1 * battery("B").charge - 1 * generator("G").generation <= 5', {}),
        ('1 * battery("B").charge - 1 * generator("G").generation >= 0', {}),
        ('1 * battery("B").charge - 1 * generator("G").generation = 0', {}),
        ('1 * battery("B").discharge - 1 * generator("G").generation <= 0', {}),
        ('1 * battery("B").charge - 1 * generator("G").pmax <= 0', {}),
        ('1 * battery("B").charge - 2 * generator("G").generation <= 0', {}),
        ('1 * battery("B").charge - 1 * demand("G").load <= 0', {}),
        ('1 * battery("B").charge - 1 * battery("C").charge <= 0', {}),
        (
            '1 * battery("B").charge - 1 * generator("G").generation <= 0',
            {"penalty": 10.0},
        ),
        (
            '1 * battery("B").charge - 1 * generator("G").generation <= 0',
            {"rhs_profile": (0.0, 5.0)},
        ),
        ("junk", {}),
    ],
)
def test_classify_charge_source_keeps_other_rows(expr: str, kw: dict[str, Any]) -> None:
    assert N.classify_charge_source(_uc("R", expr, **kw)) is None


def test_classify_charge_source_zero_profile_ok() -> None:
    uc = _uc(
        "R",
        '1 * battery("B").charge - 1 * generator("G").generation <= 0',
        rhs_profile=(0.0, 0.0),
    )
    assert N.classify_charge_source(uc) == ("B", "G")


def test_promote_charge_sources() -> None:
    def crca(bat: str, gen: str) -> UserConstraintSpec:
        return _uc(
            f"CRCA_{bat}",
            f'-1 * generator("{gen}").generation + 1 * battery("{bat}").charge <= 0',
        )

    bats = (
        BatterySpec(object_id=1, name="B1", bus_name="N"),
        BatterySpec(object_id=2, name="B2", bus_name="N", charge_source="OTHER"),
        BatterySpec(object_id=3, name="B3", bus_name="N", charge_source="PV3"),
    )
    rows = (
        crca("B1", "PV1"),  # -> native
        crca("B2", "PV2"),  # a second, different source: kept
        crca("B3", "PV3"),  # same source already set: absorbed
        crca("NOBAT", "PV1"),  # unknown battery: kept
        crca("B1", "NOGEN"),  # unknown generator: kept
    )
    case = _case(
        batteries=bats,
        generators=tuple(_gen(n) for n in ("PV1", "PV2", "PV3", "OTHER")),
        user_constraints=rows,
    )
    report = N.NativeReport()
    out = N.promote_charge_sources(case, report)
    assert [b.charge_source for b in out.batteries] == ["PV1", "OTHER", "PV3"]
    assert [u.name for u in out.user_constraints] == [
        "CRCA_B2",
        "CRCA_NOBAT",
        "CRCA_B1",
    ]
    assert report.charge_sources == [
        {"name": "CRCA_B1", "battery": "B1", "generator": "PV1"},
        {"name": "CRCA_B3", "battery": "B3", "generator": "PV3"},
    ]
    plain = _case(user_constraints=(_uc("X", 'generator("G").generation <= 1'),))
    assert N.promote_charge_sources(plain) is plain


# --------------------------------------------------------------------------
# never-binding caps
# --------------------------------------------------------------------------


def test_drop_never_binding() -> None:
    gens = (
        _gen("COLBUN_U1", 208.8),
        _gen("M1", 40.0),
        _gen("M2", 40.0),
        _gen("PV", 0.0, pmax_profile=(0.0, 90.0, 50.0)),
        _gen("OFF", 0.0),
    )
    rows = (
        _uc("COLBUNmax", '1 * generator("COLBUN_U1").generation <= 457'),
        _uc(
            "MACHICURAmax",
            'generator("M1").generation + generator("M2").generation <= 1000',
        ),
        _uc("BIND", 'generator("M1").generation + generator("M2").generation <= 70'),
        _uc("PVcap", '2 * generator("PV").generation <= 180'),
        _uc("PVbind", '2 * generator("PV").generation <= 179'),
        _uc(
            "PVprof",
            'generator("PV").generation <= 0',
            rhs_profile=(100.0, 95.0, 90.0),
        ),
        _uc("OFFcap", 'generator("OFF").generation <= 0'),
        _uc("NEG", 'generator("M1").generation - generator("M2").generation <= 50'),
        _uc("GE", 'generator("M1").generation >= -1'),
        _uc("UNKNOWN", 'generator("NOPE").generation <= 1e9'),
        _uc("OTHERKIND", 'battery("B").charge <= 1e9'),
        _uc("PREV", 'generator("M1").generation_prev <= 1e9'),
        _uc("INACTIVE", 'generator("M1").generation <= 1e9', active=False),
        _uc("DAILY", 'generator("M1").generation <= 1e9', daily_sum=True),
        _uc("BAD", "x"),
    )
    report = N.NativeReport()
    out = N.drop_never_binding(_case(generators=gens, user_constraints=rows), report)
    dropped = [d["name"] for d in report.never_binding]
    assert dropped == ["COLBUNmax", "MACHICURAmax", "PVcap", "PVprof", "OFFcap"]
    assert "208.8" in report.never_binding[0]["reason"]
    assert [u.name for u in out.user_constraints] == [
        "BIND",
        "PVbind",
        "NEG",
        "GE",
        "UNKNOWN",
        "OTHERKIND",
        "PREV",
        "INACTIVE",
        "DAILY",
        "BAD",
    ]
    plain = _case(user_constraints=(rows[2],), generators=gens)
    assert N.drop_never_binding(plain) is plain


# --------------------------------------------------------------------------
# all passes + report
# --------------------------------------------------------------------------


def test_apply_native_user_constraints_report(caplog: pytest.LogCaptureFixture) -> None:
    case = _case(
        generators=(_gen("U1"), _gen("U2"), _gen("U3"), _gen("PV"), _gen("C", 208.8)),
        batteries=(BatterySpec(object_id=1, name="B", bus_name="N"),),
        user_constraints=(
            _uc("ANGOSTURAmaxramp", ANGOSTURA),
            _uc(
                "CRCA_B",
                '1 * battery("B").charge - 1 * generator("PV").generation <= 0',
            ),
            _uc("Cmax", 'generator("C").generation <= 457'),
            _uc("KEEP", 'generator("C").generation <= 100'),
        ),
    )
    with caplog.at_level("INFO"):
        out, report = N.apply_native_user_constraints(case)
    assert [u.name for u in out.user_constraints] == ["KEEP"]
    assert sorted(N.native_names(report)) == ["ANGOSTURAmaxramp", "CRCA_B", "Cmax"]
    d = report.as_dict()
    assert set(d) == {
        "ramps_to_native",
        "charge_sources_to_native",
        "never_binding_dropped",
        "auxiliary_variables_eliminated",
        "open_hours_tightened",
    }
    assert "native user constraints" in caplog.text
    same, empty = N.apply_native_user_constraints(_case())
    assert empty.as_dict() == {
        "ramps_to_native": [],
        "charge_sources_to_native": [],
        "never_binding_dropped": [],
        "auxiliary_variables_eliminated": [],
        "open_hours_tightened": [],
    }
    assert same.user_constraints == ()


# --------------------------------------------------------------------------
# writer
# --------------------------------------------------------------------------


def test_build_plant_array_ramps() -> None:
    plants = (
        PlantSpec(name="A", generator_names=("U1", "U2"), ramp_up=330.0, ramp_down=0.0),
        PlantSpec(name="B", generator_names=("P",), ramp_up_profile=(60.0, 0.0, 60.0)),
        PlantSpec(name="C", generator_names=("P",), ramp_down_profile=(7.0, 7.0)),
        PlantSpec(name="D", generator_names=("X", "Y"), pmax=10.0),
    )
    out = build_plant_array(plants)
    assert out[0]["ramp_up"] == 330.0 and out[0]["ramp_down"] == 0.0
    assert out[1]["ramp_up"] == [[60.0, 0.0, 60.0]] and "ramp_down" not in out[1]
    assert out[2]["ramp_down"] == 7.0
    assert "ramp_up" not in out[3] and "ramp_down" not in out[3]
    layout = ((1, 2), (3,))
    agg = build_plant_array((plants[1],), block_layout=layout)
    assert agg[0]["ramp_up"] == [[30.0, 60.0]]


def test_build_battery_array_charge_source() -> None:
    out = build_battery_array(
        (
            BatterySpec(object_id=1, name="B", bus_name="N", charge_source="PV"),
            BatterySpec(object_id=2, name="C", bus_name="N"),
        )
    )
    assert out[0]["charge_source"] == "PV"
    assert "charge_source" not in out[1]


# --------------------------------------------------------------------------
# end to end: a real conversion with injected PLEXOS rows
# --------------------------------------------------------------------------


def test_e2e_native_rows(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """COAL+GAS plant ramp, GAS ramp-down, CRCA on BAT1, never-binding cap."""
    real_extract = p2g.extract_case

    def _extract(*args: Any, **kwargs: Any) -> Any:
        case = real_extract(*args, **kwargs)
        rows = (
            _uc(
                "COALGASmaxramp",
                '1 * generator("COAL").generation - 1 * generator("COAL").generation_prev'
                ' + 1 * generator("GAS").generation - 1 * generator("GAS").generation_prev'
                " <= 120",
            ),
            _uc(
                "PV1rampdown",
                '1 * generator("PV1").generation_prev - 1 * generator("PV1").generation <= 30',
            ),
            _uc(
                "CRCA_BAT1",
                '-1 * generator("PV1").generation + 1 * battery("BAT1").charge <= 0',
            ),
            _uc("COALmax", '1 * generator("COAL").generation <= 1000'),
        )
        return dataclasses.replace(
            case, user_constraints=(*case.user_constraints, *rows)
        )

    monkeypatch.setattr(p2g, "extract_case", _extract)
    out_dir = tmp_path / "out"
    out_file = out_dir / "native_reserve.json"
    convert_plexos_bundle(
        {
            "input_bundle": _BUNDLE,
            "output_dir": out_dir,
            "output_file": out_file,
            "horizon_mode": "hourly",
            "horizon_days": 1,
            "lp_relax": True,
            "run_check": False,
        }
    )
    planning = json.loads(out_file.read_text())
    system = planning["system"]
    text = json.dumps(system.get("user_constraint_array", [])) + "\n".join(
        p.read_text() for p in sorted(out_dir.glob("uc_*.pampl"))
    )
    for name in ("COALGASmaxramp", "PV1rampdown", "CRCA_BAT1", "COALmax"):
        assert name not in text
    plants = {p["name"]: p for p in system["plant_array"]}
    assert plants["COALGASmaxramp"]["generator_names"] == ["COAL", "GAS"]
    assert plants["COALGASmaxramp"]["ramp_up"] == 120.0
    ramp_targets = {p["name"]: p for p in system["plant_array"] if "ramp_down" in p}
    assert any(p["generator_names"] == ["PV1"] for p in ramp_targets.values())
    bat = next(b for b in system["battery_array"] if b["name"] == "BAT1")
    assert bat["charge_source"] == "PV1"
    prov = json.loads(out_file.with_suffix(".provenance.json").read_text())
    native = prov["native_user_constraints"]
    assert {r["name"] for r in native["ramps_to_native"]} == {
        "COALGASmaxramp",
        "PV1rampdown",
    }
    assert native["charge_sources_to_native"][0]["battery"] == "BAT1"
    assert native["never_binding_dropped"][0]["name"] == "COALmax"
