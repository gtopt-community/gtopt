"""Minimum turbined flow (``chidro`` ``QMin``, PSR "caudal turbinable minimo").

``QMin`` bounds the TURBINED flow from below (the total outflow minimum is
the separate ``Min.V+T`` column / ``mntome``).  ``--qmin soft`` (default,
PSR semantics, SDDP Manual sec. 3.3.3) prices the floor (the ``.dat``
penalty, else 1.1 x deficit cost x accumulated production factor) whatever
``--irrigation-mode`` is and keeps it out of the hard deliverability
screen; ``--qmin hard`` makes it a binding rule after the cascade-aware
screen; ``--qmin off`` ignores it.  The floor is capped at the turbine
capacity and at the generator's available power over the production factor.
The ``.dat`` dispatch path parses it and emits the floor on the hydraulic
network with the same caps.
"""

from __future__ import annotations

import re
import shutil
from pathlib import Path
from typing import Any

import pytest

from sddp2gtopt.dat_parsers import HydroParser
from sddp2gtopt.entities import HydroSpec, StudySpec
from sddp2gtopt.gtopt_writer import _build_water_network, _qmin_floors
from sddp2gtopt.main import make_parser
from sddp2gtopt.sddp_case import (
    HM3_PER_M3S_H,
    SddpHydro,
    StageInfo,
    _apply_outflow_rules,
    accumulated_production_factor,
    load_sddp_block_case,
)
from sddp2gtopt.sddp_case_writer import _min_turbine_grid, build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"

_HEADER = (
    "!NUM ...Nombre... .PV. .VAA .TAA #Uni Tipo ....Pot .FPMed. .QMin.. "
    ".QMax.. .VMin.. .VMax.. .VInic. Min.V+T ..VNC.. ..ICP.. ...IH.."
)

# code, name, station, VAA, TAA, pot, fp, qmin, qmax, vmin, vmax
_PLANTS = [
    # turbine-less reservoir releasing into Gen (like Neusa -> Tominé)
    (9301, "Head", 701, 9302, 9302, "0.", "0.", "2.", "10.", "0.", "100."),
    # generating reservoir: QMin 5 on a 10 MW / 1.0 MW/(m3/s) unit
    (9302, "Gen", 702, 9303, 9303, "10.", "1.0", "5.", "20.", "0.", "50."),
    # terminal generator without QMin
    (9303, "Ter", 0, "", "", "50.", "1.7", "0.", "40.", "0.", "0."),
    # turbine-less reservoir whose turbined water leaves the system
    (9304, "Sea", 0, "", "", "0.", "0.", "1.5", "10.", "0.", "80."),
]
_GEN = ("Gen", "Ter")


def _row(values: list[object]) -> str:
    """Right-align each value at the end column of its header token."""
    ends = [m.end() for m in re.finditer(r"\S+", _HEADER)]
    buf = [" "] * (ends[-1] + 1)
    for i, v in enumerate(values):
        s = str(v)
        if i == 1:  # name: left-justified after NUM
            buf[5 : 5 + len(s)] = list(s)
            continue
        buf[ends[i] - len(s) : ends[i]] = list(s)
    return "".join(buf).rstrip()


def _case_dir(tmp_path: Path) -> Path:
    d = tmp_path / "case"
    shutil.copytree(CASE, d)
    rows = [_HEADER]
    for code, name, pv, vaa, taa, pot, fp, qmin, qmax, vmin, vmax in _PLANTS:
        rows.append(
            _row(
                [
                    code,
                    name,
                    pv or "",
                    vaa,
                    taa,
                    1,
                    0,
                    pot,
                    fp,
                    qmin,
                    qmax,
                    vmin,
                    vmax,
                    "0.9",
                    "0.",
                    0,
                    "0.",
                    "0.",
                ]
            )
        )
    (d / "chidrott.dat").write_text("\n".join(rows) + "\n", encoding="latin-1")
    extra = "".join(
        f"    2  0 CENTRO220       {i + 3:2d}  1 {code} {name:<15s} 1\n"
        for i, (code, name, *_r) in enumerate(_PLANTS)
        if name in _GEN
    )
    dbus = (d / "dbus.dat").read_text(encoding="latin-1")
    dbus = "\n".join(
        ln for ln in dbus.splitlines() if " 9101 " not in ln and " 9102 " not in ln
    )
    (d / "dbus.dat").write_text(dbus + "\n" + extra, encoding="latin-1")
    for f in [*d.glob("rgme*"), *d.glob("vminme*")]:
        f.unlink()
    return d


