# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The conversion of the synthetic database to a gtopt planning."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS
from ose2gtopt.builder import (
    _agreements,
    BuildOptions,
    CaseBuild,
    _seepage_at,
    build_case,
    clean_seepage,
)
from ose2gtopt.catalog import Catalog
from ose2gtopt.database import OseDatabase
from ose2gtopt.tests.conftest import write_case_map


def _build(base: Path, **kw: Any) -> CaseBuild:
    case = kw.pop("case", None)
    db = OseDatabase.load(Catalog.open(base, case=case))
    return build_case(db, BuildOptions(**kw))


def _by_name(build: CaseBuild, array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in build.planning["system"].get(array, [])}


def _sched(build: CaseBuild, cls: str, fld: str) -> list[dict[str, Any]]:
    cols = build.schedules.cols[(cls, fld)]
    keys = list(cols)
    return [dict(zip(keys, vals)) for vals in zip(*cols.values())]


def _value(rows: list[dict[str, Any]], **match: Any) -> list[float]:
    return [r["value"] for r in rows if all(r.get(k) == v for k, v in match.items())]


@pytest.fixture(scope="module")
def flat_build(flat_dir: Path) -> CaseBuild:
    return _build(flat_dir)


def test_network(flat_build: CaseBuild) -> None:
    buses = _by_name(flat_build, "bus_array")
    assert set(buses) == {"Norte 220", "Centro 220", "Sur 154"}  # Futura: FOpe F
    assert buses["Centro 220"]["reference_theta"] == 0.0
    lines = _by_name(flat_build, "line_array")
    assert set(lines) == {"Norte 220->Centro 220", "Centro 220->Sur 154"}
    trunk = lines["Norte 220->Centro 220"]
    assert trunk["use_line_losses"] and trunk["loss_segments"] == 3
    # N-1 limits (150 / 140), with the maintenance (50 / 40) in March weeks 1-2
    tmax = _sched(flat_build, "Line", "tmax_ab")
    assert _value(tmax, stage=1, block=1, uid=1) == [150.0]
    assert _value(tmax, stage=2, block=3, uid=1) == [pytest.approx(100.0)]
    # non-troncal line, unlimited in OSE2000: its rating is the limit
    assert "tmax_ab" not in lines["Centro 220->Sur 154"]  # LinFMax = F
    assert any("Futura 220" in i for i in flat_build.issues)


def test_demand(flat_build: CaseBuild) -> None:
    demands = _by_name(flat_build, "demand_array")
    assert set(demands) == {"Norte 220", "Centro 220", "Sur 154"}
    # default --falla-segments first: 100 % of the demand at the first unit
    assert demands["Norte 220"]["fail_segments"] == [{"fraction": 1.0, "cost": 300.0}]
    lmax = _sched(flat_build, "Demand", "lmax")
    uid = demands["Norte 220"]["uid"]
    # Feb: 67.2 GWh over 672 h = 100 MW, block factors 0.9 / 1.3
    assert _value(lmax, stage=1, block=1, uid=uid) == [pytest.approx(90.0)]
    assert _value(lmax, stage=1, block=2, uid=uid) == [pytest.approx(130.0)]
    centro = demands["Centro 220"]["uid"]
    # vegetative: 134.4 GWh * 0.75 / 672 h = 150 MW; block 2 factor 1.2
    assert _value(lmax, stage=1, block=1, uid=centro) == [pytest.approx(150.0)]
    assert _value(lmax, stage=1, block=2, uid=centro) == [pytest.approx(180.0)]
    assert any("bar fantasma" in i.lower() for i in flat_build.issues)


def test_thermal(flat_build: CaseBuild) -> None:
    gens = _by_name(flat_build, "generator_array")
    coal = gens["Carbon Norte"]
    assert coal["capacity"] == pytest.approx(135.0)  # 150 * DisEne 0.9
    gcost = _sched(flat_build, "Generator", "gcost")
    # CV = (fuel price + transport) * RenTer + CosOpe = 70*0.4+3 in Feb 2007
    assert _value(gcost, stage=1, uid=coal["uid"]) == [pytest.approx(70 * 0.4 + 3)]
    assert _value(gcost, stage=2, uid=coal["uid"]) == [pytest.approx(80 * 0.4 + 3)]
    pmin = _sched(flat_build, "Generator", "pmin")
    assert _value(pmin, stage=1, block=1, uid=coal["uid"]) == [pytest.approx(30.0)]
    pmax = _sched(flat_build, "Generator", "pmax")
    diesel = gens["Diesel Centro"]["uid"]
    # maintenance in Feb weeks 1-2 (pmax 0): half the stage
    assert _value(pmax, stage=1, block=1, uid=diesel) == [pytest.approx(50.0)]
    assert _value(pmax, stage=2, block=3, uid=diesel) == [pytest.approx(100.0)]
    gas = gens["Gas Futuro"]["uid"]
    assert _value(pmax, stage=1, block=1, uid=gas) == [0.0]  # starts in March
    assert _value(pmax, stage=2, block=4, uid=gas) == [pytest.approx(50.0)]


