# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--irrigation-source``: Laja / Maule agreements on a PLEXOS case."""

from __future__ import annotations

import copy
import hashlib
import json
import re
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt._irrigation import (
    IrrigationProjector,
    apply_irrigation_source,
    load_irrigation_map,
    load_irrigation_topology,
)

_PLP = Path(__file__).resolve().parents[2] / "cases" / "plp_min_irrigation"
_CMD = 1.0 / 24.0  # PLEXOS CEN volume unit: m3/s.day


def _planning() -> dict[str, Any]:
    """The PLEXOS pieces the packaged map points at (05-25 names)."""
    junctions = [
        "ELTORO", "POLCURA", "Post_Antuco", "RUCUE", "Post_Quilleco", "LAJA_I",
        "L_Maule", "LA_MINA", "CIPRESES", "OJOS_DE_AGUA", "B_Maule",
        "PEHUENCHE", "COLBUN", "MACHICURA", "Post_Machicura", "SANIGNACIO",
    ]  # fmt: skip
    res = [
        ("ELTORO", 11455.8, 64651.5),
        ("COLBUN", 8741.2, 17411.8),
        ("L_Maule", 7788.1, 17601.0),
        ("CIPRESES", 1000.0, 2000.0),
    ]
    turbines = [
        ("turbine_EL_TORO_U2", "ELTORO", "POLCURA"),
        ("turbine_EL_TORO_U3", "ELTORO", "POLCURA"),
        ("turbine_CIPRESES_U1", "CIPRESES", "LA_MINA"),
        ("turbine_LOS_CONDORES_U1", "L_Maule", "LA_MINA"),
        ("turbine_COLBUN_U1", "COLBUN", "MACHICURA"),
    ]
    inflows = ["B_Maule", "B_M_Isla", "CIPRESES", "COLBUN", "L_Maule", "LA_MINA"]
    return {
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1.0} for i in range(24)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 24}],
            "scenario_array": [{"uid": 1}],
        },
        "system": {
            "junction_array": [
                {"uid": i + 1, "name": n} for i, n in enumerate(junctions)
            ],
            "reservoir_array": [
                {
                    "uid": i + 1,
                    "name": n,
                    "junction": n,
                    "eini": e0,
                    "emin": 0.0,
                    "emax": em,
                    "flow_conversion_rate": _CMD,
                }
                for i, (n, e0, em) in enumerate(res)
            ],
            "turbine_array": [
                {"uid": i + 1, "name": n, "junction_a": a, "junction_b": b}
                for i, (n, a, b) in enumerate(turbines)
            ],
            "waterway_array": [
                {
                    "uid": 1,
                    "name": "Ext_Maule",
                    "junction_a": "L_Maule",
                    "junction_b": "LA_MINA",
                },
                {
                    "uid": 2,
                    "name": "Filt_Inv",
                    "junction_a": "CIPRESES",
                    "junction_b": "OJOS_DE_AGUA",
                    "fmin": 12.3,
                    "fmax": 12.3,
                },
            ],  # fmt: skip
            "flow_array": [
                {"uid": i + 1, "name": f"inflow_{n}", "junction": n, "discharge": 10.0}
                for i, n in enumerate(inflows)
            ],  # fmt: skip
            "flow_right_array": [
                {"uid": 1, "name": "soft_Filt_Colb", "junction_a": "COLBUN"},
                {"uid": 2, "name": "soft_Riego_NoGen_Colbun", "junction_a": "COLBUN"},
                {"uid": 3, "name": "soft_Riego_RUCUE", "junction_a": "RUCUE"},
            ],
        },
    }


def test_map_loads() -> None:
    m = load_irrigation_map()
    assert {o["plp_name"] for o in m.offtakes} >= {"RieSur123SCDZ", "RieCMNB"}
    by = {o["plp_name"]: o for o in m.offtakes}
    assert by["RieSur123SCDZ"]["plexos"] == "Post_Machicura"
    assert by["RieCMNB"]["plexos"] == "COLBUN"
    assert m.reservoirs["LMAULE"] == "L_Maule"
    assert m.drop == [
        "soft_Riego_NoGen_Colbun",
        "soft_Riego_RUCUE",
        "soft_Riego_B_Maule",
        "soft_Riego_SANIGNACIO",
    ]


def test_off_by_default(tmp_path: Path) -> None:
    p = _planning()
    ref = copy.deepcopy(p)
    assert apply_irrigation_source(p, {}, tmp_path) is None
    assert p == ref


