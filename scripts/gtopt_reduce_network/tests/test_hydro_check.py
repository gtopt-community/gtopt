# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the hydro hygiene checks on small synthetic networks."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_shared.hydro_graph import (
    build_hydro_graph,
    is_spill_waterway,
    waterway_role,
)
from gtopt_reduce_network._hydro_check import (
    CHECKS,
    check_cycles,
    check_dangling,
    check_direction,
    check_fmin_spill,
    check_free_exits,
    check_reservoir_spill,
    check_ror_chains,
    run_checks,
)
from gtopt_reduce_network.tests.hydro_cases import (
    chain_system,
    gen,
    junctions,
    planning,
    turbine,
    waterway,
)


def _kinds(findings: list) -> list[tuple[str, str]]:
    return sorted((f.kind, f.severity) for f in findings)


def _rsv(name: str, jun: str, **extra: object) -> dict[str, object]:
    return {"uid": 1, "name": name, "junction": jun, "eini": 1.0, **extra}


# -- graph -------------------------------------------------------------------


def test_spill_waterway_rule_matches_cpp() -> None:
    assert is_spill_waterway({"name": "X_ver"})
    assert is_spill_waterway({"name": "X_VER_1_2"})
    assert is_spill_waterway({"name": "Vert_X"})
    assert is_spill_waterway({"name": "x", "type": "Spill"})
    assert not is_spill_waterway({"name": "X_gen_1_2"})
    assert not is_spill_waterway({"name": "vertical"})


@pytest.mark.parametrize(
    ("ww", "role"),
    [
        ({"name": "A_gen_1_2"}, "gen"),
        ({"name": "A_ver_1_2"}, "spill"),
        ({"name": "filt_A_6_7"}, "filtration"),
        ({"name": "A_extrac_0_1_2"}, "extraction"),
        ({"name": "canal"}, "canal"),
        ({"name": "x", "type": "penstock"}, "gen"),
        ({"name": "x", "type": "seepage"}, "filtration"),
        ({"name": "x", "type": "extraction"}, "extraction"),
        ({"name": "x", "type": "spill"}, "spill"),
    ],
)
def test_waterway_role(ww: dict[str, str], role: str) -> None:
    assert waterway_role(ww) == role


def test_graph_arcs_and_costs() -> None:
    plan = planning(**chain_system())
    g = build_hydro_graph(plan)
    kinds = sorted((a.kind, a.src, a.dst) for a in g.arcs)
    assert ("storage_drain", "R", None) in kinds
    assert ("drain", "J4", None) in kinds
    assert ("turbine", "R", "J1") in kinds
    spill = g.by_name["R:spillway"]
    assert spill.cost == pytest.approx(0.1 * 0.0036)  # spill O&M only
    assert spill.spill and spill.reservoir == "R"
    assert g.by_name["J4:drain"].cost == pytest.approx(0.5)
    assert g.junctions["R"].inflows == ["inflow"]
    assert g.spill_om_cost("R") == pytest.approx(0.1)
    assert g.spill_mode("R") == "free"


def test_graph_default_spill_om_cost_from_defaults_file() -> None:
    plan = planning(**chain_system())
    plan["options"] = {}
    g = build_hydro_graph(plan)
    assert g.global_spill_om_cost == pytest.approx(1.0)


def test_graph_uid_refs_and_bad_refs() -> None:
    plan = planning(
        junction_array=junctions("A", "B"),
        waterway_array=[
            waterway(1, "W", 1, 2),
            waterway(2, "BAD", "A", "NOPE"),
            waterway(3, "BAD2", "NOPE", "A"),
        ],
    )
    g = build_hydro_graph(plan)
    assert g.by_name["W"].src == "A" and g.by_name["W"].dst == "B"
    assert ("Waterway:BAD", "junction_b", "NOPE") in g.bad_refs
    assert "BAD" not in g.by_name


