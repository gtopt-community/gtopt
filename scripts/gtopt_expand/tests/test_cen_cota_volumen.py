# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CEN reservoir elevation-volume reference (templates/cen_cota_volumen.json)."""

from __future__ import annotations

import bisect
import json
from pathlib import Path

import pytest

JSON_PATH = Path(__file__).resolve().parents[1] / "templates" / "cen_cota_volumen.json"


def _load() -> dict:
    with JSON_PATH.open(encoding="utf-8") as fh:
        return json.load(fh)["reservoirs"]


def _volume(entry: dict, cota: float) -> float:
    """Volume [hm3] at ``cota`` [m.s.n.m.]."""
    if entry["form"] == "polynomial":
        x = cota - entry["h_ref_msnm"]
        return sum(a * x**k for k, a in enumerate(entry["coefficients"]))
    hs = [p["cota_msnm"] for p in entry["table"]]
    vs = [p["volumen_hm3"] for p in entry["table"]]
    i = min(max(bisect.bisect_right(hs, cota) - 1, 0), len(hs) - 2)
    t = (cota - hs[i]) / (hs[i + 1] - hs[i])
    return vs[i] + t * (vs[i + 1] - vs[i])


def test_colbun_known_points():
    colbun = _load()["COLBUN"]
    assert _volume(colbun, 422.3) == pytest.approx(956.44, abs=0.01)
    assert _volume(colbun, 437.0) == pytest.approx(1553.25, abs=0.01)


def test_every_function_is_increasing_on_its_range():
    for name, entry in _load().items():
        lo, hi = entry["valid_cota_range_msnm"]
        vols = [_volume(entry, lo + (hi - lo) * k / 200) for k in range(201)]
        assert all(b > a for a, b in zip(vols, vols[1:])), name
        assert entry["max_abs_residual_hm3"] >= 0.0, name
        assert entry["sources"], name