@pytest.fixture(name="projected")
def _projected(tmp_path: Path) -> tuple[dict[str, Any], dict[str, Any], Path]:
    p = _planning()
    rep = apply_irrigation_source(
        p,
        {
            "irrigation_source": str(_PLP),
            "rules_mode": "hard_first",
            "irrigation_topology": "plexos",
        },
        tmp_path,
    )
    assert rep is not None
    return p, rep, tmp_path


def test_offtakes_and_drop(projected: Any) -> None:
    p, rep, _ = projected
    s = p["system"]
    frs = {f["name"]: f for f in s["flow_right_array"]}
    assert "soft_Riego_NoGen_Colbun" not in frs and "soft_Riego_RUCUE" not in frs
    assert "soft_Filt_Colb" in frs
    assert rep["dropped"] == ["soft_Riego_NoGen_Colbun", "soft_Riego_RUCUE"]
    sur = frs["RieSur123SCDZ_irrigation_right"]
    assert sur["junction_a"] == "Post_Machicura" and sur["consumptive"] is True
    saltos = frs["RieSaltos_irrigation_right"]
    assert saltos["junction_b"] == "LAJA_I" and saltos["consumptive"] is False
    feeds = {w["name"]: w for w in s["waterway_array"]}
    assert feeds["feed_RieCMNB"]["junction_a"] == "COLBUN"
    assert feeds["feed_RieCMNB"]["fmax"] == 30.0
    assert "RieCMNB" in {j["name"] for j in s["junction_array"]}
    # the Maule retiro of CMNB withdraws at the new offtake junction
    assert frs["retiro_CMNB"]["junction_a"] == "RieCMNB"
    # uids stay unique per class
    for key in ("flow_right_array", "junction_array", "waterway_array"):
        uids = [e["uid"] for e in s[key]]
        assert len(uids) == len(set(uids)), key


def test_pampl_translated(projected: Any) -> None:
    p, rep, out = projected
    s = p["system"]
    assert s["user_constraint_files"] == rep["files"]
    assert set(rep["files"]) == {"laja.pampl", "maule.pampl", "irrigation_refs.pampl"}
    code = "\n".join(
        ln
        for f in rep["files"]
        for ln in (out / f).read_text(encoding="utf-8").splitlines()
        if not ln.lstrip().startswith("#")
    )
    for plp in ("turbine('ELTORO')", "waterway('LMAULE_gen", "flow('B_Maule')",
                "reservoir('LMAULE')", "seepage("):  # fmt: skip
        assert plp not in code
    assert "flow_right('plp_ref_ELTORO').flow = turbine('turbine_EL_TORO_U2')" in code
    assert "waterway('Ext_Maule').flow" in code
    # PLP inflows without a PLEXOS Flow: pinned accounting carriers
    carriers = {f["name"]: f for f in s["flow_right_array"]}
    pin = carriers["plp_ref_CMNTronco"]
    assert pin["fmin"] == pin["fmax"] and "junction_a" not in pin


def test_reservoir_volumes_rescaled(projected: Any) -> None:
    p, _, out = projected
    k = 0.0036 / _CMD  # hm3 per CMD
    frs = {f["name"]: f for f in p["system"]["flow_right_array"]}
    rule = frs["maule_gasto_ordinario_elec"]["bound_rule"]
    assert rule["reservoir"] == "L_Maule"
    vols = [seg["volume"] for seg in rule["segments"]]
    # PLP v_reserva_extraord (hm3) at the rule break, now in CMD
    assert any(abs(v * k - 129.0) < 1e-6 for v in vols)
    text = (out / "maule.pampl").read_text(encoding="utf-8")
    m = re.search(r"reservoir\('L_Maule'\)\.energy >= ([0-9.]+)", text)
    assert m is not None and float(m[1]) * k == pytest.approx(129.0)


def test_unknown_reference_fails(tmp_path: Path) -> None:
    proj = IrrigationProjector(_planning(), {"irrigation_source": str(_PLP)})
    with pytest.raises(ValueError, match="no PLEXOS element"):
        proj.translate_pampl("constraint x:\n  turbine('NOPE').flow >= 1;\n", {})
    with pytest.raises(ValueError, match="other than energy"):
        proj.translate_pampl("constraint x:\n  reservoir('ELTORO').drain >= 1;\n", {})


# -- --irrigation-topology physical --------------------------------------------