def _by_name(planning: dict[str, Any], arr: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in planning["system"].get(arr, [])}


def _fmin_rows(sink: Any, uid: int) -> list[float]:
    tab = sink.rows[("Waterway", "fmin")]
    return [v for u, v in zip(tab["uid"], tab["value"]) if u == uid]


# ── SDDP block studies: parse + emit ─────────────────────────────────────


def test_block_case_reads_qmin(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path), qmin="hard")
    by = {h.name: h for h in case.hydros}
    n = len(case.stages)
    assert by["Gen"].min_turbine == pytest.approx([5.0] * n)
    assert by["Head"].min_turbine == pytest.approx([2.0] * n)
    assert by["Sea"].min_turbine == pytest.approx([1.5] * n)
    assert by["Ter"].min_turbine == []  # QMin 0: no floor
    assert by["Gen"].min_turbine_cost == 0.0  # hard: no slack


def test_block_case_qmin_off_keeps_former_behaviour(tmp_path: Path) -> None:
    d = _case_dir(tmp_path)
    case = load_sddp_block_case(d, qmin="off")
    assert all(not h.min_turbine for h in case.hydros)
    assert any("QMin" in note and "--qmin off" in note for note in case.skipped)
    planning, _sink = build_sddp_planning(case, name="noqmin")
    ww = _by_name(planning, "waterway_array")
    assert not any(n.startswith("qmin_") for n in ww)
    assert "fmin" not in ww["q_Head"]
    tb = _by_name(planning, "turbine_array")
    assert tb["tb_Gen"]["junction_a"] == "j_Gen"


def test_block_case_emits_turbine_floor(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path), qmin="hard")
    planning, sink = build_sddp_planning(case, name="qmin")
    jn = _by_name(planning, "junction_array")
    ww = _by_name(planning, "waterway_array")
    tb = _by_name(planning, "turbine_array")
    # Gen: the turbine draws from its own junction, fed by the floor arc.
    assert tb["tb_Gen"]["junction_a"] == "jt_Gen"
    assert "drain" not in jn["jt_Gen"]
    arc = ww["qmin_Gen"]
    assert (arc["junction_a"], arc["junction_b"]) == ("j_Gen", "jt_Gen")
    assert arc["fmin"] == "fmin"
    assert "fmin_fcost" not in arc  # hard
    gen_floor = _fmin_rows(sink, arc["uid"])
    assert gen_floor and max(gen_floor) <= 5.0 + 1e-9
    assert max(gen_floor) > 0.0
    # The spill path is untouched: turbined minimum, not total outflow.
    assert ww["vt_Gen"]["junction_a"] == "j_Gen"
    # Head (no plant): the floor sits on its turbined-water waterway.
    assert ww["q_Head"]["fmin"] == "fmin"
    assert max(_fmin_rows(sink, ww["q_Head"]["uid"])) <= 2.0 + 1e-9
    # Sea (no plant, turbined water leaves): exact release, fmin = fmax.
    sea = ww["qmin_Sea"]
    assert "junction_b" not in sea
    assert sea["fmin"] == "fmin" and sea["fmax"] == "fmax"
    # Ter (QMin 0): no separate turbine junction.
    assert tb["tb_Ter"]["junction_a"] == "j_Ter"
    assert "jt_Ter" not in jn