def test_hydro(flat_build: CaseBuild) -> None:
    res = _by_name(flat_build, "reservoir_array")
    lago = res["Lago"]
    # Cot2Vol: vol = 10 * (cota - 100) / 1 ... -> emax at 120 m = 200 hm3
    assert lago["capacity"] == pytest.approx(200.0)
    assert lago["eini"] == pytest.approx(100.0)
    assert lago["spill_junction"] == "Serie Baja"
    assert res["Pasada Rio_reg"]["use_state_variable"] is False
    emax = _sched(flat_build, "Reservoir", "emax")
    assert _value(emax, stage=1, uid=lago["uid"]) == [pytest.approx(180.0)]
    seep = _by_name(flat_build, "reservoir_seepage_array")["Lago_seepage"]
    assert seep["segments"][0] == {"volume": 0.0, "slope": 0.01, "constant": 1.0}
    turbines = _by_name(flat_build, "turbine_array")
    assert turbines["Central Lago"]["production_factor"] == 2.0
    assert turbines["Central Lago"]["junction_b"] == "Boc. Riego"
    ways = _by_name(flat_build, "waterway_array")
    assert ways["Riego Valle_gen"]["fmin_fcost"] == 5000.0
    fmin = _sched(flat_build, "Waterway", "fmin")
    assert _value(fmin, stage=1, block=1, uid=ways["Riego Valle_gen"]["uid"]) == [10.0]
    flows = _by_name(flat_build, "flow_array")
    assert set(flows) == {"Pasada Rio_afl", "Lago_afl", "Serie Baja_afl"}
    discharge = _sched(flat_build, "Flow", "discharge")
    uid = flows["Lago_afl"]["uid"]
    assert _value(discharge, scenario=1, stage=1, block=1, uid=uid) == [
        pytest.approx(26.0)
    ]
    assert _value(discharge, scenario=2, stage=2, block=3, uid=uid) == [
        pytest.approx(40.0)
    ]
    # monthly energy: 6.72 GWh over 672 h = 10 MW at production factor 1
    ror = flows["Pasada Rio_afl"]["uid"]
    assert _value(discharge, scenario=1, stage=1, block=1, uid=ror) == [
        pytest.approx(10.0)
    ]
    assert any("Afluente Huerfano" in i for i in flat_build.issues)
    assert any("Pasada Sin Agua" in i for i in flat_build.issues)


def test_solar_profile(flat_build: CaseBuild) -> None:
    gens = _by_name(flat_build, "generator_array")
    uid = gens["Solar Norte"]["uid"]
    pmax = _sched(flat_build, "Generator", "pmax")
    # capacity factor 0.4 * TurRen 50 in block 1, 0 in block 2
    assert _value(pmax, stage=1, block=1, uid=uid) == [pytest.approx(20.0)]
    assert _value(pmax, stage=1, block=2, uid=uid) == [pytest.approx(0.0)]


def test_simulation_and_options(flat_build: CaseBuild) -> None:
    sim = flat_build.planning["simulation"]
    assert [b["duration"] for b in sim["block_array"]] == pytest.approx(
        [504.0, 168.0, 595.2, 148.8]
    )
    assert len(sim["phase_array"]) == 2 and len(sim["scene_array"]) == 2
    assert sim["stage_array"][1]["month"] == "march"
    opts = flat_build.planning["options"]
    assert opts["method"] == "sddp" and opts["sddp_options"]["max_iterations"] == 30
    # VOLL = the cheapest failure segment (owner decision 2026-12-09).
    assert opts["model_options"]["demand_fail_cost"] == 300.0
    assert flat_build.summary["stages"] == 2 and flat_build.summary["scenarios"] == 2


def test_monolithic_no_losses(flat_dir: Path) -> None:
    build = _build(
        flat_dir, method="monolithic", line_losses=False, use_kirchhoff=False
    )
    sim = build.planning["simulation"]
    assert "phase_array" not in sim and sim["scene_array"][0]["count_scenario"] == 2
    opts = build.planning["options"]
    assert "sddp_options" not in opts
    assert opts["model_options"]["use_kirchhoff"] is False
    lines = _by_name(build, "line_array")
    assert not any(line.get("use_line_losses") for line in lines.values())


def test_case_map_build(case_map_dir: Path) -> None:
    build = _build(case_map_dir, case="1")
    gens = _by_name(build, "generator_array")
    pmax = _sched(build, "Generator", "pmax")
    gas = gens["Gas Futuro"]["uid"]
    # weekly PotMax profile in March: mean(10, 20, 30, 40) after commissioning
    assert _value(pmax, stage=2, block=3, uid=gas) == [pytest.approx(25.0)]
    # LinFN-1 off: base limits
    tmax = _sched(build, "Line", "tmax_ab")
    assert _value(tmax, stage=1, block=1, uid=1) == [300.0]
    reduced = _build(case_map_dir)  # line maintenance file not public
    assert any("not in the database" in i for i in reduced.issues)
    assert _by_name(reduced, "line_array")["Norte 220->Centro 220"]["tmax_ab"] == 300.0