def test_graph_flow_right_bypass_and_flow_out() -> None:
    plan = planning(
        junction_array=junctions("A", "B"),
        flow_right_array=[
            {
                "uid": 1,
                "name": "FR",
                "junction_a": "A",
                "junction_b": "B",
                "use_bypass": True,
                "bypass_cost": 2.0,
                "target": 5.0,
            },
            {"uid": 2, "name": "IRR", "junction_a": "A", "consumptive": True},
            {"uid": 3, "name": "NOJ"},
        ],
        flow_array=[
            {"uid": 1, "name": "OUT", "junction": "B", "direction": -1},
            {"uid": 2, "name": "FREE"},
            # priced outflow: the band [0, discharge] at fcost (#1161)
            {
                "uid": 3,
                "name": "PRICED",
                "junction": "B",
                "direction": -1,
                "discharge": 4.0,
                "fcost": [[3.0, 2.5]],
            },
        ],
    )
    g = build_hydro_graph(plan)
    assert not g.by_name["PRICED"].forced
    assert g.by_name["PRICED"].cost == 2.5
    assert not g.by_name["PRICED"].free
    assert g.by_name["FR"].dst == "B" and g.by_name["FR"].fmin_max == 5.0
    assert g.by_name["FR:bypass"].cost == 2.0
    assert g.by_name["IRR"].dst is None
    assert g.by_name["OUT"].forced
    assert "NOJ" not in g.by_name


def test_graph_schedules_inline_and_file(tmp_path: Path) -> None:
    import pandas as pd  # pylint: disable=import-outside-toplevel

    (tmp_path / "Waterway").mkdir()
    pd.DataFrame({"stage": [1, 1], "uid": [1, 2], "value": [-3.0, 4.0]}).to_csv(
        tmp_path / "Waterway" / "fmin.csv", index=False
    )
    plan = planning(
        junction_array=junctions("A", "B"),
        waterway_array=[
            waterway(1, "W", "A", "B", fmin="fmin", fmax=[[5.0, 7.0]]),
            waterway(2, "V", "A", "B", fmin="fmin", fcost=[1.0, 2.0], fmax=[]),
        ],
    )
    plan["options"]["input_directory"] = "."
    plan["options"]["input_format"] = "csv"
    g = build_hydro_graph(plan, tmp_path)
    assert g.by_name["W"].fmin_min == -3.0
    assert g.by_name["W"].fmax_max == 7.0
    assert g.by_name["V"].fmin_max == 4.0
    assert g.by_name["V"].cost == 1.0
    assert g.by_name["V"].fmax_max is None
    g2 = build_hydro_graph(plan, tmp_path, read_schedules=False)
    assert g2.by_name["W"].fmin_min is None


def test_graph_user_constraint_file_blocks_everything() -> None:
    plan = planning(junction_array=junctions("A"), user_constraint_file="uc.pampl")
    assert "*" in build_hydro_graph(plan).uc_refs


def test_graph_turbine_on_waterway_and_seepage() -> None:
    plan = planning(
        junction_array=junctions("A", "B"),
        waterway_array=[waterway(1, "G", "A", "B"), waterway(2, "S", "A", "B")],
        turbine_array=[{"uid": 1, "name": "T", "waterway": "G", "generator": "T"}],
        reservoir_seepage_array=[{"uid": 1, "waterway": 2, "reservoir": "R"}],
        generator_array=[gen(1, "T")],
    )
    g = build_hydro_graph(plan)
    assert g.by_name["G"].generates
    assert g.by_name["S"].forced


# -- cycles ------------------------------------------------------------------


def test_cycles_energy_free_costed() -> None:
    plan = planning(
        junction_array=junctions("A", "B", "C", "D", "E", "F"),
        turbine_array=[turbine(1, "T", "A", "B")],
        generator_array=[gen(1, "T")],
        waterway_array=[
            waterway(1, "back", "B", "A"),
            waterway(2, "cd", "C", "D"),
            waterway(3, "dc", "D", "C", lossfactor=0.1),
            waterway(4, "ef", "E", "F", fcost=1.0),
            waterway(5, "fe", "F", "E"),
        ],
    )
    found = check_cycles(build_hydro_graph(plan))
    assert _kinds(found) == [
        ("costed", "info"),
        ("energy", "warning"),
        ("free", "warning"),
    ]
    energy = next(f for f in found if f.kind == "energy")
    assert energy.data["generating"] == ["T"]


