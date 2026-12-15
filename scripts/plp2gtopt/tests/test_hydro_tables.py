# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Packaged hydro tables: travel times + regulation ponds on every conversion."""

from __future__ import annotations

import json
import logging
from pathlib import Path
from types import SimpleNamespace
from typing import Any

import pytest

from gtopt_shared.water_travel import load_travel_time_table
from plp2gtopt.hydro_tables import (
    DEFAULT_REGULATION_PONDS_TABLE,
    DEFAULT_TRAVEL_TIME_TABLE,
    PondEntry,
    apply_hydro_tables,
    assumed_regulation_volume,
    regulation_hours,
    regulation_volume_of,
    apply_regulation_ponds,
    load_real_production_factors,
    load_regulation_ponds,
    resolve_table,
)
from plp2gtopt.plp2gtopt import convert_plp_case

_CASE = Path(__file__).resolve().parents[2] / "cases" / "plp_hydro_4b"
_DATA_FIELDS = (
    "travel_time",
    "travel_mode",
    "spill_travel_time",
    "spill_travel_mode",
    "regulation_volume",
    "regulation_vmin",
    "regulation_cycle",
    "regulation_energy",
    "regulation_source",
    "regulation_hours",
)


def _convert(out_dir: Path, **opts: Any) -> dict[str, Any]:
    out_dir.mkdir(parents=True, exist_ok=True)
    options: dict[str, Any] = {
        "input_dir": _CASE,
        "output_dir": out_dir,
        "output_file": out_dir / "case.json",
        "hydrologies": "1",
        **opts,
    }
    convert_plp_case(options)
    data: dict[str, Any] = json.loads(
        (out_dir / "case.json").read_text(encoding="utf-8")
    )
    return data


def test_resolve_table() -> None:
    default = Path("pkg.csv")
    assert resolve_table(None, default) == (default, False)
    assert resolve_table("default", default) == (default, False)
    assert resolve_table("none", default) == (None, False)
    assert resolve_table("OFF", default) == (None, False)
    assert resolve_table(False, default) == (None, False)
    assert resolve_table("my.csv", default) == (Path("my.csv"), True)


def test_packaged_tables_load() -> None:
    travel = load_travel_time_table(DEFAULT_TRAVEL_TIME_TABLE)
    assert len(travel) >= 100
    ponds = load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE)
    assert "ANGOSTURA" in ponds
    assert ponds["ANGOSTURA"].volume == pytest.approx(6.41)
    assert all(e.cycle in (None, "daily", "weekly", "stage") for e in ponds.values())


def _ponds(tmp_path: Path, body: str) -> Path:
    path = tmp_path / "ponds.csv"
    path.write_text(
        "plant,regulation_volume_hm3,regulation_vmin_hm3,regulation_cycle,"
        "regulation_energy_mwh,real_production_factor,source\n" + body,
        encoding="utf-8",
    )
    return path


def test_load_regulation_ponds(tmp_path: Path) -> None:
    path = _ponds(
        tmp_path,
        "A,0.5,0.1,weekly,120,2.5,src\nB,0.2,,,,,\nC,,,,,,\n,1,,,,,\n",
    )
    table = load_regulation_ponds(path)
    assert table == {
        "A": PondEntry(0.5, 0.1, "weekly", 120.0, real_pf=2.5),
        "B": PondEntry(0.2),
    }
    assert table["A"].fields() == {
        "regulation_volume": 0.5,
        "regulation_vmin": 0.1,
        "regulation_cycle": "weekly",
        "regulation_energy": 120.0,
        "regulation_source": "documented",
    }
    assert table["B"].fields() == {
        "regulation_volume": 0.2,
        "regulation_source": "documented",
    }
    assert load_real_production_factors(path) == {"A": 2.5}


@pytest.mark.parametrize(
    "row",
    ["A,0,,,,,\n", "A,1,1,,,,\n", "A,1,,monthly,,,\n", "A,1,,,-1,,\n"],
)
def test_load_regulation_ponds_bad_rows(tmp_path: Path, row: str) -> None:
    with pytest.raises(ValueError, match="bad pond row"):
        load_regulation_ponds(_ponds(tmp_path, row))