def test_duplicate_names_are_renamed(tmp_path: Path, flat_dir: Path) -> None:
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "db"
    shutil.copytree(flat_dir, base)
    path = base / "Lin" / "LinDatParOpe.csv"
    rows = path.read_text().splitlines()
    path.write_text("\n".join([*rows, rows[1].replace("1,", "9,", 1)]) + "\n")
    build = _build(base)
    lines = _by_name(build, "line_array")
    assert "Norte 220->Centro 220 #2" in lines
    assert any("renamed" in i for i in build.issues)


def _append(path: Path, *lines: str, encoding: str = "latin-1") -> None:
    with path.open("a", encoding=encoding) as fh:
        fh.write("\n".join(lines) + "\n")


def test_degraded_inputs(tmp_path: Path, flat_dir: Path) -> None:
    """Unknown bars, missing curves and parameters become warnings."""
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "db"
    shutil.copytree(flat_dir, base)
    _append(
        base / "Cen" / "Termica" / "CenTerParOpe.csv",
        "4,Fantasma,T,*,*,No Existe 220,10,0,5,1,0,1,*,0,F,*,0,0,25,X,X,Fantasma",
        "5,Apagada,F,*,*,Norte 220,10,0,5,1,0,1,*,0,F,*,0,0,25,X,X,Apagada",
        "6,Sin Datos,T,*,*,Norte 220,10,0,5,,0,,Plano,0,F,*,0,0,25,X,X,Sin Datos",
    )
    _append(
        base / "Cen" / "Termica" / "CenTerEta.csv",
        "3,F,2006,*,*,Plano,CenCosVar,EtaAno,7,,,,,,,,,,,",
    )
    _append(
        base / "Emb" / "EmbDatPar.csv",
        "2,Lago Dos,T,*,*,T,T,0,Nadie,Rio Inventado,NoCon,5,5,*,*,5,1,1",
        "3,Lago Tres,T,*,*,T,T,0,Nadie Tres,NoCon,NoCon,15,15,20,10,15,1,1",
        encoding="utf-8",
    )
    _append(
        base / "Emb" / "EmbDatCnv.csv",
        "7,Lago Tres,Cot2Vol,DatTra,0,10,2,0",
        "8,Lago Tres,Cot2Vol,DatTra,1,15,4,10",
        "9,Lago Tres,Vol2Fil,DatPol,0,1,,",
        encoding="utf-8",
    )
    _append(
        base / "Cen" / "Embalse" / "CenEmbParOpe.csv",
        "2,Central Huerfana,T,*,*,No Existe 220,NoCon,10,0,1,1,1,0,F,*,0,0,50,X,X,X",
        encoding="utf-8",
    )
    _append(
        base / "Cen" / "Pasada" / "CenPasParOpe.csv",
        "4,Pasada Lejana,T,*,*,No Existe 220,10,1,1,1,0,F,SIC,F,0,0,50,X,X,X",
        "5,Pasada Cerrada,F,*,*,Sur 154,10,1,1,1,0,F,SIC,F,0,0,50,X,X,X",
        encoding="utf-8",
    )
    _append(
        base / "Cen" / "Falla" / "CenFalPar.csv",
        "5,*,Norte 220,T,5,1,900,CNE,,",
        "6,*,*,T,6,,900,CNE,,",
        "7,*,*,F,7,1,900,CNE,,",
        encoding="utf-8",
    )
    (base / "Dem" / "Vegetativa" / "DemVegBarOpe.csv").unlink()
    build = _build(base)
    issues = "\n".join(build.issues)
    for text in (
        "'Fantasma': bar",
        "do not pair up",
        "bar-specific failure units",
        "no Cot2Vol curve",
        "no maximum level",
        "'Rio Inventado' not defined",
        "'Central Huerfana': no reservoir turbines",
        "'Central Huerfana': no bar or TurRen",
        "polynomial filtration",
        "'Pasada Lejana': bar not found",
    ):
        assert text in issues, text
    gens = _by_name(build, "generator_array")
    assert "Apagada" not in gens and "Pasada Cerrada" not in gens
    gcost = _sched(build, "Generator", "gcost")
    # yearly fuel profile 7, RenTer and DisEne default to 1
    assert _value(gcost, stage=1, uid=gens["Sin Datos"]["uid"]) == [pytest.approx(7.0)]
    assert gens["Sin Datos"]["capacity"] == pytest.approx(10.0)
    res = _by_name(build, "reservoir_array")
    # piecewise Cot2Vol: 15 m -> 10 + 4 * (15 - 15) = 10 hm3; 20 m -> 30 hm3
    assert res["Lago Tres"]["eini"] == pytest.approx(10.0)
    assert res["Lago Tres"]["capacity"] == pytest.approx(30.0)
    assert res["Lago Dos"]["eini"] == pytest.approx(5.0)
    # the vegetative demand is gone with its bar shares
    assert "Centro 220" not in _by_name(build, "demand_array")