#: sha256 of the plexos-mode projection of ``_planning()``: planning JSON with
#: sorted keys + every written file, the PAMPL without comments and blank
#: lines.  The ``physical`` topology must not change it.  2026-12-24: updated
#: for the agreement rules of 1.5.0 (2025 level-volume curve, ledgers, deficit
#: cap, savings account, stage rows).  2026-12-26: the Laja district deficit is
#: measured on the stage average, as PLP; the priced Canelon intake right of the
#: Maule is gone (``maule_canelon_cost=none``).  Only update with an intended
#: change.
_PLEXOS_MODE_SHA = "3bc3c046e7ae1a88f5d4d4cb26165be11525fe00f91e58f8415f66dbf10d21dc"


def _digest(p: dict[str, Any], out: Path) -> str:
    h = hashlib.sha256(json.dumps(p, sort_keys=True).encode())
    for f in sorted(out.iterdir()):
        h.update(f.name.encode())
        data = f.read_bytes()
        if f.suffix == ".pampl":  # the rules, not their comments and spacing
            data = b"\n".join(
                line
                for line in data.splitlines()
                if line.strip() and not line.lstrip().startswith(b"#")
            )
        h.update(data)
    return h.hexdigest()


def test_plexos_mode_byte_identical(tmp_path: Path) -> None:
    p = _planning()
    apply_irrigation_source(
        p,
        {
            "irrigation_source": str(_PLP),
            "rules_mode": "hard_first",
            "irrigation_topology": "plexos",
        },
        tmp_path,
    )
    assert _digest(p, tmp_path) == _PLEXOS_MODE_SHA
    s = p["system"]
    assert not {"Armerillo", "BPretilCol"} & {j["name"] for j in s["junction_array"]}


@pytest.mark.parametrize("topology", ["plexos", "physical"])
@pytest.mark.parametrize("model", ["agreement", "plp"])
def test_rules_read_existing_flows(tmp_path: Path, topology: str, model: str) -> None:
    """Every rule of every right names Flow elements of the PLEXOS case."""
    p = _planning()
    if topology == "physical":  # the inflows the physical map points at
        p["system"]["flow_array"] += [
            {"uid": 91, "name": "inflow_Armerillo", "junction": "COLBUN"},
            {"uid": 92, "name": "inflow_Rio_Melado", "junction": "PEHUENCHE"},
        ]
    apply_irrigation_source(
        p,
        {
            "irrigation_source": str(_PLP),
            "irrigation_topology": topology,
            "irrigation_model": model,
        },
        tmp_path,
    )
    flows = {f["name"] for f in p["system"]["flow_array"]}
    read = {
        name
        for fr in p["system"]["flow_right_array"]
        for key in ("bound_rule", "fmin_rule", "fmax_rule")
        if isinstance(fr.get(key), dict)
        for name in fr[key].get("flows") or []
    }
    assert read <= flows
    # The deficit of each hydrology needs every inflow of the basin.
    assert bool(read) == (topology == "physical")


def test_rule_with_unknown_inflow_rejected() -> None:
    proj = IrrigationProjector(_planning(), {})
    rule = {"axis": "inflow", "flows": ["NOPE"], "segments": []}
    with pytest.raises(ValueError, match="no PLEXOS Flow.*NOPE"):
        proj.translate_entity({"name": "a", "fmax_rule": rule})


def test_bad_topology_rejected() -> None:
    with pytest.raises(ValueError, match="topology"):
        IrrigationProjector(_planning(), {"irrigation_topology": "nope"})
    with pytest.raises(ValueError, match="topology"):
        load_irrigation_map(topology="nope")


def test_map_topology_filter() -> None:
    plx = {o["plp_name"]: o["plexos"] for o in load_irrigation_map().offtakes}
    phy = {
        o["plp_name"]: o["plexos"]
        for o in load_irrigation_map(topology="physical").offtakes
    }
    assert plx["RieCMNA"] == "B_Maule" and phy["RieCMNA"] == "BPasoNevado"
    assert phy["RieCMNB"] == "BPretilCol"
    assert phy["RieMaitenes"] == "SanClemente_toma"
    assert phy["RieMolinosOtros"] == "Post_SanIgnacio"
    assert plx["RieSur123SCDZ"] == phy["RieSur123SCDZ"] == "Post_Machicura"
    m = load_irrigation_map(topology="physical")
    assert m.inflows["CMNTronco"] == "inflow_Armerillo"
    assert "soft_Riego_SANIGNACIO" in m.drop
    actions = {r["action"] for r in load_irrigation_topology()}
    assert actions == {
        "junction", "waterway", "retarget", "spill", "turbine", "drain",
        "inflow_split", "inflow_fill", "route_right", "sink",
    }  # fmt: skip
    assert m.inflows["Rio_Melado"] == "inflow_Rio_Melado|inflow_PEHUENCHE"


