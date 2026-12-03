# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Weather scenarios and the manifest both study levels read.

A weather scenario is a *historical weather year* (all locations, all
variables, the same hours), optionally shifted by a *warming pathway*,
with a probability.  In a transmission case the scenario is also a
hydrology: the weather year is the hydrology's calendar year when the
weather record covers it (``policy = same-year``), so a dry, sunny year
of inflows is also a sunny year of PV and a hot year of demand.

The manifest (``weather_manifest.json``, schema
:data:`MANIFEST_SCHEMA`) records:

* ``scenarios``: ``uid, name, weather_year, hydrology_year,
  probability, warming``;
* ``locations``: the points and their roles;
* ``sources`` and ``bias_correction`` (method, version, overlap years);
* ``calendar``: the fixed UTC offset of the local calendar;
* ``outputs``: every written file with its SHA-256.

``manifest_id`` is the SHA-256 of the scenario, source, bias-correction
and calendar sections (not of the locations or outputs): two builds with
the same id are on the same weather realisations, whatever points they
cover, so a transmission build and a VAD build may be checked against
each other (:func:`compare_manifests`) and against a planning
(:func:`check_planning`).
"""

from __future__ import annotations

import csv
import hashlib
import json
import math
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from datetime import date
from pathlib import Path
from typing import Any

MANIFEST_SCHEMA = "gtopt-weather-manifest/1"
MANIFEST_NAME = "weather_manifest.json"
HYDRO_POLICIES = ("same-year", "cyclic", "nearest", "error")
WARMING_KINDS = ("none", "delta", "linear")


class ManifestError(ValueError):
    """An invalid scenario definition or manifest."""


# ---------------------------------------------------------------------------
# Warming pathway
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class Warming:
    """Additive temperature shift [°C] of a scenario.

    ``none``: 0.  ``delta``: a constant ``delta_c``.  ``linear``:
    ``delta_c + rate_c_per_decade · (year − base_year) / 10`` for the
    calendar year of the stage (0 before ``base_year``).  ``monthly``
    (12 values) is added on top (e.g. a CMIP6 month delta table)."""

    kind: str = "none"
    delta_c: float = 0.0
    rate_c_per_decade: float = 0.0
    base_year: int = 2020
    monthly: tuple[float, ...] | None = None

    def __post_init__(self) -> None:
        if self.kind not in WARMING_KINDS:
            raise ManifestError(f"warming kind must be one of {WARMING_KINDS}")
        if self.monthly is not None and len(self.monthly) != 12:
            raise ManifestError("warming monthly table needs 12 values")
        vals = [self.delta_c, self.rate_c_per_decade, *(self.monthly or ())]
        if not all(math.isfinite(v) for v in vals):
            raise ManifestError("warming values must be finite")

    def delta(self, year: int, month: int) -> float:
        """Shift [°C] at a calendar year and month (1-12)."""
        if self.kind == "none":
            return 0.0
        out = self.delta_c
        if self.kind == "linear":
            out += self.rate_c_per_decade * max(year - self.base_year, 0) / 10.0
        if self.monthly is not None:
            out += self.monthly[month - 1]
        return out

    def as_dict(self) -> dict[str, Any]:
        """JSON form."""
        out: dict[str, Any] = {"kind": self.kind}
        if self.kind != "none":
            out["delta_c"] = self.delta_c
        if self.kind == "linear":
            out["rate_c_per_decade"] = self.rate_c_per_decade
            out["base_year"] = self.base_year
        if self.monthly is not None:
            out["monthly"] = list(self.monthly)
        return out

    @classmethod
    def from_dict(cls, d: Mapping[str, Any]) -> Warming:
        """Inverse of :meth:`as_dict`."""
        monthly = d.get("monthly")
        return cls(
            str(d.get("kind", "none")),
            float(d.get("delta_c", 0.0)),
            float(d.get("rate_c_per_decade", 0.0)),
            int(d.get("base_year", 2020)),
            tuple(float(x) for x in monthly) if monthly is not None else None,
        )


def parse_warming(text: str | None, monthly: Sequence[float] | None = None) -> Warming:
    """``none`` | ``delta:<°C>`` | ``linear:<°C/decade>@<base year>[+<°C>]``."""
    mon = tuple(float(x) for x in monthly) if monthly is not None else None
    t = (text or "none").strip().lower()
    try:
        if t == "none":
            return Warming("delta", monthly=mon) if mon is not None else Warming()
        if t.startswith("delta:"):
            return Warming("delta", float(t[6:]), monthly=mon)
        if t.startswith("linear:"):
            body = t[7:]
            rate, _, rest = body.partition("@")
            base, _, off = rest.partition("+")
            return Warming(
                "linear",
                float(off) if off else 0.0,
                float(rate),
                int(base) if base else 2020,
                mon,
            )
    except ValueError:
        pass
    raise ManifestError(
        f"warming {text!r}: use none, delta:<C>, linear:<C per decade>@<year>[+<C>]"
    )


def read_monthly_delta(path: Path) -> tuple[float, ...]:
    """CSV ``month,delta_c`` (12 rows) -> 12 values."""
    rows = list(csv.DictReader(path.read_text(encoding="utf-8").splitlines()))
    table = {int(r["month"]): float(r["delta_c"]) for r in rows}
    if sorted(table) != list(range(1, 13)):
        raise ManifestError(f"{path}: needs one delta_c per month 1-12")
    return tuple(table[m] for m in range(1, 13))


# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class WeatherScenario:
    """One weather realisation."""

    uid: int
    name: str
    weather_year: int
    probability: float
    hydrology_year: int | None = None
    warming: Warming = field(default_factory=Warming)

    def as_dict(self) -> dict[str, Any]:
        """JSON form."""
        return {
            "uid": self.uid,
            "name": self.name,
            "weather_year": self.weather_year,
            "hydrology_year": self.hydrology_year,
            "probability": self.probability,
            "warming": self.warming.as_dict(),
        }

    @classmethod
    def from_dict(cls, d: Mapping[str, Any]) -> WeatherScenario:
        """Inverse of :meth:`as_dict`."""
        hy = d.get("hydrology_year")
        return cls(
            int(d["uid"]),
            str(d["name"]),
            int(d["weather_year"]),
            float(d["probability"]),
            None if hy is None else int(hy),
            Warming.from_dict(d.get("warming", {})),
        )


def _normalise(p: Sequence[float]) -> list[float]:
    if any(not math.isfinite(x) or x < 0 for x in p) or sum(p) <= 0:
        raise ManifestError("scenario probabilities must be >= 0 with a positive sum")
    s = float(sum(p))
    return [float(x) / s for x in p]


def map_weather_year(
    hydro_year: int, first: int, last: int, policy: str = "same-year"
) -> int:
    """The weather year of a hydrology year, given the weather record
    ``first..last``: ``same-year`` (= ``cyclic`` outside the record),
    ``cyclic`` (wrap modulo the record length), ``nearest`` (clamp) or
    ``error``."""
    if policy not in HYDRO_POLICIES:
        raise ManifestError(f"hydrology policy must be one of {HYDRO_POLICIES}")
    if first > last:
        raise ManifestError("weather record: first year after last year")
    if first <= hydro_year <= last:
        return hydro_year
    if policy == "error":
        raise ManifestError(
            f"hydrology year {hydro_year} is outside the weather record "
            f"{first}-{last} (policy error)"
        )
    if policy == "nearest":
        return min(max(hydro_year, first), last)
    return first + (hydro_year - first) % (last - first + 1)


def scenarios_from_years(
    years: Sequence[int],
    probabilities: Sequence[float] | None = None,
    warming: Warming | None = None,
    first_uid: int = 1,
) -> list[WeatherScenario]:
    """One scenario per weather year (equal probability by default)."""
    if not years:
        raise ManifestError("no weather years")
    p = _normalise(probabilities if probabilities is not None else [1.0] * len(years))
    if len(p) != len(years):
        raise ManifestError("one probability per weather year is needed")
    w = warming or Warming()
    return [
        WeatherScenario(first_uid + k, f"w{y}", int(y), p[k], None, w)
        for k, y in enumerate(years)
    ]


def scenarios_from_planning(
    planning: Mapping[str, Any],
    first_hydrology_year: int,
    record: tuple[int, int],
    *,
    policy: str = "same-year",
    warming: Warming | None = None,
) -> list[WeatherScenario]:
    """Scenarios of a gtopt planning (``simulation.scenario_array``): the
    uid, name and probability are the case's; the hydrology year is
    ``first_hydrology_year + hydrology`` (the 0-based PLP hydrology index
    ``plp2gtopt`` stores; scenario order when absent); the weather year
    follows ``policy`` on the weather ``record``."""
    sim = planning.get("simulation", planning)
    arr = sim.get("scenario_array") or []
    if not arr:
        raise ManifestError("planning has no simulation.scenario_array")
    active = [s for s in arr if s.get("active", True) not in (False, 0)]
    probs = _normalise([float(s.get("probability_factor", 1.0)) for s in active])
    w = warming or Warming()
    out = []
    for k, (s, p) in enumerate(zip(active, probs)):
        idx = s.get("hydrology")
        hy = first_hydrology_year + (int(idx) if idx is not None else k)
        wy = map_weather_year(hy, record[0], record[1], policy)
        uid = int(s["uid"])
        out.append(WeatherScenario(uid, str(s.get("name") or f"s{uid}"), wy, p, hy, w))
    return out


def scenarios_from_table(
    path: Path,
    record: tuple[int, int],
    *,
    policy: str = "same-year",
    warming: Warming | None = None,
) -> list[WeatherScenario]:
    """CSV ``uid, hydrology_year | weather_year [, probability, name]``."""
    rows = list(csv.DictReader(path.read_text(encoding="utf-8").splitlines()))
    if not rows:
        raise ManifestError(f"{path}: no scenarios")
    probs = _normalise([float(r.get("probability") or 1.0) for r in rows])
    w = warming or Warming()
    out = []
    for r, p in zip(rows, probs):
        hy_raw, wy_raw = r.get("hydrology_year"), r.get("weather_year")
        hy = int(hy_raw) if hy_raw else None
        if wy_raw:
            wy = int(wy_raw)
        elif hy is not None:
            wy = map_weather_year(hy, record[0], record[1], policy)
        else:
            raise ManifestError(
                f"{path}: each row needs weather_year or hydrology_year"
            )
        uid = int(r["uid"])
        out.append(WeatherScenario(uid, r.get("name") or f"s{uid}", wy, p, hy, w))
    return out


def check_scenarios(scen: Sequence[WeatherScenario]) -> None:
    """Unique uids, probabilities summing to one."""
    uids = [s.uid for s in scen]
    if len(set(uids)) != len(uids):
        raise ManifestError("duplicate scenario uids")
    if abs(sum(s.probability for s in scen) - 1.0) > 1e-9:
        raise ManifestError("scenario probabilities must sum to 1")


# ---------------------------------------------------------------------------
# Manifest
# ---------------------------------------------------------------------------

_ID_KEYS = ("scenarios", "sources", "bias_correction", "calendar")


def _canonical(obj: Any) -> str:
    return json.dumps(obj, sort_keys=True, separators=(",", ":"), default=str)


def sha256_file(path: Path) -> str:
    """SHA-256 of a file."""
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


@dataclass
class Manifest:
    """The shared description of one weather-scenario set."""

    scenarios: list[WeatherScenario]
    locations: list[dict[str, Any]] = field(default_factory=list)
    sources: dict[str, Any] = field(default_factory=dict)
    bias_correction: dict[str, Any] = field(default_factory=dict)
    calendar: dict[str, Any] = field(default_factory=dict)
    outputs: list[dict[str, Any]] = field(default_factory=list)
    created: str = field(default_factory=lambda: date.today().isoformat())

    def body(self) -> dict[str, Any]:
        """The sections that define the realisations (hashed)."""
        return {
            "scenarios": [s.as_dict() for s in self.scenarios],
            "sources": self.sources,
            "bias_correction": self.bias_correction,
            "calendar": self.calendar,
        }

    @property
    def manifest_id(self) -> str:
        """SHA-256 of :meth:`body` (canonical JSON)."""
        return hashlib.sha256(_canonical(self.body()).encode()).hexdigest()

    def add_output(self, path: Path, root: Path, kind: str) -> None:
        """Record a written file (path relative to ``root``)."""
        self.outputs.append(
            {
                "path": str(path.relative_to(root)),
                "kind": kind,
                "sha256": sha256_file(path),
            }
        )

    def as_dict(self) -> dict[str, Any]:
        """JSON form."""
        return {
            "schema": MANIFEST_SCHEMA,
            "manifest_id": self.manifest_id,
            "created": self.created,
            **self.body(),
            "locations": self.locations,
            "outputs": self.outputs,
        }

    def write(self, out_dir: Path) -> Path:
        """``<out_dir>/weather_manifest.json``."""
        check_scenarios(self.scenarios)
        out_dir.mkdir(parents=True, exist_ok=True)
        path = out_dir / MANIFEST_NAME
        path.write_text(
            json.dumps(self.as_dict(), indent=2, sort_keys=False, default=str) + "\n",
            encoding="utf-8",
        )
        return path


def read_manifest(path: Path) -> Manifest:
    """Read and verify (schema, id) a manifest file or its directory."""
    if path.is_dir():
        path = path / MANIFEST_NAME
    d = json.loads(path.read_text(encoding="utf-8"))
    if d.get("schema") != MANIFEST_SCHEMA:
        raise ManifestError(f"{path}: not a {MANIFEST_SCHEMA} manifest")
    m = Manifest(
        [WeatherScenario.from_dict(s) for s in d["scenarios"]],
        list(d.get("locations", [])),
        dict(d.get("sources", {})),
        dict(d.get("bias_correction", {})),
        dict(d.get("calendar", {})),
        list(d.get("outputs", [])),
        str(d.get("created", "")),
    )
    if d.get("manifest_id") != m.manifest_id:
        raise ManifestError(f"{path}: manifest_id does not match its content")
    return m


def verify_outputs(m: Manifest, root: Path) -> list[str]:
    """Problems with the recorded outputs (missing or changed files)."""
    out = []
    for o in m.outputs:
        p = root / o["path"]
        if not p.exists():
            out.append(f"missing output {o['path']}")
        elif sha256_file(p) != o["sha256"]:
            out.append(f"output {o['path']} changed since the build")
    return out


def compare_manifests(a: Manifest, b: Manifest) -> list[str]:
    """Why two builds are NOT on the same weather realisations (empty when
    they are): scenario set, years, probabilities, warming, sources,
    bias correction, calendar."""
    if a.manifest_id == b.manifest_id:
        return []
    out = []
    sa = {s.uid: s for s in a.scenarios}
    sb = {s.uid: s for s in b.scenarios}
    if set(sa) != set(sb):
        out.append(f"scenario uids differ: {sorted(sa)} vs {sorted(sb)}")
    for uid in sorted(set(sa) & set(sb)):
        x, y = sa[uid], sb[uid]
        if x.weather_year != y.weather_year:
            out.append(
                f"scenario {uid}: weather year {x.weather_year} vs {y.weather_year}"
            )
        if abs(x.probability - y.probability) > 1e-9:
            out.append(
                f"scenario {uid}: probability {x.probability} vs {y.probability}"
            )
        if x.warming != y.warming:
            out.append(f"scenario {uid}: warming differs")
        if x.hydrology_year != y.hydrology_year:
            out.append(
                f"scenario {uid}: hydrology year {x.hydrology_year} vs {y.hydrology_year}"
            )
    for key in _ID_KEYS[1:]:
        if _canonical(getattr(a, key)) != _canonical(getattr(b, key)):
            out.append(f"{key} differ")
    return out or ["scenario order or names differ"]


def check_planning(planning: Mapping[str, Any], m: Manifest) -> list[str]:
    """Problems between a planning's scenarios and the manifest: every
    active scenario uid present, same (normalised) probability."""
    sim = planning.get("simulation", planning)
    arr = [
        s
        for s in sim.get("scenario_array") or []
        if s.get("active", True) not in (False, 0)
    ]
    if not arr:
        return ["planning has no active scenarios"]
    probs = _normalise([float(s.get("probability_factor", 1.0)) for s in arr])
    ms = {s.uid: s for s in m.scenarios}
    out = []
    for s, p in zip(arr, probs):
        uid = int(s["uid"])
        if uid not in ms:
            out.append(f"planning scenario {uid} is not in the manifest")
        elif abs(ms[uid].probability - p) > 1e-6:
            out.append(
                f"scenario {uid}: planning probability {p:.6g} vs manifest "
                f"{ms[uid].probability:.6g}"
            )
    extra = sorted(set(ms) - {int(s["uid"]) for s in arr})
    if extra:
        out.append(f"manifest scenarios {extra} are not in the planning")
    return out