def test_soft_minimum_volume(flat_dir: Path, tmp_path: Path) -> None:
    import shutil  # pylint: disable=import-outside-toplevel

    hard = _build(flat_dir)
    assert "soft_emin" not in _by_name(hard, "reservoir_array")["Lago"]
    base = tmp_path / "db"
    shutil.copytree(flat_dir, base)
    _append(
        base / "Emb" / "EmbDatEta.csv",
        "2,F,*,*,Lago,EmbCotMin,EtaMes,0,0,0,0,0,0,0,0,0,0,105,110",
        encoding="utf-8",
    )
    _append(
        base / "Emb" / "EmbDatPar.csv",
        "3,Lago Plano,T,*,*,T,T,0,Nadie,NoCon,NoCon,5,5,9,*,5,1,1",
        encoding="utf-8",
    )
    build = _build(base, min_volume_cost=7000.0)
    res = _by_name(build, "reservoir_array")
    lago = res["Lago"]
    assert lago["soft_emin"] == "soft_emin" and lago["soft_emin_cost"] == 7000.0
    assert "soft_emin" not in res["Lago Plano"]  # no minimum level: dropped
    soft = _sched(build, "Reservoir", "soft_emin")
    assert {r["uid"] for r in soft} == {lago["uid"]}
    # Feb: 105 m -> 10 * (105 - 100) = 50 hm3; Mar: 110 m -> 100 hm3
    assert _value(soft, stage=1, uid=lago["uid"]) == [pytest.approx(50.0)]
    assert _value(soft, stage=2, uid=lago["uid"]) == [pytest.approx(100.0)]
    emin = _sched(build, "Reservoir", "emin")
    assert _value(emin, stage=2, uid=lago["uid"]) == [0.0]
    # hard mode keeps the profile as the hard minimum
    hard = _build(base)
    uid = _by_name(hard, "reservoir_array")["Lago"]["uid"]
    assert _value(_sched(hard, "Reservoir", "emin"), stage=2, uid=uid) == [
        pytest.approx(100.0)
    ]
    assert ("Reservoir", "soft_emin") not in hard.schedules.cols


def test_schedules_drop() -> None:
    from ose2gtopt.builder import Schedules  # pylint: disable=import-outside-toplevel

    sched = Schedules()
    sched.add("C", "f", 1, 1.0, stage=1)
    sched.add("C", "f", 2, 2.0, stage=1)
    sched.drop("C", "f", 1)
    assert sched.cols[("C", "f")]["uid"] == [2]
    sched.drop("C", "f", 2)
    assert ("C", "f") not in sched.cols
    sched.drop("X", "y", 1)


def test_no_filtration(flat_dir: Path) -> None:
    build = _build(flat_dir, filtration=False)
    assert "reservoir_seepage_array" not in build.planning["system"]
    assert "Lago_fil" not in _by_name(build, "waterway_array")


# -- clean filtration (A1/A2) and the loss envelope (A5) -------------------
_LAJA = [
    {"volume": 0.0, "slope": 0.005523884, "constant": 15.31563332},
    {"volume": 3300.0, "slope": 0.006746471, "constant": 11.2810978},
]


def test_clean_seepage_secant_below_minimum() -> None:
    """A curve positive at zero volume gets the secant below vmin."""
    segs, notes, at_start = clean_seepage(_LAJA, 419.93)
    q_min = 15.31563332 + 0.005523884 * 419.93
    assert at_start
    assert segs[0] == {
        "volume": 0.0,
        "slope": pytest.approx(q_min / 419.93),
        "constant": 0.0,
    }
    assert segs[1] == {**_LAJA[0], "volume": 419.93}
    assert segs[2] == _LAJA[1]
    assert len(notes) == 1
    assert "secant through the origin" in notes[0]
    # the curve above vmin is unchanged
    for vol in (419.93, 1000.0, 3300.0, 5000.0):
        assert _seepage_at(segs, vol) == pytest.approx(_seepage_at(_LAJA, vol))
    assert _seepage_at(segs, 0.0) == 0.0
    assert _seepage_at(segs, 200.0) == pytest.approx(q_min * 200.0 / 419.93)


def test_clean_seepage_downward_jump() -> None:
    """A downward jump drops the segment; the previous one is extended."""
    inv = [
        {"volume": 97.994, "slope": 0.075367073, "constant": -0.4915233},
        {"volume": 0.0, "slope": 0.039489864, "constant": 10.56252134},
    ]
    segs, notes, at_start = clean_seepage(inv, 0.0)
    assert segs == [inv[1]]
    assert not at_start
    assert notes == [
        "drops by 7.538 m3/s at 97.994 hm3: that segment and the later ones "
        "are dropped, the previous one is extended"
    ]


@pytest.mark.parametrize(
    ("segments", "vmin"),
    [
        # zero at zero volume (Colbun-like): nothing to fix
        (
            [
                {"volume": 0.0, "slope": 0.0, "constant": 0.0},
                {"volume": 658.0, "slope": 0.0120514, "constant": -7.9298212},
            ],
            380.0,
        ),
        # positive at zero volume, but no operating minimum
        (_LAJA, 0.0),
        # first breakpoint above zero volume: left as is
        ([{"volume": 10.0, "slope": 0.1, "constant": 1.0}], 50.0),
        # an upward jump is kept
        (
            [
                {"volume": 0.0, "slope": 0.0, "constant": 0.0},
                {"volume": 10.0, "slope": 0.0, "constant": 5.0},
            ],
            5.0,
        ),
    ],
)
def test_clean_seepage_unchanged(segments: list[dict[str, float]], vmin: float) -> None:
    segs, notes, at_start = clean_seepage(segments, vmin)
    assert segs == sorted(segments, key=lambda g: g["volume"])
    assert not notes
    assert not at_start


