# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for ``--uc-fuel-variants`` (:mod:`plexos2gtopt._fuel_variants`)."""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._fuel_variants import (
    EVIDENCE_FUEL,
    EVIDENCE_NAMING,
    EVIDENCE_PLANT,
    EVIDENCE_ROW,
    FuelVariantReport,
    _min_cost,
    fuel_variant_stem,
    merge_fuel_variants,
)
from plexos2gtopt.main import make_parser


def _gen(uid: int, name: str, bus: int = 1, **kw: Any) -> dict[str, Any]:
    return {"uid": uid, "name": name, "bus": bus, "pmax": 100.0, **kw}


def _uc(uid: int, gen: str, **kw: Any) -> dict[str, Any]:
    return {"uid": uid, "name": f"uc_{gen}", "generator": gen, **kw}


def _planning(
    gens: list[dict[str, Any]],
    ucs: list[dict[str, Any]],
    rows: list[dict[str, Any]] | None = None,
    plants: list[dict[str, Any]] | None = None,
) -> dict[str, Any]:
    system: dict[str, Any] = {"generator_array": gens, "commitment_array": ucs}
    if rows is not None:
        system["user_constraint_array"] = rows
    if plants is not None:
        system["plant_array"] = plants
    return {"options": {"model_options": {}}, "system": system}


def _nehuenco() -> dict[str, Any]:
    gens = [
        _gen(1, "NEH_TG_DIE"),
        _gen(2, "NEH_TG_GNL"),
        _gen(3, "SOLAR"),
    ]
    ucs = [
        _uc(
            10,
            "NEH_TG_DIE",
            pmin=40.0,
            startup_cost=3000.0,
            shutdown_cost=100.0,
            min_up_time=4.0,
            ramp_up=50.0,
            initial_status=0.0,
            initial_hours=30.0,
            noload_cost=7.0,
        ),
        _uc(
            11,
            "NEH_TG_GNL",
            pmin=[[60.0, 70.0]],
            startup_cost=2000.0,
            min_up_time=6.0,
            min_down_time=3.0,
            ramp_up=80.0,
            initial_status=1.0,
            initial_hours=12.0,
            ini_hours_up=12.0,
            initial_power=65.0,
        ),
        _uc(12, "SOLAR", relax=True),
    ]
    rows = [
        {
            "uid": 1,
            "name": "NEH_Uniq",
            "expression": 'commitment("uc_NEH_TG_DIE").status + '
            '1 * commitment("uc_NEH_TG_GNL").status <= 1',
        },
        {
            "uid": 2,
            "name": "Inertia",
            "expression": '5 * commitment("uc_NEH_TG_DIE").status + '
            '5 * commitment("uc_NEH_TG_GNL").status >= 1',
        },
    ]
    return _planning(gens, ucs, rows)


def test_stem() -> None:
    assert fuel_variant_stem("ATA-TG1A_GN_B") == ("ATA-TG1A", True)
    assert fuel_variant_stem("CANDELARIA_1_CA_GNL") == ("CANDELARIA_1", True)
    assert fuel_variant_stem("ENGIE_NOGNL_INF") == ("ENGIE", True)
    assert fuel_variant_stem("KELAR-TG1+0.5TV_DIE") == ("KELAR-TG1+0.5TV", True)
    assert fuel_variant_stem("LOS_VIENTOS") == ("LOS_VIENTOS", False)