def test_load_regulation_ponds_missing_column(tmp_path: Path) -> None:
    path = tmp_path / "p.csv"
    path.write_text("plant\nA\n", encoding="utf-8")
    with pytest.raises(ValueError, match="missing column"):
        load_regulation_ponds(path)


def test_apply_regulation_ponds_guards(caplog: pytest.LogCaptureFixture) -> None:
    planning: dict[str, Any] = {
        "system": {
            "turbine_array": [
                {"name": "FREE", "junction_a": "FREE"},
                {"name": "DAM", "junction_a": "DAM"},
                {"name": "WW", "waterway": 7},
                {"name": "FT", "flow": "FT"},
            ],
            "waterway_array": [{"uid": 7, "name": "WW_gen", "junction_a": "WWJ"}],
            "reservoir_array": [
                {"name": "DAM", "junction": "DAM"},
                {"name": "WW", "junction": "WWJ"},
            ],
        }
    }
    table = {n: PondEntry(1.0) for n in ("FREE", "DAM", "WW", "FT", "GHOST")}
    with caplog.at_level(logging.DEBUG):
        written = apply_regulation_ponds(planning, table, promoted={"DAM", "WW"})
    assert sorted(written["documented"]) == ["FREE", "FT"]
    assert not written["assumed"]
    turbines = {t["name"]: t for t in planning["system"]["turbine_array"]}
    assert turbines["FREE"]["regulation_volume"] == 1.0
    assert "regulation_volume" not in turbines["DAM"]
    assert "regulation_volume" not in turbines["WW"]
    assert "no turbine GHOST" in caplog.text


def test_apply_hydro_tables_all_off() -> None:
    planning: dict[str, Any] = {"system": {}}
    summary = apply_hydro_tables(
        planning,
        {"travel_time_table": "none", "regulation_ponds_table": "none"},
    )
    assert not summary
    assert planning == {"system": {}, "_hydro_tables": {}}


@pytest.mark.integration
def test_default_tables_add_data_fields_only(tmp_path: Path) -> None:
    """Packaged tables name no plp_hydro_4b plant: with the owner scope
    (``named``) nothing lands on it; with ``all`` only the default-hours
    assumption lands on its serie / pasada turbines; every other byte
    equals the tables-off output (itself byte-identical to the pre-change
    converter: the tables only add data fields)."""
    named = _convert(tmp_path / "named")
    default = _convert(tmp_path / "default", regulation_default_scope="all")
    off = _convert(
        tmp_path / "off",
        travel_time_table="none",
        regulation_ponds_table="none",
    )
    assert (tmp_path / "default" / "Flow" / "discharge.parquet").read_bytes() == (
        tmp_path / "off" / "Flow" / "discharge.parquet"
    ).read_bytes()
    text = json.dumps(off)
    assert not any(f'"{field}"' in text for field in _DATA_FIELDS)
    assert named == off
    turbines = {t["name"]: t for t in default["system"]["turbine_array"]}
    assert turbines["TurbineA"]["regulation_source"] == "assumed_4h"
    assert "regulation_volume" not in turbines["LakeA"]  # embalse
    for tur in default["system"]["turbine_array"]:
        for field in _DATA_FIELDS:
            tur.pop(field, None)
    assert default == off


@pytest.mark.integration
def test_matching_tables_fill_fields_only(tmp_path: Path) -> None:
    """Tables naming the case's plants add data fields and nothing else."""
    travel = tmp_path / "tt.csv"
    travel.write_text(
        "element,link,travel_time_h\nLakeA,turbined,2\n", encoding="utf-8"
    )
    ponds = _ponds(tmp_path, "TurbineA,0.3,0.05,daily,40,1.5,src\n")
    off = _convert(
        tmp_path / "off", travel_time_table="none", regulation_ponds_table="none"
    )
    on = _convert(
        tmp_path / "on",
        travel_time_table=str(travel),
        regulation_ponds_table=str(ponds),
        regulation_default_hours=0,
    )
    turbines = {t["name"]: t for t in on["system"]["turbine_array"]}
    assert turbines["LakeA"]["travel_time"] == 2.0
    assert turbines["TurbineA"]["regulation_volume"] == pytest.approx(0.3)
    assert turbines["TurbineA"]["regulation_vmin"] == pytest.approx(0.05)
    assert turbines["TurbineA"]["regulation_cycle"] == "daily"
    assert turbines["TurbineA"]["regulation_energy"] == pytest.approx(40.0)
    assert turbines["TurbineA"]["regulation_source"] == "documented"
    assert "regulation_volume" not in turbines["HydroRoR"]  # default off
    for tur in on["system"]["turbine_array"]:
        for field in _DATA_FIELDS:
            tur.pop(field, None)
    assert on == off


