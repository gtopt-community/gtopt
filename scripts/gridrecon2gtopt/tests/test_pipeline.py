# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the reconstruction pipeline on small synthetic inputs."""

from __future__ import annotations

import json
import math
from pathlib import Path

import networkx as nx
import pandas as pd
import pytest

from gridrecon2gtopt.case import BackboneLine, CaseOptions, build_case
from gridrecon2gtopt.electrical import (
    CATALOGUE,
    allocate_peak,
    size_conductor,
    size_tree,
)
from gridrecon2gtopt.geo import LocalProjection, haversine_m, iter_linestrings
from gridrecon2gtopt.lv import empalme_aggregates
from gridrecon2gtopt.sources import read_transformers
from gridrecon2gtopt.topology import (
    Terminal,
    TreeParams,
    build_feeder_tree,
    street_graph,
)
from gridrecon2gtopt.validate import validate


def _grid_streets(
    proj: LocalProjection, n: int = 5, step_deg: float = 0.001
) -> list[dict]:
    """An n x n street grid as GeoJSON LineStrings."""
    feats = []
    for i in range(n):
        lat = -45.57 + i * step_deg
        feats.append(
            {
                "type": "Feature",
                "geometry": {
                    "type": "LineString",
                    "coordinates": [[-72.07 + j * step_deg, lat] for j in range(n)],
                },
                "properties": {"highway": "residential"},
            }
        )
        lon = -72.07 + i * step_deg
        feats.append(
            {
                "type": "Feature",
                "geometry": {
                    "type": "LineString",
                    "coordinates": [[lon, -45.57 + j * step_deg] for j in range(n)],
                },
                "properties": {"highway": "residential"},
            }
        )
    feats.append(
        {
            "type": "Feature",
            "geometry": {
                "type": "LineString",
                "coordinates": [[-72.0, -45.5], [-72.0, -45.49]],
            },
            "properties": {"highway": "proposed"},
        }
    )
    del proj
    return feats


def test_geo_projection_roundtrip_and_distance() -> None:
    proj = LocalProjection(-72.07, -45.57)
    x, y = proj.xy(-72.06, -45.56)
    lon, lat = proj.lonlat(x, y)
    assert float(lon) == pytest.approx(-72.06)
    assert float(lat) == pytest.approx(-45.56)
    d = haversine_m(-72.07, -45.57, -72.06, -45.56)
    assert math.hypot(float(x), float(y)) == pytest.approx(d, rel=2e-3)
    multi = [
        {"geometry": {"type": "MultiLineString", "coordinates": [[[0, 0], [1, 1]]]}}
    ]
    assert len(list(iter_linestrings(multi))) == 1


def test_street_graph_excludes_proposed() -> None:
    proj = LocalProjection(-72.07, -45.57)
    g = street_graph(_grid_streets(proj), proj)
    assert g.number_of_nodes() == 25
    assert nx.is_connected(g)


def test_feeder_tree_is_radial_and_rooted() -> None:
    proj = LocalProjection(-72.07, -45.57)
    g = street_graph(_grid_streets(proj), proj)
    pts = [
        (-72.0695, -45.5695),
        (-72.0665, -45.5665),
        (-72.0685, -45.5665),
        (-72.0665, -45.5695),
    ]
    terms = []
    for i, (lon, lat) in enumerate(pts):
        x, y = proj.xy(lon, lat)
        terms.append(Terminal(f"t{i}", float(x), float(y), 100.0 * (i + 1), 10.0))
    hx, hy = proj.xy(-72.07, -45.57)
    tree = build_feeder_tree("F1", (float(hx), float(hy)), terms, g)
    assert tree.head == "head:F1"
    children = [b for _, b, _ in tree.edges]
    assert len(children) == len(set(children))  # each node has one parent
    assert len(tree.edges) == len(tree.xy) - 1  # a tree
    assert set(tree.kva) == {t.uid for t in terms}
    down = tree.downstream_kva()
    assert down[tree.head] == pytest.approx(1000.0)
    depth = tree.depth_km()
    assert max(depth.values()) > 0.0
    # the route cannot be shorter than the straight MST lower bound
    assert tree.length_km > 0.2


def test_feeder_tree_without_streets_and_single_terminal() -> None:
    terms = [Terminal("a", 1000.0, 0.0, 50.0), Terminal("b", 2000.0, 0.0, 50.0)]
    tree = build_feeder_tree("R", (0.0, 0.0), terms, None, TreeParams(knn=2))
    assert tree.length_km == pytest.approx(2.0)
    lone = build_feeder_tree("E", (0.0, 0.0), [], None)
    assert not lone.edges


