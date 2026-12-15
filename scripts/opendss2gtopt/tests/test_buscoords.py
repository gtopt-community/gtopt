# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""OpenDSS BusCoords -> gtopt bus lat / lon (map metadata)."""

from __future__ import annotations

import json
import math
from pathlib import Path

import pytest

from opendss2gtopt.buscoords import (
    apply_bus_positions,
    buscoords_files,
    check_crs,
    read_buscoords,
    to_lonlat,
    utm_to_lonlat,
)
from opendss2gtopt.main import main

DATA = Path(__file__).parent / "data"
TINY = DATA / "tiny_feeder.dss"

# Synthetic positions around Santiago (not a real feeder).
_ROWS = {
    "src": (-70.650, -33.440),
    "b1": (-70.640, -33.441),
    "b2": (-70.630, -33.442),
    "b3": (-70.625, -33.445),
    "b4": (-70.620, -33.442),
    "b5": (-70.610, -33.443),
    "c1": (-70.640, -33.450),
    "c2": (-70.639, -33.452),
    "c3": (-70.635, -33.455),
}


def _coords_file(path: Path, sep: str = ", ") -> Path:
    lines = ["! synthetic bus coordinates", ""]
    lines += [f"{b.upper()}{sep}{x}{sep}{y}" for b, (x, y) in _ROWS.items()]
    lines.append("// trailing comment line")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")
    return path


def _run(argv: list[str]) -> int:
    with pytest.raises(SystemExit) as exc:
        main(argv)
    return int(exc.value.code or 0)


def test_check_crs() -> None:
    assert check_crs("LonLat") == "lonlat"
    assert check_crs("utm:19s") == "utm:19s"
    with pytest.raises(ValueError, match="unknown --buscoords-crs"):
        check_crs("epsg:4326")


def test_read_buscoords_commas_and_blanks(tmp_path: Path) -> None:
    for sep in (", ", "  ", ","):
        coords = read_buscoords(_coords_file(tmp_path / "c.csv", sep))
        assert coords["b2"] == pytest.approx(_ROWS["b2"])
        assert len(coords) == len(_ROWS)


def test_node_suffix_is_stripped(tmp_path: Path) -> None:
    f = tmp_path / "n.csv"
    f.write_text("650.1.2.3, 1.0, 2.0\n", encoding="utf-8")
    assert read_buscoords(f) == {"650": (1.0, 2.0)}


def test_to_lonlat_variants() -> None:
    assert to_lonlat(-70.6, -33.4, "lonlat") == (-70.6, -33.4)
    assert to_lonlat(-33.4, -70.6, "latlon") == (-70.6, -33.4)
    assert to_lonlat(1.0, 2.0, "none") is None
    with pytest.raises(ValueError, match="not a WGS84 position"):
        to_lonlat(400.0, 250.0, "lonlat")  # an IEEE drawing-plane pair


def test_utm_inverse_known_points() -> None:
    # Central meridian of zone 19 on the equator (south hemisphere origin).
    lon, lat = utm_to_lonlat(500_000.0, 10_000_000.0, 19, True)
    assert lon == pytest.approx(-69.0, abs=1e-9)
    assert lat == pytest.approx(0.0, abs=1e-9)
    # Santiago (Plaza de Armas) ~ 346 000 E, 6 298 000 N, zone 19S.
    lon, lat = to_lonlat(346_000.0, 6_298_000.0, "utm:19S") or (0.0, 0.0)
    assert lat == pytest.approx(-33.44, abs=0.02)
    assert lon == pytest.approx(-70.65, abs=0.02)
    # 1 km east is ~1 km on the ground (UTM scale ~0.9999 here; the
    # spherical distance below is good to a few per mil).
    lon2, lat2 = to_lonlat(347_000.0, 6_298_000.0, "utm:19S") or (0.0, 0.0)
    dx = math.radians(lon2 - lon) * 6_371_008.8 * math.cos(math.radians(lat))
    dy = math.radians(lat2 - lat) * 6_371_008.8
    assert math.hypot(dx, dy) == pytest.approx(1000.0, rel=5e-3)


def test_buscoords_files(tmp_path: Path) -> None:
    f = _coords_file(tmp_path / "xy.csv")
    master = tmp_path / "m.dss"
    cmds = ["solve", "BusCoords xy.csv", 'busc "xy.csv"']
    assert buscoords_files(cmds, [master]) == [f, f]
    assert buscoords_files([f"Buscoords {f}"], []) == [f]
    with pytest.raises(FileNotFoundError, match="BusCoords file not found"):
        buscoords_files(["BusCoords missing.csv"], [master])


def test_apply_bus_positions_with_alias() -> None:
    planning = {"system": {"bus_array": [{"name": "src_src"}, {"name": "B1"}]}}
    n = apply_bus_positions(
        planning,
        {"src": (-70.65, -33.44)},
        "lonlat",
        aliases={"src_src": "src"},
    )
    assert n == 1
    assert planning["system"]["bus_array"][0]["lat"] == -33.44
    assert "lat" not in planning["system"]["bus_array"][1]
    assert apply_bus_positions(planning, {}, "none") == 0


def test_cli_places_buses(tmp_path: Path) -> None:
    coords = _coords_file(tmp_path / "xy.csv")
    base = [str(TINY), "--network-model", "lindistflow"]
    assert _run([*base, "-o", str(tmp_path / "plain")]) == 0
    assert (
        _run(
            [
                *base,
                "-o",
                str(tmp_path / "geo"),
                "--buscoords",
                str(coords),
                "--buscoords-crs",
                "lonlat",
            ]
        )
        == 0
    )
    plain = json.loads((tmp_path / "plain" / "tiny.json").read_text())
    geo = json.loads((tmp_path / "geo" / "tiny.json").read_text())
    buses = {b["name"]: b for b in geo["system"]["bus_array"]}
    assert buses["b5"]["lon"] == pytest.approx(-70.61)
    assert buses["src_src"]["lat"] == pytest.approx(-33.44)  # ideal source
    # Pure metadata: removing the positions gives the plain case back.
    for b in geo["system"]["bus_array"]:
        b.pop("lat", None)
        b.pop("lon", None)
    assert geo == plain


def test_cli_buscoords_errors(tmp_path: Path) -> None:
    # No BusCoords command in the script and no --buscoords file.
    assert (
        _run([str(TINY), "-o", str(tmp_path / "x"), "--buscoords-crs", "lonlat"]) == 1
    )
    bad = tmp_path / "bad.csv"
    bad.write_text("b1, 400, 250\n", encoding="utf-8")
    assert (
        _run(
            [
                str(TINY),
                "-o",
                str(tmp_path / "y"),
                "--buscoords",
                str(bad),
                "--buscoords-crs",
                "lonlat",
            ]
        )
        == 1
    )
    assert _run([str(TINY), "-o", str(tmp_path / "z"), "--buscoords-crs", "bogus"]) == 1