@pytest.mark.integration
def test_topology_override_on_case(tmp_path: Path) -> None:
    """End to end: pasada HydroRoR routed into TurbineA, report written."""
    table = tmp_path / "topo.csv"
    table.write_text(
        "kind,plant,downstream,subtract_inflow,apply,plant_pf,verdict\n"
        "series,HydroRoR,TurbineA,false,true,2.0,missing series\n"
        "series,LakeA,TurbineA,false,true,,conflict\n"
        "review,TurbineA,,,false,,unverified\n",
        encoding="utf-8",
    )
    out = tmp_path / "topo"
    data = _convert(
        out,
        topology_override=str(table),
        travel_time_table="none",
        regulation_ponds_table="none",
    )
    turbines = {t["name"]: t for t in data["system"]["turbine_array"]}
    assert turbines["HydroRoR"]["junction_a"] == "HydroRoR"
    assert turbines["HydroRoR"]["junction_b"] == "TurbineA"
    assert turbines["HydroRoR"]["production_factor"] == pytest.approx(2.0)
    flows = {f["name"]: f for f in data["system"]["flow_array"]}
    assert flows["HydroRoR"]["discharge"] == pytest.approx(7.5)  # 15 / 2
    report = json.loads((out / "topology_override_report.json").read_text())
    assert len(report["applied"]) == 1
    assert "conflict" in report["skipped"][0]["reason"]
    assert report["not_applied_review"][0]["row"] == "review:TurbineA->"
    assert report["water_balance"]["residual_hm3"] == pytest.approx(0.0, abs=1e-9)


def _centrals(*rows: tuple[str, str, float]) -> Any:
    return SimpleNamespace(
        centrals=[{"name": n, "type": t, "pmax": p} for n, t, p in rows]
    )


def _default_planning() -> dict[str, Any]:
    return {
        "system": {
            "turbine_array": [
                {
                    "name": "S",
                    "junction_a": "S",
                    "production_factor": 2.0,
                    "capacity": 50.0,
                },
                {"name": "P", "flow": "P", "production_factor": 1.0},
                {"name": "DOC", "junction_a": "DOC", "production_factor": 1.0},
                {"name": "B1", "junction_a": "B1", "production_factor": 1.0},
                {
                    "name": "CAP",
                    "junction_a": "CAP",
                    "production_factor": 1.0,
                    "capacity": 100.0,
                },
                {"name": "DAM", "junction_a": "DAM", "production_factor": 1.0},
                {"name": "ZERO", "junction_a": "ZERO", "production_factor": 1.0},
                {"name": "T", "junction_a": "T", "production_factor": 1.0},
            ],
            "reservoir_array": [{"name": "DAM", "junction": "DAM"}],
        }
    }


