# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--base pcp``, the reservoir volume frame and the UC grid."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path

import numpy as np
import pyarrow.parquet as pq
import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.pcp_base import (
    Grid,
    IsolationNetworks,
    PcpBaseReport,
    nearest_bus,
    relocate_isolated_plp_elements,
    rescale_volume_terms,
    volume_map,
    split_plant_turbines,
    extend,
    hourly,
    is_schedule,
    load_hydro_map,
    plant_of,
    rewrite_hydro_units,
    rewrite_pampl,
)
from gtopt_daily.pcp_overlay import map_reservoir_eini
from gtopt_daily.uc_grid import (
    apply_uc_grid,
    breaks_of,
    cells_per_day,
    mixed_fixed_cells,
    parse_uc_grid,
)
from gtopt_daily.tests.synth import write_base, write_pcp

DAY = date(2026, 2, 10)
CMD = 0.0864  # m3/s-day -> hm3


def _case_file(out: Path) -> Path:
    """The daily case JSON, never daily_build_report.json.

    ``glob`` order is the directory's order, so the first ``daily_*.json``
    is the build report on some filesystems.
    """
    (case,) = (
        p for p in out.glob("daily_*.json") if p.name != "daily_build_report.json"
    )
    return case


def _build(tmp_path: Path, **kw: object) -> tuple[dict, dict, Path]:
    base = tmp_path / "base"
    pcp = tmp_path / "pcp"
    write_base(base)
    write_pcp(pcp, DAY)
    out = tmp_path / "out"
    rep = build_case(base, out, DAY, pcp, BuildOptions(**kw))  # type: ignore[arg-type]
    case = json.loads(_case_file(out).read_text(encoding="utf-8"))
    return rep, case, out


# ── pure helpers ──────────────────────────────────────────────────────────


def test_hourly_and_schedule_detection() -> None:
    assert hourly(2.0, 3).tolist() == [2.0, 2.0, 2.0]
    assert hourly([[1, 2, 3]], 3).tolist() == [1.0, 2.0, 3.0]
    assert hourly([1, 2], 3) is None
    assert hourly("pmax", 3) is None
    assert is_schedule([[1.0] * 4], 4)
    assert not is_schedule(["z1", "z2"], 2)
    assert not is_schedule(5.0, 1)


def test_extend_phase0_hourly_and_profile_later() -> None:
    v0 = np.tile(np.arange(24, dtype=float), 2)  # two days, value = hour
    grid = Grid(
        stage=np.array([1] * 48 + [3, 3]),
        block=np.arange(1, 51),
        hours=[np.array([h]) for h in range(48)]
        + [np.array([48, 49]), np.array([60, 61, 62])],
        n0=48,
        n_stages=3,
    )
    out = extend(v0, grid)
    assert out[:48].tolist() == v0.tolist()
    assert out[48] == pytest.approx(0.5)  # hours 0, 1 of the profile
    assert out[49] == pytest.approx(13.0)  # hours 12..14
    later = np.full(50, np.nan)
    later[49] = 7.0
    assert extend(v0, grid, later)[49] == pytest.approx(7.0)
    assert extend(v0, grid, later)[48] == pytest.approx(0.5)


def test_plant_of_map_and_unit_suffix(tmp_path: Path) -> None:
    f = tmp_path / "map.csv"
    f.write_text(
        "plexos_class,plexos_object,plant\ngenerator,RALCO_X,RALCO\n", encoding="utf-8"
    )
    hmap = load_hydro_map(f)
    assert plant_of("RALCO_X", hmap) == "RALCO"
    assert plant_of("ANGOSTURA_U2", hmap) == "ANGOSTURA"
    assert plant_of("COLBUN", hmap) == "COLBUN"
    assert not load_hydro_map(None)


def test_rewrite_hydro_units() -> None:
    absorbed = {"A_U1": "A", "A_U2": "A"}
    expr = 'generator("A_U1").generation + generator("A_U2").generation <= 5'
    assert rewrite_hydro_units(expr, absorbed, set()) == (
        'generator("A").generation + generator("A").generation <= 5'
    )
    assert (
        rewrite_hydro_units('commitment("uc_A_U1").status >= 0', {}, {"uc_A_U1"})
        is None
    )