def test_block_case_soft_prices_the_floor(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path), irrigation_mode="soft")
    by = {h.name: h for h in case.hydros}
    assert by["Gen"].min_turbine_cost > 0.0
    planning, _sink = build_sddp_planning(case, name="soft")
    ww = _by_name(planning, "waterway_array")
    assert ww["qmin_Gen"]["fmin_fcost"] == pytest.approx(by["Gen"].min_turbine_cost)


def test_block_case_default_qmin_is_soft_under_hard_irrigation(
    tmp_path: Path,
) -> None:
    # --qmin omitted, --irrigation-mode hard (default): the QMin floor is
    # SOFT, priced at the PSR rule 1.1 x deficit cost x accumulated
    # production factor (Gen 1.0 + Ter 1.7 downstream), and not screened.
    case = load_sddp_block_case(_case_dir(tmp_path), irrigation_mode="hard")
    by = {h.name: h for h in case.hydros}
    n = len(case.stages)
    fp = accumulated_production_factor(case.hydros)
    assert fp[by["Gen"].code] == pytest.approx(2.7)
    expected = 1.1 * case.control.deficit_cost * 2.7
    assert by["Gen"].min_turbine_cost == pytest.approx(expected)
    assert by["Gen"].min_turbine_cost > 0.0
    assert by["Gen"].min_turbine == pytest.approx([5.0] * n)  # not screened
    assert any("minimum turbined: soft" in note for note in case.skipped)
    planning, sink = build_sddp_planning(case, name="dflt")
    arc = _by_name(planning, "waterway_array")["qmin_Gen"]
    assert arc["fmin_fcost"] == pytest.approx(expected)
    assert max(_fmin_rows(sink, arc["uid"])) == pytest.approx(5.0)


def test_block_case_qmin_hard_keeps_screened_hard_row(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path), qmin="hard")
    by = {h.name: h for h in case.hydros}
    assert by["Gen"].min_turbine_cost == 0.0
    assert any(
        "minimum turbined: hard" in note and "deliverability screen" in note
        for note in case.skipped
    )
    planning, _sink = build_sddp_planning(case, name="hard")
    arc = _by_name(planning, "waterway_array")["qmin_Gen"]
    assert arc["fmin"] == "fmin"
    assert "fmin_fcost" not in arc


def test_block_case_qmin_off_writes_no_row(tmp_path: Path) -> None:
    case = load_sddp_block_case(_case_dir(tmp_path), qmin="off")
    planning, _sink = build_sddp_planning(case, name="off")
    ww = _by_name(planning, "waterway_array")
    assert not any(name.startswith("qmin_") for name in ww)
    assert all("fmin_fcost" not in w for w in ww.values() if "Gen" in w["name"])


def test_invalid_qmin_mode_rejected(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="qmin"):
        load_sddp_block_case(tmp_path, qmin="on")


# ── deliverability screen / caps ─────────────────────────────────────────

_STAGES = [StageInfo(2030, m, [100.0]) for m in (1, 2, 3)]


def _hydro(code: int, **kw: object) -> SddpHydro:
    base: dict[str, object] = {
        "code": code,
        "name": f"H{code}",
        "station": code,
        "downstream": None,
        "spill_to": None,
        "active": [True] * 3,
        "pot": [10.0] * 3,
        "pmax": [[10.0]] * 3,
        "fp": [1.0] * 3,
        "qmax": [0.0] * 3,
    }
    base.update(kw)
    return SddpHydro(**base)  # type: ignore[arg-type]


def test_screen_caps_undeliverable_qmin() -> None:
    # Run-of-river: 3 m3/s in stage 2 cannot meet QMin 5.
    a = _hydro(1, min_turbine=[5.0] * 3, min_turbine_cost=4.0)
    notes: list[str] = []
    inflows = {1: [[10.0, 3.0, 10.0]]}
    _apply_outflow_rules(
        [a], inflows, _STAGES, 1000.0, {}, "hard", notes, qmin_mode="hard"
    )
    assert a.min_turbine == pytest.approx([5.0, 3.0, 5.0])
    assert a.min_turbine_cost == 0.0
    cut = 2.0 * 100.0 * HM3_PER_M3S_H
    assert f"H1 -{cut:.1f} hm3" in notes[-1]
    assert "minimum turbined" in notes[-1]