def _dirty_curve_db(tmp_path: Path, flat_dir: Path) -> Path:
    """Fixture copy: Lago filtration with a jump, minimum level 102 m (20 hm3)."""
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "db"
    shutil.copytree(flat_dir, base)
    cnv = base / "Emb" / "EmbDatCnv.csv"
    cnv.write_text(
        cnv.read_text(encoding="latin-1").replace(
            "6,Lago,Vol2Fil,DatTra,1,100,0.02,2", "6,Lago,Vol2Fil,DatTra,1,100,0.02,1.5"
        ),
        encoding="latin-1",
    )
    par = next((base / "Emb").glob("EmbDatPar*.csv"))
    par.write_text(
        par.read_text(encoding="latin-1").replace(
            ",110,105,120,100,", ",110,105,120,102,"
        ),
        encoding="latin-1",
    )
    return base


def test_clean_filtration_default(tmp_path: Path, flat_dir: Path) -> None:
    build = _build(_dirty_curve_db(tmp_path, flat_dir))
    segs = _by_name(build, "reservoir_seepage_array")["Lago_seepage"]["segments"]
    # q(20 hm3) = 1 + 0.01 * 20 = 1.2 m3/s; the jumping segment is dropped
    assert segs == [
        {"volume": 0.0, "slope": pytest.approx(1.2 / 20.0), "constant": 0.0},
        {"volume": pytest.approx(20.0), "slope": 0.01, "constant": 1.0},
    ]
    model = build.planning["options"]["model_options"]
    assert model["seepage_mode"] == "segment_at_start"
    assert model["seepage_mode_reservoirs"] == ["Lago"]
    text = " ".join(build.issues)
    assert "'Lago': filtration drops by 0.5 m3/s" in text
    assert "'Lago': filtration is 1 m3/s at zero volume" in text
    assert "seepage_mode = segment_at_start for Lago" in text


def test_raw_filtration_legacy(tmp_path: Path, flat_dir: Path) -> None:
    build = _build(_dirty_curve_db(tmp_path, flat_dir), clean_filtration=False)
    segs = _by_name(build, "reservoir_seepage_array")["Lago_seepage"]["segments"]
    assert segs == [
        {"volume": 0.0, "slope": 0.01, "constant": 1.0},
        {"volume": 100.0, "slope": 0.02, "constant": pytest.approx(-0.5)},
    ]
    model = build.planning["options"]["model_options"]
    assert "seepage_mode" not in model
    assert "seepage_mode_reservoirs" not in model
    assert not any("filtration" in i for i in build.issues)


def test_clean_filtration_without_filtration(tmp_path: Path, flat_dir: Path) -> None:
    """No seepage rows, so no seepage_mode either."""
    build = _build(_dirty_curve_db(tmp_path, flat_dir), filtration=False)
    assert "seepage_mode" not in build.planning["options"]["model_options"]


def _lossy_middle_line(tmp_path: Path, flat_dir: Path) -> Path:
    """Fixture copy whose unlimited line (LinFMax via the global flag) has R > 0."""
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "db"
    shutil.copytree(flat_dir, base)
    lines = base / "Lin" / "LinDatParOpe.csv"
    lines.write_text(
        lines.read_text(encoding="latin-1").replace(
            ",200,200,220,0,30,T,3,1,F", ",200,200,220,2,30,T,3,1,F"
        ),
        encoding="latin-1",
    )
    return base


def test_unlimited_lines_by_default(tmp_path: Path, flat_dir: Path) -> None:
    """An unlimited line is gtopt's unlimited line: no tmax, no losses.

    Owner decision (2026-12-10): a line without a limit is a line without
    a limit, without losses, with ONE flow variable.  ``line_losses_mode =
    none`` makes gtopt build a single free signed flow column per block
    and no loss rows; the reactance stays, so KVL still holds.
    """
    base = _lossy_middle_line(tmp_path, flat_dir)
    build = _build(base)
    lines = _by_name(build, "line_array")
    # LinFMax = F system-wide, T for trunk lines: line 1 is limited by OSE
    limited = lines["Norte 220->Centro 220"]
    assert limited["tmax_ab"] == "tmax_ab"  # scheduled
    assert "loss_envelope" not in limited and "line_losses_mode" not in limited
    # the other one stays unlimited and lossless
    mid = lines["Centro 220->Sur 154"]
    assert "tmax_ab" not in mid and "tmax_ba" not in mid
    assert mid["line_losses_mode"] == "none"
    for key in ("use_line_losses", "loss_segments", "loss_envelope"):
        assert key not in mid
    assert "loss_overflow_cost" not in mid
    assert mid["reactance"] > 0  # KVL holds on it
    assert build.summary["lines_unlimited"] == 1
    assert build.summary["lines_limited"] == 1
    assert "lines_capped" not in build.summary