def test_default_hours_rule() -> None:
    """4 h at Qmax: default, the usable-volume cap, b1_evidence, the opt-out."""
    parser = _centrals(
        ("S", "serie", 100.0),  # Qmax 50 m3/s -> 4*50*0.0036 = 0.72 hm3
        ("P", "pasada", 10.0),  # Qmax 10 -> 0.144 hm3
        ("DOC", "serie", 10.0),
        ("B1", "serie", 10.0),
        ("CAP", "serie", 100.0),  # 1.44 hm3 capped at 0.5
        ("DAM", "serie", 10.0),  # intake already a Reservoir
        ("ZERO", "serie", 0.0),
        ("T", "termica", 10.0),
        ("GHOST", "serie", 10.0),
    )
    table = {
        "DOC": PondEntry(0.3),
        "B1": PondEntry(None, pond_class="b1_evidence"),
        "CAP": PondEntry(None, usable=0.5),
    }
    planning = _default_planning()
    written = apply_regulation_ponds(
        planning,
        table,
        central_parser=parser,
        default_hours=4.0,
        promoted={"DAM"},
        default_scope="all",
    )
    tur = {t["name"]: t for t in planning["system"]["turbine_array"]}
    assert written == {"documented": ["DOC"], "assumed": ["S", "P", "CAP"]}
    # S has a scalar capacity: hours only (gtopt derives the volume)
    assert tur["S"]["regulation_hours"] == pytest.approx(4.0)
    assert "regulation_volume" not in tur["S"]
    # CAP (capacity, capped): the capped volume only
    assert tur["CAP"]["regulation_volume"] == pytest.approx(0.5)
    assert "regulation_hours" not in tur["CAP"]
    # P (no capacity): both, consistent
    assert tur["P"]["regulation_volume"] == pytest.approx(0.144)
    assert "regulation_hours" not in tur["DOC"]
    assert regulation_hours(0.72, 50.0) == pytest.approx(4.0)
    assert regulation_volume_of(4.0, 50.0) == pytest.approx(0.72)
    assert tur["S"]["regulation_source"] == "assumed_4h"
    assert tur["S"]["regulation_cycle"] == "daily"
    assert tur["P"]["regulation_hours"] == pytest.approx(4.0)
    assert tur["DOC"]["regulation_source"] == "documented"
    for name in ("B1", "DAM", "ZERO", "T"):
        assert "regulation_volume" not in tur[name]
        assert "regulation_hours" not in tur[name]
    assert assumed_regulation_volume(100.0, 2.0, 6.0, None) == pytest.approx(1.08)

    off = _default_planning()
    written = apply_regulation_ponds(
        off,
        table,
        central_parser=parser,
        default_hours=0,
        promoted={"DAM"},
        default_scope="all",
    )
    assert not written["assumed"]
    assert all(
        "regulation_volume" not in t and "regulation_hours" not in t
        for t in off["system"]["turbine_array"]
        if t["name"] != "DOC"
    )


def test_default_hours_option_marks_source() -> None:
    planning = _default_planning()
    summary = apply_hydro_tables(
        planning,
        {
            "travel_time_table": "none",
            "regulation_default_hours": 2.5,
            "regulation_default_scope": "all",
        },
        _centrals(("S", "serie", 100.0)),
    )
    tur = planning["system"]["turbine_array"][0]
    assert tur["regulation_source"] == "assumed_2.5h"
    assert tur["regulation_hours"] == pytest.approx(2.5)
    assert summary["regulation_ponds"]["assumed"] == 1


@pytest.mark.parametrize(
    "row",
    ["A,,,,,,bogus,\n", "A,,,,,,,-1\n", "A,,0.1,,,,b1_evidence,\n"],
)
def test_load_regulation_ponds_bad_class_rows(tmp_path: Path, row: str) -> None:
    path = tmp_path / "ponds.csv"
    path.write_text(
        "plant,regulation_volume_hm3,regulation_vmin_hm3,regulation_cycle,"
        "regulation_energy_mwh,real_production_factor,regulation_class,"
        "usable_volume_hm3\n" + row,
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match="bad pond row"):
        load_regulation_ponds(path)