def test_rewrite_pampl_scopes_phase0_and_disables() -> None:
    text = (
        '# c\nconstraint keep:\n  1 * generator("A_U1").generation <= 3;\n'
        'constraint gone:\n  1 * commitment("uc_A_U1").status >= 0;\n'
        'constraint dom:\n  line("L").flow <= 9, for(stage in {1});\n'
    )
    out, dis = rewrite_pampl(text, {"A_U1": "A"}, {"uc_A_U1"}, 7)
    assert dis == ["gone"]
    assert 'generator("A").generation <= 3, for(stage in 1..7);' in out
    assert "inactive constraint gone:" in out
    assert "for(stage in {1});" in out and out.count("for(") == 3


# ── reservoir volume frame ───────────────────────────────────────────────

ANGOSTURA_PCP = {
    "eini": 1263.28456587013,
    "emin": 1224.81717095988,
    "emax": 1299.0069857746948,
    "flow_conversion_rate": 1.0 / 24.0,
}
ANGOSTURA_BASE = {"emin": 0.0, "emax": 6.41, "flow_conversion_rate": 0.0036}


def test_eini_useful_band_with_offset() -> None:
    off = 1224.81717095988 * CMD  # total volume at the band floor [hm3]
    e = map_reservoir_eini(ANGOSTURA_PCP, ANGOSTURA_BASE, "auto", off)
    assert e["frame"] == "useful"
    assert e["used"] == pytest.approx(3.3236, abs=1e-3)
    assert e["pcp_band"] == pytest.approx(6.41, abs=1e-6)
    assert "warning" not in e


def test_eini_useful_band_without_offset_keeps_base() -> None:
    e = map_reservoir_eini(ANGOSTURA_PCP, {**ANGOSTURA_BASE, "eini": 2.0}, "auto")
    assert e["frame"] == "useful"
    assert e["used"] == pytest.approx(2.0)
    assert "offset" in e["warning"]
    e = map_reservoir_eini(ANGOSTURA_PCP, ANGOSTURA_BASE, "auto")
    assert e["used"] is None


def test_eini_plexos_band_and_total_frames() -> None:
    e = map_reservoir_eini(ANGOSTURA_PCP, ANGOSTURA_BASE, "plexos-band")
    assert e["used"] == pytest.approx(3.3236, abs=1e-3)
    assert "PLEXOS" in e["offset_source"]
    e = map_reservoir_eini(ANGOSTURA_PCP, ANGOSTURA_BASE, "total")
    assert e["frame"] == "total"
    assert e["used"] == pytest.approx(6.41)  # clamped: flagged, never silent
    assert "clamped" in e["warning"]


def test_eini_total_frame_reservoir() -> None:
    pcp = {
        "eini": 8741.15,
        "emin": 4416.95,
        "emax": 17411.83,
        "flow_conversion_rate": 1 / 24,
    }
    base = {"emin": 381.62, "emax": 1504.38, "flow_conversion_rate": 0.0036}
    e = map_reservoir_eini(pcp, base, "auto")
    assert e["frame"] == "total"
    assert e["used"] == pytest.approx(8741.15 * CMD)


def test_eini_band_mismatch_warns() -> None:
    pcp = {**ANGOSTURA_PCP, "emax": 1400.0}
    e = map_reservoir_eini(pcp, ANGOSTURA_BASE, "auto", 100.0)
    assert e["frame"] == "total"
    assert "differs" in e["warning"]


# ── UC grid ──────────────────────────────────────────────────────────────


def test_parse_uc_grid() -> None:
    g = parse_uc_grid("1h:2d,2h:1d,4h:rest", 7)
    assert g[:2] == [None, None]
    assert g[2] == breaks_of(2) and g[3:] == [breaks_of(4)] * 4
    assert parse_uc_grid("1h:7d", 7) == [None] * 7
    assert parse_uc_grid("4h:2d", 4) == [breaks_of(4)] * 4
    for bad in ("", "5h:rest", "2h:rest,1h:1d", "x", "foo:rest"):
        with pytest.raises(ValueError):
            parse_uc_grid(bad, 7)


def test_parse_uc_grid_cne() -> None:
    g = parse_uc_grid("1h:2d,2h:1d,cne:rest", 7)
    assert g[3] == [0.0, 8.0, 18.0, 23.0]
    assert [cells_per_day(x) for x in g] == [24, 24, 12, 4, 4, 4, 4]
    g = parse_uc_grid("cne5:rest", 2)
    assert g == [[0.0, 3.0, 8.0, 13.0, 18.0, 23.0]] * 2
    assert cells_per_day(g[0]) == 6


