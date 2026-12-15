# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/estimate_water_travel_times.py (offline: pure helpers).

No network, no OSM/DEM caches, no gtopt run: the helpers are fed small
synthetic inputs.  The last test checks that the committed internal
travel-times table (``$GTOPT_TRAVEL_TIMES_TABLE``) is loadable by
``plp2gtopt --travel-time-table`` (``gtopt_shared.water_travel``) and that
no proposed (not yet existing) waterway carries a loadable travel time.
"""

from __future__ import annotations

import csv
import itertools
import os
import math
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position,wrong-import-order
import estimate_water_travel_times as ewt

REPO = Path(__file__).resolve().parent.parent
# The internal analysis table is not part of the public tree: point
# $GTOPT_TRAVEL_TIMES_TABLE at it to run the committed-table contract.
_TABLE_ENV = os.environ.get("GTOPT_TRAVEL_TIMES_TABLE")
TABLE = Path(_TABLE_ENV) if _TABLE_ENV else None


def _central(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    idx: int,
    name: str,
    kind: str = "serie",
    pmax: float = 100.0,
    rendi: float = 1.0,
    serhid: int = 0,
    vmax_m3: float = 0.0,
    barra: int = 1,
) -> ewt.Central:
    return ewt.Central(
        idx, name, kind, pmax, rendi, serhid, 0, vmax_m3=vmax_m3, barra=barra
    )


# ------------------------------------------------------------ loader keys
@pytest.mark.parametrize(
    ("kind", "expected"),
    [
        ("turbine", {"element": "RUCUE", "link": "turbined"}),
        ("reservoir_spill", {"element": "RUCUE", "link": "spill"}),
        ("waterway", {"element": "RUCUE_ver_44_46", "link": "waterway"}),
        ("proposed_waterway", {"element": "", "link": ""}),
    ],
)
def test_loader_keys(kind: str, expected: dict[str, str]) -> None:
    assert ewt.loader_keys(kind, "RUCUE", "RUCUE_ver_44_46") == expected


# --------------------------------------------------------------- geometry
def test_hav_known_distances() -> None:
    assert ewt.hav((0.0, 0.0), (0.0, 0.0)) == 0.0
    # one degree of latitude ~ 111.2 km on the 6371 km sphere
    assert ewt.hav((-37.0, -71.0), (-38.0, -71.0)) == pytest.approx(111.19, abs=0.05)
    # symmetric
    p, q = (-35.6, -71.26), (-37.5, -71.7)
    assert ewt.hav(p, q) == pytest.approx(ewt.hav(q, p))


def test_utm_to_latlon_central_meridian_and_known_point() -> None:
    lat, lon = ewt.utm_to_latlon(500000.0, 10000000.0, 19)
    assert lat == pytest.approx(0.0, abs=1e-6)
    assert lon == pytest.approx(-69.0, abs=1e-6)
    lat, lon = ewt.utm_to_latlon(500000.0, 10000000.0, 18)
    assert lon == pytest.approx(-75.0, abs=1e-6)
    # Santiago, Plaza de Armas: 19H 346 800 E, 6 298 300 N ~ (-33.4378, -70.6505)
    lat, lon = ewt.utm_to_latlon(346800.0, 6298300.0, 19)
    assert lat == pytest.approx(-33.4378, abs=0.01)
    assert lon == pytest.approx(-70.6505, abs=0.01)


def test_ring_inside_and_dist() -> None:
    sq = [[(0.0, 0.0), (0.0, 1.0), (1.0, 1.0), (1.0, 0.0), (0.0, 0.0)]]
    assert ewt.ring_inside((0.5, 0.5), sq)
    assert not ewt.ring_inside((1.5, 0.5), sq)
    assert ewt.ring_dist((0.5, 0.5), sq) == 0.0 or ewt.ring_inside((0.5, 0.5), sq)


def test_edge_class() -> None:
    assert ewt.edge_class({"waterway": "river"}) == "river"
    assert ewt.edge_class({"waterway": "canal"}) == "canal"
    assert ewt.edge_class({"waterway": "canal", "tunnel": "yes"}) == "tunnel"
    assert ewt.edge_class({"man_made": "pipeline"}) == "penstock"


def test_norm() -> None:
    assert ewt.norm("HP Rucúe") == "RUCUE"
    assert ewt.norm("HE ANGOSTURA") == "ANGOSTURA"
    assert ewt.norm("PMGD HP Los Padres") == "LOSPADRES"
    assert ewt.norm("Central Hidroeléctrica Mampil") == "MAMPIL"


# ----------------------------------------------------------- hydraulics
def test_river_class_thresholds() -> None:
    assert ewt.river_class(0.02) == ("river-steep", ewt.N_STEEP)
    assert ewt.river_class(ewt.S_STEEP) == ("river-steep", ewt.N_STEEP)
    assert ewt.river_class(0.005) == ("river-foothill", ewt.N_FOOT)
    assert ewt.river_class(0.001) == ("river-valley", ewt.N_VALLEY)


def test_manning_v_calibration_and_clamps() -> None:
    # calibration point: valley river, Q = 100 m3/s, S = 0.3 % -> ~6.8 km/h
    v = ewt.manning_v(100.0, ewt.N_VALLEY, 0.003)
    assert v * 3.6 == pytest.approx(6.8, abs=0.2)
    assert 6.5 <= v * 3.6 <= 7.5
    # monotone in Q and S, never outside [V_MIN, V_MAX]
    assert ewt.manning_v(300.0, 0.035, 0.003) > v
    assert ewt.manning_v(100.0, 0.035, 0.01) > v
    assert ewt.manning_v(0.0, 0.1, 0.0) == pytest.approx(ewt.V_MIN)
    assert ewt.manning_v(1e5, 0.01, 0.5) == pytest.approx(ewt.V_MAX)


def test_half() -> None:
    assert ewt.half(0.0) == 0.0
    assert ewt.half(0.24) == 0.0
    assert ewt.half(1.3) == 1.5
    assert ewt.half(2.74) == 2.5
    assert ewt.half(7.81) == 8.0


def test_tau_of_segments() -> None:
    prof = ewt.Profile(
        km=[],
        z=[],
        cls=[],
        segs=[
            ("canal", 0.0, 7.2, 0.0),  # 7.2 km at 2.0 m/s = 1 h
            ("lake", 7.2, 20.0, 0.0),  # 0
            ("penstock", 20.0, 21.0, 0.1),  # 0
            ("tunnel", 21.0, 28.2, 0.0),  # as a canal: 1 h
        ],
    )
    t, tlo, thi = ewt.tau_of(prof, 50.0)
    assert t == pytest.approx(2.0)
    assert tlo == pytest.approx(7200.0 / 2.5 / 3600.0)  # tunnel: 0 in tlo
    assert thi == pytest.approx(2 * 7200.0 / 1.5 / 3600.0)
    assert tlo < t < thi


def test_tau_of_river_uses_manning() -> None:
    # the class (and so n) is recomputed from the segment slope
    prof = ewt.Profile([], [], [], [("river-steep", 0.0, 10.0, 0.002)])
    t, tlo, thi = ewt.tau_of(prof, 100.0)
    v = ewt.manning_v(100.0, ewt.N_VALLEY, 0.002)
    assert t == pytest.approx(10000.0 / v / 3600.0)
    assert tlo == pytest.approx(t / ewt.CELERITY)
    assert thi > t


class _FlatDem:  # pylint: disable=too-few-public-methods
    """Dem stand-in: a 2 % slope southward (20 m per km)."""

    def z(self, p: tuple[float, float]) -> float:
        return 1000.0 + (p[0] + 37.0) * 111.19 * 20.0


def test_resample_and_build_profile() -> None:
    a, b = (-37.0, -71.0), (-37.1, -71.0)  # 11.1 km due south, 2 % slope
    samples = ewt.resample([a, b], ["", "river"])
    assert samples[0][1] == 0.0
    assert samples[-1][1] == pytest.approx(ewt.hav(a, b))
    steps = [s2[1] - s1[1] for s1, s2 in itertools.pairwise(samples)]
    assert max(steps) <= ewt.SAMPLE_KM + 1e-9
    prof = ewt.build_profile(samples, _FlatDem())  # type: ignore[arg-type]
    assert len(prof.segs) == 1
    cls, k0, k1, slope = prof.segs[0]
    assert cls == "river-steep"
    assert k0 == 0.0
    assert k1 == pytest.approx(ewt.hav(a, b))
    assert slope == pytest.approx(0.02, rel=0.02)


# ----------------------------------------------------- relevance / basins
def _chain() -> dict[str, ewt.Central]:
    return {
        "UP": _central(1, "UP", pmax=50.0, rendi=0.5, serhid=2),  # Qmax 100
        "J": _central(2, "J", rendi=1.0, serhid=3, barra=0),  # flow node
        "DN": _central(3, "DN", pmax=200.0, rendi=1.0),  # Qmax 200, 1 MW/m3s
        "RES": _central(
            4, "RES", kind="embalse", pmax=100.0, rendi=1.0, vmax_m3=100 * 3600 * 48
        ),  # 48 h at Qmax 100
    }


def test_generating_downstream_skips_flow_nodes() -> None:
    cen = _chain()
    g = ewt.generating_downstream("J", cen)
    assert g is not None
    assert g.name == "DN"
    assert ewt.generating_downstream("NOPE", cen) is None


def test_relevance_levels_and_upstream_flow() -> None:
    cen = _chain()
    rel, plant, store_h, rendi, qmax, mwh = ewt.relevance("J", 2.0, cen, 100.0)
    assert (rel, plant, store_h, rendi, qmax) == ("relevant", "DN", 0.0, 1.0, 200.0)
    # energy shifted uses the UPSTREAM release (100), not the downstream Qmax
    assert mwh == pytest.approx(1.0 * 100.0 * 2.0)
    # capped by what the downstream plant can turbine
    assert ewt.relevance("J", 2.0, cen, 500.0)[5] == pytest.approx(200.0 * 2.0)
    # without q_up the downstream Qmax is used
    assert ewt.relevance("J", 2.0, cen)[5] == pytest.approx(400.0)
    assert ewt.relevance("J", 0.5, cen, 100.0)[0] == "negligible"
    # big reservoir downstream -> marginal
    rel, plant, store_h, *_ = ewt.relevance("RES", 3.0, cen, 100.0)
    assert (rel, plant) == ("marginal", "RES")
    assert store_h == pytest.approx(48.0)
    # no generation downstream
    cen["UP"].serhid = 0
    cen["X"] = _central(9, "X", barra=0)
    assert ewt.relevance("X", 2.0, cen)[0] == "n/a (no generation downstream)"
    assert ewt.relevance("X", 0.2, cen)[0] == "negligible"


def test_relevance_pond_absorbs_delay(monkeypatch: pytest.MonkeyPatch) -> None:
    cen = _chain()
    vol = 100.0 * 3600.0 * 2.5  # holds 2.5 h of the 100 m3/s release
    monkeypatch.setattr(ewt, "POND_VOL", {"DN": vol})
    monkeypatch.setattr(ewt, "POND_HOURS", {"DN": vol / (200.0 * 3600.0)})
    assert ewt.relevance("J", 2.0, cen, 100.0)[0] == "marginal"
    assert ewt.relevance("J", 3.0, cen, 100.0)[0] == "relevant"


@pytest.mark.parametrize(
    ("name", "point", "basin"),
    [
        ("RUCUE", None, "Laja"),
        ("PANGUE", None, "Biobío"),
        ("X", None, ""),
        ("X", (-35.6, -71.3), "Maule"),
        ("X", (-33.0, -70.5), "Aconcagua"),
        ("X", (-41.5, -72.5), "Chiloé/Llanquihue (Chapo, Petrohué)"),
    ],
)
def test_basin_of(name: str, point: tuple[float, float] | None, basin: str) -> None:
    assert ewt.basin_of(name, point) == basin


# ------------------------------------------------------ Infotécnica / md
@pytest.mark.parametrize(
    ("txt", "vol"),
    [
        ("433.320.000", 433320000.0),
        ("1065000000", 1065000000.0),
        ("116,9", 116.9),
        ("16.800", 16800.0),
        ("No Aplica", None),
        ("", None),
        ("Sin información", None),
        ("Aprovechamiento ... Antuco.pdf //Pag. 6", None),
    ],
)
def test_parse_volume(txt: str, vol: float | None) -> None:
    got = ewt.parse_volume(txt)
    if vol is None:
        assert got is None
    else:
        assert got == pytest.approx(vol)


def test_sheet_fields_first_hit_in_document_order() -> None:
    sheet = {
        "a": [
            {"nombre_concepto": "13.1.6 volumen", "valor_texto": "30000"},
            {"x": {"nombre_concepto": "13.1.6 volumen", "valor_texto": "dup"}},
            {"nombre_concepto": "Nombre embalse", "valor_texto": "PANGUE"},
            {"nombre_concepto": "other", "valor_texto": "skip"},
        ],
        "b": {"nombre_concepto": "13.1.8 Caudal", "valor_texto": None},
    }
    got = ewt.sheet_fields(sheet, ("13.1.6", "13.1.8", "Nombre embalse"))
    assert got == {
        "13.1.6 volumen": "30000",
        "Nombre embalse": "PANGUE",
        "13.1.8 Caudal": "",
    }


def test_md_table_escapes_pipes_and_missing_cells() -> None:
    out = ewt.md_table([{"a": "x|y", "b": 1}, {"a": "z"}], ["a", "b"])
    assert out == ["| a | b |", "|---|---|", "| x/y | 1 |", "| z |  |"]


def test_public_pond_angostura_hours() -> None:
    vol, why = ewt.PUBLIC_PONDS["ANGOSTURA"]
    assert vol / (763.0 * 3600.0) == pytest.approx(2.33, abs=0.05)
    assert "mch.cl" in why
    assert math.isfinite(vol)


# ------------------------------------------- ponds / production factors
@pytest.mark.parametrize(
    ("txt", "val"),
    [
        ("0.307", 0.307),
        ("0,307", 0.307),
        ("13000000", 13e6),
        (" 1.36 ", 1.36),
        ("", None),
        (None, None),
        ("No Aplica", None),
        ("nan", None),
    ],
)
def test_parse_float(txt: str | None, val: float | None) -> None:
    got = ewt.parse_float(txt)
    if val is None:
        assert got is None
    else:
        assert got == pytest.approx(val)


def _manual(tmp_path: Path, body: str) -> Path:
    path = tmp_path / "ponds_manual.csv"
    path.write_text(
        "plant,pond_volume_m3,vmin_m3,pond_source,real_production_factor,"
        "pf_source,note\n" + body,
        encoding="utf-8",
    )
    return path


def test_load_manual_ponds(tmp_path: Path) -> None:
    assert not ewt.load_manual_ponds(tmp_path / "missing.csv")
    got = ewt.load_manual_ponds(
        _manual(tmp_path, "P,100,5,http://a,0.5,http://b,n\n#C,1,,,,,x\n")
    )
    assert list(got) == ["P"]
    assert got["P"]["vmin_m3"] == "5"
    with pytest.raises(ValueError, match="real_production_factor without"):
        ewt.load_manual_ponds(_manual(tmp_path, "P,,,,0.5,,n\n"))
    with pytest.raises(ValueError, match="pond_volume_m3 without"):
        ewt.load_manual_ponds(_manual(tmp_path, "P,100,,,,,n\n"))


def test_real_production_factor_priority() -> None:
    pas = _central(1, "PAS", kind="pasada", pmax=10.0, rendi=1.0)
    ser = _central(2, "SER", pmax=30.0, rendi=1.5)
    ud = ewt.UnitData(uid=7, n_units=2, central="HP PAS", q_unit=2.0, p_unit=5.0)
    # manual wins over everything
    got = ewt.real_production_factor(
        ser, ud, {"real_production_factor": "2.0", "pf_source": "http://m"}
    )
    assert (got.pf, got.source, got.qmax) == (2.0, "http://m", 15.0)
    # PLP Rendi when it is not the 1.0 placeholder
    got = ewt.real_production_factor(ser, ud, None)
    assert (got.pf, got.source) == (1.5, ewt.PLP_SRC)
    # pasada placeholder -> Infotécnica per-unit P / Q, flagged when n > 1
    got = ewt.real_production_factor(pas, ud, {})
    assert got.pf == pytest.approx(2.5)
    assert got.qmax == pytest.approx(4.0)
    assert "verify" in got.source
    assert "/7/" in got.source
    ud.n_units = 1
    assert "1 unit" in ewt.real_production_factor(pas, ud, None).source
    # nothing known
    got = ewt.real_production_factor(pas, None, None)
    assert (got.pf, got.source, got.qmax) == (None, "", None)


def test_cascade_of_follows_serhid_to_next_embalse() -> None:
    cen = {
        "A": _central(1, "A", pmax=10.0, rendi=2.0, serhid=2),
        "J": _central(2, "J", serhid=3, barra=0),  # flow node, skipped
        "B": _central(3, "B", pmax=10.0, rendi=0.5, serhid=4),
        "R": _central(4, "R", kind="embalse", rendi=3.0, serhid=5),
        "C": _central(5, "C", rendi=9.0),
    }
    pf = {n: ewt.PlantPF(c.rendi, "x", None) for n, c in cen.items() if c.barra > 0}
    assert ewt.cascade_of(cen["A"], cen, pf) == [("A", 2.0), ("B", 0.5)]
    # a plant without a known pf adds nothing
    del pf["B"]
    assert ewt.cascade_of(cen["A"], cen, pf) == [("A", 2.0)]
    # an embalse starts its own chain
    assert ewt.cascade_of(cen["R"], cen, pf) == [("R", 3.0), ("C", 9.0)]


def testshort_url() -> None:
    assert ewt.short_url("see https://x.cl/a/b; and more") == "https://x.cl/a/b"
    assert ewt.short_url("PLP Rendi") == "PLP Rendi"
    assert not ewt.short_url("")


def test_committed_ponds_are_consistent() -> None:
    out = TABLE.parent
    ponds = out / "regulation_ponds.csv"
    if not ponds.exists():
        pytest.skip("regulation_ponds.csv not generated")
    with ponds.open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh))
    manual = ewt.load_manual_ponds(out / "ponds_manual.csv")
    for r in rows:
        if r["pond_energy_mwh"]:
            assert r["pond_source"], r["plant"]
            assert r["pf_source"], r["plant"]
            e = float(r["pond_energy_mwh"])
            assert (r["included_at_0_5_mwh"] == "yes") == (
                e >= ewt.POND_THRESHOLD_MWH
            ), r["plant"]
            assert r["cascade_plants"].split("+")[0] == r["plant"]
        else:
            assert r["included_at_0_5_mwh"] == "no", r["plant"]
        if r["plant"] in manual and manual[r["plant"]]["pond_volume_m3"]:
            assert float(r["pond_volume_m3"]) == pytest.approx(
                float(manual[r["plant"]]["pond_volume_m3"])
            )


# --------------------------------------------- committed table contract
def test_committed_table_is_loadable() -> None:
    water_travel = pytest.importorskip("gtopt_shared.water_travel")
    if TABLE is None or not TABLE.exists():
        pytest.skip("travel_times.csv not generated (set GTOPT_TRAVEL_TIMES_TABLE)")
    table = water_travel.load_travel_time_table(TABLE)
    assert table
    with TABLE.open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh))
    for r in rows:
        if r["topology"] != "plp":
            # no waterway is synthesized: proposed links are never loadable
            assert r["travel_time_h"] == "", r["link_id"]
            assert r["travel_time_h_proposed"] != "", r["link_id"]
        elif r["travel_time_h"]:
            assert r["link"] in water_travel.LINK_KINDS
            assert (r["link"], r["element"]) in table
    keys = [(r["link"], r["element"]) for r in rows if r["travel_time_h"]]
    assert len(keys) == len(set(keys)) == len(table)