def test_unlimited_line_loss_envelope_opt_in(tmp_path: Path, flat_dir: Path) -> None:
    """``--unlimited-line-loss-envelope`` (``--legacy-profile ose2000``).

    The unlimited line keeps OSE2000's losses over ``loss_envelope`` = its
    rating, and its loss above the rating is physical loss of an
    unlimited flow: priced at the small guard, never at the VOLL (in
    pncp_sic2006_2m the VOLL charged 4.6 GWh of loss at 332.752 $/MWh).
    """
    base = _lossy_middle_line(tmp_path, flat_dir)
    lines = _by_name(_build(base, unlimited_line_loss_envelope=True), "line_array")
    mid = lines["Centro 220->Sur 154"]
    assert "tmax_ab" not in mid and "line_losses_mode" not in mid
    assert mid["use_line_losses"] is True
    assert mid["loss_envelope"] == 200.0
    assert mid["loss_overflow_cost"] == LOSS_OVERFLOW_EPS
    # a limited line has no overflow tier, so no overflow price either
    assert "loss_overflow_cost" not in lines["Norte 220->Centro 220"]


def test_cap_unlimited_lines(tmp_path: Path, flat_dir: Path) -> None:
    build = _build(_lossy_middle_line(tmp_path, flat_dir), cap_unlimited_lines=True)
    mid = _by_name(build, "line_array")["Centro 220->Sur 154"]
    assert mid["tmax_ab"] == 200.0
    assert mid["tmax_ba"] == 200.0
    assert "loss_envelope" not in mid  # the envelope defaults to tmax
    assert mid["use_line_losses"] is True
    assert any(
        "'Centro 220->Sur 154': no enforced limit" in i and "is the flow limit" in i
        for i in build.issues
    )
    assert build.summary["lines_capped"] == 1
    assert "lines_unlimited" not in build.summary


def _unrated_line_db(tmp_path: Path, flat_dir: Path) -> Path:
    base = _lossy_middle_line(tmp_path, flat_dir)
    lines = base / "Lin" / "LinDatParOpe.csv"
    lines.write_text(
        lines.read_text(encoding="latin-1").replace(
            ",Sur 154,200,200,T,F,F,200,200,", ",Sur 154,0,0,T,F,F,200,200,"
        ),
        encoding="latin-1",
    )
    return base


def test_unrated_line_unlimited_lossless(tmp_path: Path, flat_dir: Path) -> None:
    base = _unrated_line_db(tmp_path, flat_dir)
    for cap in (False, True):
        build = _build(base, cap_unlimited_lines=cap)
        mid = _by_name(build, "line_array")["Centro 220->Sur 154"]
        assert "tmax_ab" not in mid
        assert "use_line_losses" not in mid and "loss_envelope" not in mid
        assert build.summary["lines_unlimited"] == 1
        assert any(
            "1 line(s) without an enforced limit have no rating" in i
            and "Centro 220->Sur 154" in i
            for i in build.issues
        )


def test_unrated_line_default_rating(tmp_path: Path, flat_dir: Path) -> None:
    base = _unrated_line_db(tmp_path, flat_dir)
    build = _build(base, default_line_rating=75.0)
    mid = _by_name(build, "line_array")["Centro 220->Sur 154"]
    assert "tmax_ab" not in mid
    assert mid["line_losses_mode"] == "none" and "loss_envelope" not in mid
    kept = _build(base, default_line_rating=75.0, unlimited_line_loss_envelope=True)
    mid = _by_name(kept, "line_array")["Centro 220->Sur 154"]
    assert mid["loss_envelope"] == 75.0
    assert any("--default-line-rating 75.0 MW" in i for i in build.issues)
    capped = _build(base, default_line_rating=75.0, cap_unlimited_lines=True)
    mid = _by_name(capped, "line_array")["Centro 220->Sur 154"]
    assert mid["tmax_ab"] == 75.0 and mid["tmax_ba"] == 75.0
    assert capped.summary["lines_capped"] == 1


def test_sen_layout_build(sen_dir: Path) -> None:
    build = _build(sen_dir, case="Case SEN")
    buses = _by_name(build, "bus_array")
    assert set(buses) == {"Norte 220", "Centro 220", "Sur 154"}  # Futura: 2012
    assert len(buses) == len(set(buses))
    assert "Centro 220->Sur 154" in _by_name(build, "line_array")
    assert "Gas Futuro" in _by_name(build, "generator_array")
    assert build.summary["tables_assembled"] == 4
    assert build.summary["duplicate_elements"] == 1
    assert any("assembled from the full Ope network" in i for i in build.issues)
    assert any("'Sur 154' is in more than one subsystem" in i for i in build.issues)
    full = _build(write_case_map(sen_dir.parent / "cm"), case="Case Full")
    assert "tables_assembled" not in full.summary