def test_pasada_volume_scaled_by_real_pf(caplog: pytest.LogCaptureFixture) -> None:
    """A PLP pasada's flows are MW-equivalent: the physical hm³ is scaled
    by real_pf / production_factor; no real pf -> not written (warning)."""
    planning: dict[str, Any] = {
        "system": {
            "turbine_array": [
                {"name": "PA", "flow": "PA", "production_factor": 1.0},
                {"name": "PB", "flow": "PB", "production_factor": 1.0},
                {"name": "PH", "junction_a": "PH", "production_factor": 2.0},
                {"name": "SE", "junction_a": "SE", "production_factor": 0.5},
            ]
        }
    }
    parser = _centrals(
        ("PA", "pasada", 10.0),
        ("PB", "pasada", 10.0),
        ("PH", "pasada", 10.0),  # made physical: production_factor = real pf
        ("SE", "serie", 10.0),
    )
    table = {
        "PA": PondEntry(0.5, vmin=0.1, real_pf=2.0, note="IBENER"),
        "PB": PondEntry(0.5),
        "PH": PondEntry(0.5, real_pf=2.0),
        "SE": PondEntry(0.5, real_pf=0.7),
    }
    with caplog.at_level(logging.WARNING):
        written = apply_regulation_ponds(planning, table, central_parser=parser)
    tur = {t["name"]: t for t in planning["system"]["turbine_array"]}
    assert sorted(written["documented"]) == ["PA", "PH", "SE"]
    assert tur["PA"]["regulation_volume"] == pytest.approx(1.0)
    assert tur["PA"]["regulation_vmin"] == pytest.approx(0.2)
    assert tur["PA"]["regulation_source"] == "documented; IBENER"
    assert "regulation_volume" not in tur["PB"]
    assert "PB has no real production factor" in caplog.text
    assert tur["PH"]["regulation_volume"] == pytest.approx(0.5)
    assert tur["SE"]["regulation_volume"] == pytest.approx(0.5)


def test_no_pond_and_assumed_note() -> None:
    """``no_pond`` stays at 0 like b1; an assumed row's note (a condition)
    is appended to ``assumed_<H>h``."""
    parser = _centrals(("S", "serie", 100.0), ("DOC", "serie", 10.0))
    table = {
        "S": PondEntry(None, pond_class="assumed", note="conditional: x"),
        "DOC": PondEntry(None, pond_class="no_pond", note="shares a pond"),
    }
    planning = _default_planning()
    written = apply_regulation_ponds(
        planning, table, central_parser=parser, default_hours=4.0
    )
    tur = {t["name"]: t for t in planning["system"]["turbine_array"]}
    assert written == {"documented": [], "assumed": ["S"]}
    assert tur["S"]["regulation_source"] == "assumed_4h; conditional: x"
    assert "regulation_hours" not in tur["DOC"]
    assert table["DOC"].no_flexibility


def test_load_regulation_ponds_note_and_bad_pf(tmp_path: Path) -> None:
    header = (
        "plant,regulation_volume_hm3,regulation_vmin_hm3,regulation_cycle,"
        "regulation_energy_mwh,real_production_factor,regulation_class,"
        "usable_volume_hm3,regulation_note,source\n"
    )
    path = tmp_path / "ponds.csv"
    path.write_text(header + "M,,,,,1.1,no_pond,,shares P,u\n", encoding="utf-8")
    entry = load_regulation_ponds(path)["M"]
    assert entry == PondEntry(None, pond_class="no_pond", note="shares P", real_pf=1.1)
    path.write_text(header + "M,1,,,,-2,,,,\n", encoding="utf-8")
    with pytest.raises(ValueError, match="bad pond row"):
        load_regulation_ponds(path)


def test_canal_fed_mariposas_lircay_have_no_pond() -> None:
    """Owner decision: MARIPOSAS and LIRCAY (fed by the Colbún Maule Norte
    canals) get no regulation pond and no default 4 h, only the
    --topology-override routing."""
    table = load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE)
    names = ("MARIPOSAS", "LIRCAY")
    planning: dict[str, Any] = {
        "system": {
            "turbine_array": [
                {"name": n, "junction_a": n, "production_factor": 1.0} for n in names
            ]
        }
    }
    parser = _centrals(*((n, "pasada", 10.0) for n in names))
    written = apply_regulation_ponds(
        planning, table, central_parser=parser, default_hours=4.0
    )
    assert written == {"documented": [], "assumed": []}
    for tur in planning["system"]["turbine_array"]:
        assert table[tur["name"]].no_flexibility
        assert tur.get("regulation_volume", 0.0) == 0.0
        assert "regulation_hours" not in tur
        assert "canal-fed" in (table[tur["name"]].note or "")


def _guard_planning(**extra: Any) -> dict[str, Any]:
    system: dict[str, Any] = {
        "turbine_array": [
            {"name": "A", "junction_a": "JA", "production_factor": 1.0},
            {"name": "B", "junction_a": "JB", "production_factor": 1.0},
        ],
    }
    system.update(extra)
    return {"system": system}