def test_screen_takes_max_of_total_and_turbined_minimum() -> None:
    # Turbined >= 4 already meets a total outflow >= 3: need 4, not 7.
    a = _hydro(1, min_turbine=[4.0] * 3, min_outflow=[3.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules(
        [a], {1: [[5.0] * 3]}, _STAGES, 1000.0, {}, "hard", notes, qmin_mode="hard"
    )
    assert a.min_turbine == pytest.approx([4.0] * 3)
    assert a.min_outflow == pytest.approx([3.0] * 3)
    assert "all deliverable" in notes[-1]


def test_screen_cuts_irrigation_first_then_both_minimums() -> None:
    a = _hydro(1, irrigation=[2.0] * 3, min_turbine=[4.0] * 3, min_outflow=[3.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules(
        [a], {1: [[3.5] * 3]}, _STAGES, 1000.0, {}, "hard", notes, qmin_mode="hard"
    )
    assert a.irrigation == pytest.approx([0.0] * 3)
    assert a.min_turbine == pytest.approx([3.5] * 3)
    assert a.min_outflow == pytest.approx([3.0] * 3)


def test_cascade_screen_upstream_release_reaches_downstream_plant() -> None:
    # --qmin hard.  R (storage, 1 m3/s inflow, 0.72 hm3 = 2 m3/s for one
    # 100 h stage) turbines into U (QMin 2), which turbines into D (QMin 4,
    # own 3 m3/s).  U draws the shared storage in stages 1-2 and is cut to
    # 1 m3/s in stage 3.  U's release flows on to D, so D gets 3 + U's
    # release (5, 5, 4 m3/s): its floor of 4 is deliverable in every stage.
    # (41577168f4 netted U's floor out of D's water as if it were lost and
    # cut D to [2, 2, 3]: on the PSR Brazil GEP case it cut the Parana
    # chain -- P. PRIMAVERA, ITAIPU -- by tens of thousands of hm3.)
    r = _hydro(3, downstream=1, fp=[0.0] * 3, vmin=0.0, vmax=0.72, eini=0.72)
    u = _hydro(1, downstream=2, station=None, min_turbine=[2.0] * 3)
    d = _hydro(2, min_turbine=[4.0] * 3)
    notes: list[str] = []
    inflows = {3: [[1.0] * 3], 2: [[3.0] * 3]}
    _apply_outflow_rules(
        [r, u, d], inflows, _STAGES, 1000.0, {}, "hard", notes, qmin_mode="hard"
    )
    assert u.min_turbine == pytest.approx([2.0, 2.0, 1.0])
    assert d.min_turbine == pytest.approx([4.0, 4.0, 4.0])
    assert u.min_turbine_cost == 0.0 and d.min_turbine_cost == 0.0
    assert "minimum turbined: hard for 2 plant(s)" in notes[-1]
    assert "H2 -" not in notes[-1]  # D is not cut


def test_cascade_screen_nets_diverted_upstream_floor_and_shared_storage() -> None:
    # Regression for 41577168f4 (Guatemala AMM): U's TURBINED water leaves
    # the basin (TAA blank) and only its spill reaches D, so U's floor and
    # the storage it draws for it are lost to D.  The closure water is
    # 1 (R) + 3 (D) less U's screened floor, with no storage left: [2, 2, 3].
    r = _hydro(3, downstream=1, fp=[0.0] * 3, vmin=0.0, vmax=0.72, eini=0.72)
    u = _hydro(1, downstream=None, spill_to=2, station=None, min_turbine=[2.0] * 3)
    d = _hydro(2, min_turbine=[4.0] * 3)
    notes: list[str] = []
    inflows = {3: [[1.0] * 3], 2: [[3.0] * 3]}
    _apply_outflow_rules(
        [r, u, d], inflows, _STAGES, 1000.0, {}, "hard", notes, qmin_mode="hard"
    )
    assert u.min_turbine == pytest.approx([2.0, 2.0, 1.0])
    assert d.min_turbine == pytest.approx([2.0, 2.0, 3.0])


def test_cascade_screen_minimum_outflow_chain_is_not_summed() -> None:
    # A series chain A -> B -> C with hard minimum total outflows 4, 5, 6
    # and 7 m3/s of natural inflow at A only: every floor is deliverable
    # (the same water passes A, B and C).  Netting the upstream floors out
    # as if consumed would leave C with 7 - 4 - 5 < 0.
    a = _hydro(1, downstream=2, spill_to=2, min_outflow=[4.0] * 3)
    b = _hydro(2, downstream=3, spill_to=3, station=None, min_outflow=[5.0] * 3)
    c = _hydro(3, station=None, min_outflow=[6.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules(
        [a, b, c], {1: [[7.0] * 3]}, _STAGES, 1000.0, {}, "hard", notes
    )
    assert a.min_outflow == pytest.approx([4.0] * 3)
    assert b.min_outflow == pytest.approx([5.0] * 3)
    assert c.min_outflow == pytest.approx([6.0] * 3)
    assert "all deliverable" in notes[-1]


def test_soft_qmin_stays_out_of_the_hard_irrigation_screen() -> None:
    # Irrigation hard, QMin soft: only the irrigation enters the screen
    # (2 of 3 m3/s deliverable, nothing cut), the QMin keeps its full value
    # and its PSR price (not zeroed by the hard irrigation path).
    a = _hydro(1, irrigation=[2.0] * 3, min_turbine=[4.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules([a], {1: [[3.0] * 3]}, _STAGES, 1000.0, {}, "hard", notes)
    assert a.irrigation == pytest.approx([2.0] * 3)
    assert a.irrigation_cost == 0.0
    assert a.min_turbine == pytest.approx([4.0] * 3)
    assert a.min_turbine_cost == pytest.approx(1.1 * 1000.0 * 1.0)
    assert any("minimum turbined: soft" in n for n in notes)
    assert "irrigation/minimum outflow: hard" in notes[-1]
    assert "all deliverable" in notes[-1]


def test_soft_qmin_keeps_dat_penalty() -> None:
    a = _hydro(1, min_turbine=[4.0] * 3, min_turbine_cost=7.0)
    notes: list[str] = []
    _apply_outflow_rules([a], {1: [[1.0] * 3]}, _STAGES, 1000.0, {}, "hard", notes)
    assert a.min_turbine_cost == pytest.approx(7.0)
    assert a.min_turbine == pytest.approx([4.0] * 3)


def test_hard_qmin_under_soft_irrigation_is_screened() -> None:
    a = _hydro(1, irrigation=[2.0] * 3, min_turbine=[5.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules(
        [a], {1: [[3.0] * 3]}, _STAGES, 1000.0, {}, "soft", notes, qmin_mode="hard"
    )
    assert a.irrigation == pytest.approx([2.0] * 3)  # soft: priced, kept
    assert a.irrigation_cost == pytest.approx(1.1 * 1000.0)
    assert a.min_turbine == pytest.approx([3.0] * 3)  # hard: screened
    assert a.min_turbine_cost == 0.0
    assert "minimum turbined: hard" in notes[-1]


def test_soft_default_prices_qmin() -> None:
    a = _hydro(1, fp=[2.0] * 3, min_turbine=[1.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules([a], {1: [[0.5] * 3]}, _STAGES, 1000.0, {}, "soft", notes)
    assert a.min_turbine_cost == pytest.approx(1.1 * 1000.0 * 2.0)
    assert a.min_turbine == [1.0] * 3  # soft: nothing screened


def test_soft_default_without_downstream_generation_uses_system_max() -> None:
    # 1 has no generation on its path: priced at the system's largest sum
    # (that of 2), never left at 0 (which the writer emits as a hard rule).
    a = _hydro(1, fp=[0.0] * 3, irrigation=[1.0] * 3)
    b = _hydro(2, fp=[3.0] * 3)
    notes: list[str] = []
    _apply_outflow_rules([a, b], {1: [[5.0] * 3]}, _STAGES, 1000.0, {}, "soft", notes)
    assert a.irrigation_cost == pytest.approx(1.1 * 1000.0 * 3.0)


def test_turbine_floor_capped_at_available_power() -> None:
    # 4 MW available in block 2 at 2 MW/(m3/s) -> at most 2 m3/s turbined.
    h = _hydro(
        1,
        fp=[2.0, 0.0],
        pmax=[[10.0, 4.0], [10.0, 10.0]],
        min_turbine=[3.0, 3.0],
    )
    assert _min_turbine_grid(h, 2, turbine=True) == [[3.0, 2.0], [0.0, 0.0]]
    assert _min_turbine_grid(h, 2, turbine=False) == [[3.0, 3.0], [3.0, 3.0]]
    assert _min_turbine_grid(_hydro(2), 2, turbine=True) is None


# ── .dat dispatch path ──────────────────────────────────────────────────


def test_dat_parser_reads_qmin(tmp_path: Path) -> None:
    rows = [
        _HEADER,
        _row(
            [
                101,
                "URRA",
                132,
                "",
                "",
                4,
                0,
                "338.",
                "0.4434",
                "75.",
                "700.",
                "336.75",
                "1570.37",
                "0.606",
                "0.",
                1,
                "0.36",
                "9.18",
            ]
        ),
        _row(
            [
                302,
                "NEUSA",
                158,
                303,
                303,
                1,
                0,
                "0.",
                "0.",
                "0.5",
                "4.5",
                "0.",
                "117.35",
                "0.664",
                "0.",
                1,
                "0.",
                "0.",
            ]
        ),
    ]
    path = tmp_path / "chidroco.dat"
    path.write_text("\n".join(rows) + "\n", encoding="latin-1")
    by = {h.name: h for h in HydroParser(path).parse()}
    assert by["URRA"].qmin == pytest.approx(75.0)
    assert by["URRA"].qmax == pytest.approx(700.0)
    assert by["NEUSA"].qmin == pytest.approx(0.5)


def _study() -> StudySpec:
    return StudySpec(stage_type=1, num_stages=1, num_blocks=24, block_hours=1.0)


def _spec(code: int, name: str, **kw: Any) -> HydroSpec:
    return HydroSpec(code=code, name=name, reference_id=code, **kw)


def test_dat_floors_caps_and_screen() -> None:
    up = _spec(1, "UP", inflow=3.0, downstream_code=2)
    plant = _spec(
        2,
        "P",
        qmin=10.0,
        qmax=8.0,
        fp_med=2.0,
        p_inst=20.0,
        max_gen=[12.0, 14.0],
        inflow=2.0,
        vmin=10.0,
        vmax=20.0,
        eini=10.0 + 4.0 * 24 * 0.0036,  # 4 m3/s over the 24 h horizon
    )
    off = _spec(3, "OFF", qmin=5.0, committed=False, inflow=50.0)
    dry = _spec(4, "DRY", qmin=5.0, inflow_profile=[6.0, 0.0])
    floors = _qmin_floors([up, plant, off, dry], _study())
    # P: min(QMax 8, pmax 12 / fp 2 = 6, water 3 + 2 + 4 = 9) = 6.
    assert floors[2] == pytest.approx(6.0)
    assert 3 not in floors  # committed off: no turbining
    assert 4 not in floors  # driest day 0 m3/s, no storage
    assert 1 not in floors


def test_dat_floors_upstream_floor_reaches_downstream() -> None:
    # A turbines into B: A's 4 m3/s floor flows on to B, so B (5 m3/s
    # floor, 1 m3/s own inflow) has the 6 m3/s of the closure.  A plant
    # whose turbined water leaves the basin (TAA blank, spill to B) takes
    # its floor out of B's water.
    a = _spec(1, "A", qmin=4.0, inflow=5.0, downstream_code=2)
    b = _spec(2, "B", qmin=5.0, inflow=1.0)
    floors = _qmin_floors([a, b], _study())
    assert floors[1] == pytest.approx(4.0)
    assert floors[2] == pytest.approx(5.0)
    a_div = _spec(1, "A", qmin=4.0, inflow=5.0, spill_downstream_code=2)
    floors = _qmin_floors([a_div, b], _study())
    assert floors[2] == pytest.approx(2.0)  # 5 + 1 - 4


def test_dat_water_network_emits_floor() -> None:
    plant = _spec(2, "P", qmin=4.0, qmax=8.0, fp_med=1.0, p_inst=20.0, inflow=10.0)
    other = _spec(5, "Q", fp_med=1.0, p_inst=5.0, inflow=1.0)
    jn_by = {2: "jn_P", 5: "jn_Q"}
    jn, _rs, tb, _fl, ww, _cut = _build_water_network([plant, other], jn_by, _study())
    tbs = {t["name"]: t for t in tb}
    assert tbs["tb_P"]["junction_a"] == "jt_P"
    assert tbs["tb_Q"]["junction_a"] == "jn_Q"
    arc = {w["name"]: w for w in ww}["qmin_P"]
    assert (arc["junction_a"], arc["junction_b"], arc["fmin"]) == ("jn_P", "jt_P", 4.0)
    # default soft: priced at 1.1 x deficit cost (1000) x fp_med 1.0
    assert arc["fmin_fcost"] == pytest.approx(1.1 * 1000.0 * 1.0)
    assert {j["name"] for j in jn} == {"jn_P", "jn_Q", "jt_P"}
    assert len({j["uid"] for j in jn}) == 3

    _jn, _rs, _tb, _fl, wwh, _cut = _build_water_network(
        [plant, other], jn_by, _study(), qmin="hard"
    )
    harc = {w["name"]: w for w in wwh}["qmin_P"]
    assert harc["fmin"] == pytest.approx(4.0)
    assert "fmin_fcost" not in harc

    jn0, _rs, tb0, _fl, ww0, _cut = _build_water_network(
        [plant, other], jn_by, _study(), qmin="off"
    )
    assert {t["name"]: t for t in tb0}["tb_P"]["junction_a"] == "jn_P"
    assert not any(w["name"].startswith("qmin_") for w in ww0)
    assert len(jn0) == 2


def test_dat_soft_floor_skips_screen_keeps_caps() -> None:
    # Soft: no deliverability screen (dry plant keeps its floor, priced),
    # the turbine / available-power caps and committed-off still apply.
    dry = _spec(4, "DRY", qmin=5.0, inflow_profile=[6.0, 0.0])
    capped = _spec(2, "P", qmin=10.0, qmax=8.0, fp_med=2.0, p_inst=12.0)
    off = _spec(3, "OFF", qmin=5.0, committed=False, inflow=50.0)
    floors = _qmin_floors([dry, capped, off], _study(), screen=False)
    assert floors[4] == pytest.approx(5.0)
    assert floors[2] == pytest.approx(6.0)  # pmax 12 / fp 2
    assert 3 not in floors


def test_dat_water_network_rejects_unknown_qmin_mode() -> None:
    plant = _spec(2, "P", qmin=4.0, fp_med=1.0, p_inst=20.0, inflow=10.0)
    with pytest.raises(ValueError, match="qmin"):
        _build_water_network([plant], {2: "jn_P"}, _study(), qmin="on")


def test_cli_qmin_option() -> None:
    parser = make_parser()
    assert parser.parse_args(["x"]).qmin == "soft"
    assert parser.parse_args(["x", "--qmin", "hard"]).qmin == "hard"
    assert parser.parse_args(["x", "--qmin", "off"]).qmin == "off"


def test_cli_qmin_on_rejected() -> None:
    with pytest.raises(SystemExit):
        make_parser().parse_args(["x", "--qmin", "on"])
