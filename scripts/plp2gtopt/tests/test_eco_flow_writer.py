"""Mapping tests for ``eco_flow_writer`` (``plpmanqeco.dat``).
The planning dicts mimic the four CEN Oct-2026 centrals as plp2gtopt
emits them: PALMUCHO (built-in turbine + ``_ver`` spill to the same
junction), PANGUE (built-in turbine + reservoir spill to the same
junction), ANGOSTURA (terminal built-in turbine) and B_LaMina (transit
``_gen`` waterway to the river, spill to another branch).
"""

from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from ..eco_flow_writer import (
    DEFAULT_ECO_FLOW_MODE,
    ECO_FLOW_TABLE,
    EcoFlowWriter,
    EcoReachData,
    apply_eco_flows,
    per_central_spec,
)
from ..main import make_parser


def _planning() -> dict[str, Any]:
    return {
        "simulation": {
            "block_array": [{"uid": 1}, {"uid": 2}, {"uid": 3}],
            "stage_array": [
                {"uid": 1, "first_block": 0, "count_block": 2},
                {"uid": 2, "first_block": 2, "count_block": 1},
            ],
        },
        "system": {
            "junction_array": [
                {"uid": 3, "name": "B_LaMina"},
                {"uid": 4, "name": "LA_MINA"},
                {"uid": 5, "name": "B_M_Isla"},
                {"uid": 65, "name": "RALCO"},
                {"uid": 66, "name": "PALMUCHO"},
                {"uid": 67, "name": "PANGUE"},
                {"uid": 68, "name": "ANGOSTURA", "drain": True},
            ],
            "turbine_array": [
                {
                    "uid": 65,
                    "name": "RALCO",
                    "junction_a": "RALCO",
                    "junction_b": "PANGUE",
                },
                {
                    "uid": 66,
                    "name": "PALMUCHO",
                    "junction_a": "PALMUCHO",
                    "junction_b": "PANGUE",
                },
                {
                    "uid": 67,
                    "name": "PANGUE",
                    "junction_a": "PANGUE",
                    "junction_b": "ANGOSTURA",
                },
                {"uid": 68, "name": "ANGOSTURA", "junction_a": "ANGOSTURA"},
            ],
            "waterway_array": [
                {
                    "uid": 3,
                    "name": "B_LaMina_gen_3_5",
                    "junction_a": "B_LaMina",
                    "junction_b": "B_M_Isla",
                    "fmax": 7.0,
                },
                {
                    "uid": 4,
                    "name": "B_LaMina_ver_3_4",
                    "junction_a": "B_LaMina",
                    "junction_b": "LA_MINA",
                },
                {
                    "uid": 65,
                    "name": "PALMUCHO_ver_66_67",
                    "junction_a": "PALMUCHO",
                    "junction_b": "PANGUE",
                },
                {
                    "uid": 76,
                    "name": "RALCO_extrac_2_65_66",
                    "junction_a": "RALCO",
                    "junction_b": "PALMUCHO",
                    "fmax": 27.1,
                },
            ],
            "reservoir_array": [
                {"uid": 65, "name": "RALCO", "junction": "RALCO"},
                {
                    "uid": 67,
                    "name": "PANGUE",
                    "junction": "PANGUE",
                    "spill_junction": "ANGOSTURA",
                },
            ],
            "flow_array": [
                {"uid": 3, "name": "B_LaMina", "junction": "B_LaMina"},
                {"uid": 65, "name": "RALCO", "junction": "RALCO"},
                {"uid": 67, "name": "PANGUE", "junction": "PANGUE"},
                {"uid": 68, "name": "ANGOSTURA", "junction": "ANGOSTURA"},
            ],
        },
    }


def _entry(name: str, upstream: list[str], stages: list[int], qmin: list[float]):
    return {
        "name": name,
        "upstream": upstream,
        "stage": np.array(stages, dtype=np.int32),
        "qmin": np.array(qmin, dtype=np.float64),
    }


_ENTRIES = [
    _entry("PALMUCHO", ["RALCO"], [1, 2], [27.1, 27.1]),
    _entry("PANGUE", ["RALCO", "PANGUE"], [1, 2], [100.0, 100.0]),
    _entry("ANGOSTURA", ["RALCO", "PANGUE", "ANGOSTURA"], [1, 2], [90.0, 90.0]),
    _entry("B_LaMina", ["B_LaMina"], [2], [6.96]),
]