def _physical_planning() -> dict[str, Any]:
    """``_planning()`` plus the PLEXOS Maule pieces the topology rewires."""
    p = _planning()
    s = p["system"]
    s["junction_array"] += [
        {"uid": 100 + i, "name": n}
        for i, n in enumerate(["LOS_HIERROS", "Post_Machicura_x"])
    ]
    s["junction_array"] = [
        {**j, "drain": True, "drain_cost": 3.6} if j["name"] == "SANIGNACIO" else j
        for j in s["junction_array"]
    ]
    s["reservoir_array"].append(
        {
            "uid": 9,
            "name": "PEHUENCHE",
            "junction": "PEHUENCHE",
            "eini": 1240.0,
            "emin": 1233.0,
            "emax": 1546.0,
            "flow_conversion_rate": _CMD,
            "spillway_cost": 3.6,
        }
    )
    s["turbine_array"] += [
        {
            "uid": 20,
            "name": "turbine_PEHUENCHE_U2",
            "generator": "PEHUENCHE_U2",
            "junction_a": "PEHUENCHE",
            "junction_b": "COLBUN",
            "production_factor": 1.74,
        },
        {
            "uid": 21,
            "name": "turbine_SAN_IGNACIO",
            "generator": "SAN_IGNACIO",
            "junction_a": "SANIGNACIO",
            "production_factor": 0.19,
        },
        {
            "uid": 22,
            "name": "turbine_LOS_HIERROS",
            "generator": "LOS_HIERROS",
            "junction_a": "LOS_HIERROS",
            "junction_b": "PEHUENCHE",
            "production_factor": 0.9,
        },
    ]
    s["waterway_array"] += [
        {"uid": 3, "name": "B_Maule", "junction_a": "B_Maule",
         "junction_b": "PEHUENCHE"},
        {"uid": 4, "name": "Vert_B_Maule", "junction_a": "B_Maule",
         "junction_b": "COLBUN", "fcost": 3.6},
        {"uid": 5, "name": "Post_Machicura", "junction_a": "Post_Machicura",
         "junction_b": "SANIGNACIO"},
    ]  # fmt: skip
    s["flow_array"] += [
        {"uid": 20, "name": "inflow_PEHUENCHE", "junction": "PEHUENCHE",
         "discharge": [[[9.6] * 24]]},
        {"uid": 21, "name": "inflow_LOS_HIERROS", "junction": "LOS_HIERROS",
         "discharge": [[[11.9] * 24]]},
    ]  # fmt: skip
    for f in s["flow_array"]:
        if f["name"] == "inflow_COLBUN":
            f["discharge"] = [[[12.5] * 24]]
    s["generator_array"] = [
        {"uid": 1, "name": "SAN_CLEMENTE", "pmax": [[3.8] * 24]},
        {"uid": 2, "name": "CHIBURGO", "pmax": 0.0},  # offline in the PCP
        {"uid": 3, "name": "SAN_IGNACIO", "pmax": 35.4},
        {"uid": 4, "name": "PEHUENCHE_U2", "pmax": 270.0},
        {"uid": 5, "name": "LOS_HIERROS", "pmax": 25.0},
    ]
    s["flow_right_array"].append(
        {"uid": 4, "name": "soft_Riego_SANIGNACIO", "junction_a": "SANIGNACIO"}
    )
    return p


@pytest.fixture(name="physical")
def _physical(tmp_path: Path) -> tuple[dict[str, Any], dict[str, Any], Path]:
    p = _physical_planning()
    rep = apply_irrigation_source(
        p, {"irrigation_source": str(_PLP), "rules_mode": "hard_first"}, tmp_path
    )
    assert rep is not None
    return p, rep, tmp_path


def _edges(s: dict[str, Any]) -> list[tuple[str, str, str]]:
    """(arc, from, to) of every water path; '' = leaves the basin."""
    out = [
        (str(e["name"]), str(e["junction_a"]), str(e.get("junction_b") or ""))
        for key in ("waterway_array", "turbine_array")
        for e in s.get(key, [])
    ]
    for r in s.get("reservoir_array", []):
        if r.get("spill_junction"):
            out.append((f"{r['name']}.spill", r["name"], r["spill_junction"]))
    return out


def _reach(s: dict[str, Any], start: str) -> set[str]:
    adj: dict[str, set[str]] = {}
    for _, a, b in _edges(s):
        if b:
            adj.setdefault(a, set()).add(b)
    seen, todo = {start}, [start]
    while todo:
        for nxt in adj.get(todo.pop(), ()):
            if nxt not in seen:
                seen.add(nxt)
                todo.append(nxt)
    return seen


