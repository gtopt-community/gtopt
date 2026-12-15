# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Class raster sampling and span aggregation."""

import sys
from pathlib import Path

import numpy as np
import pytest

from gtopt_wildfire import _structural as st
from gtopt_wildfire._route import SpanGeom
from gtopt_wildfire.tests import _fixtures as fx


def _span(c0: float, r0: float, c1: float, r1: float, k: int = 1) -> SpanGeom:
    a, b = fx.point_at(c0, r0), fx.point_at(c1, r1)
    return SpanGeom("L", k, a[0], a[1], b[0], b[1])


def test_sample_classes_nodata_and_outside(tmp_path: Path) -> None:
    path = fx.write_class_raster(tmp_path / "r.tif", nodata_rows=10)
    lats, lons = zip(
        fx.point_at(10, 50), fx.point_at(150, 50), fx.point_at(10, 5), (-40.0, -72.0)
    )
    with st.ClassRasters([path]) as r:
        got = r.sample(lats, lons)
    assert got.tolist() == [1, 4, st.NO_CLASS, st.NO_CLASS]


def test_second_raster_fills_gaps(tmp_path: Path) -> None:
    a = fx.write_class_raster(tmp_path / "a.tif", nodata_rows=100)
    b = fx.write_class_raster(tmp_path / "b.tif")
    lat, lon = fx.point_at(150, 20)
    with st.ClassRasters([a, b]) as r:
        assert r.sample([lat], [lon]).tolist() == [4]
        # every point resolved by the first raster: loop stops early
        lat2, lon2 = fx.point_at(10, 150)
        assert r.sample([lat2], [lon2]).tolist() == [1]


def test_span_classes_aggregations(tmp_path: Path) -> None:
    path = fx.write_class_raster(tmp_path / "r.tif")
    cross = _span(20, 50, 180, 50, 1)  # crosses class 1 -> 4
    left = _span(10, 100, 60, 100, 2)  # class 1 only
    with st.ClassRasters([path]) as r:
        mx = st.span_classes([cross, left], r, step_m=10.0, how="max")
        mean = st.span_classes([cross], r, step_m=10.0, how="mean")
        wtd = st.span_classes([cross], r, step_m=10.0, how="weighted")
    assert (mx[0].cls, mx[0].weight) == (4, 8.0)
    assert (mx[1].cls, mx[1].weight) == (1, 1.0)
    assert mean[0].cls in (2, 3)
    assert wtd[0].cls == 4
    assert 1.0 < wtd[0].weight < 8.0
    assert mx[0].nodata_fraction == 0.0
    assert mx[0].length_m == pytest.approx(1600.0, rel=0.01)


def test_span_classes_outside_warns(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    path = fx.write_class_raster(tmp_path / "r.tif")
    far = SpanGeom("L", 1, -40.0, -72.0, -40.0, -72.001)
    with st.ClassRasters([path]) as r:
        out = st.span_classes([far], r)
        with pytest.raises(ValueError, match="step_m"):
            st.span_classes([far], r, step_m=0)
    assert out[0].cls == st.NO_CLASS and out[0].weight == 0.0
    assert out[0].nodata_fraction == 1.0
    assert "outside every class raster" in caplog.text


def test_aggregate_rejects_unknown() -> None:
    with pytest.raises(ValueError, match="aggregation"):
        st.aggregate(np.array([1]), "median", st.DEFAULT_CLASS_WEIGHTS)


def test_parse_weights_and_find(tmp_path: Path) -> None:
    assert st.parse_weights(None) == st.DEFAULT_CLASS_WEIGHTS
    assert st.parse_weights("0:0,3:5.5") == {0: 0.0, 3: 5.5}
    assert st.class_weight(9, {1: 1.0}) == 0.0
    d = tmp_path / "05_Valparaiso"
    d.mkdir()
    f = fx.write_class_raster(d / "5_riesgo.tif")
    (d / "other.tif").write_bytes(b"")
    assert st.find_rasters(tmp_path) == [f]
    assert st.find_rasters(f) == [f]


def test_missing_geo_libs(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setitem(sys.modules, "rasterio", None)
    with pytest.raises(SystemExit, match="wildfire"):
        st.ClassRasters([Path("x.tif")])
