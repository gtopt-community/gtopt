# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro network tables on a PLEXOS conversion (:mod:`plexos2gtopt._hydro_network`).

A synthetic PLEXOS-like planning (the shapes the plexos2gtopt writer emits:
``[[stage]]`` generator profiles, ``[[[scenario]]]`` inflows, CMD storages)
and small private tables exercise the name map, the travel-time
translation, the ponds and their guards, the opt-in projection and the
byte-identity of the default output.
"""

from __future__ import annotations

import copy
import csv
import json
import logging
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from gtopt_shared.hydro_network import (
    DEFAULT_PLEXOS_HYDRO_MAP,
    DEFAULT_REGULATION_PONDS_TABLE,
    DEFAULT_TOPOLOGY_OVERRIDE_TABLE,
    DEFAULT_TRAVEL_TIME_TABLE,
    PondEntry,
    load_regulation_ponds,
    load_topology_override,
)
from gtopt_shared.water_travel import TravelTimeEntry, load_travel_time_table
from plexos2gtopt import main as main_module
from plexos2gtopt._hydro_network import (
    REPORT_NAME,
    HydroMap,
    MapRow,
    _Blocks,
    _model_option_flag,
    apply_plexos_hydro_network,
    apply_plexos_ponds,
    load_hydro_map,
    mapping_coverage,
    seed_initial_transit,
    translate_travel_table,
)
from plexos2gtopt.main import main
from plexos2gtopt.tests.test_cli_and_loader import _make_dir_bundle

NB = 48  # two days of hourly blocks

_MAP_COLS = [
    "plexos_class",
    "plexos_object",
    "plant",
    "role",
    "match",
    "travel_key",
    "on_waterway",
    "plp_downstream",
    "plp_path",
    "real_pf",
    "qmax_m3s",
    "note",
]
_MAP_ROWS = [
    # generator, plant, role, travel_key, on_waterway, plp_downstream, pf, qmax
    ("generator", "UP_G", "UP", "ror_profile", "", "", "", "2.0", "10"),
    ("generator", "OFF_G", "OFF", "ror_profile", "", "", "", "1.0", ""),
    ("generator", "DN_G", "DN", "ror_profile", "", "", "", "1.0", "40"),
    ("generator", "FED_G", "FED", "ror_profile", "", "FILT", "RES", "0.5", ""),
    ("generator", "NOPF_G", "NOPF", "ror_profile", "", "", "DN", "", ""),
    ("generator", "LAT_G", "LAT", "ror_profile", "", "", "RES", "1.0", ""),
    ("generator", "POND_G", "POND", "ror_profile", "", "", "", "1.0", "5"),
    ("generator", "LONE_G", "LONE", "ror_profile", "", "", "", "1.0", ""),
    ("generator", "RES_U1", "RES", "plexos_turbine", "", "", "", "1.5", ""),
    ("generator", "PP_U1", "PLANTP", "plexos_turbine", "", "", "", "1.0", ""),
    ("generator", "INT_U1", "INTK", "plexos_turbine", "", "", "", "1.0", "8"),
    ("generator", "ODD", "", "unmapped", "", "", "", "", ""),
    ("storage", "RES", "RES", "reservoir", "", "", "", "", ""),
    ("storage", "PONDST", "PLANTP", "reservoir_pond", "", "", "", "", ""),
    ("junction", "J_INT", "INTK", "plant_intake", "", "", "", "", ""),
    ("waterway", "FILT", "RES", "filtration", "waterway:filt_RES", "", "", "", ""),
    ("waterway", "Vert_RES", "RES", "spill", "spill:RES", "", "", "", ""),
]


def _write_map(path: Path, rows: list[tuple[str, ...]] | None = None) -> Path:
    with open(path, "w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(_MAP_COLS)
        for r in rows if rows is not None else _MAP_ROWS:
            cls, obj, plant, role, key, onw, down, pf, qmax = r
            w.writerow(
                [cls, obj, plant, role, "exact", key, onw, down, "", pf, qmax, ""]
            )
    return path


def _write_csv(path: Path, header: list[str], rows: list[list[Any]]) -> Path:
    with open(path, "w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(header)
        w.writerows(rows)
    return path


@pytest.fixture(name="tables")
def _tables(tmp_path: Path) -> dict[str, Any]:
    """Private map / override / ponds / travel tables."""
    over = _write_csv(
        tmp_path / "override.csv",
        ["kind", "plant", "downstream", "canal_from", "canal_to", "subtract_inflow"],
        [
            ["series", "UP", "OFF", "", "", "true"],
            ["series", "OFF", "DN", "", "", "true"],
            ["series", "RES", "DN", "", "", "true"],
            ["series", "GHOST", "DN", "", "", "true"],
            ["series", "LONE", "NOWHERE", "", "", "true"],
            ["series", "NOPF", "DN", "", "", "true"],
            ["insert", "DN", "", "CANAL_A", "CANAL_B", ""],
        ],
    )
    ponds = _write_csv(
        tmp_path / "ponds.csv",
        ["plant", "regulation_volume_hm3", "regulation_class", "regulation_note"],
        [
            ["UP", "0.5", "documented", ""],
            ["PLANTP", "2.0", "documented", ""],
            ["RES", "3.0", "documented", ""],
            ["POND", "", "assumed", "estanque"],
            ["DN", "", "b1_evidence", ""],
            ["INTK", "", "assumed", ""],
        ],
    )
    travel = _write_csv(
        tmp_path / "travel.csv",
        ["element", "link", "travel_time_h", "topology"],
        [
            ["UP", "turbined", "1.0", "proposed_fix"],
            ["RES", "turbined", "2.0", "plp"],
            ["filt_RES", "waterway", "0.5", "plp"],
            ["RES", "spill", "1.0", "plp"],
            ["UP", "spill", "0.5", "proposed_fix"],
            ["NOTHERE", "turbined", "1.0", "plp"],
        ],
    )
    return {
        "hydro_map": str(_write_map(tmp_path / "map.csv")),
        "topology_override": str(over),
        "regulation_ponds_table": str(ponds),
        "travel_time_table": str(travel),
    }


def _read_rows(path: str) -> list[list[str]]:
    with open(path, newline="", encoding="utf-8") as fh:
        return list(csv.reader(fh))


def _profile(values: list[float]) -> list[list[float]]:
    return [list(values)]


def _planning() -> dict[str, Any]:
    """A PLEXOS-writer-shaped planning (one stage, one scenario, 48 h)."""
    day1 = [1.0] * 24
    up = [4.0 if h % 24 >= 18 else 2.0 for h in range(NB)]  # MW, pf 2
    dn = [3.0] * NB  # MW, pf 1: 3 m³/s (holds UP's water)
    return {
        "options": {"model_options": {"demand_fail_cost": 1000.0}},
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(NB)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": NB}],
            "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
        },
        "system": {
            "generator_array": [
                {"uid": 1, "name": "UP_G", "pmax": _profile(up)},
                {"uid": 2, "name": "OFF_G", "pmax": 0.0},
                {"uid": 3, "name": "DN_G", "pmax": _profile(dn)},
                {"uid": 4, "name": "FED_G", "pmax": 2.0},
                {"uid": 5, "name": "NOPF_G", "pmax": 1.0},
                {"uid": 6, "name": "LAT_G", "pmax": 1.0},
                {"uid": 7, "name": "POND_G", "pmax": _profile(day1 + day1)},
                {"uid": 8, "name": "LONE_G", "pmax": 1.0},
                {"uid": 9, "name": "RES_U1", "pmax": 30.0},
                {"uid": 10, "name": "PP_U1", "pmax": 10.0},
                {"uid": 11, "name": "INT_U1", "pmax": 8.0},
                {"uid": 12, "name": "ODD", "pmax": 1.0, "type": "renewable:hydro"},
            ],
            "junction_array": [
                {"uid": 1, "name": "RES"},
                {"uid": 2, "name": "PONDST"},
                {"uid": 3, "name": "J_INT"},
                {"uid": 4, "name": "SEA", "drain": True},
            ],
            "reservoir_array": [
                {
                    "uid": 1,
                    "name": "RES",
                    "junction": "RES",
                    "emin": 0.0,
                    "emax": 900.0,
                },
                {
                    "uid": 2,
                    "name": "PONDST",
                    "junction": "PONDST",
                    "flow_conversion_rate": 1.0 / 24.0,
                    "emin": 10.0,
                    "emax": 20.0,
                    "eini": 19.0,
                    "efin": 10.0,
                },
            ],
            "waterway_array": [
                {"uid": 1, "name": "FILT", "junction_a": "RES", "junction_b": "SEA"},
                {
                    "uid": 2,
                    "name": "Vert_RES",
                    "junction_a": "RES",
                    "junction_b": "SEA",
                },
            ],
            "turbine_array": [
                {
                    "uid": 1,
                    "name": "turbine_RES_U1",
                    "generator": "RES_U1",
                    "junction_a": "RES",
                    "junction_b": "SEA",
                    "production_factor": 1.5,
                },
                {
                    "uid": 2,
                    "name": "turbine_PP_U1",
                    "generator": "PP_U1",
                    "junction_a": "PONDST",
                    "production_factor": 1.0,
                },
                {
                    "uid": 3,
                    "name": "turbine_INT_U1",
                    "generator": "INT_U1",
                    "junction_a": "J_INT",
                    "junction_b": "SEA",
                    "production_factor": 1.0,
                },
            ],
            "flow_array": [
                {
                    "uid": 1,
                    "name": "inflow_RES",
                    "junction": "RES",
                    "discharge": [[[50.0] * NB]],
                }
            ],
        },
    }


def _opts(tables: dict[str, Any], **extra: Any) -> dict[str, Any]:
    return {**tables, **extra}


def _by_name(planning: dict[str, Any], key: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in planning["system"][key]}


# ---------------------------------------------------------------------------
# Name map
# ---------------------------------------------------------------------------


def test_load_hydro_map_lookups(tables: dict[str, Any]) -> None:
    hmap = load_hydro_map(tables["hydro_map"])
    assert hmap.gen_plant["RES_U1"] == "RES"
    assert hmap.plant_junction["RES"] == "RES"
    assert hmap.plant_junction["INTK"] == "J_INT"
    assert hmap.pond_storage == {"PLANTP": "PONDST"}
    assert hmap.travel_waterways["spill:RES"] == ["Vert_RES"]
    assert hmap.unmapped() == ["ODD"]
    row = hmap.plant_row("UP")
    assert row is not None and row.real_pf == pytest.approx(2.0)
    assert hmap.plant_row("NOBODY") is None


@pytest.mark.parametrize(
    ("rows", "match"),
    [
        ([("bogus", "X", "X", "", "", "", "", "", "")], "bad or duplicate"),
        (
            [
                ("generator", "X", "X", "", "", "", "", "", ""),
                ("generator", "X", "X", "", "", "", "", "", ""),
            ],
            "bad or duplicate",
        ),
        ([("generator", "X", "X", "", "", "", "", "-1", "")], "real_pf"),
    ],
)
def test_load_hydro_map_rejects(
    tmp_path: Path, rows: list[tuple[str, ...]], match: str
) -> None:
    with pytest.raises(ValueError, match=match):
        load_hydro_map(_write_map(tmp_path / "m.csv", rows))


def test_load_hydro_map_missing_column_and_blank_rows(tmp_path: Path) -> None:
    bad = _write_csv(tmp_path / "bad.csv", ["plexos_class", "plant"], [["x", "y"]])
    with pytest.raises(ValueError, match="missing column"):
        load_hydro_map(bad)
    ok = _write_csv(
        tmp_path / "ok.csv",
        ["plexos_class", "plexos_object", "plant"],
        [["", "", ""], ["generator", "G", "P"]],
    )
    assert load_hydro_map(ok).gen_plant == {"G": "P"}


def test_mapping_coverage(tables: dict[str, Any]) -> None:
    planning = _planning()
    planning["system"]["generator_array"].append(
        {"name": "NEW_HYDRO", "type": "renewable:hydro"}
    )
    planning["system"]["reservoir_array"].append({"name": "EXTRA"})
    planning["system"]["waterway_array"].append({"name": "NEW_WW"})
    cov = mapping_coverage(load_hydro_map(tables["hydro_map"]), planning["system"])
    assert cov["generators_unmapped"] == ["NEW_HYDRO", "ODD"]
    assert cov["generators_not_in_map"] == ["NEW_HYDRO"]
    assert cov["storages_not_in_map"] == ["EXTRA"]
    assert cov["waterways_not_in_map"] == ["NEW_WW"]


# ---------------------------------------------------------------------------
# Travel times
# ---------------------------------------------------------------------------


def test_translate_travel_table(tables: dict[str, Any]) -> None:
    planning = _planning()
    table = load_travel_time_table(tables["travel_time_table"])
    hmap = load_hydro_map(tables["hydro_map"])
    out, unmatched = translate_travel_table(table, hmap, planning["system"])
    assert out[("turbined", "turbine_RES_U1")].travel_time == pytest.approx(2.0)
    assert out[("waterway", "FILT")].travel_time == pytest.approx(0.5)
    assert out[("waterway", "Vert_RES")].travel_time == pytest.approx(1.0)
    assert sorted(unmatched) == ["spill:UP", "turbined:NOTHERE", "turbined:UP"]
    # A projected spill waterway <plant>_ver_override is reached by spill:<plant>.
    planning["system"]["waterway_array"].append({"name": "UP_ver_override"})
    out2, _ = translate_travel_table(
        {("spill", "UP"): TravelTimeEntry(0.5)}, hmap, planning["system"]
    )
    assert ("waterway", "UP_ver_override") in out2


# ---------------------------------------------------------------------------
# Default mode: data only
# ---------------------------------------------------------------------------


def _strip_added(obj: Any) -> Any:
    """Drop the hydro data fields the default mode may add."""
    prefixes = ("travel_", "spill_travel_", "regulation_", "initial_transit")
    if isinstance(obj, dict):
        return {
            k: _strip_added(v) for k, v in obj.items() if not k.startswith(prefixes)
        }
    if isinstance(obj, list):
        return [_strip_added(v) for v in obj]
    return obj


def test_default_mode_only_adds_data_fields(tables: dict[str, Any]) -> None:
    planning = _planning()
    before = copy.deepcopy(planning)
    summary = apply_plexos_hydro_network(planning, _opts(tables))
    assert _strip_added(planning) == before
    turbines = _by_name(planning, "turbine_array")
    assert turbines["turbine_RES_U1"]["travel_time"] == pytest.approx(2.0)
    ww = _by_name(planning, "waterway_array")
    # Seepage has no lag: the filtration waterway stays instantaneous.
    assert "travel_time" not in ww["FILT"]
    assert summary["travel_times"]["seepage_without_lag"] == ["FILT"]
    # Ponds: RES and PLANTP sit on PLEXOS storages -> reported, not written.
    ponds = summary["regulation_ponds"]
    kinds = {p["plant"]: p["kind"] for p in ponds["plexos_storage"]}
    assert kinds == {"PLANTP": "plexos_storage", "RES": "embalse"}
    assert "regulation_volume" not in turbines["turbine_PP_U1"]
    # INTK (assumed, on a junction) gets the default hours from qmax 8.
    assert ponds["assumed"] == ["INTK"]
    assert turbines["turbine_INT_U1"]["regulation_hours"] == pytest.approx(4.0)
    assert turbines["turbine_INT_U1"]["regulation_volume"] == pytest.approx(
        4.0 * 8.0 * 0.0036
    )
    assert "use_water_travel_time" not in planning["options"]["model_options"]
    assert summary["mode"] == "plexos"
    assert "projection" not in summary


def test_tables_off_is_byte_identical(tables: dict[str, Any]) -> None:
    planning = _planning()
    before = json.dumps(planning, sort_keys=True)
    apply_plexos_hydro_network(
        planning,
        _opts(tables, travel_time_table="none", regulation_ponds_table="none"),
    )
    assert json.dumps(planning, sort_keys=True) == before
    planning2 = _planning()
    summary = apply_plexos_hydro_network(planning2, {"hydro_map": "none"})
    assert summary == {"mode": "plexos", "map": "off"}
    assert json.dumps(planning2, sort_keys=True) == before


def test_packaged_tables_default_mode_on_synthetic_case() -> None:
    """The packaged tables run on any case (names absent -> no change)."""
    planning = _planning()
    before = copy.deepcopy(planning)
    summary = apply_plexos_hydro_network(planning, {})
    assert _strip_added(planning) == before
    assert summary["coverage"]["hydro_generators"] == 4  # 3 turbines + ODD


@pytest.mark.parametrize(
    ("value", "expected"),
    [(None, None), (True, True), ("on", True), ("off", False), ("false", False)],
)
def test_model_option_flag(value: Any, expected: bool | None) -> None:
    assert _model_option_flag(value) is expected


def test_use_water_travel_time_writes_only_the_option(tables: dict[str, Any]) -> None:
    on = _planning()
    apply_plexos_hydro_network(on, _opts(tables, use_water_travel_time="on"))
    off = _planning()
    apply_plexos_hydro_network(off, _opts(tables, use_water_travel_time="off"))
    assert on["options"]["model_options"]["use_water_travel_time"] is True
    assert off["options"]["model_options"]["use_water_travel_time"] is False
    on["options"]["model_options"].pop("use_water_travel_time")
    off["options"]["model_options"].pop("use_water_travel_time")
    assert on == off
    with pytest.raises(ValueError, match="use_water_travel_time"):
        _model_option_flag("maybe")


@pytest.mark.parametrize(
    ("key", "value", "match"),
    [
        ("hydro_network", "bogus", "hydro_network"),
        ("regulation_default_scope", "some", "regulation_default_scope"),
    ],
)
def test_bad_options(tables: dict[str, Any], key: str, value: str, match: str) -> None:
    with pytest.raises(ValueError, match=match):
        apply_plexos_hydro_network(_planning(), _opts(tables, **{key: value}))


def test_explicit_travel_table_warns_unmatched(
    tables: dict[str, Any], caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.WARNING):
        apply_plexos_hydro_network(_planning(), _opts(tables))
    assert "no delayable link" not in caplog.text  # translated keys all exist


# ---------------------------------------------------------------------------
# Ponds and guards
# ---------------------------------------------------------------------------


def _pond_hmap() -> HydroMap:
    return HydroMap(
        [
            MapRow("generator", "A_U1", plant="A"),
            MapRow("generator", "A_U2", plant="A"),
            MapRow("generator", "B_G", plant="B", qmax=None),
            MapRow("generator", "C_G", plant="C"),
            MapRow("generator", "D_G", plant="D"),
        ]
    )


def _pond_planning() -> dict[str, Any]:
    return {
        "system": {
            "junction_array": [{"name": n} for n in ("JA", "JB", "JC")],
            "waterway_array": [{"uid": 7, "name": "W", "junction_a": "JC"}],
            "turbine_array": [
                {"name": "tA1", "generator": "A_U1", "junction_a": "JA"},
                {"name": "tA2", "generator": "A_U2", "junction_a": "JA"},
                {"name": "tB", "generator": "B_G", "production_factor": 2.0},
                {"name": "tC", "generator": "C_G", "waterway": "W"},
                {
                    "name": "tD",
                    "generator": "D_G",
                    "junction_a": "JB",
                    "production_factor": 2.0,
                },
            ],
        }
    }


def test_ponds_multi_unit_no_intake_and_nameplate_qmax() -> None:
    ponds = {
        "A": PondEntry(1.0),
        "B": PondEntry(None, pond_class="assumed"),
        "C": PondEntry(0.5, cycle="daily"),
        "D": PondEntry(None, pond_class="assumed", usable=0.01),
    }
    planning = _pond_planning()
    out = apply_plexos_ponds(
        planning,
        ponds,
        _pond_hmap(),
        default_hours=4.0,
        nameplates={"D_G": 20.0},
    )
    assert {"plant": "A", "reason": "several turbines"} in out["skipped"]
    assert {"plant": "B", "reason": "turbine without intake"} in out["skipped"]
    tur = _by_name(planning, "turbine_array")
    assert tur["tC"]["regulation_volume"] == pytest.approx(0.5)  # via waterway intake
    # D: Qmax = 20 MW / pf 2 = 10 m³/s, 4 h -> 0.144 hm³, capped at 0.01.
    assert tur["tD"]["regulation_volume"] == pytest.approx(0.01)
    assert out["documented"] == ["C"] and out["assumed"] == ["D"]


def test_ponds_hours_follow_the_turbine_capacity() -> None:
    """regulation_hours agrees with the turbine's capacity, as gtopt checks.

    D: Qmax = 20 MW / pf 2 = 10 m³/s -> 4 h = 0.144 hm³ (no usable cap); the
    turbine says capacity 5 m³/s, so the same volume is 8 h at it.
    """
    ponds = {"D": PondEntry(None, pond_class="assumed")}
    planning = _pond_planning()
    tur = _by_name(planning, "turbine_array")
    tur["tD"]["capacity"] = 5.0
    apply_plexos_ponds(
        planning,
        ponds,
        _pond_hmap(),
        default_hours=4.0,
        nameplates={"D_G": 20.0},
    )
    tur = _by_name(planning, "turbine_array")
    vol = tur["tD"]["regulation_volume"]
    assert vol == pytest.approx(4.0 * 10.0 * 0.0036)
    assert tur["tD"]["regulation_hours"] * 5.0 * 0.0036 == pytest.approx(vol)


def test_ponds_scope_all_and_no_qmax() -> None:
    planning = _pond_planning()
    planning["system"]["turbine_array"] = [
        {"name": "tD", "generator": "D_G", "junction_a": "JB"}
    ]
    out = apply_plexos_ponds(planning, {}, _pond_hmap(), 4.0, "all")
    assert out["skipped"] == [{"plant": "D", "reason": "no Qmax"}]
    out0 = apply_plexos_ponds(
        _pond_planning(),
        {"D": PondEntry(None, pond_class="assumed", usable=0.0)},
        _pond_hmap(),
        4.0,
        "named",
        {"D_G": 20.0},
    )
    assert not out0["assumed"]


def test_two_ponds_on_one_intake_raise() -> None:
    planning = _pond_planning()
    planning["system"]["turbine_array"] = [
        {"name": "tC", "generator": "C_G", "junction_a": "JA"},
        {"name": "tD", "generator": "D_G", "junction_a": "JA"},
    ]
    ponds = {"C": PondEntry(0.5), "D": PondEntry(0.5)}
    with pytest.raises(ValueError, match="same intake junction"):
        apply_plexos_ponds(planning, ponds, _pond_hmap())


def test_two_reservoirs_on_one_junction_raise(tables: dict[str, Any]) -> None:
    planning = _planning()
    planning["system"]["reservoir_array"].append({"name": "DUP", "junction": "RES"})
    with pytest.raises(ValueError, match="share the junction"):
        apply_plexos_hydro_network(planning, _opts(tables))


# ---------------------------------------------------------------------------
# Projection
# ---------------------------------------------------------------------------


def _project(tables: dict[str, Any], tmp_path: Path, **extra: Any) -> tuple[dict, dict]:
    planning = _planning()
    summary = apply_plexos_hydro_network(
        planning,
        _opts(
            tables,
            hydro_network="plp-corrected",
            output_dir=str(tmp_path / "out"),
            **extra,
        ),
        nameplates={"UP_G": 6.0, "DN_G": 3.5},
    )
    return planning, summary


def _flow(planning: dict[str, Any], name: str) -> np.ndarray:
    flow = _by_name(planning, "flow_array")[name]
    return np.array(flow["discharge"][0][0])


def test_projection_builds_the_network(tables: dict[str, Any], tmp_path: Path) -> None:
    planning, summary = _project(tables, tmp_path)
    rep = summary["projection"]
    projected = {p["plant"] for p in rep["projected"]}
    # UP -> OFF -> DN chain, FED on FILT, POND (assumed), LAT (plp -> RES).
    assert projected == {"UP", "OFF", "DN", "FED", "POND", "LAT"}
    junctions = _by_name(planning, "junction_array")
    assert junctions["DN"]["drain"] is True and "drain" not in junctions["UP"]
    tur = _by_name(planning, "turbine_array")
    assert tur["turbine_UP_G"]["junction_b"] == "OFF"
    assert tur["turbine_UP_G"]["production_factor"] == pytest.approx(2.0)
    assert tur["turbine_LAT_G"]["junction_b"] == "RES"
    ww = _by_name(planning, "waterway_array")
    assert ww["UP_ver_override"]["junction_b"] == "OFF"
    # FED is inserted on FILT: FILT ends at FED, FED turbines to SEA.
    assert ww["FILT"]["junction_b"] == "FED"
    assert tur["turbine_FED_G"]["junction_b"] == "SEA"
    assert "inflow_FED" not in _by_name(planning, "flow_array")
    # pmax never raised: the declared profile stays the cap and bounds the
    # turbine flow; an unavailable plant has no capacity.
    gens = _by_name(planning, "generator_array")
    assert gens["UP_G"]["pmax"] == _planning()["system"]["generator_array"][0]["pmax"]
    assert gens["OFF_G"]["pmax"] == 0.0
    assert gens["DN_G"]["pmax"][0][0] == pytest.approx(3.0)
    assert tur["turbine_UP_G"]["capacity"] == pytest.approx(2.0)
    assert tur["turbine_DN_G"]["capacity"] == pytest.approx(3.0)
    assert "capacity" not in tur["turbine_OFF_G"]
    # Ponds: UP documented on the projected turbine, POND assumed 4 h.
    assert tur["turbine_UP_G"]["regulation_volume"] == pytest.approx(0.5)
    assert tur["turbine_POND_G"]["regulation_source"] == "assumed_4h; estanque"
    # Travel times reach the projected links (proposed rows included).
    assert tur["turbine_UP_G"]["travel_time"] == pytest.approx(1.0)
    assert ww["UP_ver_override"]["travel_time"] == pytest.approx(0.5)
    report = json.loads((tmp_path / "out" / REPORT_NAME).read_text())
    assert report["projection"]["unchanged"] == 2  # NOPF, LONE
    reasons = {s["item"]: s["reason"] for s in rep["skipped"]}
    assert "not modelled in PLEXOS" in reasons["insert:DN->CANAL_B"]
    assert "turbine" in reasons["override:RES->DN"]
    assert "not a PLEXOS run-of-river" in reasons["override:GHOST->DN"]
    assert "not in the PLEXOS model" in reasons["override:LONE->NOWHERE"]
    assert reasons["NOPF"] == "no real production factor in the map"
    assert reasons["override:NOPF->DN"] == "an end has no real production factor"


def test_projection_subtracts_through_an_unavailable_plant(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    planning, summary = _project(tables, tmp_path)
    up = _flow(planning, "inflow_UP")
    dn = _flow(planning, "inflow_DN")
    # UP derived = pmax / 2; OFF has 0 and passes UP's water to DN.
    assert up[0] == pytest.approx(1.0) and up[20] == pytest.approx(2.0)
    up_day = (6 * 2.0 + 18 * 1.0) * 0.0036
    dn_day = 24 * 3.0 * 0.0036
    assert dn.sum() * 0.0036 == pytest.approx(2 * (dn_day - up_day))
    assert np.allclose(dn, dn[0])  # DN keeps its own (flat) shape
    edits = {e["plant"]: e for e in summary["projection"]["inflow_edits"]}
    assert edits["OFF"]["clipped_hm3"] == pytest.approx(2 * up_day)
    assert edits["DN"]["from"] == ["OFF"]
    assert edits["DN"]["clipped_hm3"] == pytest.approx(0.0)
    edges = {e["upstream"]: e for e in summary["projection"]["edges"]}
    assert edges["UP"]["decision"] == "carried"
    assert "FED" not in edges  # on its PLEXOS waterway: no new water
    # LAT -> RES: RES inflow is natural and large: the share test subtracts.
    assert edges["LAT"]["decision"] == "subtract"
    assert _flow(planning, "inflow_RES")[0] == pytest.approx(49.0)


def test_projection_block_basis(tables: dict[str, Any], tmp_path: Path) -> None:
    planning, _ = _project(tables, tmp_path, hydro_subtract_basis="block")
    dn = _flow(planning, "inflow_DN")
    up = np.array([2.0 if h % 24 >= 18 else 1.0 for h in range(NB)])
    assert np.allclose(dn, 3.0 - up)


def test_projection_share_rule_routes(tables: dict[str, Any], tmp_path: Path) -> None:
    _, summary = _project(
        tables,
        tmp_path,
        hydro_derived_subtract="share",
        topology_subtract_min_share=1.0,
    )
    edits = {e["plant"]: e for e in summary["projection"]["inflow_edits"]}
    assert edits["OFF"]["decision"] == "route_only"  # OFF has 0 < UP
    assert edits["DN"]["decision"] == "subtract"


@pytest.mark.parametrize("rule", ["total", "share"])
def test_projection_honours_subtract_false(
    tables: dict[str, Any], tmp_path: Path, rule: str
) -> None:
    """A partial offtake (subtract_inflow = false) is routed, never subtracted."""
    rows = _read_rows(tables["topology_override"])
    rows[1][5] = "false"  # UP -> OFF
    rows[2][5] = "false"  # OFF -> DN
    _write_csv(Path(tables["topology_override"]), rows[0], rows[1:])
    planning, summary = _project(
        tables,
        tmp_path,
        hydro_derived_subtract=rule,
        topology_subtract_min_share=0.0,
    )
    edits = {e["plant"] for e in summary["projection"]["inflow_edits"]}
    assert "DN" not in edits and "OFF" not in edits
    edges = {e["upstream"]: e for e in summary["projection"]["edges"]}
    assert edges["OFF"]["decision"] == "route_only"
    assert "partial offtake" in edges["OFF"]["why"]
    assert np.allclose(_flow(planning, "inflow_DN"), 3.0)


def test_projection_pmax_clipped_to_nameplate(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    planning = _planning()
    summary = apply_plexos_hydro_network(
        planning,
        _opts(tables, hydro_network="plp-corrected"),
        nameplates={"UP_G": 3.0},
    )
    gens = _by_name(planning, "generator_array")
    assert max(gens["UP_G"]["pmax"][0]) == pytest.approx(3.0)
    tur = _by_name(planning, "turbine_array")
    assert tur["turbine_UP_G"]["capacity"] == pytest.approx(1.5)
    up = next(p for p in summary["projection"]["projected"] if p["plant"] == "UP")
    assert up["pmax_clipped_to_nameplate"] == pytest.approx(3.0)


def test_projection_storage_band(tables: dict[str, Any], tmp_path: Path) -> None:
    planning, summary = _project(tables, tmp_path)
    rsv = _by_name(planning, "reservoir_array")["PONDST"]
    # CMD storage (fcr 1/24): unit = 0.0864 hm³; band 10 CMD = 0.864 hm³ -> 2 hm³.
    assert rsv["emax"] == pytest.approx(10.0 + 2.0 / 0.0864)
    assert rsv["eini"] == pytest.approx(19.0) and rsv["efin"] == pytest.approx(10.0)
    band = summary["projection"]["storage_bands"][0]
    assert band["plexos_band_hm3"] == pytest.approx(0.864)
    assert band["action"] == "band set to the network volume"


def test_projection_storage_band_agrees_and_profile(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    rows = _read_rows(tables["regulation_ponds_table"])
    rows[2][1] = "0.864"
    _write_csv(Path(tables["regulation_ponds_table"]), rows[0], rows[1:])
    _, summary = _project(tables, tmp_path)
    assert summary["projection"]["storage_bands"][0]["action"] == "agrees"
    planning = _planning()
    planning["system"]["reservoir_array"][1]["emax"] = [[20.0] * NB]
    summary2 = apply_plexos_hydro_network(
        planning, _opts(tables, hydro_network="plp-corrected")
    )
    skipped = {s["item"]: s["reason"] for s in summary2["projection"]["skipped"]}
    assert "per-block profile" in skipped["PONDST"]


def test_projection_name_collisions_and_odd_profiles(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    planning = _planning()
    system = planning["system"]
    system["junction_array"].append({"uid": 9, "name": "UP"})
    system["flow_array"].append({"uid": 9, "name": "inflow_DN", "junction": "SEA"})
    gens = _by_name(planning, "generator_array")
    gens["POND_G"]["pmax"] = "not a profile"
    gens["LAT_G"]["pmax"] = [[1.0, 2.0]]  # wrong length
    summary = apply_plexos_hydro_network(
        planning, _opts(tables, hydro_network="plp-corrected")
    )
    assert "hn_UP" in _by_name(planning, "junction_array")
    assert "hn_inflow_DN" in _by_name(planning, "flow_array")
    skipped = {s["item"]: s["reason"] for s in summary["projection"]["skipped"]}
    assert "pmax is not" in skipped["POND"] and "pmax is not" in skipped["LAT"]


def test_projection_misc_skips(tables: dict[str, Any], tmp_path: Path) -> None:
    planning = _planning()
    system = planning["system"]
    system["waterway_array"] = [
        w for w in system["waterway_array"] if w["name"] != "FILT"
    ]
    system["generator_array"].append({"name": "UP_G2"})
    hmap_rows = [
        *_MAP_ROWS,
        ("generator", "UP_G2", "UP", "ror_profile", "", "", "", "2.0", ""),
    ]
    _write_map(Path(tables["hydro_map"]), hmap_rows)
    summary = apply_plexos_hydro_network(
        planning, _opts(tables, hydro_network="plp-corrected", topology_override="none")
    )
    skipped = {s["item"]: s["reason"] for s in summary["projection"]["skipped"]}
    assert skipped["FED"] == "waterway FILT absent"
    assert skipped["UP"].startswith("several generators")


def test_projection_junction_without_inline_inflow(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    planning = _planning()
    planning["system"]["flow_array"][0]["discharge"] = "inflow_RES.parquet"
    summary = apply_plexos_hydro_network(
        planning, _opts(tables, hydro_network="plp-corrected")
    )
    edges = {e["upstream"]: e for e in summary["projection"]["edges"]}
    assert edges["LAT"]["why"] == "PLEXOS junction without an inline inflow series"
    planning2 = _planning()
    planning2["system"]["flow_array"] = []
    summary2 = apply_plexos_hydro_network(
        planning2, _opts(tables, hydro_network="plp-corrected")
    )
    edges2 = {e["upstream"]: e for e in summary2["projection"]["edges"]}
    assert edges2["LAT"]["decision"] == "route_only"


def test_projection_incremental_junction_inflow(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    planning = _planning()
    planning["system"]["flow_array"][0]["discharge"] = [[[0.1] * NB]]
    summary = apply_plexos_hydro_network(
        planning, _opts(tables, hydro_network="plp-corrected")
    )
    edges = {e["upstream"]: e for e in summary["projection"]["edges"]}
    assert edges["LAT"]["decision"] == "route_only"
    assert "incremental PLEXOS inflow" in edges["LAT"]["why"]


def test_projection_subtract_false_into_junction(
    tables: dict[str, Any], tmp_path: Path
) -> None:
    over = _write_csv(
        tmp_path / "o2.csv",
        ["kind", "plant", "downstream", "subtract_inflow"],
        [["series", "LONE", "RES", "false"]],
    )
    planning = _planning()
    summary = apply_plexos_hydro_network(
        planning,
        _opts(tables, hydro_network="plp-corrected", topology_override=str(over)),
    )
    edges = {e["upstream"]: e for e in summary["projection"]["edges"]}
    assert edges["LONE"]["why"] == "override row: subtract_inflow = false"


@pytest.mark.parametrize(
    ("key", "value", "match"),
    [
        ("hydro_subtract_basis", "week", "hydro_subtract_basis"),
        ("hydro_derived_subtract", "maybe", "hydro_derived_subtract"),
        ("topology_subtract_min_share", 2.0, "outside"),
    ],
)
def test_projection_bad_options(
    tables: dict[str, Any], key: str, value: Any, match: str
) -> None:
    with pytest.raises(ValueError, match=match):
        apply_plexos_hydro_network(
            _planning(), _opts(tables, hydro_network="plp-corrected", **{key: value})
        )


def test_projection_cycle_raises(tables: dict[str, Any], tmp_path: Path) -> None:
    over = _write_csv(
        tmp_path / "cyc.csv",
        ["kind", "plant", "downstream", "subtract_inflow"],
        [["series", "UP", "DN", "true"], ["series", "DN", "UP", "true"]],
    )
    with pytest.raises(ValueError, match="cycle"):
        apply_plexos_hydro_network(
            _planning(),
            _opts(tables, hydro_network="plp-corrected", topology_override=str(over)),
        )


def test_projection_without_pond_table(tables: dict[str, Any], tmp_path: Path) -> None:
    _, summary = _project(tables, tmp_path, regulation_ponds_table="none")
    assert summary["projection"]["storage_bands"] == []
    assert "regulation_ponds" not in summary
    assert "POND" not in {p["plant"] for p in summary["projection"]["projected"]}


def test_blocks_helpers() -> None:
    planning = _planning()
    planning["simulation"]["scenario_array"] = [
        {"probability_factor": 1.0},
        {"probability_factor": 3.0},
    ]
    blocks = _Blocks(planning)
    assert blocks.prob.tolist() == [0.25, 0.75]
    assert blocks.flow_matrix(2.0).shape == (2, NB)
    assert blocks.flow_matrix([[[1.0] * NB]]).shape == (2, NB)  # broadcast
    assert blocks.flow_matrix([[[1.0]]]) is None
    assert blocks.flow_matrix("file") is None
    assert blocks.volume(None) == 0.0
    empty = _Blocks({"simulation": {"block_array": [{"duration": 2.0}]}})
    assert empty.stage_counts == [1]


# ---------------------------------------------------------------------------
# Packaged tables
# ---------------------------------------------------------------------------


def test_packaged_map_is_consistent() -> None:
    """The packaged map agrees with the other packaged tables."""
    hmap = load_hydro_map(DEFAULT_PLEXOS_HYDRO_MAP)
    travel = load_travel_time_table(DEFAULT_TRAVEL_TIME_TABLE)
    keys = {f"{link}:{elem}" for link, elem in travel}
    for key in hmap.travel_waterways:
        assert key in keys, key
    waterways = {r.plexos_object for r in hmap.rows if r.plexos_class == "waterway"}
    for row in hmap.rows:
        if row.on_waterway:
            assert row.on_waterway in waterways
    # Same real production factor as the ponds table where both have one.
    ponds = load_regulation_ponds(DEFAULT_REGULATION_PONDS_TABLE)
    for row in hmap.gen_row.values():
        entry = ponds.get(row.plant)
        if entry is not None and entry.real_pf is not None and row.real_pf:
            assert row.real_pf == pytest.approx(entry.real_pf, rel=1e-3), row.plant
    # The three PLEXOS storages that are our ponds, each one storage.
    assert hmap.pond_storage == {
        "ANGOSTURA": "ANGOSTURA",
        "ANTUCO": "POLCURA",
        "MACHICURA": "MACHICURA",
    }
    for plant in hmap.pond_storage:
        entry = ponds.get(plant)
        assert entry is not None and entry.volume is not None
    # Every override plant PLEXOS models is mapped (DOSAL /
    # DOS_VALLES_AMPL2 are absent from PLEXOS).
    mapped = set(hmap.gen_plant.values())
    for orow in load_topology_override(DEFAULT_TOPOLOGY_OVERRIDE_TABLE):
        if orow.kind == "series":
            for name in (orow.plant, orow.downstream):
                assert name in mapped or name in {
                    "DOSAL",
                    "DOS_VALLES_AMPL2",
                    "ISLA",
                    "ANGOSTURA",
                    "LOMA_ALTA",
                }, name
    assert len(hmap.unmapped()) <= 6


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def test_cli_passes_hydro_options(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: list[dict[str, Any]] = []
    monkeypatch.setattr(
        main_module, "convert_plexos_bundle", lambda o: seen.append(o) or 0
    )
    bundle = _make_dir_bundle(tmp_path)
    main(
        [
            str(bundle),
            "-o",
            str(tmp_path / "out"),
            "--hydro-network",
            "plp-corrected",
            "--use-water-travel-time",
            "on",
            "--no-travel-time-table",
            "--hydro-subtract-basis",
            "block",
            "--hydro-derived-subtract",
            "share",
            "--storage-band",
            "plexos",
            "--initial-transit-flow",
            "none",
        ]
    )
    opts = seen[0]
    assert opts["hydro_network"] == "plp-corrected"
    assert opts["use_water_travel_time"] == "on"
    assert opts["travel_time_table"] == "none"
    assert opts["hydro_subtract_basis"] == "block"
    assert opts["hydro_derived_subtract"] == "share"
    assert opts["regulation_default_hours"] == pytest.approx(4.0)
    assert opts["storage_band"] == "plexos"
    assert opts["initial_transit_flow"] == "none"


def test_ponds_skip_unavailable_turbines() -> None:
    planning = _pond_planning()
    planning["system"]["generator_array"] = [
        {"name": "C_G", "pmax": [[0.0, 0.0]]},
        {"name": "D_G", "pmax": 0.0},
    ]
    ponds = {"C": PondEntry(0.5), "D": PondEntry(0.5)}
    out = apply_plexos_ponds(planning, ponds, _pond_hmap())
    reasons = {s["plant"]: s["reason"] for s in out["skipped"]}
    assert reasons["C"] == reasons["D"] == "pmax 0 in every block (unavailable)"
    assert not out["documented"]
    planning["system"]["generator_array"][0]["pmax"] = "profile.parquet"
    out2 = apply_plexos_ponds(planning, {"C": PondEntry(0.5)}, _pond_hmap())
    assert out2["documented"] == ["C"]


def test_storage_band_plexos_keeps_the_band(
    tables: dict[str, Any], tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.INFO):
        planning, summary = _project(tables, tmp_path, storage_band="plexos")
    rsv = _by_name(planning, "reservoir_array")["PONDST"]
    assert rsv["emax"] == pytest.approx(20.0)
    band = summary["projection"]["storage_bands"][0]
    assert band["action"] == "PLEXOS band kept (--storage-band plexos)"
    assert band["network_band_hm3"] == pytest.approx(2.0)
    assert "proxy for unmodelled irrigation rules" in band["note"]
    assert "kept (PLEXOS; network volume 2.000 hm3" in caplog.text
    with pytest.raises(ValueError, match="storage_band"):
        _project(tables, tmp_path / "x", storage_band="bogus")


def test_initial_transit_seeding() -> None:
    planning = {
        "system": {
            "generator_array": [
                {"name": "G1", "pmax": [[4.0, 1.0]]},
                {"name": "G2", "pmax": 9.0},
                {"name": "G3", "pmax": "file"},
            ],
            "reservoir_array": [{"name": "R", "junction": "JR"}],
            "turbine_array": [
                {
                    "name": "t1",
                    "generator": "G1",
                    "production_factor": 2.0,
                    "travel_time": 1.0,
                },
                {
                    "name": "t2",
                    "generator": "G2",
                    "production_factor": 1.0,
                    "travel_time": 1.0,
                    "capacity": 5.0,
                },
                {
                    "name": "t3",
                    "generator": "G3",
                    "production_factor": 1.0,
                    "travel_time": 1.0,
                },
                {
                    "name": "tr",
                    "generator": "G2",
                    "junction_a": "JR",
                    "travel_time": 1.0,
                },
                {"name": "t0", "generator": "G1", "travel_time": 0.0},
                {
                    "name": "tk",
                    "generator": "G1",
                    "production_factor": 1.0,
                    "travel_time": 1.0,
                    "initial_transit_flow": 7.0,
                },
            ],
            "waterway_array": [
                {"name": "Vert_X", "travel_time": 1.0},
                {"name": "P_ver_override", "travel_time": 1.0},
                {"name": "fixed", "travel_time": 1.0, "fmin": 3.0, "fmax": 3.0},
                {"name": "minf", "travel_time": 1.0, "fmin": 2.0},
                {"name": "prof", "travel_time": 1.0, "fmin": [[1.5, 2.0]]},
                {"name": "free", "travel_time": 1.0},
                {"name": "empty", "travel_time": 1.0, "fmin": []},
            ],
        }
    }
    out = seed_initial_transit(planning)
    seeded = {s["element"]: s["flow_m3s"] for s in out["seeded"]}
    assert seeded == {
        "t1": pytest.approx(2.0),
        "t2": pytest.approx(5.0),
        "Vert_X": 0.0,
        "P_ver_override": 0.0,
        "fixed": pytest.approx(3.0),
        "minf": pytest.approx(2.0),
        "prof": pytest.approx(1.5),
    }
    unset = {u["element"]: u["reason"] for u in out["unset"]}
    assert unset == {
        "t3": "no declared first-block generation",
        "tr": "storage turbine: flow is a decision",
        "free": "no fixed or minimum flow",
        "empty": "no fixed or minimum flow",
    }
    tur = _by_name(planning, "turbine_array")
    assert tur["tk"]["initial_transit_flow"] == 7.0
    assert "initial_transit_flow" not in tur["t0"]


def test_initial_transit_option(tables: dict[str, Any]) -> None:
    steady = _planning()
    summary = apply_plexos_hydro_network(steady, _opts(tables))
    assert summary["initial_transit"]["seeded"]
    tur = _by_name(steady, "turbine_array")
    assert "initial_transit_flow" not in tur["turbine_RES_U1"]  # storage turbine
    ww = _by_name(steady, "waterway_array")
    assert ww["Vert_RES"]["initial_transit_flow"] == 0.0
    none = _planning()
    summary = apply_plexos_hydro_network(
        none, _opts(tables, initial_transit_flow="none")
    )
    assert "initial_transit" not in summary
    assert "initial_transit_flow" not in _by_name(none, "waterway_array")["Vert_RES"]
    with pytest.raises(ValueError, match="initial_transit_flow"):
        apply_plexos_hydro_network(
            _planning(), _opts(tables, initial_transit_flow="full")
        )


def test_unverified_chain_is_flagged(tables: dict[str, Any], tmp_path: Path) -> None:
    rows = [r for r in _MAP_ROWS if r[1] != "NOPF_G"]
    rows.append(("generator", "NOPF_G", "NOPF", "ror_profile", "", "", "DN", "1.0", ""))
    path = tmp_path / "m2.csv"
    with open(path, "w", newline="", encoding="utf-8") as fh:
        w = csv.writer(fh)
        w.writerow(_MAP_COLS)
        for cls, obj, plant, role, key, onw, down, pf, qmax in rows:
            note = "PLP serie; NOPF -> DN unverified" if plant == "NOPF" else ""
            w.writerow(
                [cls, obj, plant, role, "exact", key, onw, down, "", pf, qmax, note]
            )
    _, summary = _project(
        {**tables, "hydro_map": str(path)}, tmp_path, topology_override="none"
    )
    edges = {e["upstream"]: e for e in summary["projection"]["edges"]}
    assert edges["NOPF"]["unverified"] is True
    assert "unverified" in edges["NOPF"]["note"]