def test_physical_nodes_and_arcs(physical: Any) -> None:
    p, rep, _ = physical
    s = p["system"]
    topo = rep["topology"]
    assert rep["missing"] == [] or all("inflow" not in m for m in rep["missing"])
    names = {j["name"] for j in s["junction_array"]}
    assert {"Armerillo", "BPasoNevado", "BCanelon", "BPretilCol",
            "Chiburgo_toma", "Post_SanIgnacio", "Rio_Melado",
            "C_Melado"} <= names  # fmt: skip
    arcs = {n: (a, b) for n, a, b in _edges(s)}
    assert arcs["Vert_B_Maule"] == ("B_Maule", "Armerillo")
    assert arcs["PEHUENCHE.spill"] == ("PEHUENCHE", "Armerillo")
    assert arcs["turbine_PEHUENCHE_U2"] == ("PEHUENCHE", "BCanelon")
    assert arcs["Bocatoma_Armerillo"] == ("Armerillo", "BPasoNevado")
    assert arcs["Rio_Maule_Armerillo"] == ("Armerillo", "BCanelon")
    assert arcs["Canalon"] == ("BCanelon", "BPretilCol")
    assert arcs["Rio_Maule_Colbun"] == ("BCanelon", "COLBUN")
    assert arcs["Paso_Nevado"] == ("BPasoNevado", "BPretilCol")
    assert arcs["COLBUN_extrac_425"] == ("COLBUN", "BPretilCol")
    assert arcs["feed_RieCMNA"] == ("BPasoNevado", "RieCMNA")
    assert arcs["feed_RieCMNB"] == ("BPretilCol", "RieCMNB")
    assert arcs["Canal_Maitenes"] == ("BPretilCol", "SanClemente_toma")
    assert arcs["feed_RieMaitenes"] == ("SanClemente_toma", "RieMaitenes")
    assert arcs["feed_RieMelado"] == ("C_Melado", "RieMelado")
    assert arcs["turbine_SAN_CLEMENTE"] == ("SanClemente_toma", "RieMaitenes")
    # Chiburgo is offline in this PCP: no turbine, the bypass carries water
    assert "turbine_CHIBURGO" not in arcs
    assert "offline" in topo["not_coupled"]["CHIBURGO"]
    assert arcs["feed_RieMauleSur"] == ("Chiburgo_toma", "RieMauleSur")
    wws = {w["name"]: w for w in s["waterway_array"]}
    assert wws["Canalon"]["fmax"] == 180.0
    assert wws["COLBUN_extrac_425"]["fmax"] == 50.0
    assert wws["COLBUN_extrac_Chiburgo"]["fmax"] == 24.0
    assert wws["feed_RieCMNB"]["fmax"] == 30.0
    turb = {t["name"]: t for t in s["turbine_array"]}
    assert turb["turbine_SAN_CLEMENTE"]["production_factor"] == pytest.approx(0.324)
    assert turb["turbine_SAN_CLEMENTE"]["generator"] == "SAN_CLEMENTE"
    # the irrigation soft flows the agreements replace are gone
    frs = {f["name"] for f in s["flow_right_array"]}
    assert "soft_Riego_SANIGNACIO" not in frs
    for key in ("junction_array", "waterway_array", "turbine_array", "flow_array"):
        uids = [e["uid"] for e in s[key]]
        assert len(uids) == len(set(uids)), key


def test_physical_water_conservation(physical: Any) -> None:
    """Every new node is a pass-through: water in has a way out, the
    PLEXOS inflow total is unchanged, no new node drains or stores."""
    p, rep, _ = physical
    s = p["system"]
    ref = _physical_planning()["system"]

    def total(sys_: dict[str, Any]) -> float:
        return sum(_flat_sum(f["discharge"]) for f in sys_["flow_array"])

    assert total(s) == pytest.approx(total(ref))
    split = rep["topology"]["inflow_split"]["inflow_Armerillo"]
    assert 0.0 < split["fraction"] < 1.0 and split["from"] == "inflow_COLBUN"
    juncs = {j["name"]: j for j in s["junction_array"]}
    outs = {a for _, a, _ in _edges(s)} | {
        str(f["junction_a"]) for f in s["flow_right_array"] if f.get("junction_a")
    }
    ins = {b for _, _, b in _edges(s) if b} | {f["junction"] for f in s["flow_array"]}
    reservoirs = {r["name"] for r in s["reservoir_array"]}
    for n in rep["topology"]["junctions"]:
        assert n not in reservoirs
        assert n in ins and n in outs, n
        # only the river below San Ignacio and the Maitenes canal surplus
        # (PLP RieMaitenes is a sink) leave the basin
        assert not juncs[n].get("drain") or n in {"Post_SanIgnacio", "SanClemente_toma"}