def test_guard_pond_row_names_embalse() -> None:
    """(a) a pond row naming a PLP embalse is an error."""
    parser = _centrals(("A", "embalse", 10.0), ("B", "serie", 10.0))
    with pytest.raises(ValueError, match=r"\['A'\] name PLP embalse"):
        apply_regulation_ponds(
            _guard_planning(), {"A": PondEntry(1.0)}, central_parser=parser
        )


def test_guard_two_ponds_same_intake() -> None:
    """(b) two ponds on one intake junction are an error, documented or
    assumed alike."""
    planning = _guard_planning()
    planning["system"]["turbine_array"][1]["junction_a"] = "JA"
    parser = _centrals(("A", "serie", 10.0), ("B", "serie", 10.0))
    with pytest.raises(ValueError, match="same intake junction 'JA'"):
        apply_regulation_ponds(
            planning,
            {"A": PondEntry(1.0), "B": PondEntry(None, pond_class="assumed")},
            central_parser=parser,
            default_hours=4.0,
        )


def test_guard_two_reservoirs_same_junction() -> None:
    """(b) two Reservoirs (two promotions, or a promotion on an embalse)
    sharing a junction are an error."""
    planning = _guard_planning(
        reservoir_array=[
            {"name": "A", "junction": "JA"},
            {"name": "A2", "junction": "JA"},
        ]
    )
    with pytest.raises(ValueError, match="share the junction 'JA'"):
        apply_regulation_ponds(planning, {})


def test_guard_pond_on_existing_reservoir() -> None:
    """(c) a pond on an intake that holds a Reservoir is an error unless
    the plant itself is the --ror-as-reservoirs promotion (it wins)."""
    parser = _centrals(("A", "serie", 10.0), ("B", "serie", 10.0))
    embalse = _guard_planning(reservoir_array=[{"name": "EMB", "junction": "JA"}])
    with pytest.raises(ValueError, match="already holds the Reservoir 'EMB'"):
        apply_regulation_ponds(embalse, {"A": PondEntry(1.0)}, central_parser=parser)
    # assumed (default hours) on another plant's promotion: also an error
    other = _guard_planning(reservoir_array=[{"name": "B", "junction": "JA"}])
    with pytest.raises(ValueError, match="already holds the Reservoir 'B'"):
        apply_regulation_ponds(
            other,
            {"A": PondEntry(None, pond_class="assumed")},
            central_parser=parser,
            default_hours=4.0,
            promoted={"B"},
        )
    own = _guard_planning(reservoir_array=[{"name": "A", "junction": "JA"}])
    written = apply_regulation_ponds(
        own,
        {"A": PondEntry(1.0), "B": PondEntry(None, pond_class="assumed")},
        central_parser=parser,
        default_hours=4.0,
        promoted={"A"},
    )
    assert written == {"documented": [], "assumed": ["B"]}
    assert "regulation_volume" not in own["system"]["turbine_array"][0]


def test_guard_absent_plant_strict_only(caplog: pytest.LogCaptureFixture) -> None:
    """(d) an explicit table naming a plant absent from plpcnfce is an
    error; the packaged table (non-strict) only logs."""
    parser = _centrals(("A", "serie", 10.0))
    table = {"GHOST": PondEntry(1.0)}
    with pytest.raises(ValueError, match=r"\['GHOST'\] name no PLP central"):
        apply_regulation_ponds(
            _guard_planning(), table, central_parser=parser, strict=True
        )
    with caplog.at_level(logging.DEBUG):
        written = apply_regulation_ponds(
            _guard_planning(), table, central_parser=parser
        )
    assert written == {"documented": [], "assumed": []}
    assert "no turbine GHOST" in caplog.text


def test_explicit_table_strict_on_case(tmp_path: Path) -> None:
    """(d) end to end: --regulation-ponds-table with an unknown plant fails."""
    table = tmp_path / "ponds.csv"
    table.write_text("plant,regulation_volume_hm3\nNOT_A_PLANT,1\n", encoding="utf-8")
    with pytest.raises(RuntimeError, match="NOT_A_PLANT"):
        _convert(
            tmp_path / "out",
            regulation_ponds_table=str(table),
            travel_time_table="none",
        )


