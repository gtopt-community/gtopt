# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for gtopt_shared.geo_route (tower CSV, spans, exports)."""

from __future__ import annotations

import csv
import json
import math
from pathlib import Path

import pytest

from gtopt_shared import geo_route


def _write(path: Path, header: list[str], rows: list[list[str]]) -> Path:
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(header)
        writer.writerows(rows)
    return path


def test_read_tower_csv_by_line_in_seq_order(tmp_path: Path) -> None:
    path = _write(
        tmp_path / "towers.csv",
        [
            "line",
            "seq",
            "name",
            "lat",
            "lon",
            "elevation",
            "structure_type",
            "attachment",
            "structure_height",
        ],
        [
            ["L1", "2", "T-2", "-33.1", "-70.2", "", "22AD+3", "21.5", "38"],
            ["L1", "1", "T-1", "-33.0", "-70.1", "640", "", "", ""],
            ["L2", "1", "A", "-34.0", "-71.0", "", "", "", ""],
        ],
    )
    routes = geo_route.read_tower_csv(path)
    assert list(routes) == ["L1", "L2"]
    assert routes["L1"] == [
        {
            "lat": -33.0,
            "lon": -70.1,
            "kind": "tower",
            "name": "T-1",
            "elevation": 640.0,
        },
        {
            "lat": -33.1,
            "lon": -70.2,
            "kind": "tower",
            "name": "T-2",
            "structure_type": "22AD+3",
            "attachment": 21.5,
            "structure_height": 38.0,
        },
    ]
    assert routes["L2"][0]["name"] == "A"


def test_minimal_columns_keep_row_order(tmp_path: Path) -> None:
    path = _write(tmp_path / "t.csv", ["lat", "lon"], [["-1", "2"], ["-3", "4"]])
    assert geo_route.read_tower_csv(path) == {
        "": [
            {"lat": -1.0, "lon": 2.0, "kind": "tower"},
            {"lat": -3.0, "lon": 4.0, "kind": "tower"},
        ]
    }


def test_bom_header_is_accepted(tmp_path: Path) -> None:
    path = tmp_path / "bom.csv"
    path.write_text("﻿lat,lon\n-1,2\n", encoding="utf-8")
    assert geo_route.read_tower_csv(path)[""][0]["lat"] == -1.0


def test_missing_columns(tmp_path: Path) -> None:
    path = _write(tmp_path / "t.csv", ["name", "lat"], [["x", "1"]])
    with pytest.raises(ValueError, match="missing column"):
        geo_route.read_tower_csv(path)


@pytest.mark.parametrize(
    ("row", "message"),
    [
        ({"lat": "x", "lon": "1"}, "lat = 'x' is not a number"),
        ({"lat": "", "lon": "1"}, "lat = '' is not a number"),
        ({"lat": "nan", "lon": "1"}, "not finite"),
        ({"lat": "95", "lon": "1"}, "invalid WGS84"),
        ({"lat": "1", "lon": "181"}, "invalid WGS84"),
        (
            {"lat": "1", "lon": "1", "attachment": "-2"},
            "attachment = -2.0 must be >= 0",
        ),
        ({"lat": "1", "lon": "1", "structure_height": "-1"}, "structure_height = -1.0"),
        ({"lat": "1", "lon": "1", "elevation": "high"}, "elevation = 'high'"),
    ],
)
def test_tower_vertex_errors(row: dict[str, str], message: str) -> None:
    with pytest.raises(ValueError, match=message):
        geo_route.tower_vertex(row, 7)


def test_bad_seq() -> None:
    with pytest.raises(ValueError, match="row 2: seq"):
        geo_route.waypoints_from_rows([{"lat": "1", "lon": "1", "seq": "first"}])


_ROUTE = [
    {"lat": -34.0, "lon": -71.0, "kind": "tower", "name": "T-1"},
    {"lat": -34.05, "lon": -71.3},  # plain bend: not a tower
    {"lat": -34.1, "lon": -71.0, "kind": "Tower", "name": "T-2"},
    {"lat": 95.0, "lon": 0.0, "kind": "tower"},  # invalid: skipped
    {"lat": -34.2, "lon": -70.9, "kind": "tower"},
]


def test_span_segments_follow_dlr_numbering() -> None:
    spans = geo_route.span_segments(_ROUTE)
    assert [s.seq for s in spans] == [1, 2]
    s1 = spans[0]
    assert (s1.start_name, s1.end_name) == ("T-1", "T-2")
    assert s1.length_m == pytest.approx(11_119.5, rel=1e-3)  # 0.1 deg lat
    assert s1.midpoint == pytest.approx((-34.05, -71.0))
    assert s1.azimuth == pytest.approx(0.0, abs=1e-9)  # due south: axis 0
    assert s1.chainage_km == pytest.approx(s1.length_m / 2000)
    assert spans[1].chainage_km == pytest.approx(
        (s1.length_m + spans[1].length_m / 2) / 1000
    )
    assert 0.0 <= spans[1].azimuth < 180.0
    assert not geo_route.span_segments([_ROUTE[0]])


def test_line_path_and_path_segments() -> None:
    path = geo_route.line_path((-33.9, -71.0), _ROUTE, (-34.3, -70.8))
    assert path[0] == (-33.9, -71.0) and path[-1] == (-34.3, -70.8)
    assert len(path) == 6  # 2 buses + 4 valid waypoints
    assert geo_route.line_path(None, [], None) == []
    segs = geo_route.path_segments(path)
    assert len(segs) == 5
    assert sum(s.length_m for s in segs) == pytest.approx(
        sum(geo_route.haversine_m(a, b) for a, b in zip(path, path[1:]))
    )


def test_exports_are_lon_first_2d() -> None:
    path = [(-33.0, -70.5), (-33.5, -71.25)]
    assert geo_route.to_wkt(path) == "LINESTRING (-70.5 -33.0, -71.25 -33.5)"
    assert geo_route.to_wkt(path[:1]) == "LINESTRING EMPTY"
    geom = geo_route.geojson_geometry(path)
    assert geom == {
        "type": "LineString",
        "coordinates": [[-70.5, -33.0], [-71.25, -33.5]],
    }
    assert json.loads(geo_route.pandapower_geo(path)) == geom
    assert geo_route.SRID == 4326 and geo_route.CRS_URN.endswith("4326")


def test_valid_and_is_tower_edge_cases() -> None:
    assert not geo_route.span_segments(
        [{"lat": True, "lon": 1.0, "kind": "tower"}, "x", {"lat": "1", "lon": 2}]
    )
    assert geo_route.is_tower({"kind": " TOWER "})
    assert not geo_route.is_tower({"kind": 3})
    assert geo_route.bearing_deg((0.0, 0.0), (0.0, 1.0)) == pytest.approx(90.0)
    assert math.isclose(geo_route.haversine_m((0.0, 0.0), (0.0, 0.0)), 0.0)