def test_cycles_self_loop_and_closed_arcs() -> None:
    plan = planning(
        junction_array=junctions("A", "B"),
        waterway_array=[
            waterway(1, "self", "A", "A"),
            waterway(2, "ab", "A", "B"),
            waterway(3, "ba", "B", "A", fmax=0.0),
        ],
    )
    found = check_cycles(build_hydro_graph(plan))
    assert [f.element for f in found] == ["A"]
    assert found[0].kind == "free" and found[0].severity == "info"


# -- free exits ----------------------------------------------------------------


def test_free_exits_dump_and_ror() -> None:
    plan = planning(
        junction_array=junctions("R", "X", "Y", "Z", drains=("X", "Z")),
        reservoir_array=[_rsv("R", "R")],
        waterway_array=[
            waterway(1, "R_to_X", "R", "X"),
            waterway(2, "sea", "Y", None),
            waterway(3, "priced", "R", None, fcost=1.0),
        ],
        flow_array=[{"uid": 1, "name": "f", "junction": "Y"}],
        turbine_array=[turbine(1, "T", "R", "Z")],
        generator_array=[gen(1, "T")],
        flow_right_array=[{"uid": 1, "name": "irr", "junction_a": "R"}],
    )
    found = check_free_exits(build_hydro_graph(plan))
    got = {(f.element, f.kind) for f in found}
    assert ("drain:X:drain", "dump") in got  # R -> X (free) -> drain
    assert ("waterway:sea", "ror") in got  # nothing stored reaches Y
    assert ("drain:Z:drain", "ror") in got  # only through a turbine
    assert not any("priced" in f.element or "irr" in f.element for f in found)


def test_free_exit_reach_stops_at_other_reservoirs() -> None:
    plan = planning(
        junction_array=junctions("R", "S", "X", drains=("X",)),
        reservoir_array=[_rsv("R", "R"), {**_rsv("S", "S"), "uid": 2}],
        waterway_array=[waterway(1, "rs", "R", "S"), waterway(2, "sx", "S", "X")],
    )
    found = check_free_exits(build_hydro_graph(plan))
    assert found[0].data["reservoirs"] == ["S"]


# -- reservoir spill ---------------------------------------------------------------


def test_reservoir_spill_routes() -> None:
    plan = planning(
        junction_array=junctions("A", "B", "C", "D", "E"),
        reservoir_array=[
            {"uid": 1, "name": "no_route", "junction": "A"},
            {"uid": 2, "name": "soft_end", "junction": "B", "efin_cost": 10.0},
            {"uid": 3, "name": "spillway", "junction": "C", "spillway_cost": 0.0},
            {
                "uid": 4,
                "name": "closed",
                "junction": "D",
                "spillway_cost": 1.0,
                "spillway_capacity": 0.0,
            },
            {"uid": 5, "name": "canal", "junction": "E"},
        ],
        turbine_array=[turbine(1, "T", "A", None), turbine(2, "U", "D", None)],
        generator_array=[gen(1, "T"), gen(2, "U")],
        waterway_array=[waterway(1, "free_out", "E", None)],
    )
    found = check_reservoir_spill(build_hydro_graph(plan))
    assert {(f.element, f.kind, f.severity) for f in found} == {
        ("Reservoir:no_route", "no_spill", "warning"),
        ("Reservoir:soft_end", "no_spill_efin_cost", "info"),
        ("Reservoir:closed", "no_spill", "warning"),
    }


_LAJA_REASON = (
    "Lago Laja: lago natural, tan grande y con tantas filtraciones que no es "
    "posible llenarlo; sin vertimiento por diseño"
)