def test_merge_basic() -> None:
    planning = _nehuenco()
    report = merge_fuel_variants(planning)
    cms = planning["system"]["commitment_array"]
    assert [c["name"] for c in cms] == ["uc_cfg_NEH_TG", "uc_SOLAR"]
    cfg = cms[0]
    assert cfg["uid"] == 10
    assert cfg["members"] == [
        {
            "generator": "NEH_TG_DIE",
            "name": "uc_NEH_TG_DIE",
            "pmin": 40.0,
            "noload_cost": 7.0,
            "startup_cost": 3000.0,
        },
        {
            "generator": "NEH_TG_GNL",
            "name": "uc_NEH_TG_GNL",
            "pmin": [[60.0, 70.0]],
            "startup_cost": 2000.0,
        },
    ]
    # --uc-config-startup member (default): each variant's own start cost.
    assert cfg["startup_cost_mode"] == "member"
    assert "startup_cost" not in cfg
    assert cfg["shutdown_cost"] == 100.0
    assert cfg["min_up_time"] == 6.0  # max
    assert cfg["min_down_time"] == 3.0
    assert cfg["ramp_up"] == 80.0  # least restrictive
    assert cfg["initial_status"] == 1.0  # the GNL variant was on
    assert cfg["initial_hours"] == 12.0
    assert cfg["ini_hours_up"] == 12.0
    assert cfg["initial_power"] == 65.0
    assert "relax" not in cfg
    # Implied Σ ≤ 1 row dropped; the inertia row kept (reads the shares).
    assert [r["name"] for r in planning["system"]["user_constraint_array"]] == [
        "Inertia"
    ]
    assert report.dropped_rows == ["NEH_Uniq"]
    assert report.before == 3 and report.after == 2
    assert report.integer_before == 2 and report.integer_after == 1
    assert report.evidence == {"uc_cfg_NEH_TG": EVIDENCE_ROW}
    assert report.as_dict()["members"] == 2
    # The emitted entry parses as a gtopt Commitment shape (JSON-able).
    json.dumps(cfg)


def test_keep_is_identity() -> None:
    planning = _nehuenco()
    before = copy.deepcopy(planning)
    report = merge_fuel_variants(planning, mode="keep")
    assert planning == before
    assert report.after == report.before == 3


def test_unknown_mode() -> None:
    with pytest.raises(ValueError, match="uc-fuel-variants"):
        merge_fuel_variants(_nehuenco(), mode="bogus")


def test_power_based_skipped() -> None:
    planning = _nehuenco()
    planning["options"]["model_options"]["uc_formulation"] = "power_based"
    before = copy.deepcopy(planning)
    merge_fuel_variants(planning)
    assert planning == before


def test_no_commitments() -> None:
    planning = _planning([], [])
    assert merge_fuel_variants(planning).after == 0


def test_different_bus_not_merged() -> None:
    gens = [_gen(1, "U_DIE", bus=1), _gen(2, "U_GNL", bus=2)]
    planning = _planning(gens, [_uc(1, "U_DIE"), _uc(2, "U_GNL")])
    report = merge_fuel_variants(planning)
    assert not report.groups
    assert len(planning["system"]["commitment_array"]) == 2


def test_unit_and_configuration_duplicates_stay_apart() -> None:
    gens = [
        _gen(1, "KELAR_TG1_DIE"),
        _gen(2, "KELAR_TG1_GNL"),
        _gen(3, "KELAR-TG1+0.5TV_DIE"),
        _gen(4, "KELAR-TG1+0.5TV_GNL"),
    ]
    ucs = [_uc(i + 1, g["name"]) for i, g in enumerate(gens)]
    report = merge_fuel_variants(_planning(gens, ucs))
    assert sorted(report.groups) == ["uc_cfg_KELAR-TG1+0.5TV", "uc_cfg_KELAR_TG1"]
    assert set(report.evidence.values()) == {EVIDENCE_NAMING}


def test_evidence_plant_and_fuel() -> None:
    gens = [
        _gen(1, "A_DIE", fuel="Diesel"),
        _gen(2, "A_GN_A", fuel="GasA"),
        _gen(3, "B_DIE", fuel="Diesel"),
        _gen(4, "B_GN_A", fuel="GasB"),
    ]
    ucs = [_uc(i + 1, g["name"]) for i, g in enumerate(gens)]
    plants = [{"uid": 1, "name": "A", "generator_names": ["A_DIE", "A_GN_A"]}]
    report = merge_fuel_variants(_planning(gens, ucs, plants=plants))
    assert report.evidence == {
        "uc_cfg_A": EVIDENCE_PLANT,
        "uc_cfg_B": EVIDENCE_FUEL,
    }