def test_feeder_tree_joins_disconnected_streets() -> None:
    proj = LocalProjection(-72.07, -45.57)
    feats = [
        {
            "geometry": {
                "type": "LineString",
                "coordinates": [[-72.07, -45.57], [-72.069, -45.57]],
            },
            "properties": {"highway": "residential"},
        },
        {
            "geometry": {
                "type": "LineString",
                "coordinates": [[-72.06, -45.57], [-72.059, -45.57]],
            },
            "properties": {"highway": "residential"},
        },
    ]
    g = street_graph(feats, proj)
    assert nx.number_connected_components(g) == 2
    x, y = proj.xy(-72.059, -45.5701)
    hx, hy = proj.xy(-72.07, -45.5701)
    tree = build_feeder_tree(
        "D",
        (float(hx), float(hy)),
        [Terminal("far", float(x), float(y), 10.0)],
        g,
        TreeParams(knn=1),
    )
    assert "far" in tree.xy
    assert tree.length_km == pytest.approx(0.86, rel=0.1)


def test_conductor_sizing_rules() -> None:
    assert size_conductor(100.0, 23.0).name == "Cu13"
    assert size_conductor(20000.0, 23.0).name == CATALOGUE[-1].name
    assert CATALOGUE[0].r_ohm_km == pytest.approx(17.24 * 1.12 / 13.3)
    terms = [Terminal("a", 1000.0, 0.0, 400.0), Terminal("b", 9000.0, 0.0, 400.0)]
    tree = build_feeder_tree("R", (0.0, 0.0), terms, None, TreeParams(knn=2))
    segs = size_tree(tree, 23.0, 0.6, trunk=(500.0, "Al120", 5.0))
    by_child = {s.child: s for s in segs}
    assert by_child["a"].conductor.name == "Al120"  # 800 kVA within 5 km
    assert by_child["b"].conductor.name == "Cu13"  # beyond the trunk depth


def test_allocate_peak_splits_bt_and_at() -> None:
    kva = {"t1": 50.0, "t2": 50.0, "t3": 300.0}
    cust = {"t1": 30.0, "t2": 10.0, "t3": 1.0}
    out = allocate_peak(kva, cust, bt_peak_mw=4.1, at_peak_mw=1.0)
    assert sum(out.values()) == pytest.approx(5.1)
    assert out["t3"] > 1.0  # the dedicated (MV customer) transformer gets the AT peak
    flat = allocate_peak({"a": 10.0}, {"a": 5.0}, bt_peak_mw=0.0, at_peak_mw=2.0)
    assert flat["a"] == pytest.approx(2.0)


def _tiny_case(tmp_path: Path) -> Path:
    terms = [
        Terminal("1", 500.0, 0.0, 100.0, 10.0),
        Terminal("2", 1000.0, 0.0, 100.0, 10.0),
    ]
    tree = build_feeder_tree("F", (0.0, 0.0), terms, None, TreeParams(knn=2))
    segs = {"F": size_tree(tree, 23.0, 0.6)}
    plan = build_case(
        [tree],
        segs,
        {"1": 0.05, "2": 0.05},
        {"F": "SE"},
        CaseOptions(name="tiny", blocks={"peak": 1.0, "valley": 0.5}),
        backbone=[BackboneLine.from_conductor("SE", "UP", 1.0, CATALOGUE[0], 23.0)],
        slack="UP",
        generators=[{"name": "g", "bus": "SE", "pmax": 1.0, "gcost": 0.0}],
    )
    (tmp_path / "tiny.json").write_text(json.dumps(plan), encoding="utf-8")
    return tmp_path / "tiny.json"


def test_build_case_structure(tmp_path: Path) -> None:
    plan = json.loads(_tiny_case(tmp_path).read_text(encoding="utf-8"))
    s = plan["system"]
    names = [b["name"] for b in s["bus_array"]]
    assert names[0] == "UP" and "SE" in names and "tx1" in names
    refs = [b for b in s["bus_array"] if "reference_theta" in b]
    assert [b["name"] for b in refs] == ["UP"]
    assert any(ln["name"].startswith("bb_") for ln in s["line_array"])
    assert [d["lmax"][0] for d in s["demand_array"]] == [[0.05, 0.025], [0.05, 0.025]]
    assert [g["name"] for g in s["generator_array"]] == ["g"]
    assert [b["name"] for b in plan["simulation"]["block_array"]] == ["peak", "valley"]