def test_reservoir_spill_by_design() -> None:
    """``no_spill_reason`` turns the missing route into an info with the reason."""
    plan = planning(
        junction_array=junctions("A", "B", "C", "D"),
        reservoir_array=[
            {
                "uid": 1,
                "name": "ELTORO",
                "junction": "A",
                "no_spill_reason": _LAJA_REASON,
            },
            # by design wins over the efin_cost info
            {
                "uid": 2,
                "name": "soft_by_design",
                "junction": "B",
                "efin_cost": 10.0,
                "no_spill_reason": "  natural lake  ",
            },
            # blank / non-string reasons are no statement: warning kept
            {"uid": 3, "name": "blank", "junction": "C", "no_spill_reason": "  "},
            {"uid": 4, "name": "nonstr", "junction": "D", "no_spill_reason": 1},
        ],
        turbine_array=[
            turbine(i, f"T{i}", j, None) for i, j in enumerate("ABCD", start=1)
        ],
        generator_array=[gen(i, f"T{i}") for i in range(1, 5)],
    )
    found = {f.element: f for f in check_reservoir_spill(build_hydro_graph(plan))}
    assert {(e, f.kind, f.severity) for e, f in found.items()} == {
        ("Reservoir:ELTORO", "no_spill_by_design", "info"),
        ("Reservoir:soft_by_design", "no_spill_by_design", "info"),
        ("Reservoir:blank", "no_spill", "warning"),
        ("Reservoir:nonstr", "no_spill", "warning"),
    }
    laja = found["Reservoir:ELTORO"]
    assert laja.data == {"junction": "A", "no_spill_reason": _LAJA_REASON}
    assert _LAJA_REASON in laja.message
    assert "by design" in laja.message
    assert found["Reservoir:soft_by_design"].data["no_spill_reason"] == "natural lake"


def test_reservoir_spill_by_design_with_route_is_silent() -> None:
    """A reason on a reservoir that does spill changes nothing (no finding)."""
    plan = planning(
        junction_array=junctions("A"),
        reservoir_array=[
            {
                "uid": 1,
                "name": "R",
                "junction": "A",
                "spillway_cost": 0.0,
                "no_spill_reason": "stale",
            }
        ],
    )
    assert not check_reservoir_spill(build_hydro_graph(plan))


# -- dangling ------------------------------------------------------------------------


def test_dangling() -> None:
    plan = planning(
        junction_array=junctions("iso", "dead", "dry", "up", "sink", "R"),
        reservoir_array=[_rsv("R", "R")],
        flow_array=[{"uid": 1, "name": "f", "junction": "dead"}],
        waterway_array=[
            waterway(1, "w", "dry", None),
            waterway(2, "bad", "up", "nope"),
        ],
        turbine_array=[
            turbine(1, "T", "up", "sink"),
            turbine(2, "TR", "up", "R"),
            {"uid": 3, "name": "orphan", "generator": "ghost", "flow": "f"},
        ],
        generator_array=[gen(1, "T"), gen(2, "TR")],
    )
    found = check_dangling(build_hydro_graph(plan))
    got = {(f.kind, f.element) for f in found}
    assert ("isolated", "Junction:iso") in got
    assert ("dead_end", "Junction:dead") in got
    assert ("dead_end", "Junction:sink") in got
    assert ("dead_end", "Junction:R") in got  # reservoir can only fill
    assert ("dry", "Junction:dry") in got
    assert ("dry", "Junction:up") in got
    assert ("stranded_turbine", "Turbine:T") in got
    assert ("stranded_turbine", "Turbine:TR") not in got  # reaches storage
    assert ("bad_ref", "Waterway:bad") in got
    assert ("bad_ref", "Turbine:orphan") in got


# -- direction -------------------------------------------------------------------------


def test_direction() -> None:
    plan = planning(
        junction_array=junctions("A", "B"),
        waterway_array=[
            waterway(1, "A_gen_1_2", "A", "B", fmin=-5.0),
            waterway(2, "canal", "A", "B", fmin=[[-1.0, 0.0]]),
            waterway(3, "river", "A", "B", fmin=-1.0, type="river"),
            waterway(4, "ok", "A", "B", fmin=0.0),
            waterway(5, "sea", "A", None, fmin=-2.0),
            waterway(6, "tw", "A", "B", fmin=-1.0),
        ],
        turbine_array=[
            {
                "uid": 1,
                "name": "T",
                "waterway": "tw",
                "generator": "T",
                "junction_a": "A",
            }
        ],
        generator_array=[gen(1, "T")],
    )
    found = check_direction(build_hydro_graph(plan))
    assert {(f.element, f.kind) for f in found} == {
        ("Waterway:A_gen_1_2", "reversible_one_way"),
        ("Waterway:canal", "reversible_canal"),
        ("Waterway:river", "reversible_one_way"),
        ("Waterway:sea", "reversible_one_way"),
        ("Waterway:tw", "reversible_one_way"),
    }


