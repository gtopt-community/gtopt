# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Live danger sources (mocked network) and the source priority."""

import json
import math
from datetime import date, datetime, timedelta, timezone
from pathlib import Path

import numpy as np
import pytest
from rasterio.transform import from_origin

from gtopt_wildfire import _danger as dg
from gtopt_wildfire._live import LiveCache
from gtopt_wildfire._route import SpanGeom
from gtopt_wildfire.tests import _fixtures as fx

SPANS = [
    SpanGeom("A", 1, -32.95, -71.30, -32.95, -71.31),
    SpanGeom("A", 2, -32.95, -71.31, -32.96, -71.32),
    SpanGeom("B", 1, -38.00, -72.00, -38.00, -72.01),
]
STATIONS = [
    ("Quillota", -32.91, -71.27, 31.0, 25.0, 35.0),
    ("Valpo", -33.02, -71.63, 20.0, 70.0, 10.0),
]


def _cache(tmp_path: Path, net: fx.FakeNet, offline: bool = False) -> LiveCache:
    return LiveCache(tmp_path, "s", get=net, pause=0.0, offline=offline)


def test_parse_dmc_page() -> None:
    gen, st = dg.parse_dmc_page(fx.dmc_page(STATIONS))
    assert gen == datetime(2026, 12, 4, 18, 3)
    assert [s.name for s in st] == ["Quillota", "Valpo"]
    assert st[0].exceed() == 3 and st[1].exceed() == 0
    assert st[0].exceed(t=40.0) == 2


def test_parse_dmc_page_errors() -> None:
    with pytest.raises(dg.DangerSourceError, match="humedad|rhmin"):
        dg.parse_dmc_page(fx.dmc_page(STATIONS, layers=("temperaturaMaxima",)))
    with pytest.raises(dg.DangerSourceError, match="bad capa"):
        dg.parse_dmc_page("var capa = {broken")
    gen, st = dg.parse_dmc_page(fx.dmc_page(STATIONS, generated=None))
    assert gen is None and len(st) == 2
    bad = fx.dmc_page([("X", -33.0, -71.0, "n/a", 20.0, 40.0)])  # type: ignore[list-item]
    assert math.isnan(dg.parse_dmc_page(bad)[1][0].tmax)


@pytest.mark.parametrize(
    ("hour", "want"),
    [
        (21, datetime(2026, 12, 4, 20)),
        (9, datetime(2026, 12, 4, 8)),
        (3, datetime(2026, 12, 3, 20)),
    ],
)
def test_dmc_issue(hour: int, want: datetime) -> None:
    assert dg.dmc_issue(datetime(2026, 12, 4, hour, 30)) == want


def test_nearest_station() -> None:
    _, st = dg.parse_dmc_page(fx.dmc_page(STATIONS))
    near = dg.nearest_station(-32.95, -71.30, st, 40.0)
    assert near is not None and near.name == "Quillota"
    assert dg.nearest_station(-38.0, -72.0, st, 40.0) is None
    assert dg.nearest_station(-38.0, -72.0, [], 40.0) is None


def test_dmc_danger(tmp_path: Path) -> None:
    page = fx.dmc_page(STATIONS).encode()
    net = fx.FakeNet({"mapaRiesgoIncendios": lambda u: page})
    s = dg.dmc_danger(SPANS, _cache(tmp_path, net), now_local=datetime(2026, 12, 4, 21))
    assert s.days == [date(2026, 12, 4), date(2026, 12, 5)]
    assert s.values["A", 1] == [3.0, 3.0]
    assert all(math.isnan(v) for v in s.values["B", 1])
    assert len(s.provenance) == 2 and "page 2026-12-04" in s.provenance[0].issue
    assert s.kind == dg.KIND_DMC


def test_dmc_danger_without_generated_time(tmp_path: Path) -> None:
    page = fx.dmc_page(STATIONS, generated=None).encode()
    net = fx.FakeNet({"mapaRiesgoIncendios": lambda u: page})
    s = dg.dmc_danger(
        SPANS[:1], _cache(tmp_path, net), now_local=datetime(2026, 12, 4, 9)
    )
    assert s.days[0] == date(2026, 12, 4)
    assert s.provenance[0].issue == "2026-12-04T08"


def test_gwis_url() -> None:
    u = dg.gwis_url((-34.0, -72.0, -32.0, -70.0), date(2026, 12, 8))
    assert "FORMAT=image/tiff" in u and "TIME=2026-12-08" in u
    assert "BBOX=-34.0000,-72.0000,-32.0000,-70.0000" in u
    assert "WIDTH=40" in u and "STYLES=&" in u


def test_sample_grid() -> None:
    g = np.array([[0.0, 0.0, 0.0], [0.0, 0.0, 7.0], [0.0, 0.0, 0.0]])
    tf = from_origin(0.0, 3.0, 1.0, 1.0)
    assert dg.sample_grid(g, tf, 1.5, 2.5) == 7.0  # (lat, lon) = (row 1, col 2)
    assert dg.sample_grid(g, tf, 1.5, 1.5) == 7.0  # sea cell -> nearest land
    assert dg.sample_grid(g, tf, 1.5, 0.5, radius=1) == 0.0  # none within radius
    assert math.isnan(dg.sample_grid(g, tf, 10.0, 10.0))