def _agreement_db(tmp_path: Path, flat_dir: Path) -> Path:
    """Mini database whose irrigation demand belongs to ``Riego Laja``."""
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "agr"
    shutil.copytree(flat_dir, base)
    path = base / "Cen" / "Virtual" / "CenVirPar.csv"
    path.write_text(
        path.read_text(encoding="latin-1").replace(
            "Serie Baja,10,10,1,1,0,F,0,0,0,X,X,SIC",
            "Serie Baja,10,10,1,1,0,F,0,0,0,Riego Laja,X,SIC",
        ),
        encoding="latin-1",
    )
    return base


def _fmin(build: CaseBuild, name: str) -> list[float]:
    uid = _by_name(build, "waterway_array")[name]["uid"]
    return [
        v
        for stage in range(len(build.planning["simulation"]["stage_array"]))
        for v in _value(
            _sched(build, "Waterway", "fmin"), stage=stage, block=1, uid=uid
        )
    ]


def test_irrigation_agreements_default(tmp_path: Path, flat_dir: Path) -> None:
    build = _build(_agreement_db(tmp_path, flat_dir))
    assert max(_fmin(build, "Riego Valle_gen")) > 0
    assert any(
        "agreements laja: the OSE2000 virtual units are used as given" in i
        for i in build.issues
    )


def test_no_irrigation_agreements(tmp_path: Path, flat_dir: Path) -> None:
    base = _agreement_db(tmp_path, flat_dir)
    for value in (("all",), ("laja",), ("",)):
        build = _build(base, no_irrigation_agreements=value)
        assert max(_fmin(build, "Riego Valle_gen")) == 0.0
        assert "Riego Valle_ver" in _by_name(build, "waterway_array")
        assert any("agreements dropped" in i and "laja" in i for i in build.issues)
    other = _build(base, no_irrigation_agreements=("maule",))
    assert max(_fmin(other, "Riego Valle_gen")) > 0
    assert any("no agreement 'maule'" in i for i in other.issues)


def test_agreement_membership_inherited() -> None:
    rows = [
        {
            "cennom": "Bal",
            "centip": "RieBal",
            "cenemp": "Riego Maule",
            "cenconqgen": "",
        },
        {"cennom": "Dem", "centip": "RieDem", "cenemp": "Endesa", "cenconqgen": "Bal"},
        {"cennom": "Boc", "centip": "BocCap", "cenemp": "Endesa", "cenconqgen": "Bal"},
    ]
    assert _agreements(rows) == {"bal": "maule", "dem": "maule"}


def test_bess_as_batteries(sen_dir: Path) -> None:
    build = _build(sen_dir, case="Case SEN")
    bats = _by_name(build, "battery_array")
    assert list(bats) == ["Cen-ESS-1"]  # Cen-ESS-2 enters in 2012
    bat = bats["Cen-ESS-1"]
    assert bat["bus"] == "Centro 220"
    assert bat["emax"] == pytest.approx(200.0)  # 0.2 GWh
    assert bat["capacity"] == pytest.approx(200.0)
    assert bat["pmax_charge"] == 50.0 and bat["pmax_discharge"] == 50.0
    assert bat["input_efficiency"] == 1.0 and bat["output_efficiency"] == 1.0
    # commissioning in March 2007: inactive in February, active after
    act = _sched(build, "Battery", "active")
    assert [r["value"] for r in act if r["uid"] == bat["uid"]] == [0.0, 1.0]
    assert bat["active"] == "active"
    # the fixed-profile twin is replaced, not converted as run-of-river
    assert "Almacenamiento Centro 01" not in _by_name(build, "generator_array")
    assert any("1 OSE2000 fixed dispatch profiles" in i for i in build.issues)
    assert any(
        "'Cen-ESS-2': not in operation in the horizon" in i for i in build.issues
    )


def test_bess_efficiency_and_profiles(sen_dir: Path) -> None:
    eff = _build(sen_dir, case="Case SEN", bess_round_trip_efficiency=0.81)
    bat = _by_name(eff, "battery_array")["Cen-ESS-1"]
    assert bat["input_efficiency"] == pytest.approx(0.9)
    assert bat["output_efficiency"] == pytest.approx(0.9)
    legacy = _build(sen_dir, case="Case SEN", bess_profiles=True)
    assert not _by_name(legacy, "battery_array")
    assert any("fixed dispatch profiles kept" in i for i in legacy.issues)


def test_bess_storage_must_be_one_run(sen_dir: Path) -> None:
    store = sen_dir / "Dat" / "SIC" / "Emb" / "EmbDatAcu.csv"
    store.write_text(
        store.read_text(encoding="latin-1").replace(
            "1,Cen-ESS-1_Emb,T,T,MesMar-2007,*",
            "1,Cen-ESS-1_Emb,T,T,MesFeb-2007,MesFeb-2007",
        ),
        encoding="latin-1",
    )
    plants = sen_dir / "Dat" / "SIC" / "Cen" / "Embalse" / "CenEmbParAcu.csv"
    plants.write_text(
        plants.read_text(encoding="latin-1").replace(
            "1,Cen-ESS-1,T,MesMar-2007,*", "1,Cen-ESS-1,T,*,*"
        ),
        encoding="latin-1",
    )
    build = _build(sen_dir, case="Case SEN")
    # storage dated Feb only, plant always: active Feb only (one run)
    bat = _by_name(build, "battery_array")["Cen-ESS-1"]
    act = _sched(build, "Battery", "active")
    assert [r["value"] for r in act if r["uid"] == bat["uid"]] == [1.0, 0.0]