def test_cmna_uses_intermediate_inflow(physical: Any) -> None:
    p, _, out = physical
    s = p["system"]
    flows = {f["name"]: f for f in s["flow_array"]}
    assert flows["inflow_Armerillo"]["junction"] == "Armerillo"
    # the intermediate basin, the Maule past the Pehuenche intake and the
    # Melado spill all reach the CMNA (and, via Paso Nevado, the CMNB) offtake
    for start in ("Armerillo", "B_Maule", "PEHUENCHE"):
        assert {"RieCMNA", "RieCMNB"} <= _reach(s, start), start
    # ... and Colbun only through the river: CMNA does not hang off COLBUN
    assert "RieCMNA" not in _reach(s, "COLBUN")
    # the agreement's Armerillo row reads the physical inflow, not a pin
    code = (out / "maule.pampl").read_text(encoding="utf-8")
    assert "flow('inflow_Armerillo').flow" in code
    assert "plp_ref_CMNTronco" not in code
    assert "flow_right('plp_ref_BCanelon_gen')" not in code
    # the Canelon intake has no price by default, so it needs no right
    assert "flow_right('maule_bocatoma_canelon')" not in code
    assert "Canalon" in {w["name"] for w in s["waterway_array"]}
    # cota 425 closes the direct Colbun intake to the Pretil only
    assert "waterway('COLBUN_extrac_425').flow <= flow_right('maule_cota_425')" in code


def test_molinos_otros_passes_san_ignacio(physical: Any) -> None:
    p, _, _ = physical
    s = p["system"]
    into_post = {(n, a) for n, a, b in _edges(s) if b == "Post_SanIgnacio"}
    assert into_post == {
        ("turbine_SAN_IGNACIO", "SANIGNACIO"),
        ("Vert_SANIGNACIO_rio", "SANIGNACIO"),
    }
    feeds = [n for n, _, b in _edges(s) if b == "RieMolinosOtros"]
    assert feeds == ["feed_RieMolinosOtros"]
    assert {n for n, a, _ in _edges(s) if a == "SANIGNACIO"} == {
        "turbine_SAN_IGNACIO",
        "Vert_SANIGNACIO_rio",
    }
    juncs = {j["name"]: j for j in s["junction_array"]}
    assert not juncs["SANIGNACIO"].get("drain")  # no escape above the plant
    assert juncs["Post_SanIgnacio"]["drain"] is True
    assert juncs["Post_SanIgnacio"]["drain_cost"] == 3.6
    frs = {f["name"]: f for f in s["flow_right_array"]}
    assert frs["retiro_MolinosOtros"]["junction_a"] == "RieMolinosOtros"


def test_missing_generator_is_proposed_not_added(tmp_path: Path) -> None:
    p = _physical_planning()
    s = p["system"]
    s["generator_array"] = [
        g for g in s["generator_array"] if g["name"] != "SAN_CLEMENTE"
    ]
    rep = apply_irrigation_source(
        p, {"irrigation_source": str(_PLP), "rules_mode": "hard_first"}, tmp_path
    )
    assert rep is not None
    assert "proposed" in rep["topology"]["not_coupled"]["SAN_CLEMENTE"]
    assert "turbine_SAN_CLEMENTE" not in {t["name"] for t in s["turbine_array"]}
    assert "SAN_CLEMENTE" not in {g["name"] for g in s["generator_array"]}


def test_dead_end_node_fails_loudly(tmp_path: Path) -> None:
    topo = tmp_path / "topo.csv"
    topo.write_text(
        "action,name,element,junction_a,junction_b,fmax,factor,plp,note\n"
        "junction,Lonely,,,,,,,\n"
        "waterway,into_lonely,,COLBUN,Lonely,,,,\n",
        encoding="utf-8",
    )
    proj = IrrigationProjector(_planning(), {"irrigation_topology_file": str(topo)})
    proj.build_topology_nodes()
    with pytest.raises(ValueError, match="no outflow"):
        proj.build_topology_arcs()


def _flat_sum(v: Any) -> float:
    if isinstance(v, list):
        return sum(_flat_sum(x) for x in v)
    return float(v)