def test_read_grid_tiff_error() -> None:
    with pytest.raises(dg.DangerSourceError, match="GeoTIFF"):
        dg.read_grid_tiff(b"<ServiceExceptionReport/>")


def test_gwis_danger(tmp_path: Path) -> None:
    days = [date(2026, 12, 4), date(2026, 12, 5)]

    def tile(url: str) -> bytes:
        bbox = dg._bbox(SPANS[:2], 0.1)  # pylint: disable=protected-access
        return fx.fwi_tiff(0.0 if "2026-12-05" in url else 25.0, bbox)

    net = fx.FakeNet({"maps.effis": tile})
    s = dg.gwis_danger(SPANS[:2], _cache(tmp_path, net), days, issue="2026-12-04")
    assert s.values["A", 1][0] == pytest.approx(25.0)
    assert math.isnan(s.values["A", 1][1])  # all-zero tile: no forecast
    assert len(s.provenance) == 1 and s.kind == dg.KIND_FWI


def test_open_meteo_fwi(tmp_path: Path) -> None:
    today = datetime.now(timezone.utc).date()
    start = today - timedelta(days=3)
    days = [today, today + timedelta(days=1)]

    def payload(url: str) -> bytes:
        n = url.split("latitude=")[1].split("&")[0].count(",") + 1
        items = [fx.open_meteo_item(start, 6) for _ in range(n)]
        return json.dumps(items if n > 1 else items[0]).encode()

    net = fx.FakeNet({"open-meteo": payload})
    s = dg.openmeteo_fwi_danger(
        SPANS, _cache(tmp_path, net), days, issue="t", snap_deg=0.1, batch=1
    )
    assert len(net.urls) == 2  # A spans share one snapped point; B the other
    assert "past_days=30" in net.urls[0] and "wind_speed_unit=kmh" in net.urls[0]
    v = s.values["A", 1]
    assert v[0] > 10.0 and v[1] > 10.0  # 30 C, 20 %, 25 km/h: high danger
    assert s.provenance[0].attribution.startswith("Weather data by Open-Meteo")


def test_open_meteo_mismatch(tmp_path: Path) -> None:
    net = fx.FakeNet({"open-meteo": lambda u: b"[]"})
    with pytest.raises(dg.DangerSourceError, match="mismatch"):
        dg.openmeteo_fwi_danger(
            SPANS[:1], _cache(tmp_path, net), [date(2026, 12, 4)], issue="t"
        )


def test_hourly_noon_skips_gaps() -> None:
    it = fx.open_meteo_item(date(2026, 12, 1), 3)
    it["hourly"]["temperature_2m"][16 + 24] = None
    out = dg._hourly_noon(it["hourly"], 16)  # pylint: disable=protected-access
    assert [d for d, _ in out] == [
        date(2026, 12, 3)
    ]  # day 1: < 24 h of rain; day 2: gap
    assert out[0][1].rain == 0.0
    fwi = dg.fwi_from_open_meteo(fx.open_meteo_item(date(2026, 12, 1), 3), -33.0)
    assert list(fwi) == [date(2026, 12, 2), date(2026, 12, 3)]


def _series(source: str, kind: str, vals: list[float]) -> dg.DangerSeries:
    return dg.DangerSeries(
        source, kind, [date(2026, 12, 4), date(2026, 12, 5)], {("A", 1): vals}
    )


def test_combine_priority_and_multipliers() -> None:
    dmc = _series("dmc", dg.KIND_DMC, [3.0, math.nan])
    gwis = _series("gwis", dg.KIND_FWI, [5.0, 40.0])
    days = [date(2026, 12, 4), date(2026, 12, 5), date(2026, 12, 6)]
    out = dg.combine([dmc, gwis], SPANS[:1], days)
    c0, c1, c2 = out["A", 1]
    assert c0 is not None and (c0.source, c0.level, c0.g) == ("dmc", "dmc30_3", 3.0)
    assert c1 is not None and (c1.source, c1.level, c1.g) == ("gwis", "extreme", 2.0)
    assert c2 is None
    # a span missing from a series is skipped
    assert dg.combine([dmc], [SPANS[2]], days)["B", 1] == [None, None, None]


def test_multiplier_tables() -> None:
    assert dg.multiplier(dg.KIND_FWI, 60.0) == 3.0
    assert dg.multiplier(dg.KIND_FWI, 15.0, fwi_mult=(0.0, 1.0, 9.0)) == 9.0
    assert dg.multiplier(dg.KIND_DMC, 5.0) == 3.0
    assert dg.danger_level(dg.KIND_DMC, 1.0) == (1, "dmc30_1")
    assert dg.parse_multipliers(None, (1.0,)) == (1.0,)
    assert dg.parse_multipliers("0,2", (1.0,)) == (0.0, 2.0)


def test_local_now() -> None:
    fixed = datetime(2026, 12, 4, 12, 0, tzinfo=timezone.utc)
    assert dg.local_now("America/Santiago", lambda: fixed) == datetime(
        2026, 12, 4, 9, 0
    )
    assert dg.local_now().year >= 2026
