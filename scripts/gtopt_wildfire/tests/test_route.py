# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Routes from towers CSV and planning JSON."""

import json
from pathlib import Path

import pytest

from gtopt_wildfire import _route as rt


def test_span_points_and_length() -> None:
    s = rt.SpanGeom("L", 1, -33.0, -71.0, -33.0, -71.01)
    assert s.length_m == pytest.approx(932.6, rel=1e-3)
    pts = s.points(100.0)
    assert len(pts) == 11
    assert pts[0] == (-33.0, -71.0)
    assert pts[-1] == pytest.approx((-33.0, -71.01))
    assert s.mid == pytest.approx((-33.0, -71.005))
    # exact multiple of the step: no extra point
    assert len(rt.SpanGeom("L", 1, 0.0, 0.0, 0.0, 0.0).points(50.0)) == 2


def test_spans_from_vertices_merges_duplicates() -> None:
    spans = rt.spans_from_vertices(
        "L", [(-33.0, -71.0), (-33.0, -71.0), (-33.0, -71.01), (-33.01, -71.01)]
    )
    assert [s.span for s in spans] == [1, 2]
    assert rt.spans_from_vertices("L", []) == []


def test_spans_from_towers(tmp_path: Path) -> None:
    p = tmp_path / "t.csv"
    p.write_text(
        "line,tower_seq,lat,lon\nA,0,-33,-71\nA,1,-33,-71.01\nB,0,-32,-71\n"
        "B,1,-32,-71.001\nB,2,-32,-71.002\n",
        encoding="utf-8",
    )
    spans = rt.spans_from_towers(p)
    assert [(s.line, s.span) for s in spans] == [("A", 1), ("B", 1), ("B", 2)]


def _planning() -> dict:
    return {
        "system": {
            "bus_array": [
                {"uid": 1, "name": "b1", "lat": -33.0, "lon": -71.0},
                {"uid": 2, "name": "b2", "lat": -33.0, "lon": -71.02},
                {"uid": 3, "name": "b3"},
            ],
            "line_array": [
                {
                    "uid": 10,
                    "name": "l12",
                    "bus_a": "b1",
                    "bus_b": 2,
                    "waypoints": [
                        {"lat": -33.005, "lon": -71.01, "kind": "tower"},
                        {"lat": None, "lon": -71.0},
                    ],
                },
                {"uid": 11, "name": "l12s", "bus_a": 1, "bus_b": 2},
                {"uid": 12, "name": "l13", "bus_a": 1, "bus_b": 3},
                {
                    "uid": 13,
                    "bus_a": 3,
                    "bus_b": 3,
                    "waypoints": [
                        {"lat": -33.1, "lon": -71.1},
                        {"lat": -33.2, "lon": -71.1},
                    ],
                },
            ],
        }
    }


def test_spans_from_planning_routes() -> None:
    spans, items = rt.spans_from_planning(_planning())
    by = {}
    for s in spans:
        by.setdefault(s.line, []).append(s)
    assert len(by["l12"]) == 2  # bus, waypoint, bus
    assert len(by["l12s"]) == 1  # straight segment
    assert len(by["13"]) == 1  # waypoints only, no bus positions
    assert items["l13"]["skipped"] is True
    assert "l13" not in by


def test_spans_from_planning_filter(tmp_path: Path) -> None:
    p = tmp_path / "p.json"
    p.write_text(json.dumps(_planning()["system"]), encoding="utf-8")
    spans, items = rt.spans_from_planning(rt.load_planning(p), ["11", "l12"])
    assert {s.line for s in spans} == {"l12", "l12s"}
    assert set(items) == {"l12", "l12s"}