def test_validate_reads_long_outputs(tmp_path: Path) -> None:
    _tiny_case(tmp_path)
    plan = json.loads((tmp_path / "tiny.json").read_text(encoding="utf-8"))
    res = tmp_path / "out"
    for sub in ("Demand", "Generator", "Line", "Bus"):
        (res / sub).mkdir(parents=True)

    def write(rel: str, rows: list[tuple[int, int, float]]) -> None:
        pd.DataFrame(
            [
                {"scenario": 1, "stage": 1, "block": b, "uid": u, "value": v}
                for b, u, v in rows
            ]
        ).to_csv(res / rel, index=False)

    write(
        "Demand/load_sol_s0_p0.csv",
        [(1, 1, 0.05), (1, 2, 0.05), (2, 1, 0.025), (2, 2, 0.025)],
    )
    write("Demand/fail_sol_s0_p0.csv", [(1, 1, 0.0)])
    write("Generator/generation_sol_s0_p0.csv", [(1, 1, 0.101), (2, 1, 0.0505)])
    write("Line/loss_sol_s0_p0.csv", [(1, 1, 0.001)])
    nlines = len(plan["system"]["line_array"])
    write("Line/lossac_sol_s0_p0.csv", [(1, u, 0.0005) for u in range(1, nlines + 1)])
    nbus = len(plan["system"]["bus_array"])
    write(
        "Bus/vac_sol_s0_p0.csv",
        [(b, u, 1.0 - 0.01 * u) for b in (1, 2) for u in range(1, nbus + 1)],
    )
    rep = validate(tmp_path, res)
    peak = rep["blocks"]["peak"]
    assert peak["served_mw"] == pytest.approx(0.1)
    assert peak["loss_ac_mw"] == pytest.approx(0.0005 * nlines)
    assert set(peak["loss_ac_mw_by_group"]) == {"backbone", "feeders"}
    assert peak["v_ac_max"] == pytest.approx(0.99)
    assert rep["blocks"]["valley"]["served_mw"] == pytest.approx(0.05)


def test_read_transformers_and_lv_aggregates(tmp_path: Path) -> None:
    tx = {
        "type": "FeatureCollection",
        "features": [
            {
                "properties": {
                    "Trafo_dx_id": 10.0,
                    "Poste_id": 1.0,
                    "Trafo_capacidad": 75,
                    "Alimentador_id": 826.0,
                    "Poste_Latitud": -45.57,
                    "Poste_Longitud": -72.06,
                    "EG_capacidad_instalada": 0.0,
                    "Tipo_Demanda": "Disponible",
                    "Descripcion": "EDELAYSEN",
                }
            },
            {
                "properties": {
                    "Trafo_dx_id": 11.0,
                    "Trafo_capacidad": 15,
                    "Alimentador_id": 826.0,
                    "Poste_Latitud": None,
                    "Poste_Longitud": None,
                    "Descripcion": "EDELAYSEN",
                }
            },
        ],
    }
    (tmp_path / "tx.geojson").write_text(json.dumps(tx), encoding="utf-8")
    (tmp_path / "agg.json").write_text(
        json.dumps([{"Trafo_dx_id": 10.0, "n_empalmes": 7, "sum_cap_empalme": 14}]),
        encoding="utf-8",
    )
    df = read_transformers(tmp_path / "tx.geojson", tmp_path / "agg.json")
    assert list(df["tx_id"]) == ["10"]
    assert df.attrs["dropped_no_xy"] == 1
    assert float(df["customers"].iloc[0]) == 7.0
    emp = {
        "type": "FeatureCollection",
        "features": [
            {
                "properties": {
                    "Trafo_dx_id": 10.0,
                    "Capacidad_empalme": c,
                    "Poste_Latitud": -45.57,
                    "Poste_Longitud": -72.06,
                    "Descripcion": "EDELAYSEN",
                }
            }
            for c in (2, 2, 5)
        ],
    }
    (tmp_path / "emp.geojson").write_text(json.dumps(emp), encoding="utf-8")
    agg = empalme_aggregates(tmp_path / "emp.geojson", df)
    row = agg.iloc[0]
    assert row["customers"] == 3.0
    assert row["cap_code_2"] == 2.0 and row["cap_code_5"] == 1.0
    assert row["lv_reach_m"] == pytest.approx(0.0, abs=1e-6)