def test_topology_guards_report_and_skip(tmp_path: Path) -> None:
    """Rows whose PLEXOS element / junction is absent or not where the table
    expects it are reported and left alone, never applied blindly."""
    topo = tmp_path / "topo.csv"
    topo.write_text(
        "action,name,element,junction_a,junction_b,fmax,factor,plp,note\n"
        "junction,COLBUN,,,,,,,already there\n"
        "junction,Nodo,,,,,,,\n"
        "waterway,Nodo_out,,Nodo,COLBUN,,,,\n"
        "waterway,ghost,,Nowhere,COLBUN,,,,\n"
        "retarget,r1,turbine:turbine_COLBUN_U*,PEHUENCHE,Nodo,,,,\n"
        "retarget,r2,waterway:Nope,,Nodo,,,,\n"
        "retarget,r3,waterway:Ext_Maule,,Nowhere,,,,\n"
        "spill,s1,reservoir:Nope,,Nodo,,,,\n"
        "turbine,t1,GEN_A,Nowhere,Nodo,,0.5,,\n"
        "turbine,t2,GEN_B,COLBUN,Nodo,,0.5,,\n"
        "drain,d1,,Nowhere,Nodo,,,,\n"
        "drain,d2,,COLBUN,Nodo,,,,\n"
        "inflow_split,f1,flow:inflow_B_Maule,,Nodo,,0.5,,\n"
        "inflow_split,f2,flow:Nope,,Nodo,,0.5,,\n"
        "route_right,rr1,flow_right:Nope,,Nodo,,,,\n"
        "route_right,rr2,flow_right:soft_Filt_Colb,RUCUE,Nodo,,,,\n"
        "sink,k1,,,Nowhere,,1,,\n"
        "inflow_fill,ff1,flow:Nope,,Nowhere,,,X,\n",
        encoding="utf-8",
    )
    p = _planning()
    s = p["system"]
    s["generator_array"] = [{"name": "GEN_A", "pmax": 5.0}, {"name": "GEN_B"}]
    s["turbine_array"].append(
        {"name": "tb", "generator": "GEN_B", "junction_a": "MACHICURA"}
    )
    for f in s["flow_array"]:
        if f["name"] == "inflow_B_Maule":
            f["discharge"] = "inflow_B_Maule.parquet"  # not inline
    ref = copy.deepcopy(s)
    proj = IrrigationProjector(p, {"irrigation_topology_file": str(topo)})
    proj.build_topology_nodes()
    proj.build_topology_arcs()
    miss = "\n".join(proj.report["missing"])
    for frag in (
        "junction COLBUN already",
        "ghost",
        "expected 'PEHUENCHE'",
        "retarget waterway:Nope",
        "no junction Nowhere",
        "spill reservoir:Nope",
        "turbine t1",
        "takes at 'MACHICURA'",
        "drain Nowhere",
        "not inline",
        "inflow_split flow:Nope",
        "route_right flow_right:Nope",
        "expected 'RUCUE'",
        "sink Nowhere",
        "inflow_fill ff1: no junction Nowhere",
    ):
        assert frag in miss, frag
    # nothing but the new node and its exit arc changed
    assert s["turbine_array"] == ref["turbine_array"]
    assert s["flow_array"] == ref["flow_array"]
    assert s["flow_right_array"] == ref["flow_right_array"]
    assert [j["name"] for j in s["junction_array"]][-1] == "Nodo"
    assert s["waterway_array"][-1]["name"] == "Nodo_out"


def test_topology_unknown_action(tmp_path: Path) -> None:
    topo = tmp_path / "topo.csv"
    topo.write_text(
        "action,name,element,junction_a,junction_b,fmax,factor,plp,note\n"
        "teleport,x,,,,,,,\n",
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match="unknown action"):
        load_irrigation_topology(topo)
    proj = IrrigationProjector(_planning(), {})
    with pytest.raises(ValueError, match="bad element"):
        proj._elements("pump:X")  # noqa: SLF001  # pylint: disable=protected-access


def test_colbun_filtration_to_san_clemente(physical: Any) -> None:
    p, rep, _ = physical
    frs = {f["name"]: f for f in p["system"]["flow_right_array"]}
    filt = frs["soft_Filt_Colb"]
    assert filt["junction_a"] == "COLBUN"
    assert filt["junction_b"] == "SanClemente_toma"
    assert filt["consumptive"] is False  # routed water, not a loss
    assert rep["topology"]["retargeted"]["soft_Filt_Colb"] == [None, "SanClemente_toma"]
    juncs = {j["name"]: j for j in p["system"]["junction_array"]}
    assert juncs["SanClemente_toma"]["drain_cost"] == 3.6