def test_bess_without_storage_or_charge(sen_dir: Path) -> None:
    plants = sen_dir / "Dat" / "SIC" / "Cen" / "Embalse" / "CenEmbParAcu.csv"
    plants.write_text(
        plants.read_text(encoding="latin-1").replace(
            "Cen-ESS-1,T,MesMar-2007,*,Centro 220,*,50,-50",
            "Cen-ESS-1,T,MesMar-2007,*,Centro 220,*,50,0",
        )
        + "3,Cen-ESS-3,T,*,*,Centro 220,*,50,-50,1,1,Almacenamiento\n"
        + "4,Cen-ESS-4,T,*,*,Nowhere 220,*,50,-50,1,1,Almacenamiento\n",
        encoding="latin-1",
    )
    store = sen_dir / "Dat" / "SIC" / "Emb" / "EmbDatAcu.csv"
    store.write_text(
        store.read_text(encoding="latin-1")
        + "4,Cen-ESS-4_Emb,T,T,*,*,Cen-ESS-4,0,0,0.2,0\n",
        encoding="latin-1",
    )
    build = _build(sen_dir, case="Case SEN")
    assert any("'Cen-ESS-1': CenPotMin >= 0" in i for i in build.issues)
    assert any("'Cen-ESS-3': no storage" in i for i in build.issues)
    assert any("'Cen-ESS-4': bar not found" in i for i in build.issues)


def _planned_db(tmp_path: Path, flat_dir: Path) -> Path:
    """Mini database with a planned bar (Mar-2007) and a planned unit."""
    import shutil  # pylint: disable=import-outside-toplevel

    base = tmp_path / "planned"
    shutil.copytree(flat_dir, base)
    bars = base / "Bar" / "BarDatParOpe.csv"
    bars.write_text(
        bars.read_text(encoding="latin-1").replace(
            "Futura 220,F,MesEne-2012", "Futura 220,F,MesMar-2007"
        ),
        encoding="latin-1",
    )
    ter = base / "Cen" / "Termica" / "CenTerParOpe.csv"
    ter.write_text(
        ter.read_text(encoding="latin-1").replace(
            "3,Gas Futuro,T,MesMar-2007", "3,Gas Futuro,F,MesMar-2007"
        ),
        encoding="latin-1",
    )
    return base


def test_planned_elements_commission(tmp_path: Path, flat_dir: Path) -> None:
    build = _build(_planned_db(tmp_path, flat_dir))
    buses = _by_name(build, "bus_array")
    assert buses["Futura 220"]["active"] == "active"
    act = _sched(build, "Bus", "active")
    assert [r["value"] for r in act if r["uid"] == buses["Futura 220"]["uid"]] == [
        0.0,
        1.0,
    ]
    assert "Sur 154->Futura 220" in _by_name(build, "line_array")
    gas = _by_name(build, "generator_array")["Gas Futuro"]["uid"]
    pmax = _sched(build, "Generator", "pmax")
    assert _value(pmax, stage=1, block=1, uid=gas) == [0.0]
    assert _value(pmax, stage=2, block=3, uid=gas)[0] > 0
    assert build.summary["planned_buses"] == 1
    assert build.summary["planned_thermal"] == 1
    assert any("commissioning schedules: 1 buses, 1 thermal" in i for i in build.issues)


def test_drop_planned(tmp_path: Path, flat_dir: Path) -> None:
    build = _build(_planned_db(tmp_path, flat_dir), drop_planned=True)
    assert "Futura 220" not in _by_name(build, "bus_array")
    assert "Gas Futuro" not in _by_name(build, "generator_array")
    assert build.summary["planned_buses_dropped"] == 1
    assert any(
        "left out (--drop-planned): 1 buses, 1 thermal" in i for i in build.issues
    )


def test_n1_limits_normal(flat_dir: Path) -> None:
    build = _build(flat_dir, n1_limits="normal")
    tmax_ab = _sched(build, "Line", "tmax_ab")
    tmax_ba = _sched(build, "Line", "tmax_ba")
    # LinPotMax (300 / 280) instead of LinPotN-1 (150 / 140); the March
    # maintenance only changes the N-1 values, so it does not apply
    assert _value(tmax_ab, stage=1, block=1, uid=1) == [300.0]
    assert _value(tmax_ba, stage=1, block=1, uid=1) == [280.0]
    assert _value(tmax_ab, stage=2, block=3, uid=1) == [pytest.approx(300.0)]
    assert any("--n1-limits normal: 1 lines" in i for i in build.issues)


def test_n1_limits_invalid(flat_dir: Path) -> None:
    with pytest.raises(ValueError, match="n1_limits"):
        _build(flat_dir, n1_limits="bogus")