def test_unsuffixed_base_needs_confirmation() -> None:
    gens = [_gen(1, "LV"), _gen(2, "LV_GN_A"), _gen(3, "LV_GNL_A")]
    ucs = [_uc(i + 1, g["name"]) for i, g in enumerate(gens)]
    report = merge_fuel_variants(_planning(gens, ucs))
    assert report.groups == {"uc_cfg_LV": ["uc_LV_GN_A", "uc_LV_GNL_A"]}

    rows = [
        {
            "uid": 1,
            "name": "LV_Uniq",
            "expression": 'commitment("uc_LV").status + '
            'commitment("uc_LV_GN_A").status <= 1',
        }
    ]
    ucs = [_uc(i + 1, g["name"]) for i, g in enumerate(gens)]
    planning = _planning(gens, ucs, rows=rows)
    report = merge_fuel_variants(planning)
    assert report.groups == {"uc_cfg_LV": ["uc_LV", "uc_LV_GN_A", "uc_LV_GNL_A"]}
    assert report.dropped_rows == ["LV_Uniq"]


def test_exclusions() -> None:
    gens = [
        _gen(1, "U_DIE"),
        _gen(2, "U_GN_A"),
        _gen(3, "U_GN_B"),
        _gen(4, "U_GN_C"),
        _gen(5, "U_GNL"),
    ]
    ucs = [
        _uc(1, "U_DIE"),
        _uc(2, "U_GN_A", fixed_status=[[0.0]]),
        _uc(3, "U_GN_B"),
        _uc(4, "U_GN_C", relax=True),
        _uc(5, "U_GNL"),
    ]
    rows = [
        {
            "uid": 1,
            "name": "no_start",
            "expression": 'commitment("uc_U_GNL").startup <= 0',
        },
        # Mixed with a variant left out: not implied, kept.
        {
            "uid": 2,
            "name": "U_Uniq",
            "expression": 'commitment("uc_U_DIE").status + '
            'commitment("uc_U_GN_A").status + commitment("uc_U_GN_B").status <= 1',
        },
    ]
    planning = _planning(gens, ucs, rows=rows)
    report = merge_fuel_variants(planning)
    assert report.groups == {"uc_cfg_U": ["uc_U_DIE", "uc_U_GN_B", "uc_U_GNL"]}
    assert report.excluded == {
        "uc_U_GN_A": "pinned or not a plain generator commitment",
        "uc_U_GN_C": "relaxed variant in an integer group",
    }
    # A start of one variant is a start in that fuel: the member start.
    assert report.rewritten_rows == {"no_start": "fuel-specific"}
    out_rows = planning["system"]["user_constraint_array"]
    assert [r["name"] for r in out_rows] == ["no_start", "U_Uniq"]
    assert out_rows[0]["expression"] == 'commitment("uc_U_GNL").startup <= 0'
    names = [c["name"] for c in planning["system"]["commitment_array"]]
    assert names == ["uc_cfg_U", "uc_U_GN_A", "uc_U_GN_C"]
    assert planning["system"]["commitment_array"][0]["startup_cost_mode"] == ("member")


def test_file_references(tmp_path: Path) -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL"), _gen(3, "V_DIE"), _gen(4, "V_GNL")]
    ucs = [_uc(i + 1, g["name"]) for i, g in enumerate(gens)]
    (tmp_path / "x.pampl").write_text(
        'constraint c: commitment("uc_V_GNL").shutdown <= 0;\n'
        "constraint d: commitment('uc_U_DIE').status <= 1;\n",
        encoding="utf-8",
    )
    planning = _planning(gens, ucs)
    planning["system"]["user_constraint_files"] = ["x.pampl", "missing.pampl"]
    report = merge_fuel_variants(planning, output_dir=tmp_path)
    # A .status reference keeps working (it reads the share); a file
    # .shutdown cannot be rewritten and keeps the variant separate; the
    # unreadable file only warns.
    assert report.groups == {"uc_cfg_U": ["uc_U_DIE", "uc_U_GNL"]}
    assert report.excluded == {
        "uc_V_GNL": "start / stop referenced outside the inline user constraints"
    }


def test_grid_mismatch_skips_group() -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL")]
    ucs = [_uc(1, "U_DIE", cycle="stage"), _uc(2, "U_GNL")]
    report = merge_fuel_variants(_planning(gens, ucs))
    assert report.skipped_groups == {"U": "commitment grid differs between variants"}