def test_melado_canal_water_on_the_river(physical: Any) -> None:
    p, rep, out = physical
    flows = {f["name"]: f for f in p["system"]["flow_array"]}
    assert flows["inflow_PEHUENCHE"]["junction"] == "Rio_Melado"
    assert flows["inflow_LOS_HIERROS"]["junction"] == "Rio_Melado"
    assert "inflow_Rio_Melado" not in flows  # the PCP has a Melado inflow
    assert "inflow_fill" not in rep["topology"]
    assert {"RieMelado", "LOS_HIERROS", "PEHUENCHE"} <= _reach(
        p["system"], "Rio_Melado"
    )
    code = (out / "maule.pampl").read_text(encoding="utf-8")
    assert "flow('inflow_PEHUENCHE').flow" in code


def test_melado_gap_fill(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    """A PCP without a Melado inflow gets the PLP stage mean, labelled."""
    import plexos2gtopt._irrigation as irr  # noqa: PLC0415

    real = irr._aflce_stage_mean  # pylint: disable=protected-access

    def fake(data: Any, name: str) -> float | None:
        return 28.5 if name == "Rio_Melado" else real(data, name)

    monkeypatch.setattr(irr, "_aflce_stage_mean", fake)
    p = _physical_planning()
    s = p["system"]
    for f in s["flow_array"]:
        if f["name"] == "inflow_PEHUENCHE":
            f["discharge"] = [[[0.0] * 24]]  # summer PCP: all zero
    rep = apply_irrigation_source(
        p, {"irrigation_source": str(_PLP), "rules_mode": "hard_first"}, tmp_path
    )
    assert rep is not None
    flows = {f["name"]: f for f in s["flow_array"]}
    fill = flows["inflow_Rio_Melado"]
    assert fill["junction"] == "Rio_Melado"
    assert _flat_sum(fill["discharge"]) == pytest.approx(28.5 * 24)
    assert "PLP gap-fill" in fill["description"]
    assert rep["topology"]["inflow_fill"]["inflow_Rio_Melado"]["q"] == 28.5
    code = (tmp_path / "maule.pampl").read_text(encoding="utf-8")
    assert "flow('inflow_Rio_Melado').flow" in code


def test_melado_gap_fill_needs_plp_data(tmp_path: Path) -> None:
    p = _physical_planning()
    s = p["system"]
    s["flow_array"] = [f for f in s["flow_array"] if f["name"] != "inflow_PEHUENCHE"]
    rep = apply_irrigation_source(
        p, {"irrigation_source": str(_PLP), "rules_mode": "hard_first"}, tmp_path
    )
    assert rep is not None
    assert "inflow_Rio_Melado" not in {f["name"] for f in s["flow_array"]}
    assert any("inflow_fill inflow_Rio_Melado" in m for m in rep["missing"])


@pytest.mark.parametrize("topology", ["plexos", "physical"])
def test_no_double_counted_soft_irrigation(tmp_path: Path, topology: str) -> None:
    """The PLEXOS soft irrigation flows the agreements replace go in BOTH
    modes: soft_Riego_SANIGNACIO (Sur123SCDZ + MolinosOtros at San Ignacio)
    and soft_Riego_B_Maule (Res. 105 pass-through at B_Maule) next to the
    retiro_* districts counted the Maule irrigation twice in plexos mode."""
    p = _physical_planning() if topology == "physical" else _planning()
    s = p["system"]
    s["flow_right_array"] = [
        f for f in s["flow_right_array"] if f["name"] != "soft_Riego_SANIGNACIO"
    ] + [
        {"uid": 90, "name": "soft_Riego_SANIGNACIO", "junction_a": "SANIGNACIO"},
        {"uid": 91, "name": "soft_Riego_B_Maule", "junction_a": "B_Maule",
         "junction_b": "COLBUN", "use_bypass": True},
    ]  # fmt: skip
    rep = apply_irrigation_source(
        p,
        {
            "irrigation_source": str(_PLP),
            "rules_mode": "hard_first",
            "irrigation_topology": topology,
        },
        tmp_path,
    )
    assert rep is not None
    names = {f["name"] for f in s["flow_right_array"]}
    assert not {"soft_Riego_SANIGNACIO", "soft_Riego_B_Maule"} & names
    assert {"soft_Riego_SANIGNACIO", "soft_Riego_B_Maule"} <= set(rep["dropped"])
    assert {"retiro_Sur123SCDZ", "retiro_MolinosOtros"} <= names