# -- fmin via spill ----------------------------------------------------------------------


def _floor_plan(mode: str | None, floor_kind: str = "waterway") -> dict[str, object]:
    rsv = {
        "uid": 1,
        "name": "R",
        "junction": "R",
        "spillway_cost": 0.0,
        "spill_junction": "M",
    }
    if mode is not None:
        rsv["spill_mode"] = mode
    system: dict[str, object] = {
        "junction_array": junctions("R", "M", "E"),
        "reservoir_array": [rsv],
        "turbine_array": [turbine(1, "T", "R", "M")],
        "generator_array": [gen(1, "T")],
        "waterway_array": [waterway(1, "M_to_E", "M", "E")],
    }
    if floor_kind == "waterway":
        system["waterway_array"] = [waterway(1, "eco", "M", "E", fmin=[[3.0, 0.0]])]
    else:
        system["flow_right_array"] = [
            {"uid": 1, "name": "eco", "junction_a": "M", "target": 4.0}
        ]
    return planning(**system)


@pytest.mark.parametrize("floor_kind", ["waterway", "flow_right"])
def test_fmin_spill_free_mode_flags(floor_kind: str) -> None:
    found = check_fmin_spill(build_hydro_graph(_floor_plan(None, floor_kind)))
    assert len(found) == 1
    assert found[0].data["reservoir"] == "R"
    assert found[0].data["spill_arcs"] == ["R:spillway"]


def test_fmin_spill_overflow_mode_clean() -> None:
    assert not check_fmin_spill(build_hydro_graph(_floor_plan("overflow")))
    plan = _floor_plan(None)
    plan["options"]["model_options"]["reservoir_spill_mode"] = "overflow"
    assert not check_fmin_spill(build_hydro_graph(plan))


def test_fmin_spill_floor_on_spill_waterway_itself() -> None:
    plan = planning(
        junction_array=junctions("R", "E"),
        reservoir_array=[_rsv("R", "R")],
        waterway_array=[waterway(1, "R_ver", "R", "E", fmin=2.0)],
    )
    found = check_fmin_spill(build_hydro_graph(plan))
    assert found and found[0].data["spill_arcs"] == ["R_ver"]


def test_fmin_spill_reach_stops_at_reservoir() -> None:
    plan = planning(
        junction_array=junctions("R", "S", "E"),
        reservoir_array=[
            {
                "uid": 1,
                "name": "R",
                "junction": "R",
                "spillway_cost": 0.0,
                "spill_junction": "S",
            },
            {"uid": 2, "name": "S", "junction": "S"},
        ],
        waterway_array=[waterway(1, "S_out", "S", "E", fmin=1.0)],
    )
    assert not check_fmin_spill(build_hydro_graph(plan))


# -- ror chains --------------------------------------------------------------------------


def test_ror_chains() -> None:
    plan = planning(**chain_system(pass_through=False))
    found = check_ror_chains(build_hydro_graph(plan))
    assert {f.element: f.kind for f in found} == {
        "Junction:J2": "collapsible",  # T0 -> J2 -> T1
        "Junction:J3": "collapsible",
    }
    assert found[0].data["mw"] > 0.0
    plan["system"]["waterway_array"] = [waterway(9, "J3_ver", "J3", "J4")]
    plan["system"]["flow_array"].append({"uid": 2, "name": "f2", "junction": "J2"})
    found = check_ror_chains(build_hydro_graph(plan))
    assert {f.element: f.data["reason"] for f in found} == {
        "Junction:J2": "intermediate inflow",
        "Junction:J3": "intermediate spill / outlet",
    }


# -- runner ---------------------------------------------------------------------------------


def test_run_checks_and_report() -> None:
    report = run_checks(build_hydro_graph(planning(**chain_system())))
    assert report.checks == CHECKS
    data = report.as_dict()
    json.dumps(data)
    assert set(data["severity"]) == {"error", "warning", "info"}
    assert report.counts()["ror_chains"]
    skipped = run_checks(build_hydro_graph(planning(**chain_system())), skip=CHECKS)
    assert not skipped.findings and not skipped.checks
    with pytest.raises(ValueError, match="unknown hydro check"):
        run_checks(build_hydro_graph(planning()), skip=["nope"])