def test_all_relaxed_group_stays_relaxed() -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL")]
    ucs = [_uc(1, "U_DIE", relax=True), _uc(2, "U_GNL", relax=True)]
    planning = _planning(gens, ucs)
    merge_fuel_variants(planning)
    assert planning["system"]["commitment_array"][0]["relax"] is True


def test_starts_and_loose_limits() -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL"), _gen(3, "W_DIE"), _gen(4, "W_GNL")]
    ucs = [
        _uc(1, "U_DIE", max_starts=2, min_starts=1, starts_scope="day", ramp_up=5.0),
        _uc(
            2, "U_GNL", max_starts=3, min_starts=2, starts_scope="day", fast_start=True
        ),
        _uc(3, "W_DIE", max_starts=2, starts_scope="day", fast_start=True),
        _uc(4, "W_GNL", max_starts=2, starts_scope="week", fast_start=True),
    ]
    planning = _planning(gens, ucs)
    merge_fuel_variants(planning)
    u, w = planning["system"]["commitment_array"]
    assert u["max_starts"] == 3 and u["min_starts"] == 1
    assert u["starts_scope"] == "day"
    assert "ramp_up" not in u  # one variant has no ramp limit
    assert "fast_start" not in u  # differs
    assert "max_starts" not in w  # scopes differ
    assert w["fast_start"] is True


def test_min_up_times_by_start_type() -> None:
    """Times by start type: the maximum per type with common thresholds."""
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL"), _gen(3, "W_DIE"), _gen(4, "W_GNL")]
    limits = {"hot_start_time": 8.0, "cold_start_time": 48.0}
    ucs = [
        _uc(1, "U_DIE", min_up_time=6.0, **limits, cold_min_up_time=36.0),
        _uc(2, "U_GNL", min_up_time=9.0),
        _uc(3, "W_DIE", min_up_time=6.0, **limits, cold_min_up_time=36.0),
        _uc(4, "W_GNL", min_up_time=9.0, hot_start_time=4.0, hot_min_up_time=5.0),
    ]
    planning = _planning(gens, ucs)
    merge_fuel_variants(planning)
    u, w = planning["system"]["commitment_array"]
    assert (u["hot_start_time"], u["cold_start_time"]) == (8.0, 48.0)
    assert (u["hot_min_up_time"], u["warm_min_up_time"]) == (9.0, 9.0)
    assert u["cold_min_up_time"] == 36.0
    # different thresholds: one time, the longest
    assert w["min_up_time"] == 36.0
    assert "cold_min_up_time" not in w


def test_initial_state_all_off() -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL")]
    ucs = [
        _uc(1, "U_DIE", initial_status=0.0, initial_hours=50.0, ini_hours_down=50.0),
        _uc(2, "U_GNL", initial_status=0.0, initial_hours=8.0, ini_hours_down=8.0),
    ]
    planning = _planning(gens, ucs)
    merge_fuel_variants(planning)
    cfg = planning["system"]["commitment_array"][0]
    assert cfg["initial_status"] == 0.0
    assert cfg["initial_hours"] == 8.0  # latest shutdown: fewest hours off
    assert cfg["ini_hours_down"] == 8.0


def test_name_collision() -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL"), _gen(3, "X")]
    ucs = [
        _uc(1, "U_DIE"),
        _uc(2, "U_GNL"),
        {"uid": 3, "name": "uc_cfg_U", "generator": "X"},
    ]
    planning = _planning(gens, ucs)
    report = merge_fuel_variants(planning)
    assert list(report.groups) == ["uc_cfg_U_"]