def _run(
    tmp_path: Path,
    entries: list[dict[str, Any]] | None = None,
    planning: dict[str, Any] | None = None,
    **options: Any,
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    planning = _planning() if planning is None else planning
    report = EcoFlowWriter(
        planning,
        _ENTRIES if entries is None else entries,
        {"output_dir": tmp_path, **options},
        lambda: 25200.0,
    ).run()
    return planning, report


def _by_name(planning: dict[str, Any], array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in planning["system"].get(array, [])}


def _table(tmp_path: Path) -> pd.DataFrame:
    return pd.read_parquet(tmp_path / "Waterway" / f"{ECO_FLOW_TABLE}.parquet")


def test_default_mode_is_cap() -> None:
    assert DEFAULT_ECO_FLOW_MODE == "cap"


def test_builtin_turbine_and_same_river_spill_route_through_eco(tmp_path):
    planning, _ = _run(tmp_path)
    turbines = _by_name(planning, "turbine_array")
    ww = _by_name(planning, "waterway_array")
    junctions = _by_name(planning, "junction_array")
    assert turbines["PALMUCHO"]["junction_b"] == "PALMUCHO_eco"
    assert ww["PALMUCHO_ver_66_67"]["junction_b"] == "PALMUCHO_eco"
    assert "PALMUCHO_eco" in junctions
    assert not junctions["PALMUCHO_eco"].get("drain")
    for arc in ("PALMUCHO_eco_min", "PALMUCHO_eco_free"):
        assert ww[arc]["junction_a"] == "PALMUCHO_eco"
        assert ww[arc]["junction_b"] == "PANGUE"
    # the extraction INTO Palmucho and RALCO's own turbine are untouched
    assert ww["RALCO_extrac_2_65_66"]["junction_b"] == "PALMUCHO"
    assert turbines["RALCO"]["junction_b"] == "PANGUE"


def test_reservoir_spill_junction_is_redirected(tmp_path):
    planning, report = _run(tmp_path)
    res = _by_name(planning, "reservoir_array")
    assert res["PANGUE"]["spill_junction"] == "PANGUE_eco"
    assert "spill_junction" not in res["RALCO"]
    rec = next(r for r in report if r["central"] == "PANGUE")
    assert rec["redirected"] == ["PANGUE", "reservoir PANGUE spill"]


def test_terminal_turbine_eco_arcs_are_outflows(tmp_path):
    planning, _ = _run(tmp_path)
    turbines = _by_name(planning, "turbine_array")
    ww = _by_name(planning, "waterway_array")
    assert turbines["ANGOSTURA"]["junction_b"] == "ANGOSTURA_eco"
    assert "junction_b" not in ww["ANGOSTURA_eco_min"]
    assert "junction_b" not in ww["ANGOSTURA_eco_free"]
    # the junction drain (spill to the sea) is not a river release
    assert _by_name(planning, "junction_array")["ANGOSTURA"]["drain"] is True


def test_transit_gen_waterway_counts_only_the_river_arc(tmp_path):
    planning, report = _run(tmp_path)
    ww = _by_name(planning, "waterway_array")
    assert ww["B_LaMina_gen_3_5"]["junction_b"] == "B_LaMina_eco"
    assert ww["B_LaMina_gen_3_5"]["fmax"] == 7.0
    # the spill to the La Mina plant canal is another branch: untouched
    assert ww["B_LaMina_ver_3_4"]["junction_b"] == "LA_MINA"
    assert ww["B_LaMina_eco_min"]["junction_b"] == "B_M_Isla"
    rec = next(r for r in report if r["central"] == "B_LaMina")
    assert rec["redirected"] == ["B_LaMina_gen_3_5"]


def test_cap_mode_uses_inflow_rule_and_qmin_as_fmax(tmp_path):
    planning, report = _run(tmp_path)
    ww = _by_name(planning, "waterway_array")
    eco = ww["ANGOSTURA_eco_min"]
    assert eco["fmax"] == ECO_FLOW_TABLE
    assert "fmin" not in eco
    assert "fmin_fcost" not in eco
    assert eco["fmin_rule"] == {
        "axis": "inflow",
        "flows": ["RALCO", "PANGUE", "ANGOSTURA"],
        "aggregate": "stage_mean",
        "segments": [{"volume": 0.0, "slope": 1.0, "constant": 0.0}],
    }
    free = ww["ANGOSTURA_eco_free"]
    assert not {"fmin", "fmax", "fmin_rule", "fmin_fcost"} & set(free)
    assert {r["central"]: r["action"] for r in report} == {
        "PALMUCHO": "cap",
        "PANGUE": "cap",
        "ANGOSTURA": "cap",
        "B_LaMina": "cap",
    }
    # unique uids
    uids = [w["uid"] for w in planning["system"]["waterway_array"]]
    assert len(uids) == len(set(uids))
    juids = [j["uid"] for j in planning["system"]["junction_array"]]
    assert len(juids) == len(set(juids))


def test_qmin_table_covers_every_block_with_zero_outside(tmp_path):
    planning, _ = _run(tmp_path)
    ww = _by_name(planning, "waterway_array")
    df = _table(tmp_path)
    assert list(df.columns) == ["stage", "block", "uid", "value"]
    lamina = df[df["uid"] == ww["B_LaMina_eco_min"]["uid"]]
    # stage 1 (blocks 1, 2) is not listed: no minimum; stage 2 (block 3) is
    assert lamina[["stage", "block", "value"]].values.tolist() == [
        [1, 1, 0.0],
        [1, 2, 0.0],
        [2, 3, 6.96],
    ]
    palmucho = df[df["uid"] == ww["PALMUCHO_eco_min"]["uid"]]
    assert palmucho["value"].tolist() == pytest.approx([27.1, 27.1, 27.1])
    assert len(df) == 4 * 3


def test_hard_mode(tmp_path):
    planning, report = _run(tmp_path, eco_flow_mode="hard")
    eco = _by_name(planning, "waterway_array")["PANGUE_eco_min"]
    assert eco["fmin"] == ECO_FLOW_TABLE
    assert eco["fmax"] == ECO_FLOW_TABLE
    assert "fmin_rule" not in eco
    assert "fmin_fcost" not in eco
    assert all(r["action"] == "hard" for r in report)


def test_soft_mode_default_cost(tmp_path):
    planning, report = _run(tmp_path, eco_flow_mode="soft")
    eco = _by_name(planning, "waterway_array")["PANGUE_eco_min"]
    assert eco["fmin"] == ECO_FLOW_TABLE
    assert eco["fmin_fcost"] == pytest.approx(25200.0)
    assert "fmin_rule" not in eco
    assert all(r["fmin_fcost"] == pytest.approx(25200.0) for r in report)


def test_soft_mode_explicit_cost(tmp_path):
    planning, _ = _run(tmp_path, eco_flow_mode="soft", eco_flow_fcost=12.5)
    eco = _by_name(planning, "waterway_array")["PANGUE_eco_min"]
    assert eco["fmin_fcost"] == pytest.approx(12.5)


def test_cap_with_fcost_is_soft_cap(tmp_path):
    planning, _ = _run(tmp_path, eco_flow_fcost=3.0)
    eco = _by_name(planning, "waterway_array")["PANGUE_eco_min"]
    assert "fmin_rule" in eco
    assert eco["fmin_fcost"] == pytest.approx(3.0)


def test_drop_mode_changes_nothing(tmp_path):
    before = _planning()
    planning, report = _run(tmp_path, eco_flow_mode="drop")
    assert not report
    assert planning == before
    assert not (tmp_path / "Waterway").exists()


def test_unknown_mode_raises(tmp_path):
    with pytest.raises(ValueError, match="eco_flow_mode"):
        _run(tmp_path, eco_flow_mode="bogus")


def test_upstream_without_flow_is_skipped_from_cap(tmp_path, caplog):
    entry = _entry("PANGUE", ["RALCO", "PALMUCHO"], [1], [100.0])
    planning, report = _run(tmp_path, [entry])
    eco = _by_name(planning, "waterway_array")["PANGUE_eco_min"]
    assert eco["fmin_rule"]["flows"] == ["RALCO"]
    assert "PALMUCHO" in report[0]["note"]
    assert "cap inflow skips" in caplog.text


def test_cap_without_any_flow_falls_back_to_hard(tmp_path, caplog):
    entry = _entry("PALMUCHO", ["PALMUCHO"], [1], [27.1])
    planning, report = _run(tmp_path, [entry])
    eco = _by_name(planning, "waterway_array")["PALMUCHO_eco_min"]
    assert eco["fmin"] == ECO_FLOW_TABLE
    assert "fmin_rule" not in eco
    assert report[0]["action"] == "hard"
    assert "without the inflow cap" in caplog.text


def test_cap_with_inflow_model_falls_back_to_hard(tmp_path):
    planning = _planning()
    planning["system"]["flow_array"][1]["inflow_model"] = {"type": "ar1"}
    entry = _entry("PALMUCHO", ["RALCO"], [1], [27.1])
    planning, report = _run(tmp_path, [entry], planning)
    assert report[0]["action"] == "hard"
    assert "inflow_model" in report[0]["note"]


@pytest.mark.parametrize(
    ("entry", "why"),
    [
        (_entry("NOWHERE", ["RALCO"], [1], [5.0]), "no turbine"),
        (_entry("PANGUE", ["RALCO"], [1], [0.0]), "no positive minimum"),
        (_entry("PANGUE", ["RALCO"], [9], [50.0]), "no positive minimum"),
    ],
)
def test_entries_that_cannot_be_mapped_are_dropped(tmp_path, caplog, entry, why):
    planning, report = _run(tmp_path, [entry])
    assert report == [
        {"central": entry["name"], "action": "dropped", "note": report[0]["note"]}
    ]
    assert why in report[0]["note"]
    assert "dropped" in caplog.text
    assert not any("_eco" in w["name"] for w in planning["system"]["waterway_array"])
    assert not (tmp_path / "Waterway").exists()


def test_turbine_with_waterway_reference_uses_the_gen_waterway(tmp_path):
    """A turbine-linked ``_gen`` waterway (no built-in junctions)."""
    planning = _planning()
    system = planning["system"]
    system["turbine_array"] = [
        {"uid": 67, "name": "PANGUE", "waterway": "PANGUE_gen_67_68"}
    ]
    system["waterway_array"] = [
        {
            "uid": 9,
            "name": "PANGUE_gen_67_68",
            "junction_a": "PANGUE",
            "junction_b": "ANGOSTURA",
        }
    ]
    entry = _entry("PANGUE", ["PANGUE"], [1], [100.0])
    planning, report = _run(tmp_path, [entry], planning)
    ww = _by_name(planning, "waterway_array")
    assert ww["PANGUE_gen_67_68"]["junction_b"] == "PANGUE_eco"
    assert report[0]["redirected"][0] == "PANGUE_gen_67_68"


def test_compression_option_is_passed(tmp_path):
    _run(tmp_path, compression="zstd")
    assert len(_table(tmp_path)) == 12


def test_apply_eco_flows_without_parser_is_noop(tmp_path):
    planning = _planning()
    assert not apply_eco_flows(planning, None, {"output_dir": tmp_path}, float)
    assert planning == _planning()


def test_apply_eco_flows_with_parser(tmp_path):
    class _Parser:  # pylint: disable=too-few-public-methods
        eco_flows = [_ENTRIES[0]]

    planning = _planning()
    report = apply_eco_flows(planning, _Parser(), {"output_dir": tmp_path}, float)
    assert [r["central"] for r in report] == ["PALMUCHO"]


def test_empty_simulation_has_no_stages(tmp_path):
    planning = _planning()
    planning["simulation"] = {}
    _, report = _run(tmp_path, planning=planning)
    assert all(r["action"] == "dropped" for r in report)


# ---------------------------------------------------------------------------
# volume mode and per-central options
# ---------------------------------------------------------------------------
_BOUNDS = {"RALCO": (409.4, 1173.3), "PANGUE": (57.6, 72.0), "LMAULE": (0.0, 1453.4)}


def _run_vol(tmp_path: Path, planning=None, entries=None, **options: Any):
    planning = _planning() if planning is None else planning
    report = EcoFlowWriter(
        planning,
        _ENTRIES if entries is None else entries,
        {"output_dir": tmp_path, **options},
        lambda: 25200.0,
        _BOUNDS.get,
    ).run()
    return planning, report


def test_per_central_spec_forms() -> None:
    assert not per_central_spec(None, "--x")
    assert per_central_spec("A=1", "--x") == {"A": "1"}
    assert per_central_spec(["A=1", "B = 2,C=3"], "--x") == {
        "A": "1",
        "B": "2",
        "C": "3",
    }
    assert per_central_spec({"A": 0.3}, "--x") == {"A": "0.3"}
    assert per_central_spec(["", " , "], "--x") == {}
    for bad in ("A", "=1", "A="):
        with pytest.raises(ValueError, match="--x: expected NAME=VALUE"):
            per_central_spec(bad, "--x")


def test_cli_per_central_options_use_the_shared_action() -> None:
    args = make_parser().parse_args(
        [
            "-i",
            "x",
            "--eco-flow-mode-for",
            "PALMUCHO=volume,PANGUE=hard",
            "--eco-flow-mode-for",
            "B_*=drop",
            "--eco-flow-vol-ref",
            "PALMUCHO=RALCO",
            "--eco-flow-vol-threshold",
            "0.3",
            "--eco-flow-vol-threshold-for",
            "PALMUCHO=0.5",
        ]
    )
    assert args.eco_flow_mode_for == {
        "PALMUCHO": "volume",
        "PANGUE": "hard",
        "B_*": "drop",
    }
    assert args.eco_flow_vol_ref == {"PALMUCHO": "RALCO"}
    assert args.eco_flow_vol_threshold == pytest.approx(0.3)
    assert args.eco_flow_vol_threshold_for == {"PALMUCHO": pytest.approx(0.5)}
    with pytest.raises(SystemExit):
        make_parser().parse_args(["-i", "x", "--eco-flow-mode-for", "PALMUCHO=bogus"])


def test_globs_and_exact_names_resolve_per_central(tmp_path):
    planning, report = _run_vol(
        tmp_path, eco_flow_mode_for="P*=hard,PANGUE=volume,B_*=drop"
    )
    actions = {r["central"]: r["action"] for r in report}
    assert actions == {
        "PALMUCHO": "hard",
        "PANGUE": "volume",
        "ANGOSTURA": "cap",
        "B_LaMina": "dropped",
    }
    assert "PANGUE_eco_min" in _by_name(planning, "flow_right_array")


def test_volume_options_for_a_non_volume_central_warn(tmp_path, caplog):
    _run_vol(
        tmp_path,
        eco_flow_vol_ref={"PANGUE": "RALCO"},
        eco_flow_vol_threshold_for="ANGOSTURA=0.4",
    )
    assert "--eco-flow-vol-ref given for 'PANGUE', whose mode is cap" in caplog.text
    assert "--eco-flow-vol-threshold-for given for 'ANGOSTURA'" in caplog.text


def test_volume_mode_emits_flow_rights(tmp_path):
    planning, report = _run_vol(tmp_path, None, _ENTRIES[:3], eco_flow_mode="volume")
    rights = _by_name(planning, "flow_right_array")
    ww = _by_name(planning, "waterway_array")
    assert not any(n.endswith("_eco_min") for n in ww)
    palmucho = rights["PALMUCHO_eco_min"]
    assert palmucho["consumptive"] is False
    assert palmucho["junction_a"] == "PALMUCHO_eco"
    assert palmucho["junction_b"] == "PANGUE"
    assert palmucho["purpose"] == "environmental"
    assert palmucho["fmax"] == ECO_FLOW_TABLE
    assert "description" not in palmucho
    assert palmucho["fmin_rule"]["flows"] == ["RALCO"]
    rule = palmucho["bound_rule"]
    assert rule["reservoir"] == "RALCO"
    assert rule["axis"] == "reservoir_volume"
    assert rule["cap"] == pytest.approx(27.1)
    assert rule["floor"] == 0.0
    vmin, vmax = _BOUNDS["RALCO"]
    slope = 27.1 / (0.2 * (vmax - vmin))
    assert rule["segments"] == [
        {"volume": 0.0, "slope": 0.0, "constant": 0.0},
        {
            "volume": vmin,
            "slope": pytest.approx(slope),
            "constant": pytest.approx(-slope * vmin),
        },
    ]
    # PANGUE: largest named upstream reservoir is RALCO, not PANGUE
    assert rights["PANGUE_eco_min"]["bound_rule"]["reservoir"] == "RALCO"
    # ANGOSTURA: terminal -> consumptive outflow, no junction_b
    assert "junction_b" not in rights["ANGOSTURA_eco_min"]
    assert "consumptive" not in rights["ANGOSTURA_eco_min"]
    # the table goes under FlowRight/
    df = pd.read_parquet(tmp_path / "FlowRight" / f"{ECO_FLOW_TABLE}.parquet")
    assert set(df["uid"]) == {r["uid"] for r in rights.values()}
    assert not (tmp_path / "Waterway").exists()
    rec = next(r for r in report if r["central"] == "PALMUCHO")
    assert rec["action"] == "volume"
    assert rec["volume_reservoir"] == "RALCO"
    assert rec["volume_threshold"] == pytest.approx(0.2)
    assert "volume of RALCO" in rec["description"]


def test_volume_reservoir_found_upstream_by_topology(tmp_path):
    """B_LaMina names no reservoir: the nearest one upstream is used."""
    planning = _planning()
    system = planning["system"]
    system["junction_array"] += [
        {"uid": 1, "name": "LMAULE"},
        {"uid": 2, "name": "LOS_CONDORES"},
    ]
    system["reservoir_array"].append({"uid": 1, "name": "LMAULE", "junction": "LMAULE"})
    system["waterway_array"].append(
        {
            "uid": 90,
            "name": "LMAULE_gen_1_2",
            "junction_a": "LMAULE",
            "junction_b": "LOS_CONDORES",
        }
    )
    system["turbine_array"].append(
        {
            "uid": 2,
            "name": "LOS_CONDORES",
            "junction_a": "LOS_CONDORES",
            "junction_b": "B_LaMina",
        }
    )
    entry = _entry("B_LaMina", ["B_LaMina"], [1], [6.96])
    planning, _ = _run_vol(tmp_path, planning, [entry], eco_flow_mode="volume")
    rule = _by_name(planning, "flow_right_array")["B_LaMina_eco_min"]["bound_rule"]
    assert rule["reservoir"] == "LMAULE"
    # Vmin = 0: one segment from the origin
    assert rule["segments"] == [
        {"volume": 0.0, "slope": pytest.approx(6.96 / (0.2 * 1453.4)), "constant": 0.0}
    ]


def test_volume_upstream_search_visits_each_junction_once(tmp_path):
    """Two parallel arcs into B_LaMina: the shared junction is walked once."""
    planning = _planning()
    system = planning["system"]
    system["junction_array"] += [
        {"uid": 1, "name": "LMAULE"},
        {"uid": 2, "name": "MID"},
    ]
    system["reservoir_array"].append({"uid": 1, "name": "LMAULE", "junction": "LMAULE"})
    system["waterway_array"] += [
        {"uid": 90, "name": "a1", "junction_a": "MID", "junction_b": "B_LaMina"},
        {"uid": 91, "name": "a2", "junction_a": "MID", "junction_b": "B_LaMina"},
        {"uid": 92, "name": "a3", "junction_a": "LMAULE", "junction_b": "MID"},
    ]
    entry = _entry("B_LaMina", ["B_LaMina"], [1], [6.96])
    planning, _ = _run_vol(tmp_path, planning, [entry], eco_flow_mode="volume")
    rule = _by_name(planning, "flow_right_array")["B_LaMina_eco_min"]["bound_rule"]
    assert rule["reservoir"] == "LMAULE"


def test_volume_bounds_of_unknown_reservoir_is_none(tmp_path):
    writer = EcoFlowWriter(_planning(), [], {"output_dir": tmp_path}, lambda: 1.0, None)
    assert writer._volume_bounds("NOPE") is None  # pylint: disable=protected-access


def test_volume_spill_junction_edge_is_followed(tmp_path):
    planning = _planning()
    system = planning["system"]
    system["junction_array"].append({"uid": 9, "name": "UP"})
    system["reservoir_array"].append(
        {
            "uid": 9,
            "name": "UPRES",
            "junction": "UP",
            "spill_junction": "B_LaMina",
            "emin": 1.0,
            "emax": 11.0,
        }
    )
    entry = _entry("B_LaMina", ["B_LaMina"], [1], [5.0])
    planning, _ = _run_vol(tmp_path, planning, [entry], eco_flow_mode="volume")
    rule = _by_name(planning, "flow_right_array")["B_LaMina_eco_min"]["bound_rule"]
    assert rule["reservoir"] == "UPRES"  # bounds from the JSON (not in _BOUNDS)
    assert rule["segments"][1]["slope"] == pytest.approx(5.0 / 2.0)


def test_volume_without_reservoir_falls_back_to_cap(tmp_path, caplog):
    entry = _entry("B_LaMina", ["B_LaMina"], [1], [5.0])
    planning, report = _run_vol(tmp_path, None, [entry], eco_flow_mode="volume")
    assert report[0]["action"] == "cap"
    assert "fmin_rule" in _by_name(planning, "waterway_array")["B_LaMina_eco_min"]
    assert "volume rule is dropped" in caplog.text


def test_volume_reservoir_without_numeric_bounds_falls_back(tmp_path):
    planning = _planning()
    planning["system"]["reservoir_array"][0]["emin"] = "emin"  # RALCO
    entry = _entry("PALMUCHO", ["RALCO"], [1], [27.1])
    report = EcoFlowWriter(
        planning, [entry], {"output_dir": tmp_path, "eco_flow_mode": "volume"}, float
    ).run()
    assert report[0]["action"] == "cap"


def test_volume_zero_threshold_is_a_constant_rule(tmp_path):
    planning, _ = _run_vol(tmp_path, eco_flow_mode="volume", eco_flow_vol_threshold=0.0)
    rule = _by_name(planning, "flow_right_array")["PALMUCHO_eco_min"]["bound_rule"]
    assert rule["segments"] == [{"volume": 0.0, "slope": 0.0, "constant": 27.1}]


def test_volume_without_flows_keeps_qmin_table_and_volume(tmp_path):
    entry = _entry("PALMUCHO", ["PALMUCHO"], [1], [27.1])
    planning, report = _run_vol(
        tmp_path,
        None,
        [entry],
        eco_flow_mode="volume",
        eco_flow_vol_ref={"PALMUCHO": "RALCO"},
    )
    fr = _by_name(planning, "flow_right_array")["PALMUCHO_eco_min"]
    assert fr["fmin"] == ECO_FLOW_TABLE
    assert "fmin_rule" not in fr
    assert fr["bound_rule"]["reservoir"] == "RALCO"
    assert report[0]["action"] == "volume"


def test_volume_ignores_fcost_with_warning(tmp_path, caplog):
    planning, _ = _run_vol(tmp_path, eco_flow_mode="volume", eco_flow_fcost=5.0)
    assert "fmin_fcost" not in _by_name(planning, "flow_right_array")["PANGUE_eco_min"]
    assert "--eco-flow-fcost ignored" in caplog.text


def test_per_central_modes_stand_alone(tmp_path):
    planning, report = _run_vol(
        tmp_path,
        eco_flow_mode="cap",
        eco_flow_mode_for=["PALMUCHO=volume", "ANGOSTURA=hard", "B_LaMina=drop"],
        eco_flow_vol_ref=["PALMUCHO=PANGUE"],
        eco_flow_vol_threshold=0.3,
        eco_flow_vol_threshold_for=["PALMUCHO=0.5"],
    )
    rights = _by_name(planning, "flow_right_array")
    ww = _by_name(planning, "waterway_array")
    assert set(rights) == {"PALMUCHO_eco_min"}
    rule = rights["PALMUCHO_eco_min"]["bound_rule"]
    assert rule["reservoir"] == "PANGUE"
    vmin, vmax = _BOUNDS["PANGUE"]
    assert rule["segments"][1]["slope"] == pytest.approx(27.1 / (0.5 * (vmax - vmin)))
    assert "fmin_rule" in ww["PANGUE_eco_min"]
    assert ww["ANGOSTURA_eco_min"]["fmin"] == ECO_FLOW_TABLE
    assert "B_LaMina_eco_min" not in ww
    assert {r["central"]: r["action"] for r in report} == {
        "PALMUCHO": "volume",
        "PANGUE": "cap",
        "ANGOSTURA": "hard",
        "B_LaMina": "dropped",
    }
    assert (tmp_path / "FlowRight").exists() and (tmp_path / "Waterway").exists()


def test_vol_ref_unknown_reservoir_uses_default(tmp_path, caplog):
    planning, _ = _run_vol(
        tmp_path, eco_flow_mode="volume", eco_flow_vol_ref={"PALMUCHO": "NOPE"}
    )
    rule = _by_name(planning, "flow_right_array")["PALMUCHO_eco_min"]["bound_rule"]
    assert rule["reservoir"] == "RALCO"
    assert "no such reservoir" in caplog.text


@pytest.mark.parametrize(
    "options",
    [
        {"eco_flow_mode_for": ["NOPE=volume"]},
        {"eco_flow_vol_ref": ["NOPE=RALCO"]},
        {"eco_flow_vol_threshold_for": ["NOPE=0.1"]},
    ],
)
def test_unknown_central_names_are_errors(tmp_path, options):
    with pytest.raises(
        ValueError,
        match=r"no plpmanqeco central matches 'NOPE'.*centrals of "
        r"plpmanqeco.dat are \['PALMUCHO'",
    ):
        _run_vol(tmp_path, **options)


@pytest.mark.parametrize(
    "options",
    [
        {"eco_flow_mode_for": ["PALMUCHO=bogus"]},
        {"eco_flow_vol_threshold": 1.5},
        {"eco_flow_vol_threshold_for": ["PALMUCHO=-0.1"]},
    ],
)
def test_invalid_per_central_values(tmp_path, options):
    with pytest.raises(ValueError):
        _run_vol(tmp_path, **options)


# --- reach mode --------------------------------------------------------


_REACH = EcoReachData(
    gen_pmax=lambda name: {3: 0.0} if name == "RALCO" else None,
    inflow_min={
        "PANGUE": {1: 5.0, 2: 6.0, 3: 4.0},
        "ANGOSTURA": {1: 20.0, 2: 20.0, 3: 10.0},
    }.get,
)


def _reach_planning() -> dict[str, Any]:
    planning = _planning()
    ralco = _by_name(planning, "turbine_array")["RALCO"]
    ralco.update({"generator": "RALCO", "production_factor": 2.0, "capacity": 300.0})
    return planning


def _run_reach(tmp_path, planning=None, reach=_REACH, **options):
    planning = _reach_planning() if planning is None else planning
    report = EcoFlowWriter(
        planning,
        _ENTRIES,
        {"output_dir": tmp_path, "eco_flow_mode": "reach", **options},
        lambda: 25200.0,
        None,
        reach,
    ).run()
    return planning, report


def _qmin_of(tmp_path, planning, name):
    uid = _by_name(planning, "waterway_array")[name]["uid"]
    df = _table(tmp_path)
    return dict(zip(df[df.uid == uid].block, df[df.uid == uid].value))


def test_reach_caps_the_floor_during_an_upstream_outage(tmp_path):
    """RALCO out (Pmax 0, stage 2): only the 27.1 extraction reaches PANGUE."""
    planning, report = _run_reach(tmp_path)
    rec = {r["central"]: r for r in report}
    # stage 1: 300 (turbine) + 27.1 + 5 > 100 -> QMin; stage 2: 27.1 + 4
    assert _qmin_of(tmp_path, planning, "PANGUE_eco_min") == {
        1: 100.0,
        2: 100.0,
        3: pytest.approx(31.1),
    }
    assert rec["PANGUE"]["action"] == "reach"
    assert rec["PANGUE"]["reach_capped_stages"] == [2]
    assert "fmin_rule" in _by_name(planning, "waterway_array")["PANGUE_eco_min"]
    # PALMUCHO: the extraction (27.1) covers its 27.1 minimum
    assert "reach_capped_stages" not in rec["PALMUCHO"]
    # B_LaMina: only its own inflow, which always reaches it: the cap floor
    assert "reach_capped_stages" not in rec["B_LaMina"]
    # ANGOSTURA: PANGUE's spill reaches it (unbounded: driest inflow 4),
    # its own driest inflow 10, RALCO 27.1 -> 41.1 < 90
    assert _qmin_of(tmp_path, planning, "ANGOSTURA_eco_min")[3] == pytest.approx(41.1)


def test_reach_unbounded_waterway_keeps_the_cap_floor(tmp_path):
    planning = _reach_planning()
    planning["system"]["waterway_array"].append(
        {"uid": 77, "name": "free", "junction_a": "RALCO", "junction_b": "PANGUE"}
    )
    reach = EcoReachData(
        gen_pmax=_REACH.gen_pmax,
        inflow_min=lambda name: (
            {1: 150.0, 2: 150.0, 3: 120.0}
            if name == "RALCO"
            else _REACH.inflow_min(name)
        ),
    )
    planning, report = _run_reach(tmp_path, planning, reach)
    # RALCO now reaches PANGUE without bound: its driest inflow counts
    assert _qmin_of(tmp_path, planning, "PANGUE_eco_min")[3] == 100.0
    assert "reach_capped_stages" not in {r["central"]: r for r in report}["PANGUE"]


def test_reach_without_plp_data_uses_capacities_and_zero_inflow(tmp_path):
    planning = _reach_planning()
    _by_name(planning, "turbine_array")["RALCO"]["capacity"] = 50.0
    planning["system"]["flow_array"].append({"uid": 99, "name": "NOJ"})
    entries = [
        _entry("PANGUE", ["RALCO", "PANGUE", "NOJ", "MISSING"], [1, 2], [100.0, 100.0])
    ]
    report = EcoFlowWriter(
        planning,
        entries,
        {"output_dir": tmp_path, "eco_flow_mode": "reach"},
        lambda: 25200.0,
    ).run()
    # 50 (turbine) + 27.1 (extraction) + 0 (PANGUE inflow unknown)
    assert _qmin_of(tmp_path, planning, "PANGUE_eco_min") == {
        1: pytest.approx(77.1),
        2: pytest.approx(77.1),
        3: pytest.approx(77.1),
    }
    assert report[0]["reach_capped_stages"] == [1, 2]


def test_reach_soft_with_fcost_and_hard_fallback(tmp_path, caplog):
    planning, report = _run_reach(tmp_path, eco_flow_fcost=5.0)
    assert _by_name(planning, "waterway_array")["PANGUE_eco_min"]["fmin_fcost"] == 5.0
    planning = _reach_planning()
    planning["system"]["flow_array"] = []
    planning, report = _run_reach(tmp_path, planning)
    assert {r["central"]: r["action"] for r in report}["PANGUE"] == "hard"
    assert "without the inflow cap" in caplog.text


def test_reach_keeps_a_stage_minimum_the_reach_covers(tmp_path):
    entries = [_entry("PANGUE", ["RALCO", "PANGUE"], [1, 2], [100.0, 20.0])]
    planning = _reach_planning()
    report = EcoFlowWriter(
        planning,
        entries,
        {"output_dir": tmp_path, "eco_flow_mode": "reach"},
        lambda: 25200.0,
        None,
        _REACH,
    ).run()
    # stage 2: R = 27.1 + 4 = 31.1 >= 20, so QMin stays
    assert _qmin_of(tmp_path, planning, "PANGUE_eco_min")[3] == 20.0
    assert "reach_capped_stages" not in report[0]