def test_duplicate_reservoir_junction_checked_with_tables_off() -> None:
    planning = _guard_planning(
        reservoir_array=[
            {"name": "A", "junction": "JA"},
            {"name": "B", "junction": "JA"},
        ]
    )
    with pytest.raises(ValueError, match="share the junction"):
        apply_hydro_tables(
            planning, {"travel_time_table": "none", "regulation_ponds_table": "none"}
        )


def test_default_scope_named_only_assumed_rows() -> None:
    """Owner scope: the default hours land only on rows of class
    ``assumed`` (own named reservoir); ``all`` keeps the earlier rule."""
    parser = _centrals(("S", "serie", 100.0), ("P", "pasada", 10.0))
    table = {"P": PondEntry(None, pond_class="assumed")}
    planning = _default_planning()
    written = apply_regulation_ponds(
        planning, table, central_parser=parser, default_hours=4.0
    )
    assert written == {"documented": [], "assumed": ["P"]}
    planning = _default_planning()
    written = apply_regulation_ponds(
        planning, table, central_parser=parser, default_hours=4.0, default_scope="all"
    )
    assert written == {"documented": [], "assumed": ["S", "P"]}
    with pytest.raises(ValueError, match="regulation_default_scope"):
        apply_hydro_tables(
            _default_planning(),
            {"travel_time_table": "none", "regulation_default_scope": "bogus"},
        )


#: Owner decision: the plp_2y plants with their own named reservoir and no
#: documented volume -- the only ones the 4 h default applies to.
#: After the CEN-meter validation (e4392fa8f9): PULLINQUE measured 0.98
#: hm3, RIO_HUASCO b1, CONVENTO_VIEJO an irrigation dam (no pond).
PLP_2Y_ASSUMED = {"NUBLE"}


def test_packaged_assumed_set_is_the_owner_list() -> None:
    """The packaged table marks exactly the owner's list as ``assumed``;
    canal-fed, b1 and no_pond plants have no flexibility."""
    table = load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE)
    assumed = {n for n, e in table.items() if e.pond_class == "assumed"}
    assert assumed == PLP_2Y_ASSUMED
    for name in (
        "MARIPOSAS",
        "LIRCAY",
        "MAMPIL",
        "ISLA",
        "CURILLINQUE",
        "LOMA_ALTA",
        "RUCUE",
        "QUILLECO",
        "LAJA_I",
        "ANCOA",
        "DIGUA",
    ):
        assert table[name].no_flexibility, name


def test_plp_2y_assumed_set(tmp_path: Path) -> None:
    """On the real plp_2y central list the default-hours rule lands on
    exactly the owner's list (needs GTOPT_CASES_DIR)."""
    import lzma  # noqa: PLC0415
    import os  # noqa: PLC0415

    from plp2gtopt.central_parser import CentralParser  # noqa: PLC0415

    root = os.environ.get("GTOPT_CASES_DIR")
    src = (
        Path(root) / "chile/medium_long_term/plp_2y/source/plpcnfce.dat.xz"
        if root
        else None
    )
    if src is None or not src.is_file():
        pytest.skip("plp_2y source not available (GTOPT_CASES_DIR)")
    dat = tmp_path / "plpcnfce.dat"
    dat.write_bytes(lzma.open(src).read())
    parser = CentralParser(dat)
    parser.parse()
    planning: dict[str, Any] = {
        "system": {
            "turbine_array": [
                {"name": c["name"], "junction_a": c["name"], "production_factor": 1.0}
                for c in parser.centrals
                if c["type"] in ("serie", "pasada", "embalse")
            ]
        }
    }
    written = apply_regulation_ponds(
        planning,
        load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE),
        central_parser=parser,
        default_hours=4.0,
    )
    assert set(written["assumed"]) == PLP_2Y_ASSUMED