def test_row_forms_not_implied() -> None:
    gens = [_gen(1, "U_DIE"), _gen(2, "U_GNL"), _gen(3, "V_DIE"), _gen(4, "V_GNL")]
    ucs = [_uc(i + 1, g["name"]) for i, g in enumerate(gens)]
    exprs = {
        "two_groups": 'commitment("uc_U_DIE").status + commitment("uc_V_GNL").status <= 1',
        "coef": '2 * commitment("uc_U_DIE").status + commitment("uc_U_GNL").status <= 1',
        "ge": 'commitment("uc_U_DIE").status + commitment("uc_U_GNL").status >= 1',
        "rhs2": 'commitment("uc_U_DIE").status + commitment("uc_U_GNL").status <= 2',
        "const": 'commitment("uc_U_DIE").status + commitment("uc_U_GNL").status + 1 <= 1',
        "range": '0 <= commitment("uc_U_DIE").status + commitment("uc_U_GNL").status <= 1',
        "dup": 'commitment("uc_U_DIE").status + commitment("uc_U_DIE").status <= 1',
        "other": 'commitment("uc_U_DIE").status + generator("X").generation <= 1',
    }
    rows = [
        {"uid": i, "name": n, "expression": e} for i, (n, e) in enumerate(exprs.items())
    ]
    rows.append(
        {
            "uid": 99,
            "name": "sched",
            "expression": 'commitment("uc_U_DIE").status + commitment("uc_U_GNL").status <= 1',
            "rhs": [[1.0]],
        }
    )
    rows.append(
        {
            "uid": 98,
            "name": "daily",
            "daily_sum": True,
            "expression": 'commitment("uc_U_DIE").status + commitment("uc_U_GNL").status <= 1',
        }
    )
    planning = _planning(gens, ucs, rows=rows)
    report = merge_fuel_variants(planning)
    assert not report.dropped_rows
    assert len(planning["system"]["user_constraint_array"]) == len(rows)


def test_min_cost() -> None:
    assert _min_cost([3.0, 2.0]) == 2.0
    assert _min_cost([[[1.0, 2.0]], [[1.0, 2.0]]]) == [[1.0, 2.0]]
    assert _min_cost([[[5.0, 5.0]], 1.0]) == 1.0
    assert _min_cost(["file_a", "file_b"]) == "file_a"


def test_report_defaults() -> None:
    report = FuelVariantReport(mode="merge")
    assert report.as_dict()["configurations"] == 0


def test_cli_option() -> None:
    parser = make_parser()
    assert parser.parse_args(["-i", "x"]).uc_fuel_variants == "merge"
    args = parser.parse_args(["-i", "x", "--uc-fuel-variants", "keep"])
    assert args.uc_fuel_variants == "keep"


def _ata() -> dict[str, Any]:
    gens = [
        _gen(1, "ATA_TV_DIE"),
        _gen(2, "ATA_TV_GNL"),
        _gen(3, "ATA_TG_DIE"),
        _gen(4, "ATA_TG_GNL"),
        _gen(5, "ATA_TG_GN_A"),
    ]
    ucs = [
        _uc(1, "ATA_TV_DIE", startup_cost=300.0),
        _uc(2, "ATA_TV_GNL", startup_cost=200.0),
        _uc(3, "ATA_TG_DIE"),
        _uc(4, "ATA_TG_GNL"),
        _uc(5, "ATA_TG_GN_A"),
    ]
    return _planning(gens, ucs)


def _rows(*exprs: str, **extra: Any) -> list[dict[str, Any]]:
    return [
        {"uid": i + 1, "name": f"r{i + 1}", "expression": e, **extra}
        for i, e in enumerate(exprs)
    ]


