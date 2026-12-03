# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Locations of a weather build: points with a role.

A location is a point (lat, lon) and a ``role`` that says what the
weather is for:

==============  =========================================  ==============
role            level / consumer                           outputs
==============  =========================================  ==============
``pv_plant``    transmission utility PV                    PV CF, T
``pmgd``        distribution-connected PV (PMGD, <= 9 MW)   PV CF, T
``rooftop``     rooftop PV (VAD prosumers)                 PV CF, T
``demand_zone`` comuna / demand bus (temperature demand)   T, HDH, CDH
``feeder``      distribution feeder (rating, demand)       T, T_max, wind
``line_segment``transmission / MV line (derated rating)    T, T_max, wind
==============  =========================================  ==============

Table (CSV or JSON list of objects) columns: ``name, lat, lon, role``
and optional ``uid`` (default: 1-based row order), ``element`` (the
gtopt generator / demand / line the series feeds; default ``name``) and
PV overrides ``tracking, tilt, azimuth, dc_ac_ratio, soiling``.
"""

from __future__ import annotations

import csv
import json
import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

ROLES = ("pv_plant", "pmgd", "rooftop", "demand_zone", "feeder", "line_segment")
PV_ROLES = frozenset({"pv_plant", "pmgd", "rooftop"})
RATING_ROLES = frozenset({"feeder", "line_segment"})
DEMAND_ROLES = frozenset({"demand_zone", "feeder"})
PV_OVERRIDES = ("tracking", "tilt", "azimuth", "dc_ac_ratio", "soiling")


class LocationError(ValueError):
    """A malformed location table."""


@dataclass(frozen=True)
class Location:
    """One point of the build."""

    name: str
    lat: float
    lon: float
    role: str
    uid: int
    element: str = ""
    pv: Mapping[str, Any] = field(default_factory=dict)

    @property
    def is_pv(self) -> bool:
        """True for the PV roles (a capacity-factor series is made)."""
        return self.role in PV_ROLES

    def as_dict(self) -> dict[str, Any]:
        """JSON form (manifest)."""
        out: dict[str, Any] = {
            "name": self.name,
            "uid": self.uid,
            "lat": self.lat,
            "lon": self.lon,
            "role": self.role,
            "element": self.element or self.name,
        }
        if self.pv:
            out["pv"] = dict(self.pv)
        return out


def _num(row: Mapping[str, Any], key: str, where: str) -> float:
    try:
        val = float(row[key])
    except (KeyError, TypeError, ValueError):
        raise LocationError(f"{where}: {key} must be a number") from None
    if not math.isfinite(val):
        raise LocationError(f"{where}: {key} must be finite")
    return val


def _pv_overrides(row: Mapping[str, Any], where: str) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for key in PV_OVERRIDES:
        val = row.get(key)
        if val is None or val == "":
            continue
        if key == "tracking":
            if val not in ("fixed", "single-axis"):
                raise LocationError(f"{where}: tracking must be fixed or single-axis")
            out[key] = str(val)
        else:
            out[key] = _num(row, key, where)
    return out


def make_locations(rows: Sequence[Mapping[str, Any]]) -> list[Location]:
    """Validated locations from rows (dicts); uids unique, names unique."""
    out: list[Location] = []
    for k, row in enumerate(rows, start=1):
        where = f"location row {k}"
        name = str(row.get("name") or "").strip()
        if not name:
            raise LocationError(f"{where}: no name")
        role = str(row.get("role") or "").strip()
        if role not in ROLES:
            raise LocationError(f"{where} ({name}): role must be one of {ROLES}")
        lat, lon = _num(row, "lat", where), _num(row, "lon", where)
        if not (-90.0 <= lat <= 90.0 and -180.0 <= lon <= 180.0):
            raise LocationError(f"{where} ({name}): lat/lon out of range")
        uid_raw = row.get("uid")
        uid = k if uid_raw in (None, "") else int(_num(row, "uid", where))
        out.append(
            Location(
                name,
                lat,
                lon,
                role,
                uid,
                str(row.get("element") or name),
                _pv_overrides(row, where),
            )
        )
    if not out:
        raise LocationError("no locations")
    for attr in ("name", "uid"):
        vals = [getattr(x, attr) for x in out]
        dup = sorted({str(v) for v in vals if vals.count(v) > 1})
        if dup:
            raise LocationError(f"duplicate location {attr}: {', '.join(dup)}")
    return out


def read_locations(path: Path) -> list[Location]:
    """Locations from a CSV or a JSON list."""
    text = path.read_text(encoding="utf-8")
    if path.suffix.lower() == ".json":
        data = json.loads(text)
        if not isinstance(data, list):
            raise LocationError(f"{path}: a JSON list of locations is expected")
        return make_locations(data)
    return make_locations(list(csv.DictReader(text.splitlines())))