def test_packaged_validation_classes() -> None:
    """Validation classes of the packaged table (validation_plan §13)."""
    table = load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE)
    assert table["COSAPILLA"].pond_class == "b1_evidence"
    assert table["RIO_HUASCO"].pond_class == "b1_evidence"
    assert table["CONVENTO_VIEJO"].pond_class == "no_pond"
    assert "irrigation dam" in (table["CONVENTO_VIEJO"].note or "")
    # ISLA: the 0.5 hm3 candidate was rejected (Infotécnica 'No Aplica',
    # Enel memoria, Sentinel-2, meters): run-of-river, no pond.
    isla = table["ISLA"]
    assert isla.pond_class == "no_pond"
    assert isla.volume is None
    assert isla.applied_volume is None and isla.no_flexibility
    assert "No Aplica" in (isla.note or "")
    for name, volume in (
        ("RUCATAYO", 0.8),
        ("PULLINQUE", 0.98),
        ("ABANICO", 0.30),
        ("LA_HIGUERA", 0.24),
        ("SAUZAL", 0.1),
        ("LICAN", 0.13),
        ("SAN_ANDRES", 0.08),
    ):
        assert table[name].applied_volume == pytest.approx(volume), name
    assert table["RUCATAYO"].pond_class == "measured"
    assert "placeholder" in (table["PULELFU"].note or "")


def test_packaged_energy_is_the_own_energy() -> None:
    """regulation_energy_mwh = V·1e6·pf/3600 (own energy, never cascade):
    MACHICURA 13 hm3 x 0.3393 -> 1225.2 MWh, ANTUCO 1.0 x 1.6 -> 444.4."""
    table = load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE)
    assert table["MACHICURA"].energy == pytest.approx(1225.25, abs=0.01)
    assert table["ANTUCO"].energy == pytest.approx(444.444, abs=0.01)
    for name, entry in table.items():
        if entry.volume and entry.real_pf:
            own = entry.volume * 1e6 * entry.real_pf / 3600.0
            assert entry.energy == pytest.approx(own, rel=1e-5), name


def test_candidate_row_is_never_applied() -> None:
    """A candidate pond writes nothing and blocks the default hours."""
    planning = {
        "system": {
            "turbine_array": [
                {"name": "C", "junction_a": "C", "production_factor": 1.0}
            ]
        }
    }
    parser = SimpleNamespace(centrals=[{"name": "C", "type": "serie", "pmax": 10.0}])
    written = apply_regulation_ponds(
        planning,
        {"C": PondEntry(0.5, pond_class="candidate")},
        central_parser=parser,
        default_hours=4.0,
        default_scope="all",
    )
    assert written == {"documented": [], "assumed": []}
    assert "regulation_volume" not in planning["system"]["turbine_array"][0]


def test_regulation_ponds_cyclic_converts_pond_pasadas(tmp_path: Path) -> None:
    """--regulation-ponds cyclic: model_options.regulation_ponds = cyclic
    and the pond pasada becomes a junction plant (physical m3/s, real pf),
    so its pond has an intake; off leaves the plant and options alone;
    a pond pasada without a real pf is an error."""
    table = tmp_path / "ponds.csv"
    table.write_text(
        "plant,regulation_volume_hm3,real_production_factor\nHydroRoR,0.1,2.0\n",
        encoding="utf-8",
    )
    common = {
        "regulation_ponds_table": str(table),
        "travel_time_table": "none",
        "regulation_default_hours": 0.0,
    }
    off = _convert(tmp_path / "off", **common)
    tur_off = {t["name"]: t for t in off["system"]["turbine_array"]}["HydroRoR"]
    assert "flow" in tur_off
    assert "regulation_ponds" not in off["options"].get("model_options", {})

    on = _convert(tmp_path / "on", regulation_ponds="cyclic", **common)
    assert on["options"]["model_options"]["regulation_ponds"] == "cyclic"
    tur = {t["name"]: t for t in on["system"]["turbine_array"]}["HydroRoR"]
    assert "flow" not in tur and tur["junction_a"] == "HydroRoR"
    assert tur["production_factor"] == pytest.approx(2.0)
    assert tur["regulation_volume"] == pytest.approx(0.1)  # physical hm3

    table.write_text(
        "plant,regulation_volume_hm3\nHydroRoR,0.1\n",
        encoding="utf-8",
    )
    with pytest.raises((ValueError, RuntimeError), match="intake junction"):
        _convert(tmp_path / "bad", regulation_ponds="cyclic", **common)
    with pytest.raises((ValueError, RuntimeError), match="regulation_ponds"):
        _convert(tmp_path / "mode", regulation_ponds="weekly", **common)
