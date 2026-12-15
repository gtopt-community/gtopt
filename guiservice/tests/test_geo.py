# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Map view: geometry, layout checks, tile config, GeoJSON / KMZ export.

No network access: tile layers are configuration only (URLs are never
fetched by the service), and the KMZ is built in memory.
"""

from __future__ import annotations

import io
import json
import math
import sys
import zipfile
from pathlib import Path
from typing import Any

import pytest

from guiservice import _geo as geo
from guiservice import _security as security
from guiservice.app import app

# Synthetic positions (not real assets): a 3-bus loop at 220 kV plus a
# small 12 kV radial feeder hanging off bus 3 through a transformer.
_SYSTEM: dict[str, Any] = {
    "bus_array": [
        {
            "uid": 1,
            "name": "n1",
            "voltage": 220,
            "lat": -33.40,
            "lon": -70.60,
            "reference_theta": 0,
        },
        {"uid": 2, "name": "n2", "voltage": 220, "lat": -33.50, "lon": -70.50},
        {"uid": 3, "name": "n3", "voltage": 220, "lat": -33.45, "lon": -70.40},
        {"uid": 4, "name": "f1", "voltage": 12, "lat": -33.451, "lon": -70.399},
        {"uid": 5, "name": "f2", "voltage": 12, "lat": -33.455, "lon": -70.395},
        {"uid": 6, "name": "f3", "voltage": 12, "lat": -33.458, "lon": -70.390},
        {"uid": 7, "name": "far", "voltage": 12},
    ],
    "line_array": [
        {"uid": 1, "name": "l12", "bus_a": 1, "bus_b": 2, "reactance": 5.0, "tmax_ab": 300},
        {"uid": 2, "name": "l23", "bus_a": "n2", "bus_b": "n3", "reactance": 5.0, "tmax_ab": 300},
        {
            "uid": 3,
            "name": "l13",
            "bus_a": 1,
            "bus_b": 3,
            "reactance": 5.0,
            "waypoints": [{"lat": -33.38, "lon": -70.50}],
        },
        {"uid": 4, "name": "t34", "bus_a": 3, "bus_b": 4, "reactance": 0.5},
        {"uid": 5, "name": "d45", "bus_a": 4, "bus_b": 5, "reactance": 0.3},
        {"uid": 6, "name": "d56", "bus_a": 5, "bus_b": 6, "reactance": 0.3},
        {"uid": 7, "name": "d64", "bus_a": 6, "bus_b": 4, "reactance": 0.3},
        {"uid": 8, "name": "sw", "bus_a": 4, "bus_b": 6, "reactance": 0.3, "switchable": True},
        {"uid": 9, "name": "off", "bus_a": 2, "bus_b": 7, "reactance": 1, "active": 0},
    ],
    "generator_array": [
        {"uid": 1, "name": "hydro_a", "bus": 1, "pmax": 100},
        {"uid": 2, "name": "pv_b", "bus": "n2", "pmax": 50, "lat": -33.49, "lon": -70.49},
        {"uid": 3, "name": "lost", "bus": 99},
    ],
    "demand_array": [{"uid": 1, "name": "d1", "bus": 5, "lmax": [[1.0, 2.0]]}],
    "battery_array": [{"uid": 1, "name": "bess", "bus": 3, "emax": 10}],
    "junction_array": [{"uid": 1, "name": "j1", "lat": -33.3, "lon": -70.3}],
    "reservoir_array": [{"uid": 1, "name": "r1", "junction": "j1"}],
    "turbine_array": [{"uid": 1, "name": "t1", "generator": "hydro_a"}],
}


def _system() -> dict[str, Any]:
    return json.loads(json.dumps(_SYSTEM))


# ---------------------------------------------------------------------------
# Geometry helpers
# ---------------------------------------------------------------------------


def test_valid_position() -> None:
    assert geo.valid_position(-33.4, -70.6)
    assert geo.valid_position(0, 0)
    assert not geo.valid_position(91, 0)
    assert not geo.valid_position(0, -181)
    assert not geo.valid_position(None, 1.0)
    assert not geo.valid_position(True, 1.0)
    assert not geo.valid_position("1", 1.0)
    assert not geo.valid_position(math.nan, 1.0)


def test_haversine_and_path_length() -> None:
    # One degree of latitude ~ 111.2 km.
    assert geo.haversine_m(0, 0, 1, 0) == pytest.approx(111_195, rel=1e-3)
    assert geo.path_length_km([(0, 0), (1, 0), (1, 1)]) == pytest.approx(222.37, rel=1e-3)
    assert geo.path_length_km([(0, 0)]) == 0.0


def test_voltage_colour_and_technology() -> None:
    assert geo.voltage_colour(500) == "#b54eb2"
    assert geo.voltage_colour(None) == "#7a7a85"
    assert geo.voltage_colour(12) == "#6e97b8"
    assert geo.technology({"name": "PV_Atacama"})[0] == "solar"
    assert geo.technology({"type": "hydro"})[0] == "hydro"
    assert geo.technology({"name": "x"}) == ("other", geo.KIND_COLOURS["generator"])


# ---------------------------------------------------------------------------
# Layout checks
# ---------------------------------------------------------------------------


def test_layout_checks_islands_loops_feeders() -> None:
    checks = geo.layout_checks(_system())
    s = checks["summary"]
    assert s["buses"] == 7 and s["placed_buses"] == 6
    assert [u["name"] for u in checks["unplaced"]] == ["far"]
    # "far" only hangs on an inactive line: a second island.
    assert s["islands"] == 2
    assert checks["islands"][0]["reference"] is True
    assert checks["islands"][1]["names"] == ["far"]
    # The 12 kV triangle d45-d56-d64 is a loop; the switchable tie is not.
    assert s["radial_loops"] == 1
    assert sorted(checks["radial_loops"][0]["lines"]) == ["d45", "d56", "d64"]
    # Feeders: {f1, f2, f3} and the isolated {far}.
    heads = {f["head"]: f["buses"] for f in checks["feeders"]}
    assert heads["f1"] == 3


def test_layout_checks_dist_threshold_and_radial_flags() -> None:
    sys_ = _system()
    assert geo.layout_checks(sys_, dist_kv_max=5.0)["summary"]["radial_loops"] == 0
    for bus in sys_["bus_array"]:
        if bus["voltage"] == 12:
            bus["ldf_radial"] = False
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == 0
    sys_ = _system()
    for bus in sys_["bus_array"]:
        bus["network_model"] = "lindistflow" if bus["voltage"] == 220 else "dc"
    checks = geo.layout_checks(sys_)
    # The 220 kV loop counts now; the 12 kV one is DC and is ignored.
    assert [sorted(ly["lines"]) for ly in checks["radial_loops"]] == [["l12", "l13", "l23"]]


def test_layout_checks_out_of_service_and_transformers() -> None:
    sys_ = _system()
    sys_["line_array"][5]["in_service"] = False  # d56
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == 0
    sys_ = _system()
    sys_["line_array"][5]["in_service"] = [0]
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == 0
    sys_ = _system()
    sys_["line_array"][5]["type"] = "transformer"
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == 0
    sys_ = _system()
    sys_["line_array"][5]["tap_ratio"] = 1.0
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == 0


@pytest.mark.parametrize("flag", [False, 0, [False], [0]])
def test_layout_checks_inactive_line_bool_or_int(flag: Any) -> None:
    """``active: false`` (gtopt accepts booleans) is out of service."""
    sys_ = _system()
    sys_["line_array"][5]["active"] = flag
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == 0
    sys_ = _system()
    sys_["line_array"][5]["active"] = True
    baseline = geo.layout_checks(_system())["summary"]["radial_loops"]
    assert baseline > 0
    assert geo.layout_checks(sys_)["summary"]["radial_loops"] == baseline


def test_layout_checks_invalid_coordinates() -> None:
    sys_ = _system()
    sys_["bus_array"][1]["lat"] = 123.0
    sys_["line_array"][2]["waypoints"] = [{"lat": 1.0}, "x"]
    inv = geo.layout_checks(sys_)["invalid"]
    assert {"kind": "bus", "name": "n2", "uid": 2, "lat": 123.0, "lon": -70.5} in inv
    assert [i["waypoint"] for i in inv if i["kind"] == "line"] == [0, 1]


def test_length_outlier() -> None:
    # Five 220 kV lines with ~0.5 ohm/km; one whose ends are 10x too far.
    buses = [
        {"uid": i, "name": f"b{i}", "voltage": 220, "lat": 0.0, "lon": i * 0.1} for i in range(7)
    ]
    lines = [
        {"uid": i, "name": f"l{i}", "bus_a": i, "bus_b": i + 1, "reactance": 0.5 * 11.12}
        for i in range(5)
    ]
    buses[6]["lon"] = 5.0 + 0.1
    lines.append({"uid": 5, "name": "bad", "bus_a": 5, "bus_b": 6, "reactance": 0.5 * 11.12})
    # zero / missing reactance, same-position ends and transformers are skipped
    lines.append({"uid": 6, "name": "nox", "bus_a": 0, "bus_b": 2})
    lines.append({"uid": 7, "name": "zero", "bus_a": 0, "bus_b": 0, "reactance": 1.0})
    checks = geo.layout_checks({"bus_array": buses, "line_array": lines})
    assert [o["name"] for o in checks["length_outliers"]] == ["bad"]
    assert checks["length_outliers"][0]["factor"] < 1 / 25
    # Too few lines in a voltage class: no verdict.
    few = geo.layout_checks({"bus_array": buses, "line_array": lines[4:6]})
    assert not few["length_outliers"]


def test_layout_checks_ignores_bad_rows() -> None:
    checks = geo.layout_checks({"bus_array": ["x", {"uid": 1, "name": "a"}], "line_array": [3]})
    assert checks["summary"]["buses"] == 1


# ---------------------------------------------------------------------------
# GeoJSON
# ---------------------------------------------------------------------------


def _by(collection: dict[str, Any], kind: str) -> dict[str, dict[str, Any]]:
    return {
        f["properties"]["name"]: f
        for f in collection["features"]
        if f["properties"]["kind"] == kind
    }


def test_case_geojson_positions_and_fallbacks() -> None:
    col = geo.case_geojson(_system())
    assert col["type"] == "FeatureCollection"
    buses = _by(col, "bus")
    assert set(buses) == {"n1", "n2", "n3", "f1", "f2", "f3"}
    # RFC 7946 order: [lon, lat]
    assert buses["n1"]["geometry"]["coordinates"] == [-70.6, -33.4]
    assert buses["n1"]["properties"]["reference"] is True
    gens = _by(col, "generator")
    assert gens["hydro_a"]["properties"]["at_connection"] is True
    assert gens["hydro_a"]["geometry"]["coordinates"] == [-70.6, -33.4]
    assert gens["hydro_a"]["properties"]["technology"] == "hydro"
    assert gens["pv_b"]["properties"]["at_connection"] is False
    assert "lost" not in gens
    # turbine -> its generator's position, reservoir -> its junction's
    assert _by(col, "turbine")["t1"]["geometry"]["coordinates"] == [-70.6, -33.4]
    assert _by(col, "reservoir")["r1"]["geometry"]["coordinates"] == [-70.3, -33.3]
    assert _by(col, "demand")["d1"]["properties"]["bus"] == 5.0
    unplaced = {(u["kind"], u["name"]) for u in col["checks"]["unplaced"]}
    assert ("generator", "lost") in unplaced and ("bus", "far") in unplaced
    assert col["checks"]["summary"]["unplaced"] == len(col["checks"]["unplaced"])
    assert "bus_island" not in col["checks"]


def test_case_geojson_lines() -> None:
    col = geo.case_geojson(_system())
    lines = _by(col, "line")
    assert lines["l13"]["geometry"]["coordinates"] == [
        [-70.6, -33.4],
        [-70.5, -33.38],
        [-70.4, -33.45],
    ]
    assert lines["l12"]["properties"]["rating"] == 300
    assert lines["l12"]["properties"]["colour"] == geo.voltage_colour(220)
    assert lines["d45"]["properties"]["radial_loop"] is True
    assert lines["sw"]["properties"]["switchable"] is True
    assert "off" not in lines  # bus "far" has no position
    trafo = _by(col, "transformer")["t34"]["properties"]
    assert trafo["colour"] == geo.KIND_COLOURS["transformer"]
    assert trafo["km"] > 0


def test_case_geojson_empty() -> None:
    col = geo.case_geojson({})
    assert not col["features"] and col["checks"]["summary"]["buses"] == 0


# ---------------------------------------------------------------------------
# KMZ
# ---------------------------------------------------------------------------


def test_to_kmz_folders_and_styles() -> None:
    pytest.importorskip("simplekml")
    body = geo.to_kmz(geo.case_geojson(_system()), name="demo")
    with zipfile.ZipFile(io.BytesIO(body)) as zf:
        assert zf.namelist() == ["doc.kml"]
        kml = zf.read("doc.kml").decode("utf-8")
    for folder in ("Buses", "Lines", "Transformers", "Generators", "Demands", "Storage", "Hydro"):
        assert f"<name>{folder}</name>" in kml
    assert "<name>hydro</name>" in kml  # technology sub-folder
    assert "<name>l13</name>" in kml
    # #c73030 (220 kV) as KML aabbggrr
    assert "ff3030c7" in kml
    assert "-70.6,-33.4" in kml


def test_kml_colour() -> None:
    assert geo._kml_colour("#112233") == "ff332211"  # pylint: disable=protected-access


# ---------------------------------------------------------------------------
# Tile layers + CSP
# ---------------------------------------------------------------------------


def test_tile_layers_default_and_presets() -> None:
    layers = geo.tile_layers({})
    assert [ly["id"] for ly in layers] == ["osm", "s2cloudless_2016", "none"]
    for layer in layers[:-1]:
        assert layer["url"].startswith("https://") and layer["attribution"]
    assert "CC BY 4.0" in layers[1]["licence"]
    picked = geo.tile_layers({"GTOPT_GUI_TILE_LAYERS": "esri_imagery, bogus ,opentopomap"})
    assert [ly["id"] for ly in picked] == ["esri_imagery", "opentopomap", "none"]
    assert geo.tile_layers({"GTOPT_GUI_TILES": "off"}) == [geo._NONE_LAYER]  # pylint: disable=protected-access


def test_tile_layers_custom_file(tmp_path: Path) -> None:
    f = tmp_path / "tiles.json"
    f.write_text(
        json.dumps(
            [
                {"name": "Own", "url": "https://tiles.example.org/{z}/{x}/{y}.png", "max_zoom": 12},
                {"name": "no url"},
                {"name": "ftp", "url": "ftp://x/{z}"},
                "junk",
            ]
        ),
        encoding="utf-8",
    )
    single = tmp_path / "one.json"
    single.write_text(json.dumps({"id": "x", "name": "One", "url": "http://h:8080/{z}/{x}/{y}"}))
    layers = geo.tile_layers({"GTOPT_GUI_TILE_LAYERS": f"{f},{single},{tmp_path / 'missing.json'}"})
    assert [(ly["id"], ly["max_zoom"]) for ly in layers] == [
        ("tiles_0", 12),
        ("x", 19),
        ("none", 22),
    ]
    assert geo.tile_origins(layers) == ["https://tiles.example.org", "http://h:8080"]


def test_tile_origins_dedup() -> None:
    layers = geo.tile_layers({"GTOPT_GUI_TILE_LAYERS": "s2cloudless_2016,s2cloudless_latest,osm"})
    assert geo.tile_origins(layers) == [
        "https://tiles.maps.eox.at",
        "https://tile.openstreetmap.org",
    ]


def test_content_security_policy() -> None:
    base = security.content_security_policy()
    assert "img-src 'self' data: blob:;" in base
    assert base == security.CONTENT_SECURITY_POLICY
    wide = security.content_security_policy(["https://a.example"])
    assert "img-src 'self' data: blob: https://a.example;" in wide
    assert "script-src 'self' 'unsafe-inline';" in wide


# ---------------------------------------------------------------------------
# Endpoints
# ---------------------------------------------------------------------------


@pytest.fixture(name="client")
def fixture_client():
    app.config["TESTING"] = True
    with app.test_client() as c:
        c.environ_base["HTTP_X_GTOPT_GUI"] = "1"
        yield c


def _gui_case() -> dict[str, Any]:
    s = _system()
    return {
        "case_name": "demo case/../x",
        "options": {},
        "simulation": {},
        "system": {
            "bus": s["bus_array"],
            "line": s["line_array"],
            "generator": s["generator_array"],
            "demand": s["demand_array"],
        },
    }


def test_map_config(client, monkeypatch) -> None:
    monkeypatch.delenv("GTOPT_GUI_TILE_LAYERS", raising=False)
    monkeypatch.delenv("GTOPT_GUI_TILES", raising=False)
    body = client.get("/api/map/config").get_json()
    assert [ly["id"] for ly in body["layers"]] == ["osm", "s2cloudless_2016", "none"]
    assert body["dist_kv_max"] == geo.DIST_KV_MAX


def test_catalog_endpoint(client) -> None:
    body = client.get("/api/catalog").get_json()
    assert any("bus" in g["elements"] for g in body["groups"])
    assert body["options"][0]["key"] == ""


def test_map_geojson_endpoint(client) -> None:
    resp = client.post("/api/map/geojson", json=_gui_case())
    assert resp.status_code == 200
    body = resp.get_json()
    assert body["checks"]["summary"]["placed_buses"] == 6
    assert body["checks"]["summary"]["radial_loops"] == 1
    resp = client.post("/api/map/geojson?dist_kv_max=5", json=_gui_case())
    assert resp.get_json()["checks"]["summary"]["radial_loops"] == 0
    for bad in ("abc", "-1", "nan"):
        resp = client.post(f"/api/map/geojson?dist_kv_max={bad}", json=_gui_case())
        assert resp.get_json()["checks"]["summary"]["radial_loops"] == 1
    assert client.post("/api/map/geojson", data="x").status_code == 400


def test_map_export_geojson(client) -> None:
    resp = client.post("/api/map/export/geojson", json=_gui_case())
    assert resp.status_code == 200
    assert resp.mimetype == "application/geo+json"
    assert "demo_case_.._x.geojson" in resp.headers["Content-Disposition"]
    assert json.loads(resp.data)["type"] == "FeatureCollection"
    assert client.post("/api/map/export/geojson", json=[1]).status_code == 400


def test_map_export_kmz(client, monkeypatch) -> None:
    pytest.importorskip("simplekml")
    resp = client.post("/api/map/export/kmz", json=_gui_case())
    assert resp.status_code == 200
    assert resp.mimetype == "application/vnd.google-earth.kmz"
    with zipfile.ZipFile(io.BytesIO(resp.data)) as kmz:
        assert kmz.namelist() == ["doc.kml"]
    empty = {"case_name": "e", "system": {"bus": [{"uid": 1, "name": "b"}]}}
    assert client.post("/api/map/export/kmz", json=empty).status_code == 400
    assert client.post("/api/map/export/kmz", data="x").status_code == 400
    monkeypatch.setitem(sys.modules, "simplekml", None)
    resp = client.post("/api/map/export/kmz", json=_gui_case())
    assert resp.status_code == 503
    assert "simplekml" in resp.get_json()["error"]


def _tower_system() -> dict:
    sys_ = _system()
    sys_["line_array"][2]["waypoints"] = [
        {"lat": -33.38, "lon": -70.50},
        {
            "lat": -33.39,
            "lon": -70.48,
            "kind": "tower",
            "name": "T-7",
            "elevation": 640.0,
            "structure_type": "22AD+3",
            "attachment": 21.5,
            "structure_height": 38.0,
            "future_field": "kept",
        },
        {"lat": 95.0, "lon": 0.0, "kind": "tower", "name": "bad"},
        {"lat": -33.40, "lon": -70.46, "kind": "Tower"},
        {"lat": -33.41, "lon": -70.44, "kind": "point", "name": "bend"},
    ]
    return sys_


def test_route_polyline_follows_valid_vertices() -> None:
    gj = geo.case_geojson(_tower_system())
    line = next(f for f in gj["features"] if f["properties"].get("name") == "l13")
    coords = line["geometry"]["coordinates"]
    # bus_a, 4 valid vertices (the invalid one is skipped), bus_b
    assert len(coords) == 6
    assert coords[1] == [-70.5, -33.38]
    assert coords[4] == [-70.44, -33.41]


def test_route_towers_become_point_features() -> None:
    gj = geo.case_geojson(_tower_system())
    towers = [f for f in gj["features"] if f["properties"]["kind"] == "tower"]
    # plain points (absent / "point" kind) and invalid vertices give no tower
    assert [t["properties"]["waypoint"] for t in towers] == [1, 3]
    assert [t["properties"]["seq"] for t in towers] == [1, 2]
    t7 = towers[0]
    assert t7["geometry"] == {"type": "Point", "coordinates": [-70.48, -33.39]}
    props = t7["properties"]
    assert props["line"] == "l13" and props["line_uid"] == 3
    assert props["name"] == "T-7"
    assert props["elevation"] == 640.0
    assert props["structure_type"] == "22AD+3"
    assert props["attachment"] == 21.5
    assert props["structure_height"] == 38.0
    # 2-D coordinates only; elevation is a property, never an altitude
    assert len(t7["geometry"]["coordinates"]) == 2
    # unknown attributes pass through unchanged (field-name agnostic)
    assert props["future_field"] == "kept"
    assert "lat" not in props and "lon" not in props
    line = next(f for f in gj["features"] if f["properties"].get("name") == "l13")
    assert props["colour"] == line["properties"]["colour"]
    # the invalid tower is a layout issue with its route index
    inv = gj["checks"]["invalid"]
    assert {"kind": "line", "name": "l13", "uid": 3, "waypoint": 2} in inv


def test_is_tower() -> None:
    assert geo.is_tower({"kind": "tower"})
    assert geo.is_tower({"kind": " TOWER "})
    assert not geo.is_tower({"kind": "point"})
    assert not geo.is_tower({})
    assert not geo.is_tower({"kind": 1})


def test_waypoints_not_a_list_are_ignored() -> None:
    sys_ = _system()
    sys_["line_array"][2]["waypoints"] = "not a list"
    gj = geo.case_geojson(sys_)
    line = next(f for f in gj["features"] if f["properties"].get("name") == "l13")
    assert len(line["geometry"]["coordinates"]) == 2
    assert not [f for f in gj["features"] if f["properties"]["kind"] == "tower"]


def test_kmz_has_tower_folder() -> None:
    pytest.importorskip("simplekml")
    data = geo.to_kmz(geo.case_geojson(_tower_system()))
    with zipfile.ZipFile(io.BytesIO(data)) as zf:
        kml = zf.read("doc.kml").decode()
    assert "<name>Towers</name>" in kml
    assert "<name>T-7</name>" in kml
    assert "22AD+3" in kml