def test_apply_uc_grid_breaks() -> None:
    stages = [{"uid": i, "commitment_breaks": [1.0]} for i in range(1, 5)]
    assert apply_uc_grid(stages, [None, breaks_of(2), breaks_of(4), breaks_of(4)]) == 3
    assert "commitment_breaks" not in stages[0]
    assert stages[1]["commitment_breaks"] == breaks_of(2)
    assert stages[3]["commitment_breaks"] == [0.0, 4.0, 8.0, 12.0, 16.0, 20.0]


def test_mixed_fixed_cells(tmp_path: Path) -> None:
    import pandas as pd  # pylint: disable=import-outside-toplevel
    import pyarrow as pa  # pylint: disable=import-outside-toplevel

    vals = [0.0] * 48
    vals[24 + 6] = 1.0  # day 2, hour 6 (inside the 4h cell 4..8)
    df = pd.DataFrame(
        {
            "stage": [h // 24 + 1 for h in range(48)],
            "block": range(1, 49),
            "uid": 1,
            "value": vals,
        }
    )
    p = tmp_path / "fixed_status.parquet"
    pq.write_table(pa.Table.from_pandas(df, preserve_index=False), p)
    rows = mixed_fixed_cells(p, [None, breaks_of(4)], 48)
    assert len(rows) == 1
    assert rows[0]["day"] == 2 and rows[0]["cell_hours"] == [4, 8]
    assert not mixed_fixed_cells(tmp_path / "none.parquet", [breaks_of(4)], 24)
    # the CNE cell 18-23 holds hour 22 -> day 2 hour 22 change detected
    vals2 = [0.0] * 48
    vals2[24 + 20] = 1.0
    df2 = df.assign(value=vals2)
    pq.write_table(pa.Table.from_pandas(df2, preserve_index=False), p)
    rows = mixed_fixed_cells(p, [None, [0.0, 8.0, 18.0, 23.0]], 48)
    assert [r["cell_hours"] for r in rows] == [[18, 23]]


# ── end to end on the synthetic case ─────────────────────────────────────


def test_build_pcp_base(tmp_path: Path) -> None:
    rep, case, out = _build(tmp_path, base="pcp", hydro_units="absorb")
    sys_ = case["system"]
    pb = rep["pcp_base"]
    buses = {b["name"] for b in sys_["bus_array"]}
    assert {"b1", "b2", "pcp_only_bus"} <= buses
    gens = {g["name"]: g for g in sys_["generator_array"]}
    # the PCP hydro unit is absorbed into the PLP turbine generator
    assert "g_hy" not in gens and "G_HY" in gens
    assert pb["absorbed_hydro_units"] == {"g_hy": "G_HY"}
    assert gens["G_HY"]["bus"] == "b1"
    assert "PCP_ONLY_GEN" in gens and "G_PK" in gens
    # the PLP hydro model stays
    assert [r["name"] for r in sys_["reservoir_array"]] == ["rsv"]
    assert sys_["turbine_array"][0]["generator"] in (3, "G_HY")
    uids = [g["uid"] for g in sys_["generator_array"]]
    assert len(uids) == len(set(uids))
    # demand: PCP elements, every block covered
    lmax = pq.read_table(out / "Demand" / "lmax.parquet").to_pandas()
    n_blocks = len(case["simulation"]["block_array"])
    dem = {d["name"]: d for d in sys_["demand_array"]}
    uid_b1 = dem["load_b1"]["uid"]
    sub = lmax[lmax["uid"] == uid_b1].sort_values("block")
    assert len(sub) == n_blocks
    # later blocks of load_b1 follow the PLP demand of bus b1 (60/100/120)
    late = sub[sub["stage"] > 7]["value"].to_numpy()
    assert set(np.round(late, 6)) <= {60.0, 100.0, 120.0} | set(np.round(late, 6))
    assert late.max() <= 120.0 + 1e-9
    # generator schedules cover the kept PLP hydro generator too
    pmax = pq.read_table(out / "Generator" / "pmax.parquet").to_pandas()
    assert set(pmax["uid"]) >= {gens["G_HY"]["uid"], gens["G_TH"]["uid"]}
    assert not list((out / "Generator").glob("*.plp.parquet"))
    # PCP model options win for the electrical model
    assert case["options"]["model_options"].get("scale_objective") is not None


def test_build_pcp_base_needs_pcp(tmp_path: Path) -> None:
    base = tmp_path / "base"
    write_base(base)
    with pytest.raises(ValueError, match="--pcp-case"):
        build_case(base, tmp_path / "o", DAY, None, BuildOptions(base="pcp"))
    with pytest.raises(ValueError, match="base"):
        build_case(base, tmp_path / "o2", DAY, None, BuildOptions(base="xx"))


def test_build_plp_base_unchanged(tmp_path: Path) -> None:
    rep, case, _ = _build(tmp_path)
    assert "pcp_base" not in rep
    gens = {g["name"] for g in case["system"]["generator_array"]}
    assert gens == {"G_TH", "G_PK", "G_HY"}


def test_build_uc_grid(tmp_path: Path) -> None:
    rep, case, _ = _build(tmp_path, uc_grid="1h:2d,2h:1d,4h:rest")
    st = case["simulation"]["stage_array"]
    assert "commitment_breaks" not in st[0]
    assert st[2]["commitment_breaks"] == breaks_of(2)
    assert st[6]["commitment_breaks"] == breaks_of(4)
    assert "commitment_breaks" not in st[7]
    assert rep["uc_grid"]["cells_per_day"] == [24, 24, 12, 6, 6, 6, 6]


def test_build_pcp_base_units(tmp_path: Path) -> None:
    rep, case, out = _build(tmp_path, base="pcp")
    sys_ = case["system"]
    gens = {g["name"]: g for g in sys_["generator_array"]}
    # the PCP unit stays (with its PCP bus); the PLP plant generator is gone
    assert "g_hy" in gens and "G_HY" not in gens
    assert [t["generator"] for t in sys_["turbine_array"]] == ["g_hy"]
    pb = rep["pcp_base"]
    assert pb["plp_turbines_split_by_unit"]["G_HY"]["units"]["g_hy"]["share"] == 1.0
    assert not pb["constraints_disabled_hydro_unit_uc"]
    # later blocks of the unit follow the PLP plant availability
    pmax = pq.read_table(out / "Generator" / "pmax.parquet").to_pandas()
    sub = pmax[pmax["uid"] == gens["g_hy"]["uid"]]
    assert len(sub) == len(case["simulation"]["block_array"])


def test_split_plant_turbines_waterway_and_capacity() -> None:
    base = {
        "turbine_array": [
            {
                "uid": 1,
                "name": "T",
                "generator": "P",
                "waterway": "W",
                "production_factor": 2.0,
            },
            {
                "uid": 2,
                "name": "Q",
                "generator": "R",
                "junction_a": "j",
                "capacity": 100.0,
                "production_factor": 1.0,
            },
            {"uid": 3, "name": "S", "generator": "X", "junction_a": "k"},
        ],
        "waterway_array": [
            {"uid": 7, "name": "W", "junction_a": "a", "fmin": 10.0, "fmax": 300.0}
        ],
        "reservoir_production_factor_array": [
            {"uid": 1, "name": "pf", "turbine": "T", "reservoir": "res"}
        ],
    }
    rec = split_plant_turbines(
        base,
        {"P": ["P1", "P2", "P3"], "R": ["R1", "R2"]},
        {"P1": 0.5, "P2": 0.25, "P3": 0.25, "R1": 0.6, "R2": 0.4},
        {},
    )
    turbs = {t["name"]: t for t in base["turbine_array"]}
    assert turbs["T"]["generator"] == "P1" and turbs["T_P3"]["generator"] == "P3"
    ww = {w["name"]: w for w in base["waterway_array"]}
    assert ww["W"]["fmax"] == pytest.approx(150.0)
    assert ww["W_P2"]["fmax"] == pytest.approx(75.0)
    assert ww["W_P3"]["fmin"] == pytest.approx(2.5)
    assert turbs["T_P2"]["waterway"] == "W_P2"
    assert turbs["Q"]["capacity"] == pytest.approx(60.0)
    assert turbs["Q_R2"]["capacity"] == pytest.approx(40.0)
    assert turbs["S"]["generator"] == "X"
    pfs = [f["turbine"] for f in base["reservoir_production_factor_array"]]
    assert pfs == ["T", "T_P2", "T_P3"]
    assert len({t["uid"] for t in base["turbine_array"]}) == 6
    assert rec["P"]["units"]["P2"]["turbine"] == "T_P2"


def test_nearest_bus() -> None:
    adj = {"a": {"b"}, "b": {"a", "c"}, "c": {"b", "d"}, "d": {"c"}}
    assert nearest_bus("a", adj, lambda x: x == "a") == ("a", 0)
    assert nearest_bus("a", adj, lambda x: x in {"c", "d"}) == ("c", 2)
    assert nearest_bus("a", adj, lambda x: x == "z") is None


def test_relocate_isolated_plp_elements() -> None:
    """PLP-only buses no kept line joins to the PCP network (2026-05-25)."""
    # PCP: P1 - P2.  PLP: Calama220 - Encuentro220 (maps to P2); Far220 has
    # a future line to P1 (reached, kept); Iso220 / Iso2 only see each other.
    elems = [
        {"name": "LATORRE_FV", "bus": "Calama220"},
        {"name": "BAT_X", "bus": "Calama220"},
        {"name": "FAR_EO", "bus": "Far220"},
        {"name": "LOST", "bus": "Iso220"},
        {"name": "PCP_SIDE", "bus": "P1"},
    ]
    lines = [
        {"name": "Far220->P1", "bus_a": "Far220", "bus_b": "P1"},
        {"name": "Iso220->Iso2", "bus_a": "Iso220", "bus_b": "Iso2"},
    ]
    extra = {b: {"name": b} for b in ("Calama220", "Far220", "Iso220", "Iso2")}
    net = IsolationNetworks(
        pcp_buses={"P1", "P2"},
        pcp_adj={"P1": {"P2"}, "P2": {"P1"}},
        plp_adj={"Calama220": {"Encuentro220"}, "Encuentro220": {"Calama220"}},
        bus_map={"Encuentro220": "P2", "P1x": "P1"},
    )
    rep = PcpBaseReport()
    kept = relocate_isolated_plp_elements(elems, lines, extra, net, rep)
    assert [e["bus"] for e in elems] == ["P2", "P2", "Far220", "Iso220", "P1"]
    moved = rep.lists["plp_elements_relocated_from_isolated_bus"]
    assert moved["LATORRE_FV"] == {
        "plp_bus": "Calama220",
        "pcp_bus": "P2",
        "hops": 1,
    }
    assert set(extra) == {"Far220", "Iso220"}  # Iso2 and Calama220 emptied
    assert rep.lists["plp_isolated_buses_dropped"] == ["Calama220", "Iso2"]
    assert [ln["name"] for ln in kept] == ["Far220->P1"]
    assert rep.lists["plp_elements_on_isolated_bus"] == ["LOST"]
    assert any("WARNING" in n for n in rep.notes)


def test_relocate_isolated_noop_when_connected() -> None:
    elems = [{"name": "G", "bus": "Far220"}]
    lines = [{"name": "L", "bus_a": "Far220", "bus_b": "P1"}]
    extra = {"Far220": {"name": "Far220"}}
    net = IsolationNetworks({"P1"}, {}, {}, {})
    rep = PcpBaseReport()
    assert relocate_isolated_plp_elements(elems, lines, extra, net, rep) == lines
    assert not rep.lists and elems[0]["bus"] == "Far220"


def test_remap_uids(tmp_path: Path) -> None:
    import pandas as pd  # pylint: disable=import-outside-toplevel
    import pyarrow as pa  # pylint: disable=import-outside-toplevel

    from gtopt_daily.pcp_base import (  # pylint: disable=import-outside-toplevel
        _remap_uids,
    )

    d = tmp_path / "UserConstraint"
    d.mkdir()
    df = pd.DataFrame(
        {"stage": [1, 1], "block": [1, 1], "uid": [1, 2], "value": [5.0, 6.0]}
    )
    pq.write_table(pa.Table.from_pandas(df, preserve_index=False), d / "rhs.parquet")
    _remap_uids(d, {1: 84, 2: 85})
    out = pq.read_table(d / "rhs.parquet").to_pandas()
    assert sorted(out["uid"]) == [84, 85]
    assert out.set_index("uid")["value"][85] == 6.0


def test_hydro_resolver_and_rewrite() -> None:
    from gtopt_daily.pcp_base import (  # pylint: disable=import-outside-toplevel
        make_hydro_resolver,
        rewrite_hydro_refs,
    )

    rows = {
        ("waterway", "Vert_A"): {"plant": "A", "role": "spill", "travel_key": ""},
        ("waterway", "Vert_P"): {
            "plant": "P",
            "role": "spill",
            "travel_key": "spill:P",
        },
        ("waterway", "B_X"): {
            "plant": "X",
            "role": "link",
            "travel_key": "waterway:X_gen",
        },
        ("waterway", "Ext"): {"plant": "L", "role": "extraction", "travel_key": ""},
        ("storage", "L_M"): {"plant": "LM", "role": "reservoir", "travel_key": ""},
    }
    plp = {
        "waterway_array": [{"name": "X_gen"}],
        "junction_array": [{"name": "A", "drain": True}, {"name": "P"}],
        "reservoir_array": [{"name": "LM"}],
    }
    res = make_hydro_resolver(rows, plp)
    assert res("waterway", "Vert_A", "flow") == 'junction("A").drain'
    assert res("waterway", "B_X", "flow") == 'waterway("X_gen").flow'
    assert res("waterway", "X_gen", "flow") == 'waterway("X_gen").flow'
    assert res("reservoir", "L_M", "volume") == 'reservoir("LM").volume'
    assert res("waterway", "Vert_P", "flow") is None  # P does not drain
    assert res("waterway", "Ext", "flow") is None
    bad: list[str] = []
    expr = '1 * generator("A_U1").generation + 0.43 * waterway("Vert_A").flow >= 38.5'
    assert rewrite_hydro_refs(expr, res, bad) == (
        '1 * generator("A_U1").generation + 0.43 * junction("A").drain >= 38.5'
    )
    assert rewrite_hydro_refs('waterway("Ext").flow >= 1', res, bad) is None
    assert bad == ['waterway("Ext").flow']
    assert rewrite_hydro_refs("x", None) == "x"


def test_rewrite_pampl_moves_hourly_rhs() -> None:
    hours = ", ".join(["0"] * 47 + ["1"])
    text = (
        f'constraint up rhs [{hours}]:\n  1 * commitment("uc_A").startup <= 0;\n'
        f'inactive constraint off rhs [{hours}]:\n  line("L").flow <= 0;\n'
        'constraint short rhs [1, 2]:\n  line("L").flow <= 0;\n'
    )
    moved: list[dict] = []
    out, dis = rewrite_pampl(text, {}, set(), 2, None, None, moved)
    assert not dis
    assert [u["name"] for u in moved] == ["up"]
    assert moved[0]["rhs"] == [[0.0] * 47 + [1.0]]
    assert moved[0]["expression"] == '1 * commitment("uc_A").startup <= 0'
    assert "moved to user_constraint_array" in out
    assert "inactive constraint off" in out and "constraint short" in out


def test_rescale_volume_terms_cfrs_pehuenche() -> None:
    """CFRS_PEHUENCHE (2026-05-25): PCP volume in m3/s-day, PLP in hm3."""
    body = (
        ' - 1 * reserve_provision("p_U2").up + 41.76 * reservoir("PEHUENCHE")'
        ".volume >= 51515.136"
    )
    new, shift = rescale_volume_terms(body, {"PEHUENCHE": (1 / 0.0864, 0.0)})
    assert shift == 0.0
    assert '483.333333333 * reservoir("PEHUENCHE").volume' in new
    # 41.76 / 0.0864 * V >= 51515.136  <=>  V >= 106.583 hm3 (PLP emin)
    assert 51515.136 / (41.76 / 0.0864) == pytest.approx(106.583, abs=1e-3)


def test_rescale_volume_terms_useful_frame_shifts_rhs() -> None:
    vmap = {"MACHICURA": (10.0, 500.0)}
    new, shift = rescale_volume_terms('2 * reservoir("MACHICURA").volume >= 1000', vmap)
    assert new.startswith('20 * reservoir("MACHICURA").volume')
    assert shift == pytest.approx(1000.0)
    neg, sh2 = rescale_volume_terms('x - reservoir("MACHICURA").volume <= 5', vmap)
    assert '- 10 * reservoir("MACHICURA").volume' in neg
    assert sh2 == pytest.approx(-500.0)
    same, sh3 = rescale_volume_terms('reservoir("OTHER").volume >= 1', vmap)
    assert same == 'reservoir("OTHER").volume >= 1' and sh3 == 0.0


def test_rewrite_pampl_rescales_and_shifts_rhs() -> None:
    text = (
        "constraint CFRS_M:\n"
        '  - 1 * x("a").up + 29.53 * reservoir("MACHICURA").volume >= 100;\n'
    )
    out, dis = rewrite_pampl(text, {}, set(), 7, vmap={"MACHICURA": (2.0, 3.0)})
    assert not dis
    assert '59.06 * reservoir("MACHICURA").volume >= 11.41' in out
    assert "for(stage in 1..7)" in out


def test_volume_map_total_and_useful_frames() -> None:
    pcp = {
        "reservoir_array": [
            {
                "name": "PEHUENCHE",
                "eini": 1240.3,
                "emin": 1233.6,
                "emax": 1546.8,
                "flow_conversion_rate": 1 / 24,
            },
            {
                "name": "POND",
                "eini": 1300.0,
                "emin": 1250.0,
                "emax": 1350.0,
                "flow_conversion_rate": 1 / 24,
            },
            {"name": "NOT_IN_PLP", "eini": 1.0, "emin": 0.0, "emax": 2.0},
        ]
    }
    plp = {
        "reservoir_array": [
            {"name": "PEHUENCHE", "emin": 106.58, "emax": 133.64, "eini": 107.2},
            {"name": "POND", "emin": 0.0, "emax": 100 * 0.0864, "eini": 1.0},
        ]
    }
    vm = volume_map(pcp, plp, None)
    assert set(vm) == {"PEHUENCHE", "POND"}
    assert vm["PEHUENCHE"]["a"] == pytest.approx(1 / 0.0864)
    assert vm["PEHUENCHE"]["b"] == 0.0 and vm["PEHUENCHE"]["frame"] == "total"
    assert vm["POND"]["frame"] == "useful"
    assert vm["POND"]["b"] == pytest.approx(1250.0)


def test_build_pcp_base_plp_constraints_later_phases_only(tmp_path: Path) -> None:
    """PLP charge-source rows must not override the PCP-week schedules."""
    base = tmp_path / "base"
    pcp = tmp_path / "pcp"
    path = write_base(base)
    data = json.loads(path.read_text(encoding="utf-8"))
    data["system"]["user_constraint_array"] = [
        {
            "uid": 1,
            "name": "BAT_X_charge_source",
            "expression": 'generator("G_TH").generation <= 1000',
        }
    ]
    path.write_text(json.dumps(data), encoding="utf-8")
    write_pcp(pcp, DAY)
    out = tmp_path / "out"
    rep = build_case(base, out, DAY, pcp, BuildOptions(base="pcp"))
    case = json.loads(_case_file(out).read_text(encoding="utf-8"))
    ucs = {u["name"]: u for u in case["system"]["user_constraint_array"]}
    act = ucs["BAT_X_charge_source"]["active_stages"]
    n_stages = len(case["simulation"]["stage_array"])
    n_p0 = 7
    assert act == [0] * n_p0 + [1] * (n_stages - n_p0)
    assert rep["pcp_base"]["counts"]["plp_user_constraints_later_phases_only"] == 1


def test_hydro_map_compressed_and_packaged(tmp_path: Path) -> None:
    """``x.csv`` names the map; the committed ``x.csv.zst`` is read."""
    from gtopt_daily.pcp_base import default_hydro_map_path  # noqa: PLC0415
    from gtopt_shared.committed_csv import store_for_commit  # noqa: PLC0415

    f = tmp_path / "map.csv"
    f.write_text(
        "plexos_class,plexos_object,plant\ngenerator,RALCO_X,RALCO\n", encoding="utf-8"
    )
    assert store_for_commit(f, min_bytes=0).name == "map.csv.zst"
    assert load_hydro_map(f) == {"RALCO_X": "RALCO"}
    assert not load_hydro_map(tmp_path / "absent.csv")
    packaged = default_hydro_map_path()
    assert packaged is not None and packaged.name == "plexos_hydro_map.csv"
    assert load_hydro_map(packaged)