def test_transition_rewrites() -> None:
    planning = _ata()
    planning["system"]["user_constraint_array"] = _rows(
        # Start / stop of the whole TV: one unit start + one unit stop.
        'commitment("uc_ATA_TV_GNL").startup + commitment("uc_ATA_TV_DIE")'
        '.startup + commitment("uc_ATA_TV_GNL").shutdown + '
        'commitment("uc_ATA_TV_DIE").shutdown <= 0',
        # A stop of one TG variant: a stop of the unit (SSCC style).
        '1 * commitment("uc_ATA_TG_DIE").shutdown + '
        '1 * decision_variable("r").value <= 1',
        # Start of all TV variants + stop of a TG variant, negative coef.
        '- 2 * commitment("uc_ATA_TV_GNL").startup - 2 * '
        'commitment("uc_ATA_TV_DIE").startup + commitment("uc_ATA_TG_GNL")'
        ".shutdown >= -3",
        # A start of SOME TG variants: fuel-specific, kept on the members.
        'commitment("uc_ATA_TG_GNL").startup + commitment("uc_ATA_TG_GN_A")'
        ".startup <= 1",
    )
    report = merge_fuel_variants(planning, startup="min")
    exprs = [r["expression"] for r in planning["system"]["user_constraint_array"]]
    assert exprs == [
        '1.0 * commitment("uc_cfg_ATA_TV").shutdown + 1.0 * '
        'commitment("uc_cfg_ATA_TV").startup <= 0',
        '1 * decision_variable("r").value + 1.0 * '
        'commitment("uc_cfg_ATA_TG").shutdown <= 1',
        '1.0 * commitment("uc_cfg_ATA_TG").shutdown - 2.0 * '
        'commitment("uc_cfg_ATA_TV").startup >= -3',
        'commitment("uc_ATA_TG_GNL").startup + commitment("uc_ATA_TG_GN_A")'
        ".startup <= 1",
    ]
    assert report.rewritten_rows == {
        "r1": "unit",
        "r2": "unit",
        "r3": "unit",
        "r4": "fuel-specific",
    }
    cms = {c["name"]: c for c in planning["system"]["commitment_array"]}
    # min mode: one start cost; the TG needs member starts (row r4).
    assert cms["uc_cfg_ATA_TV"]["startup_cost"] == 200.0
    assert "startup_cost_mode" not in cms["uc_cfg_ATA_TV"]
    assert cms["uc_cfg_ATA_TG"]["startup_cost_mode"] == "member"
    assert report.integer_after == 2


def test_transition_blocks() -> None:
    planning = _ata()
    planning["system"]["user_constraint_array"] = _rows(
        # Different coefficients on members of one configuration.
        '2 * commitment("uc_ATA_TV_GNL").shutdown + '
        'commitment("uc_ATA_TV_DIE").shutdown <= 2',
        # Not a plain summand.
        'commitment("uc_ATA_TG_GNL").startup * 2 <= 1',
        # Another attribute.
        'commitment("uc_ATA_TG_DIE").ramp <= 1',
        # Not ``lhs op number``.
        'commitment("uc_ATA_TG_GN_A").startup <= 1, for(stage in {1})',
    )
    report = merge_fuel_variants(planning)
    assert not report.groups
    assert report.excluded == {
        "uc_ATA_TV_GNL": "members of one configuration with different coefficients",
        "uc_ATA_TV_DIE": "members of one configuration with different coefficients",
        "uc_ATA_TG_GNL": "start / stop reference cannot be rewritten",
        "uc_ATA_TG_DIE": "start / stop reference cannot be rewritten",
        "uc_ATA_TG_GN_A": "start / stop reference cannot be rewritten",
    }
    assert report.after == report.before


def test_unknown_startup_mode() -> None:
    with pytest.raises(ValueError, match="uc-config-startup"):
        merge_fuel_variants(_nehuenco(), startup="bogus")


def test_cli_config_startup() -> None:
    parser = make_parser()
    assert parser.parse_args(["-i", "x"]).uc_config_startup == "member"
    args = parser.parse_args(["-i", "x", "--uc-config-startup", "min"])
    assert args.uc_config_startup == "min"


def test_sum_of_the_variants_stays_apart() -> None:
    """The machine of a unit as a member would halve it: its share is the sum
    of the others and all the shares add up to 1."""
    planning = _planning(
        [_gen(1, "U_DIE"), _gen(2, "U_GNL_A"), _gen(3, "U_CA_GNL")],
        [_uc(1, "U_DIE"), _uc(2, "U_GNL_A"), _uc(3, "U_CA_GNL")],
        [
            {
                "uid": 1,
                "name": "U_ConfCA",
                "expression": "-1 * commitment('uc_U_CA_GNL').status"
                " + 1 * commitment('uc_U_DIE').status"
                " + 1 * commitment('uc_U_GNL_A').status = 0",
            }
        ],
    )
    report = merge_fuel_variants(planning)
    assert report.groups == {"uc_cfg_U": ["uc_U_DIE", "uc_U_GNL_A"]}
    assert "sum of other variants (U_ConfCA)" in report.excluded["uc_U_CA_GNL"]
    system = planning["system"]
    assert [c["name"] for c in system["commitment_array"]] == [
        "uc_cfg_U",
        "uc_U_CA_GNL",
    ]
    assert len(system["user_constraint_array"]) == 1
