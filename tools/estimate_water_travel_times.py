#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro topology review + water travel times of the plp_2y hydro links.

Two products, one pass over the same geography:

1. **Topology review** (``topology_review.csv/md``): for every hydro plant of
   the PLP case (``plpcnfce.dat``), walk DOWNSTREAM on the directed OSM
   waterway network (river / canal / pressurised; OSM draws waterways in the
   flow direction) from the plant restitution and report the first other
   modelled plant or reservoir met.  Compare with the PLP declared links
   (SerHid / SerVer / plpfilemb / plpextrac) and flag missing series links,
   wrong targets, shared sites and double-count risks.  The PLP data are
   never changed: proposed fixes are topology OVERRIDES for plp2gtopt.

2. **Travel times** (``travel_times.csv/md`` + ``profiles/*.png``) for every
   link of the CORRECTED topology (PLP links confirmed + proposed fixes):
   route on the OSM waterway graph, DEM sampled along the path (SRTM 30 m,
   OpenTopoData), path split into segments by class (river steep / foothill /
   valley, lake, canal, tunnel, penstock), Manning velocity per segment with
   the plant design flow, tau = sum L_i / v_i with a low / high range.

Velocity model (wide channel, regime width):
    B = 4.0 * Q**0.5,   h = (Q n / (B S**0.5))**0.6,   v = Q / (B h)
n = 0.045 (steep, S >= 1 %), 0.040 (foothill, 0.3-1 %), 0.035 (valley).
With Q = 100 m3/s, S = 0.003 this gives 6.8 km/h, inside the Chilean
empirical 6.5-7.5 km/h band for valley rivers; v is bounded to [1.5, 15]
km/h.  tau_low uses the kinematic-wave celerity c = 5/3 v (a release change
travels faster than the water itself); tau_high uses 0.3 Q and n x 1.15.
Canals 2.0 m/s (1.5-2.5), free-surface tunnels as canals (low bound 0),
penstocks / pressurised conduits and lakes 0 (level propagation).

Inputs (all cached, re-runs offline):
  ~/data/fuentes/geofabrik_chile/hydro.geojsonseq   (osmium export, ODbL)
  ~/data/fuentes/osm_overpass/*.json                (Overpass, ODbL)
  ~/data/fuentes/opentopodata/srtm30m_points.json   (SRTM, public domain)
  ~/data/fuentes/cen_infotecnica/...                (CEN Infotécnica 11.1.39)
  plp_2y case + PLP source (the internal case repository)

Usage:
  python3 -I tools/estimate_water_travel_times.py [--fetch] [--no-plots]
  python3 -I tools/estimate_water_travel_times.py --ponds-only
      (regulation_ponds.csv/md + real_production_factors.csv only, from the
      Infotécnica cache + docs/analysis/hydro_travel_time/ponds_manual.csv)
"""

from __future__ import annotations

import argparse
import csv
import heapq
import itertools
import json
import lzma
import math
import os
import re
import sys
import time
import unicodedata
import urllib.request
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, ClassVar

HOME = Path.home()
FUENTES = HOME / "data" / "fuentes"
GEO_FILE = FUENTES / "geofabrik_chile" / "hydro.geojsonseq"
OSM_DIR = FUENTES / "osm_overpass"
DEM_DIR = FUENTES / "opentopodata"
INFOTEC_DIR = FUENTES / "cen_infotecnica"
USER_AGENT = "gtopt-research/1.0"
OPENTOPO_URL = "https://api.opentopodata.org/v1/srtm30m"
REPO = Path(__file__).resolve().parents[1]
OUT_DEFAULT = REPO / "docs" / "analysis" / "hydro_travel_time"
PROFILES_DEFAULT = Path.home() / "data/fuentes/hydro_travel_time/profiles"
CASE_REL = Path("chile/medium_long_term/plp_2y")
CASES_FALLBACK = HOME / "git" / "gtopt-wt" / "the internal case repository"

# ---------------------------------------------------------------- model
N_STEEP, N_FOOT, N_VALLEY = 0.045, 0.040, 0.035
S_STEEP, S_FOOT = 0.01, 0.003
WIDTH_COEF = 4.0
V_MIN, V_MAX = 1.5 / 3.6, 15.0 / 3.6  # m/s
CELERITY = 5.0 / 3.0
Q_LOW_FACTOR, N_HIGH_FACTOR = 0.3, 1.15
CANAL_V = (2.5, 2.0, 1.5)  # m/s: fast / central / slow
Q_DEFAULT = 30.0
SAMPLE_KM = 0.25
SNAP_KM = 2.5
BRIDGE_KM = 1.5
LAKE_NEAR_KM = 3.0
WALK_MAX_KM = 250.0
HIT_KM = 1.2  # a downstream plant is "met" if within this of the path
SAME_SITE_KM = 0.6
# routing preference: natural reaches first, irrigation canals only when
# nothing else connects (avoids shortcuts through the canal network)
ROUTE_WEIGHT = {
    "river": 1.0,
    "lake": 1.0,
    "gap": 1.5,
    "canal": 2.5,
    "tunnel": 2.5,
    "penstock": 2.5,
}

CLASS_COLORS = {  # validated default categorical palette, fixed order
    "river-steep": "#257de0",
    "river-foothill": "#f47230",
    "river-valley": "#00b894",
    "lake": "#f2a600",
    "canal": "#ee7fac",
    "tunnel": "#008a17",
    "penstock": "#008a17",
}


def loader_keys(gtopt_kind: str, src: str, element: str) -> dict[str, str]:
    """`element` / `link` columns read by gtopt_shared.water_travel."""
    if gtopt_kind == "turbine":
        return {"element": src, "link": "turbined"}
    if gtopt_kind == "reservoir_spill":
        return {"element": src, "link": "spill"}
    if gtopt_kind == "waterway":
        return {"element": element, "link": "waterway"}
    return {"element": "", "link": ""}


def hav(a: tuple[float, float], b: tuple[float, float]) -> float:
    la1, lo1, la2, lo2 = map(math.radians, (a[0], a[1], b[0], b[1]))
    h = (
        math.sin((la2 - la1) / 2) ** 2
        + math.cos(la1) * math.cos(la2) * math.sin((lo2 - lo1) / 2) ** 2
    )
    return 2 * 6371.0 * math.asin(math.sqrt(min(1.0, h)))


def norm(s: str) -> str:
    s = unicodedata.normalize("NFKD", s).encode("ascii", "ignore").decode().upper()
    s = re.sub(r"^(CENTRAL )?(HIDROELECTRICA |HIDROELECTRICO )?", "", s)
    s = re.sub(r"^(PMGD |PMG )?(HP|HE|CH|PE) ", "", s)
    s = re.sub(r"^(CENTRAL )?(HIDROELECTRICA |MINICENTRAL )", "", s)
    return re.sub(r"[^A-Z0-9]", "", s)


# ------------------------------------------------------------ PLP parse
@dataclass
class Central:
    idx: int
    name: str
    kind: str  # embalse | serie | pasada
    pmax: float
    rendi: float
    serhid: int
    server: int
    afluen: float = 0.0
    vmax_m3: float = 0.0  # embalse: Maximo x Escala
    barra: int = 0

    @property
    def qmax(self) -> float:
        if self.pmax >= 9990:
            return Q_DEFAULT
        return self.pmax / self.rendi if self.rendi > 0 else Q_DEFAULT


def read_xz(path: Path) -> str:
    if path.suffix == ".xz":
        return lzma.decompress(path.read_bytes()).decode("latin-1")
    return path.read_text(encoding="latin-1")


def parse_plpcnfce(path: Path) -> dict[str, Central]:
    lines = read_xz(path).splitlines()
    out: dict[str, Central] = {}
    kind = ""
    for i, line in enumerate(lines):
        if line.startswith("# Centrales"):
            low = line.lower()
            kind = (
                "embalse"
                if "embalse" in low and "termicas" not in low
                else "serie"
                if "serie" in low
                else "pasada"
                if "pasada" in low
                else "otra"
            )
        m = re.match(r"\s+(\d+) '([^']+)'", line)
        if not m or kind == "otra":
            continue
        pmax = float(lines[i + 2].split()[1])
        vals: list[str] = []
        for j in range(i + 3, min(i + 10, len(lines))):
            if "CosVar" in lines[j]:
                vals = lines[j + 1].split()
                break
        out[m[2]] = Central(
            int(m[1]),
            m[2],
            kind,
            pmax,
            float(vals[1]),
            int(vals[3]),
            int(vals[4]),
            float(vals[6]) if len(vals) > 6 else 0.0,
            float(vals[10]) * float(vals[11])
            if kind == "embalse" and len(vals) > 11
            else 0.0,
            int(vals[2]),
        )
    return out


def parse_named_pairs(path: Path, first_key: str) -> list[tuple[str, str]]:
    """plpfilemb / plpextrac: (source, 'Nombre de la Central aguas abajo')."""
    if not path.exists():
        return []
    lines = read_xz(path).splitlines()
    pairs, cur = [], ""
    for i, line in enumerate(lines):
        if line.startswith("#") and first_key in line:
            cur = lines[i + 1].strip().strip("'").strip()
        if line.startswith("#") and "aguas abajo" in line:
            pairs.append((cur, lines[i + 1].strip().strip("'").strip()))
    return pairs


# ----------------------------------------------------------- geography
@dataclass
class Geo:
    ways: list[tuple[int, dict, list[tuple[float, float]]]]
    lakes: dict[str, list[list[tuple[float, float]]]]
    plants: list[tuple[str, tuple[float, float], str]]


def load_geo() -> Geo:
    if not GEO_FILE.exists():
        sys.exit(f"missing {GEO_FILE}; see SOURCES.txt there (osmium export)")
    ways: list[tuple[int, dict, list[tuple[float, float]]]] = []
    lakes: dict[str, list[list[tuple[float, float]]]] = defaultdict(list)
    plants: list[tuple[str, tuple[float, float], str]] = []
    with GEO_FILE.open(encoding="utf-8") as fh:
        for raw in fh:
            raw = raw.strip().lstrip("\x1e")
            if not raw:
                continue
            ft = json.loads(raw)
            tags = ft.get("properties") or {}
            g = ft.get("geometry") or {}
            typ = g.get("type")
            co: Any = g.get("coordinates") or []
            if tags.get("power") == "plant":
                pts = _flatten(co)
                if pts:
                    c = (
                        sum(p[0] for p in pts) / len(pts),
                        sum(p[1] for p in pts) / len(pts),
                    )
                    plants.append((tags.get("name", ""), c, str(ft.get("id", ""))))
                continue
            if typ == "LineString" and (
                tags.get("waterway") in ("river", "canal", "pressurised")
                or tags.get("man_made") == "pipeline"
            ):
                ways.append((len(ways), tags, [(lat, lon) for lon, lat in co]))
            elif (
                typ in ("Polygon", "MultiPolygon")
                and tags.get("name")
                and (
                    tags.get("natural") == "water"
                    or tags.get("water") in ("reservoir", "lake")
                )
            ):
                polys = co if typ == "MultiPolygon" else [co]
                for poly in polys:
                    for ring in poly:
                        lakes[tags["name"]].append([(lat, lon) for lon, lat in ring])
    return Geo(ways, dict(lakes), plants)


def _flatten(co: object) -> list[tuple[float, float]]:
    out: list[tuple[float, float]] = []

    def rec(o: object) -> None:
        if (
            isinstance(o, list)
            and len(o) == 2
            and all(isinstance(v, (int, float)) for v in o)
        ):
            out.append((float(o[1]), float(o[0])))
        elif isinstance(o, list):
            for v in o:
                rec(v)

    rec(co)
    return out


def ring_inside(p: tuple[float, float], rings: list[list[tuple[float, float]]]) -> bool:
    y, x = p
    c = False
    for ring in rings:
        for (y1, x1), (y2, x2) in itertools.pairwise(ring):
            if (y1 > y) != (y2 > y) and x1 + (y - y1) * (x2 - x1) / (y2 - y1) > x:
                c = not c
    return c


def ring_dist(p: tuple[float, float], rings: list[list[tuple[float, float]]]) -> float:
    best = math.inf
    for ring in rings:
        for q in ring[:: max(1, len(ring) // 400)]:
            best = min(best, hav(p, q))
    return best


def edge_class(tags: dict) -> str:
    if tags.get("man_made") == "pipeline" or tags.get("waterway") == "pressurised":
        return "penstock"
    if tags.get("tunnel") in ("yes", "culvert", "flooded"):
        return "tunnel"
    if tags.get("waterway") == "canal":
        return "canal"
    return "river"


class Net:
    """Directed OSM waterway graph (+ undirected view for routing)."""

    def __init__(self, geo: Geo, lake_rings: dict[str, list]) -> None:
        self.xy: list[tuple[float, float]] = []
        self.key: dict[tuple[float, float], int] = {}
        self.out: dict[int, list[tuple[int, float, str, int]]] = defaultdict(list)
        self.und: dict[int, list[tuple[int, float, str]]] = defaultdict(list)
        self.name: dict[int, str] = {}
        self.wayof: dict[int, int] = {}
        self.ends: list[int] = []
        self.starts: list[int] = []
        for wid, tags, pts in geo.ways:
            cls = edge_class(tags)
            ids = [self._nid(p) for p in pts]
            for i in ids:
                self.name.setdefault(i, tags.get("name", ""))
                self.wayof.setdefault(i, wid)
            for u, v in itertools.pairwise(ids):
                d = hav(self.xy[u], self.xy[v])
                self.out[u].append((v, d, cls, wid))
                self.und[u].append((v, d, cls))
                self.und[v].append((u, d, cls))
            if ids:
                self.starts.append(ids[0])
                self.ends.append(ids[-1])
        self.grid: dict[tuple[int, int], list[int]] = defaultdict(list)
        for i, (la, lo) in enumerate(self.xy):
            self.grid[(int(la * 50), int(lo * 50))].append(i)
        # gap bridges (both directions in the routing view; directed from a
        # way END to the nearest node of another way)
        for u in self.ends:
            if self.out.get(u):
                continue
            cand = [
                (d, v)
                for v, d in self.near(self.xy[u], BRIDGE_KM)
                if self.wayof.get(v) != self.wayof.get(u)
            ]
            if cand:
                d, v = min(cand)
                self.out[u].append((v, d, "gap", -1))
                self.und[u].append((v, d, "gap"))
                self.und[v].append((u, d, "gap"))
        # lakes: join inflow way ends with outflow way starts
        self.lake_of_edge: dict[tuple[int, int], str] = {}
        self.lake_rings = lake_rings
        start_set = set(self.starts)
        for lname, rings in lake_rings.items():
            near_ends = [
                u for u in set(self.ends) if self._near_lake(self.xy[u], rings)
            ]
            near_starts = [u for u in start_set if self._near_lake(self.xy[u], rings)]
            for u in near_ends:
                for v in near_starts:
                    if u == v:
                        continue
                    d = hav(self.xy[u], self.xy[v])
                    self.out[u].append((v, d, "lake", -2))
                    self.und[u].append((v, d, "lake"))
                    self.und[v].append((u, d, "lake"))
                    self.lake_of_edge[(u, v)] = lname
                    self.lake_of_edge[(v, u)] = lname

    def _near_lake(self, p: tuple[float, float], rings: list) -> bool:
        bb = self._bbox(rings)
        if not (
            bb[0] - 0.05 <= p[0] <= bb[1] + 0.05
            and bb[2] - 0.05 <= p[1] <= bb[3] + 0.05
        ):
            return False
        return ring_inside(p, rings) or ring_dist(p, rings) < LAKE_NEAR_KM

    _bb_cache: ClassVar[dict[int, tuple[float, float, float, float]]] = {}

    def _bbox(self, rings: list) -> tuple[float, float, float, float]:
        k = id(rings)
        if k not in self._bb_cache:
            la = [p[0] for r in rings for p in r]
            lo = [p[1] for r in rings for p in r]
            self._bb_cache[k] = (min(la), max(la), min(lo), max(lo))
        return self._bb_cache[k]

    def _nid(self, p: tuple[float, float]) -> int:
        k = (round(p[0], 6), round(p[1], 6))
        if k not in self.key:
            self.key[k] = len(self.xy)
            self.xy.append(k)
        return self.key[k]

    def near(self, p: tuple[float, float], r: float) -> list[tuple[int, float]]:
        cells = int(r / 2.2) + 1
        ci, cj = int(p[0] * 50), int(p[1] * 50)
        res = []
        for di in range(-cells, cells + 1):
            for dj in range(-cells, cells + 1):
                for i in self.grid.get((ci + di, cj + dj), []):
                    d = hav(p, self.xy[i])
                    if d <= r:
                        res.append((i, d))
        return res

    def snap(
        self, p: tuple[float, float], r: float = SNAP_KM
    ) -> tuple[int, float] | None:
        c = self.near(p, r)
        return min(c, key=lambda t: t[1]) if c else None

    def snap_class(
        self, p: tuple[float, float], classes: set[str], r: float = SNAP_KM
    ) -> tuple[int, float] | None:
        c = [
            (i, d)
            for i, d in self.near(p, r)
            if any(e[2] in classes for e in self.und.get(i, []))
        ]
        return min(c, key=lambda t: t[1]) if c else self.snap(p, r)

    def snap_flowing(
        self, p: tuple[float, float], r: float = SNAP_KM
    ) -> tuple[int, float] | None:
        c = [(i, d) for i, d in self.near(p, r) if self.out.get(i)]
        return min(c, key=lambda t: t[1]) if c else None

    def route(self, s: int, t: int) -> list[tuple[int, str]] | None:
        """Undirected shortest path; returns [(node, class of edge INTO node)]."""
        dist = {s: 0.0}
        prev: dict[int, tuple[int, str]] = {}
        pq = [(0.0, s)]
        while pq:
            d, u = heapq.heappop(pq)
            if u == t:
                break
            if d > dist[u] or d > 400:
                continue
            for v, w, cls in self.und[u]:
                nd = d + w * ROUTE_WEIGHT.get(cls, 1.0)
                if nd < dist.get(v, math.inf):
                    dist[v] = nd
                    prev[v] = (u, cls)
                    heapq.heappush(pq, (nd, v))
        if t not in dist:
            return None
        path = [(t, prev[t][1] if t in prev else "")]
        while path[-1][0] != s:
            u, _ = prev[path[-1][0]]
            path.append((u, prev[u][1] if u in prev else ""))
        path.reverse()
        return path

    def walk_down(
        self, s: int, max_km: float = WALK_MAX_KM
    ) -> list[tuple[int, str, float]]:
        """Follow the directed network downstream; [(node, edge class, km)]."""
        out = [(s, "", 0.0)]
        seen = {s}
        u, km = s, 0.0
        while km < max_km:
            nxt = self.out.get(u, [])
            nxt = [e for e in nxt if e[0] not in seen]
            if not nxt:
                break
            # prefer continuing on the same way, then rivers, then lakes
            way = self.wayof.get(u)
            nxt.sort(
                key=lambda e: (
                    e[3] != way,
                    {"river": 0, "lake": 1, "gap": 2}.get(e[2], 3),
                    e[1],
                )
            )
            v, d, cls, _ = nxt[0]
            km += d
            seen.add(v)
            out.append((v, cls, km))
            u = v
        return out


# --------------------------------------------------------------- DEM
class Dem:
    def __init__(self, fetch: bool) -> None:
        self.fetch = fetch
        self.path = DEM_DIR / "srtm30m_points.json"
        self.cache: dict[str, float | None] = (
            json.loads(self.path.read_text(encoding="utf-8"))
            if self.path.exists()
            else {}
        )
        self.pending: set[str] = set()

    @staticmethod
    def key(p: tuple[float, float]) -> str:
        return f"{p[0]:.4f},{p[1]:.4f}"

    def want(self, p: tuple[float, float]) -> None:
        k = self.key(p)
        if k not in self.cache:
            self.pending.add(k)

    def resolve(self) -> None:
        if not self.pending:
            return
        if not self.fetch:
            sys.exit(f"{len(self.pending)} DEM points not cached; use --fetch")
        raw_dir = DEM_DIR / "raw"
        raw_dir.mkdir(parents=True, exist_ok=True)
        keys = sorted(self.pending)
        n0 = len(list(raw_dir.glob("*.json")))
        for i in range(0, len(keys), 100):
            chunk = keys[i : i + 100]
            url = f"{OPENTOPO_URL}?locations=" + "|".join(chunk)
            req = urllib.request.Request(url, headers={"User-Agent": USER_AGENT})
            for attempt in range(5):
                try:
                    with urllib.request.urlopen(req, timeout=120) as r:
                        raw = r.read()
                    break
                except OSError:
                    time.sleep(5 * (attempt + 1))
            else:
                sys.exit("OpenTopoData unreachable")
            (raw_dir / f"srtm30m_{n0 + i // 100:04d}.json").write_bytes(raw)
            for k, res in zip(chunk, json.loads(raw)["results"], strict=True):
                ev = res.get("elevation")
                self.cache[k] = float(ev) if isinstance(ev, (int, float)) else None
            self.path.write_text(json.dumps(self.cache), encoding="utf-8")
            time.sleep(1.1)
        self.pending.clear()

    def z(self, p: tuple[float, float]) -> float | None:
        return self.cache.get(self.key(p))


# ------------------------------------------------------- Infotécnica
def utm_to_latlon(east: float, north: float, zone: int) -> tuple[float, float]:
    a, f, k0 = 6378137.0, 1 / 298.257223563, 0.9996
    e2 = f * (2 - f)
    ep2 = e2 / (1 - e2)
    x, y = east - 500000.0, north - 10000000.0
    mu = (y / k0) / (a * (1 - e2 / 4 - 3 * e2**2 / 64 - 5 * e2**3 / 256))
    e1 = (1 - math.sqrt(1 - e2)) / (1 + math.sqrt(1 - e2))
    phi1 = (
        mu
        + (3 * e1 / 2 - 27 * e1**3 / 32) * math.sin(2 * mu)
        + (21 * e1**2 / 16 - 55 * e1**4 / 32) * math.sin(4 * mu)
        + (151 * e1**3 / 96) * math.sin(6 * mu)
    )
    n1 = a / math.sqrt(1 - e2 * math.sin(phi1) ** 2)
    t1 = math.tan(phi1) ** 2
    c1 = ep2 * math.cos(phi1) ** 2
    r1 = a * (1 - e2) / (1 - e2 * math.sin(phi1) ** 2) ** 1.5
    d = x / (n1 * k0)
    lat = phi1 - (n1 * math.tan(phi1) / r1) * (
        d**2 / 2
        - (5 + 3 * t1 + 10 * c1 - 4 * c1**2 - 9 * ep2) * d**4 / 24
        + (61 + 90 * t1 + 298 * c1 + 45 * t1**2 - 252 * ep2 - 3 * c1**2) * d**6 / 720
    )
    lon = (
        d
        - (1 + 2 * t1 + c1) * d**3 / 6
        + (5 - 2 * c1 + 28 * t1 - 3 * c1**2 + 8 * ep2 + 24 * t1**2) * d**5 / 120
    ) / math.cos(phi1)
    return math.degrees(lat), math.degrees(math.radians(zone * 6 - 183) + lon)


def sheet_fields(o: object, prefixes: tuple[str, ...]) -> dict[str, str]:
    """``nombre_concepto -> valor_texto`` of an Infotécnica sheet (first hit)."""
    vals: dict[str, str] = {}
    stack = [o]
    while stack:
        cur = stack.pop()
        if isinstance(cur, dict):
            c = cur.get("nombre_concepto") or ""
            if c.startswith(prefixes) or c in prefixes:
                vals.setdefault(c, str(cur.get("valor_texto") or ""))
            stack.extend(reversed(list(cur.values())))
        elif isinstance(cur, list):
            stack.extend(reversed(cur))
    return vals


def infotec_points() -> dict[str, tuple[float, float]]:
    """normalised central name -> (lat, lon) from the cached unit sheets."""
    units_path = INFOTEC_DIR / "unidades.json"
    if not units_path.exists():
        return {}
    cache = INFOTEC_DIR / "controles" / "cache" / "infotecnica"
    out: dict[str, tuple[float, float]] = {}
    for unit in json.loads(units_path.read_text(encoding="utf-8")):
        nm = unit.get("central_nombre") or ""
        k = norm(nm)
        if k in out:
            continue
        f = cache / f"unidadesgeneradoras{unit['id']}fichastecnicasgeneral.json"
        if not f.exists():
            continue
        vals = {
            k[8:20]: v
            for k, v in sheet_fields(
                json.loads(f.read_text(encoding="utf-8")), ("11.1.39 ",)
            ).items()
        }
        try:
            e = float(vals["Coordenada E"].replace(",", "."))
            n = float(vals["Coordenada N"].replace(",", "."))
            z = int("".join(ch for ch in vals["Zona o Huso "] if ch.isdigit())[:2])
        except (KeyError, ValueError):
            continue
        if 100000 < e < 900000 and 5.0e6 < n < 7.0e6 and z in (18, 19):
            out[k] = utm_to_latlon(e, n, z)
    return out


# ------------------------------------------------ element geography
# Abstract PLP junctions (intakes, canal nodes, irrigation offtakes) and
# plants without an Infotécnica / OSM point.  "manual" = placed by hand on
# the OSM map from the plant layout; rough.
MANUAL = {
    "LMAULE": (-36.0142, -70.5566),  # Río Maule leaves Laguna del Maule
    "B_LaMina": (-35.845, -70.712),
    "B_M_Isla": (-35.8182, -70.7715),  # OSM 'Presa La Mina' (Isla Maule intake)
    "B_C_Isla": (-35.7880, -70.8100),
    "FILT_CIPRESES": (-35.7859, -70.8075),  # Ojos de Agua springs
    "B_Maule": (-35.785, -71.000),
    "Rio_Melado": (-35.870, -71.010),
    "C_Melado": (-35.870, -71.010),
    "CMNTronco": (-35.722, -71.100),
    "BCanelon": (-35.712, -71.125),
    "BPasoNevado": (-35.700, -71.150),
    "BPretilCol": (-35.6527, -71.2696),  # OSM 'Pretil El Colorado'
    "RieCMNA": (-35.700, -71.150),
    "RieCMNB": (-35.6527, -71.2696),
    "RieMelado": (-35.880, -71.150),
    "RieMauleSur": (-35.6614, -71.3550),
    "RieMaitenes": (-35.5982, -71.3558),
    "RieSur123SCDZ": (-35.729, -71.3985),
    "RieMolinosOtros": (-35.6146, -71.5413),
    "RIEGZACO": (-37.3080, -71.6400),
    "CLAJRUCUE": (-37.3063, -71.6449),  # OSM 'Bocatoma' (Rucúe intake)
    "CANECOL": (-37.340, -71.760),
    "CANRUCUE": (-37.340, -71.760),
    "TUCAPEL": (-37.3055, -71.9677),  # OSM 'Bocatoma Tucapel'
    "CANAL_LAJA": (-37.3055, -71.9677),
    "RieSaltos": (-37.2139, -72.4173),
    "RieTucapel": (-37.4229, -72.0817),
    "CANHORN": (-32.890, -70.200),
    "HORNITOS_CH": (-32.9003, -70.2632),
    "CANBLANCO": (-32.930, -70.300),
    "CANACO": (-32.905, -70.330),
    "CANCOLOR": (-32.860, -70.390),
    "CANCHAC": (-32.866, -70.410),
    "RIO_TENO": (-34.930, -70.900),
    "HLH_TINGUIRIRICA": (-34.840, -70.575),
    "HLH_AZUFRE": (-34.810, -70.560),
    "HLC_TINGUIRIRICA": (-34.870, -70.400),
    "HLC_PORTILLO": (-34.850, -70.420),
    "CIPRESES_CHAC": (-34.300, -70.360),
    "A_CHACAYES": (-34.2554, -70.3538),  # OSM 'Bocatoma' on the Cachapoal
    "LOS_LAGOS": (-40.5717, -72.7951),
    "DOS_VALLES_AMPL": (-34.9324, -70.376),
    "DOS_VALLES_AMPL2": (-34.9324, -70.376),
    "LOS_HIERROS_2": (-35.8576, -71.0639),  # OSM 'Central Los Hierros II'
    "ANCOA": (-35.8528, -71.1868),  # unnamed OSM plant on the Río Ancoa (guess)
    "ANTUCO_INTAKE": (-37.2929, -71.4915),  # OSM 'Bocatoma Polcura'
    "ANTUCO_LAJA_INTAKE": (-37.3616, -71.4978),  # OSM 'Bocatoma Laja'
}
DAMS = {  # reservoir outlets (spill / extraction start), OSM dam features
    "COLBUN": (-35.6745, -71.3471),
    "RALCO": (-38.0459, -71.4758),
    "PANGUE": (-37.9111, -71.6119),
    "ANGOSTURA": (-37.7108, -71.8183),
    "RAPEL": (-34.041, -71.5891),
    "PEHUENCHE": (-35.7582, -71.0883),  # Melado dam
    "MACHICURA": (-35.729, -71.3985),
}
LAKE_NAMES = {  # PLP reservoir junction -> OSM water polygon name
    "LMAULE": "Laguna del Maule",
    "CIPRESES": "Laguna La Invernada",
    "PEHUENCHE": "Lago Melado",
    "COLBUN": "Lago Colbún",
    "MACHICURA": "Lago Machicura",
    "ELTORO": "Laguna del Laja",
    "RAPEL": "Lago Rapel",
    "CANUTILLAR": "Lago Chapo",
    "RALCO": "Embalse Ralco",
    "PANGUE": "Embalse Pangue",
    "ANGOSTURA": "Embalse Angostura",
    "PILMAIQUEN": "Lago Puyehue",
}
OTHER_LAKES = ["Lago Calafquén", "Lago Panguipulli", "Lago Pellaifa", "Lago Riñihue"]
# Abstract PLP junction -> physical plant whose site it stands for (used to
# compare a geographic downstream plant with a PLP declared junction).
JUNCTION_SITE = {
    "B_LaMina": "LA_MINA",
    "B_M_Isla": "ISLA",
    "B_C_Isla": "ISLA",
    "FILT_CIPRESES": "OJOS_DE_AGUA",
    "B_Maule": "PEHUENCHE",
    "BCanelon": "COLBUN",
    "CMNTronco": "COLBUN",
    "BPretilCol": "COLBUN",
    "RIEGZACO": "RUCUE",
    "CLAJRUCUE": "RUCUE",
    "CANRUCUE": "RUCUE",
    "TUCAPEL": "LAJA_I",
    "RieSaltos": "LAJA_I",
    "CANAL_LAJA": "EL_DIUTO",
    "CANACO": "LOS_QUILOS",
    "CANCHAC": "CHACABUQUITO",
    "HLH_TINGUIRIRICA": "LA_HIGUERA",
    "HLC_TINGUIRIRICA": "LA_CONFLUENCIA",
    "A_CHACAYES": "CHACAYES",
    "RieSur123SCDZ": "SAN_IGNACIO",
}
OSM_NAME_ALIASES = {"ACONCAGUA": "JUNCAL"}


@dataclass
class Link:
    src: str
    dst: str
    ltype: str  # turbinado | vertimiento | filtracion | extraccion
    gtopt_kind: str  # waterway | turbine | reservoir_spill | proposed_waterway
    element: str
    topology: str = "plp"  # plp | proposed_fix
    pcp: str = ""
    notes: list[str] = field(default_factory=list)
    mode: str = "route"  # route | same_site | tunnel | groundwater | offtake
    a_pt: tuple[float, float] | None = None  # explicit start point
    b_pt: tuple[float, float] | None = None  # explicit end point


PCP_MAP = {
    "LA_MINA": "turbine_LA_MINA",
    "LA_MINA_ver_4_5": "Vert_LA_MINA",
    "CIPRESES": "turbine_CIPRESES_U1..U3",
    "filt_CIPRESES_6_7": "Filt_Inv",
    "B_M_Isla_gen_5_10": "B_M_Isla",
    "B_C_Isla_gen_9_10": "B_C_Isla",
    "B_M_Isla_ver_5_13": "Vert_B_M_Isla",
    "B_C_Isla_ver_9_13": "Vert_B_C_Isla",
    "ISLA": "turbine_ISLA;Post_Isla",
    "ISLA_ver_10_13": "Vert_ISLA",
    "CURILLINQUE": "turbine_CURILLINQUE",
    "CURILLINQUE_ver_11_13": "Vert_CURILLINQUE",
    "LOMA_ALTA": "turbine_LOMA_ALTA",
    "LOMA_ALTA_ver_12_13": "Vert_LOMAALTA",
    "B_Maule_gen_13_21": "B_Maule",
    "B_Maule_ver_13_22": "Vert_B_Maule (PCP: ->COLBUN)",
    "PEHUENCHE": "turbine_PEHUENCHE_U1/U2 (PCP: ->COLBUN)",
    "COLBUN": "turbine_COLBUN_U1/U2",
    "MACHICURA": "turbine_MACHICURA_U1/U2;Post_Machicura",
    "ELTORO": "turbine_EL_TORO_U2..U4 (PCP: ->POLCURA)",
    "filt_ELTORO_37_38": "Filt_Laja (PCP: ->POLCURA)",
    "ANTUCO": "turbine_ANTUCO_U1/U2;Post_Antuco (PCP: ->RUCUE)",
    "RUCUE": "turbine_RUCUE",
    "QUILLECO": "turbine_QUILLECO;Post_Quilleco (PCP: ->LAJA_I)",
    "CLAJRUCUE_ver_43_46": "Vert_RUCUE (PCP: ->LAJA_I)",
    "QUILLECO_ver_45_46": "Vert_QUILLECO (PCP: ->LAJA_I)",
    "RALCO": "turbine_RALCO_U1/U2",
    "RALCO_extrac_2_65_66": "Caudal_Eco_Ralco",
    "PANGUE": "turbine_PANGUE_U1/U2;Post_Pangue;Vert_PANGUE",
    "LMAULE_gen_1_2": "Ext_Maule (PCP: L_Maule->LA_MINA)",
}
# Links whose geometry is not a waterway reach.
MODE_OVERRIDE = {
    "LMAULE_gen_1_2": "tunnel",  # lake intake -> Los Cóndores pressure tunnel
    "B_Maule_gen_13_21": "tunnel",  # Maule-Melado transfer tunnel
    "CIPRESES": "same_site",
    "OJOS_DE_AGUA": "same_site",
    "OJOS_DE_AGUA_ver_8_9": "same_site",
    "FILT_CIPRESES_gen_7_8": "same_site",
    "Rio_Melado_gen_14_15": "same_site",
    "C_Melado_ver_15_16": "same_site",
    "COLBUN": "same_site",  # tailrace into Lago Machicura
    "RALCO": "same_site",  # powerhouse discharges into Embalse Pangue
    "RALCO_extrac_2_65_66": "same_site",  # dam-toe Palmucho
    "COLBUN_extrac_0_28_29": "same_site",
    "COLBUN_extrac_1_28_26": "same_site",
    "PILMAIQUEN": "route",
    "DOS_VALLES": "same_site",
    "DOS_VALLES_AMPL": "same_site",
    "DOS_VALLES_ver_169_170": "same_site",
    "DOS_VALLES_AMPL_ver_170_171": "same_site",
    "CANUTILLAR": "same_site",
}


def links_from_case(case: dict, cen: dict[str, Central]) -> list[Link]:
    s = case["system"]
    out: list[Link] = []
    for w in s.get("waterway_array", []):
        if not w.get("junction_b"):
            continue
        nm = w["name"]
        lt = (
            "filtracion"
            if nm.startswith("filt_")
            else "extraccion"
            if "_extrac_" in nm
            else "vertimiento"
            if "_ver_" in nm
            else "turbinado"
        )
        mode = "groundwater" if lt == "filtracion" else "route"
        out.append(
            Link(w["junction_a"], w["junction_b"], lt, "waterway", nm, mode=mode)
        )
    for t in s.get("turbine_array", []):
        if t.get("junction_a") and t.get("junction_b"):
            out.append(
                Link(
                    t["junction_a"], t["junction_b"], "turbinado", "turbine", t["name"]
                )
            )
    for r in s.get("reservoir_array", []):
        if r.get("spill_junction"):
            out.append(
                Link(
                    r["junction"],
                    r["spill_junction"],
                    "vertimiento",
                    "reservoir_spill",
                    r["name"],
                )
            )
    drains = {j["name"] for j in s.get("junction_array", []) if j.get("drain")}
    for lk in out:
        lk.mode = MODE_OVERRIDE.get(lk.element, lk.mode)
        lk.pcp = PCP_MAP.get(lk.element, "")
        if lk.dst in drains and lk.dst.startswith("Rie"):
            lk.mode = "offtake"
    _ = cen
    return out


def plp_declared(
    cen: dict[str, Central], filt: list[tuple[str, str]], extr: list[tuple[str, str]]
) -> set[tuple[str, str, str]]:
    byidx = {c.idx: c.name for c in cen.values()}
    dec = set()
    for c in cen.values():
        if c.serhid:
            dec.add((c.name, byidx.get(c.serhid, str(c.serhid)), "turbinado"))
        if c.server:
            dec.add((c.name, byidx.get(c.server, str(c.server)), "vertimiento"))
    for a, b in filt:
        dec.add((a, b, "filtracion"))
    for a, b in extr:
        dec.add((a, b, "extraccion"))
    return dec


# ------------------------------------------------------------- profile
def manning_v(q: float, n: float, s: float) -> float:
    q = max(q, 0.5)
    s = max(s, 0.0003)
    b = WIDTH_COEF * math.sqrt(q)
    h = (q * n / (b * math.sqrt(s))) ** 0.6
    return min(V_MAX, max(V_MIN, q / (b * h)))


def river_class(s: float) -> tuple[str, float]:
    if s >= S_STEEP:
        return "river-steep", N_STEEP
    if s >= S_FOOT:
        return "river-foothill", N_FOOT
    return "river-valley", N_VALLEY


def resample(
    path_xy: list[tuple[float, float]], classes: list[str]
) -> list[tuple[tuple[float, float], float, str]]:
    """Points every SAMPLE_KM with cumulative km and the class of the piece."""
    pts = [(path_xy[0], 0.0, classes[1] if len(classes) > 1 else "river")]
    km = 0.0
    carry = 0.0
    for (a, b), cls in zip(itertools.pairwise(path_xy), classes[1:], strict=False):
        d = hav(a, b)
        t = SAMPLE_KM - carry
        while t < d:
            f = t / d
            pts.append(
                ((a[0] + f * (b[0] - a[0]), a[1] + f * (b[1] - a[1])), km + t, cls)
            )
            t += SAMPLE_KM
        carry = d - (t - SAMPLE_KM)
        km += d
    pts.append((path_xy[-1], km, classes[-1] or "river"))
    return pts


@dataclass
class Profile:
    km: list[float]
    z: list[float]
    cls: list[str]  # class of the piece ending at point i
    segs: list[tuple[str, float, float, float]]  # class, km0, km1, slope


def build_profile(samples: list, dem: Dem) -> Profile:
    km = [s[1] for s in samples]
    zr = [dem.z(s[0]) for s in samples]
    z: list[float] = []
    last = next((v for v in zr if v is not None), 0.0)
    for v in zr:
        last = v if v is not None else last
        z.append(last)
    # water surface: running minimum outside lakes / pressurised reaches
    zw = []
    cur = z[0]
    for i, v in enumerate(z):
        c = samples[i][2]
        cur = min(cur, v) if c not in ("tunnel", "penstock") else cur
        zw.append(cur)
    base = []
    for smp in samples:
        c = smp[2]
        c = {"gap": "river", "": "river"}.get(c, c)
        base.append(c)
    # slope over a 3 km window of the water-surface profile
    cls = []
    for i, c in enumerate(base):
        if c != "river":
            cls.append(c)
            continue
        j0 = i
        while j0 > 0 and km[i] - km[j0] < 1.5:
            j0 -= 1
        j1 = i
        while j1 < len(km) - 1 and km[j1] - km[i] < 1.5:
            j1 += 1
        dk = (km[j1] - km[j0]) * 1000.0
        s = (zw[j0] - zw[j1]) / dk if dk > 0 else 0.0
        cls.append(river_class(s)[0])
    # merge into segments, absorbing river pieces shorter than 1 km
    segs: list[list] = []
    for i in range(1, len(km)):
        c = cls[i]
        if segs and segs[-1][0] == c:
            segs[-1][2] = km[i]
            segs[-1][4] = i
        else:
            segs.append([c, km[i - 1], km[i], i - 1, i])
    merged: list[list] = []
    for sg in segs:
        if (
            merged
            and sg[0].startswith("river")
            and merged[-1][0].startswith("river")
            and (sg[2] - sg[1] < 1.0)
        ):
            merged[-1][2], merged[-1][4] = sg[2], sg[4]
        else:
            merged.append(sg)
    out = []
    for c, k0, k1, i0, i1 in merged:
        dk = (k1 - k0) * 1000.0
        s = (zw[i0] - zw[i1]) / dk if dk > 0 else 0.0
        if c.startswith("river"):
            c = river_class(s)[0]
        out.append((c, k0, k1, s))
    return Profile(km, z, cls, out)


def tau_of(profile: Profile, q: float) -> tuple[float, float, float]:
    t = tlo = thi = 0.0
    for c, k0, k1, s in profile.segs:
        L = (k1 - k0) * 1000.0
        if c.startswith("river"):
            _, n = river_class(s)
            v = manning_v(q, n, s)
            t += L / v
            tlo += L / (CELERITY * v)
            thi += L / manning_v(q * Q_LOW_FACTOR, n * N_HIGH_FACTOR, s)
        elif c == "canal":
            t += L / CANAL_V[1]
            tlo += L / CANAL_V[0]
            thi += L / CANAL_V[2]
        elif c == "tunnel":
            t += L / CANAL_V[1]
            thi += L / CANAL_V[2]
    return t / 3600.0, tlo / 3600.0, thi / 3600.0


LAJA = {
    "ELTORO",
    "ABANICO",
    "ANTUCO",
    "RIEGZACO",
    "CANECOL",
    "CANRUCUE",
    "CLAJRUCUE",
    "RUCUE",
    "QUILLECO",
    "TUCAPEL",
    "CANAL_LAJA",
    "RieSaltos",
    "LAJA_I",
    "EL_DIUTO",
    "RieTucapel",
    "ANTUCO_INTAKE",
}
BIOBIO = {
    "RALCO",
    "PALMUCHO",
    "PANGUE",
    "ANGOSTURA",
    "PEUCHEN",
    "MAMPIL",
    "LLAUQUEREO",
    "QUILLAILEO",
    "EL_MIRADOR",
    "BOQUIAMARGO",
}


# Rapel basin by sub-basin: "Rapel" alone would be read as the Rapel
# plant / reservoir (a PLP embalse, never a pond).
CACHAPOAL = {
    "CHACAYES",
    "A_CHACAYES",
    "CIPRESES_CHAC",
    "CIPRESILLOS",
    "COYA",
    "SAUZAL",
    "SAUZALITO",
}
TINGUIRIRICA = {
    "LA_HIGUERA",
    "LA_CONFLUENCIA",
    "HLC_PORTILLO",
    "HLC_TINGUIRIRICA",
    "HLH_AZUFRE",
    "HLH_TINGUIRIRICA",
    "EL_PASO",
    "PALACIOS",
    "PIEDRAS_NEGRAS",
    "PUNTA_DEL_VIENTO",
    "DON_EUGENIO",
    "CORRALES",
    "SAN_ANDRES",
    "CONVENTO_VIEJO",
    "RIO_TENO",
    "DOS_VALLES",
    "DOS_VALLES_AMPL",
    "DOS_VALLES_AMPL2",
}
CACHAPOAL_SOUTH_LAT = -34.45  # north of it: Cachapoal; south: Tinguiririca


def rapel_sub_basin(name: str, lat: float | None) -> str:
    """Sub-basin label of a plant in the Rapel basin."""
    if name == "RAPEL":
        return "Rapel"
    if name in CACHAPOAL:
        return "Cachapoal"
    if name in TINGUIRIRICA:
        return "Tinguiririca"
    if lat is None:
        return "Cachapoal/Tinguiririca"
    return "Cachapoal" if lat > CACHAPOAL_SOUTH_LAT else "Tinguiririca"


def basin_of(name: str, p: tuple[float, float] | None) -> str:
    if name in CACHAPOAL or name in TINGUIRIRICA or name == "RAPEL":
        return rapel_sub_basin(name, None)
    if name in LAJA:
        return "Laja"
    if name in BIOBIO:
        return "Biobío"
    if p is None:
        return ""
    lat = p[0]
    for lim, b in (
        (-33.2, "Aconcagua"),
        (-34.0, "Maipo"),
        (-35.0, "Rapel"),
        (-36.3, "Maule"),
        (-37.0, "Itata"),
        (-37.45, "Laja"),
        (-38.5, "Biobío"),
        (-39.4, "Toltén"),
        (-40.2, "Valdivia"),
        (-40.9, "Bueno"),
    ):
        if lat > lim:
            return rapel_sub_basin(name, lat) if b == "Rapel" else b
    return "Chiloé/Llanquihue (Chapo, Petrohué)"


def generating_downstream(name: str, cen: dict[str, Central]) -> Central | None:
    """First element at/after ``name`` that generates (Rendi != 1) or stores."""
    byidx = {c.idx: c for c in cen.values()}
    seen = set()
    cur = cen.get(name)
    while cur and cur.name not in seen:
        seen.add(cur.name)
        if cur.kind == "embalse" or cur.barra > 0:
            return cur
        cur = byidx.get(cur.serhid)
    return None


POND_HOURS: dict[str, float] = {}  # filled from the Infotécnica pond sheets
POND_VOL: dict[str, float] = {}  # [m3], same plants as POND_HOURS

# Public operator data that overrides a missing / mis-scaled Infotécnica
# pond value: plant -> (usable volume [m3], source).
PUBLIC_PONDS: dict[str, tuple[float, str]] = {
    "ANGOSTURA": (
        6.41e6,
        (
            "641 ha at the normal level 317 m a.s.l. (Colbún EIA as quoted by "
            "CIPER, https://www.ciperchile.cl/?p=2099; SMA inspection "
            "https://snifa.sma.gob.cl/General/Descargar/1404180489) x ~1 m "
            "operating band ('la cota del embalse no variará más de un metro', "
            "https://www.mch.cl/colbun-pone-operar-angostura-la-mayor-"
            "hidroelectrica-de-embalse-en-10-anos/); Infotécnica 13.1.6 says "
            "6733 [m3], consistent with 6733 x 10^3 m3 (675 ha x 1 m, SMA "
            "1104009485): unit slip"
        ),
    ),
}


def relevance(
    dst: str, tau: float, cen: dict[str, Central], q_up: float | None = None
) -> tuple[str, str, float, float, float, float]:
    """(relevance, downstream plant, storage h at Qmax, rendi, qmax, MWh).

    MWh shifted = downstream Rendi x min(q_up, downstream Qmax) x tau: the
    water in transit is what the UPSTREAM element releases (``q_up``, its
    Qmax), capped by what the downstream plant can turbine.
    """
    g = generating_downstream(dst, cen)
    if g is None:
        return (
            "negligible" if tau < 1.0 else "n/a (no generation downstream)",
            "",
            0.0,
            0.0,
            0.0,
            0.0,
        )
    store_h = g.vmax_m3 / (g.qmax * 3600.0) if g.vmax_m3 > 0 and g.qmax > 0 else 0.0
    store_h = max(store_h, POND_HOURS.get(g.name, 0.0))
    q_in = g.qmax if q_up is None else min(q_up, g.qmax)
    rendi = g.rendi
    mwh = rendi * q_in * tau
    if tau < 1.0:
        rel = "negligible"
    elif store_h >= max(24.0, tau) or (
        # a regulation pond absorbs the delay if it holds the water in
        # transit: V >= q_in x tau
        g.name in POND_VOL and POND_VOL[g.name] >= q_in * tau * 3600.0
    ):
        rel = "marginal"
    else:
        rel = "relevant"
    return rel, g.name, store_h, rendi, g.qmax, mwh


def half(x: float) -> float:
    return round(x * 2.0) / 2.0


def plot_profile(path: Path, title: str, prof: Profile) -> None:
    import matplotlib  # pylint: disable=import-outside-toplevel  # lazy: --no-plots

    matplotlib.use("Agg")
    import matplotlib.pyplot as plt  # pylint: disable=import-outside-toplevel

    fig, ax = plt.subplots(figsize=(8, 3.2), dpi=110)
    ax.plot(prof.km, prof.z, color="#9c9c9c", linewidth=1.0, zorder=1)
    seen = set()
    for c, k0, k1, s in prof.segs:
        xs = [k for k in prof.km if k0 <= k <= k1]
        zs = [z for k, z in zip(prof.km, prof.z, strict=True) if k0 <= k <= k1]
        if len(xs) < 2:
            continue
        lab = None if c in seen else c
        seen.add(c)
        ax.plot(xs, zs, color=CLASS_COLORS.get(c, "#555555"), linewidth=2.0, label=lab)
        _ = s
    ax.set_xlabel("distance along path [km]")
    ax.set_ylabel("elevation SRTM30 [m]")
    ax.set_title(title, fontsize=9)
    ax.grid(color="#e6e6e6", linewidth=0.6)
    for sp in ("top", "right"):
        ax.spines[sp].set_visible(False)
    ax.legend(fontsize=7, frameon=False, loc="upper right")
    fig.tight_layout()
    fig.savefig(path)
    plt.close(fig)


# ------------------------------------------------------------- main
@dataclass
class Ctx:
    net: Net
    dem: Dem
    pts: dict[str, tuple[tuple[float, float], str]]
    lake_rings: dict[str, list]
    cen: dict[str, Central]


def element_point(ctx: Ctx, name: str) -> tuple[tuple[float, float], str] | None:
    return ctx.pts.get(name)


def outlet_point(
    ctx: Ctx, lk: Link, target: tuple[float, float]
) -> tuple[tuple[float, float], str] | None:
    """Start of a link: plant tailrace, dam or lake outlet."""
    if lk.ltype in ("vertimiento", "extraccion") and lk.src in DAMS:
        return DAMS[lk.src], "OSM dam"
    lake = LAKE_NAMES.get(lk.src)
    if (
        lake
        and lake in ctx.lake_rings
        and (lk.ltype != "turbinado" or lk.src not in ctx.pts)
    ):
        rings = ctx.lake_rings[lake]
        best = min((q for r in rings for q in r), key=lambda q: hav(q, target))
        return best, f"OSM {lake} shore nearest the target"
    return element_point(ctx, lk.src)


def inlet_point(ctx: Ctx, lk: Link) -> tuple[tuple[float, float], str, str] | None:
    """End of a link: intake / reservoir (with the lake polygon to drop)."""
    if lk.dst == "ANTUCO":
        key = "ANTUCO_LAJA_INTAKE" if lk.src == "ABANICO" else "ANTUCO_INTAKE"
        return MANUAL[key], "OSM bocatoma", ""
    lake = LAKE_NAMES.get(lk.dst, "")
    if lake and lk.dst in DAMS:
        return DAMS[lk.dst], "OSM dam", lake
    p = element_point(ctx, lk.dst)
    if p is None:
        return None
    return p[0], p[1], lake if lake in ctx.lake_rings else ""


# Hand-checked topology cases (OSM canal geometry read link by link).  Each
# entry: plant -> (verdict, geographic upstream/downstream, evidence, fix,
# proposed link (src, dst, a_pt, b_pt) or None).
MANUAL_TOPO = {
    # Duqueco (Biobío): resolved by hand from the OSM way order of Río
    # Duqueco (way 360973312, drawn downstream): Peuchen restitution (node 0)
    # -> Mampil headrace intake (node 50, canal way 665954129) -> Mampil
    # restitution (node 317, tailrace 779419728) -> mouth of Estero Los
    # Padres (node 343, way 1575616641) -> mouth of Estero Mámpil (node 348).
    "MAMPIL": (
        "OK (no modelled element downstream; fed by PEUCHEN, see PEUCHEN)",
        (
            "upstream: headrace canal from Río Duqueco 1.7 km below the "
            "PEUCHEN restitution; downstream: Río Duqueco -> Biobío below "
            "ANGOSTURA (no modelled plant)"
        ),
        (
            "OSM Río Duqueco way 360973312 node order: PEUCHEN restitution "
            "(0) -> Mampil headrace intake (50; canal 665954129, 8 km) -> "
            "penstock 779419729 -> Mampil (-37.5365,-71.7077) -> tailrace "
            "779419728 (317) -> Estero Los Padres mouth (343).  Duqueco "
            "joins the Biobío at -37.585,-72.148, downstream of ANGOSTURA"
        ),
        "none for MAMPIL (the PEUCHEN -> MAMPIL link is proposed under PEUCHEN)",
        None,
    ),
    "LOS_PADRES": (
        "OK (independent: Estero Los Padres enters Río Duqueco below MAMPIL)",
        (
            "downstream: Estero Los Padres -> Río Duqueco 0.6 km below the "
            "MAMPIL restitution -> Biobío below ANGOSTURA (no modelled plant)"
        ),
        (
            "Infotécnica plant -37.5283,-71.7059 on OSM 'Estero Los Padres' "
            "(way 1575616641, -37.503,-71.647 -> mouth -37.5282,-71.7130); "
            "the mouth is node 343 of Río Duqueco, after the Mampil tailrace "
            "(node 317): neither plant feeds the other"
        ),
        "",
        None,
    ),
    "MARIA_ELENA": (
        (
            "OK (same Infotécnica point as LOS_PADRES: Estero Los Padres, "
            "independent of MAMPIL)"
        ),
        "downstream: Estero Los Padres -> Río Duqueco below MAMPIL",
        (
            "Infotécnica 11.1.39 gives the same coordinates as LOS_PADRES "
            "(-37.5283,-71.7059); 0.3 m3/s; mouth below the Mampil tailrace"
        ),
        "",
        None,
    ),
    "MARIPOSAS": (
        "missing series (fed by a Colbún canal drained in PLP)",
        (
            "upstream: Canal Maule Norte Alto (from Lago Colbún, PLP BPasoNevado "
            "-> RieCMNA drain); downstream: Canal Mariposas Alto (irrigation, "
            "no modelled plant)"
        ),
        (
            "OSM 'Canal Maule Norte Alto' (way flows -35.626,-71.264 -> "
            "-35.597,-71.262) ends at the plant; penstock 'Canal Mariposas Alto' "
            "(pipeline) + canal 'Canal Mariposas Alto' leave it westward "
            "(-35.596,-71.264 -> -35.569,-71.330); Infotécnica plant at "
            "-35.5958,-71.2637, SRTM 428 m"
        ),
        (
            "override: route BPasoNevado turbined flow (today -> RieCMNA drain) "
            "into MARIPOSAS, MARIPOSAS turbined+spill -> drain; set MARIPOSAS "
            "own inflow series to the non-canal remainder (likely 0) to avoid "
            "counting the canal water twice"
        ),
        ("BPasoNevado", "MARIPOSAS", (-35.6527, -71.2696), None),
    ),
    "LIRCAY": (
        "missing series (fed by a Colbún canal drained in PLP)",
        (
            "upstream: Canal Maule Norte Bajo (from Lago Colbún, PLP BPretilCol "
            "-> RieCMNB drain) + Río Lircay; downstream: Canal Maule Bajo "
            "(irrigation)"
        ),
        (
            "OSM 'Canal Maule Norte Bajo' (-35.647,-71.262 -> -35.542,-71.264) "
            "ends in pressurised conduits into the plant (-35.5377,-71.2616); "
            "tailrace 'Canal Maule Bajo' northward (-35.537,-71.261 -> "
            "-35.475,-71.272)"
        ),
        (
            "override: route BPretilCol turbined flow (today -> RieCMNB drain) "
            "into LIRCAY; LIRCAY inflow series = Río Lircay part only"
        ),
        ("BPretilCol", "LIRCAY", (-35.6527, -71.2696), None),
    ),
}


def declared_downstream(name: str, cen: dict[str, Central], hops: int = 4) -> set[str]:
    byidx = {c.idx: c.name for c in cen.values()}
    out: set[str] = set()
    frontier = [name]
    for _ in range(hops):
        nxt = []
        for n in frontier:
            c = cen.get(n)
            if not c:
                continue
            for j in (c.serhid, c.server):
                if j and j in byidx:
                    t = byidx[j]
                    if t not in out:
                        out.add(t)
                        out.add(JUNCTION_SITE.get(t, t))
                        nxt.append(t)
        frontier = nxt
    return out


def topology_review(
    ctx: Ctx, links: list[Link], declared: set[tuple[str, str, str]]
) -> tuple[list[dict], list[Link]]:
    """Walk downstream from every plant; compare with PLP declared links."""
    cen, pts, net = ctx.cen, ctx.pts, ctx.net
    real = [
        c
        for c in cen.values()
        if c.name in pts
        and not c.name.startswith(("Rie", "B_", "CAN", "HLH_", "HLC_"))
        and pts[c.name][1].startswith(("Infotecnica", "OSM"))
    ]
    site_pts = [(c.name, pts[c.name][0]) for c in real]
    byidx = {c.idx: c.name for c in cen.values()}
    rows: list[dict] = []
    proposed: list[Link] = []
    for c in sorted(real, key=lambda c: c.idx):
        p0 = pts[c.name][0]
        ctx.dem.want(p0)
        sn = net.snap_flowing(p0)
        hits: list[tuple[str, float]] = []
        note = ""
        if sn is None:
            note = "no flowing OSM waterway within 2.5 km"
        else:
            walk = net.walk_down(sn[0])
            prev = sn[0]
            for node, ecls, km in walk[1:]:
                q = net.xy[node]
                hit = ""
                if ecls == "lake":
                    lake = net.lake_of_edge.get((prev, node), "")
                    hit = next((r for r, ln in LAKE_NAMES.items() if ln == lake), "")
                    hit = "" if hit == c.name else hit
                if not hit:
                    for other, op in site_pts:
                        if (
                            other == c.name
                            or hav(op, p0) < SAME_SITE_KM
                            or abs(op[0] - q[0]) > 0.02
                            or abs(op[1] - q[1]) > 0.025
                        ):
                            continue
                        if hav(op, q) < HIT_KM:
                            hit = other
                            break
                prev = node
                if hit and hit not in [h for h, _ in hits]:
                    hits.append((hit, km))
                    if len(hits) == 3:
                        break
            if not hits:
                note = f"walk ended after {walk[-1][2]:.0f} km, no modelled plant met"
        same = sorted(
            {o for o, op in site_pts if o != c.name and hav(op, p0) < SAME_SITE_KM}
        )
        dec = declared_downstream(c.name, cen)
        plp_h = byidx.get(c.serhid, "") if c.serhid else ""
        plp_v = byidx.get(c.server, "") if c.server else ""
        fix = ""
        prop: (
            tuple[str, str, tuple[float, float] | None, tuple[float, float] | None]
            | None
        )
        if c.name in MANUAL_TOPO:
            verdict, geo_txt, evidence, fix, prop = MANUAL_TOPO[c.name]
            geo_dn = geo_txt
        else:
            prop = None
            geo_dn = "; ".join(f"{h} ({k:.1f} km)" for h, k in hits)
            evidence = (
                "directed OSM waterway walk from the plant (Geofabrik "
                "2026-12-07)" + (f"; {note}" if note else "")
            )
            if not hits:
                verdict = (
                    "OK (declared target is an irrigation offtake / drain)"
                    if dec and all(t.startswith("Rie") for t in dec if t in cen)
                    else "unverified (no OSM path to the declared target; see "
                    "the travel-time route)"
                    if dec
                    else "OK (no modelled element downstream)"
                )
            elif any(h in dec for h, _ in hits):
                verdict = "OK"
            elif not dec:
                h1, k1 = hits[0]
                tgt = cen.get(h1)
                verdict = "missing series" + (
                    " / double-count risk" if tgt and tgt.kind != "embalse" else ""
                )
                fix = (
                    f"override: {c.name} turbined+spill -> {h1}; subtract the "
                    f"{c.name} inflow series from the {h1} inflow (else the "
                    "water is counted twice)"
                    if tgt and tgt.kind != "embalse"
                    else f"override: {c.name} turbined+spill -> {h1}"
                )
                if k1 <= 80.0:
                    prop = (c.name, h1, None, None)
            else:
                verdict = "check (geographic downstream differs from PLP)"
                fix = "review by hand: " + ", ".join(h for h, _ in hits)
        if same:
            verdict += f"; shares site with {', '.join(same)}"
        if prop:
            src, dst, apt, bpt = prop
            sc, dc = cen.get(src), cen.get(dst)
            wname = f"{src}_gen_{sc.idx}_{dc.idx}" if sc and dc else f"{src}_gen_{dst}"
            lk = Link(
                src,
                dst,
                "turbinado",
                "proposed_waterway",
                wname,
                topology="proposed_fix",
                a_pt=apt,
                b_pt=bpt,
            )
            lk.notes.append(f"exists only under the override ({verdict})")
            proposed.append(lk)
        rows.append(
            {
                "basin": basin_of(c.name, p0),
                "plant": c.name,
                "plp_kind": c.kind,
                "qmax_m3s": round(c.qmax, 1),
                "plp_turbined_to": plp_h,
                "plp_spill_to": plp_v,
                "geo_downstream": geo_dn,
                "verdict": verdict,
                "evidence": evidence,
                "proposed_fix": fix,
                "lat": round(p0[0], 5),
                "lon": round(p0[1], 5),
                "point_source": pts[c.name][1],
            }
        )
    pairs = {(lk.src, lk.dst) for lk in proposed}
    mutual = {lk.src for lk in proposed if (lk.dst, lk.src) in pairs}
    proposed = [lk for lk in proposed if lk.src not in mutual]
    for r in rows:
        if r["plant"] in mutual:
            r["verdict"] = "check (adjacent plants, each walk meets the other)"
            r["proposed_fix"] = "review by hand (flow direction ambiguous)"
    _ = (links, declared)
    return rows, proposed


def compute_link(ctx: Ctx, lk: Link, q: float) -> dict:  # pylint: disable=unused-argument
    row: dict = {"length_km": 0.0, "drop_m": 0.0, "profile": None, "src": set()}
    if lk.mode in ("same_site", "groundwater", "offtake", "tunnel"):
        row["tau"] = (0.0, 0.0, 0.0)
        row["classes"] = {
            "same_site": "same site / tailrace into intake or lake",
            "groundwater": "groundwater filtration (no surface reach)",
            "offtake": "irrigation offtake (water leaves the system)",
            "tunnel": "pressure tunnel",
        }[lk.mode]
        row["confidence"] = "medium" if lk.mode != "offtake" else "n/a"
        return row
    inl = inlet_point(ctx, lk)
    if inl is None:
        row.update(tau=(0.0, 0.0, 0.0), classes="no location", confidence="low")
        lk.notes.append(f"no location for {lk.dst}")
        return row
    b, bsrc, end_lake = inl
    if lk.b_pt:
        b, bsrc = lk.b_pt, "manual (OSM map)"
    outl = (lk.a_pt, "manual (OSM map)") if lk.a_pt else outlet_point(ctx, lk, b)
    if outl is None:
        row.update(tau=(0.0, 0.0, 0.0), classes="no location", confidence="low")
        lk.notes.append(f"no location for {lk.src}")
        return row
    a, asrc = outl
    row["src"].update({asrc.split(" ", maxsplit=1)[0], bsrc.split(" ", maxsplit=1)[0]})
    if lk.ltype == "vertimiento":
        sa = ctx.net.snap_class(a, {"river"})
        sb = ctx.net.snap_class(b, {"river"})
    else:
        sa, sb = ctx.net.snap(a), ctx.net.snap(b)
    path = ctx.net.route(sa[0], sb[0]) if sa and sb else None
    if hav(a, b) < 0.3:
        row.update(
            tau=(0.0, 0.0, 0.0),
            classes="same site / tailrace into intake or lake",
            confidence="medium",
        )
        return row
    if path is not None:
        plen = sum(
            hav(ctx.net.xy[u], ctx.net.xy[v])
            for (u, _), (v, _) in itertools.pairwise(path)
        )
        if plen > 3.0 * hav(a, b) + 5.0:
            lk.notes.append(
                f"OSM route {plen:.0f} km vs straight {hav(a, b):.0f} km: rejected"
            )
            path = None
    if path is None or sa is None or sb is None:
        L = hav(a, b)
        cls0 = "canal" if lk.ltype == "turbinado" and L < 20 else "river"
        xy = [a, b]
        classes = ["", cls0]
        if L >= 0.3:
            lk.notes.append("FALLBACK straight line (no OSM waterway route)")
            xy = [a, b]
        conf = "low"
    else:
        xy = [ctx.net.xy[n] for n, _ in path]
        classes = [c for _, c in path]
        # lake passage: lake bridge edges and pieces inside the end lake
        rings = ctx.lake_rings.get(end_lake)
        for i in range(1, len(xy)):
            if classes[i] == "lake":
                continue
            mid = ((xy[i - 1][0] + xy[i][0]) / 2, (xy[i - 1][1] + xy[i][1]) / 2)
            if rings and ring_inside(mid, rings):
                classes[i] = "lake"
        xy = [a, *xy, b]
        classes = ["", "gap", *classes[1:], "gap"]
        row["src"].add("OSM-waterways")
        conf = "medium" if max(sa[1], sb[1]) < 1.0 else "low"
        if max(sa[1], sb[1]) >= 1.0:
            lk.notes.append(f"snap {sa[1]:.1f}/{sb[1]:.1f} km")
    samples = resample(xy, classes)
    for s in samples:
        ctx.dem.want(s[0])
    row["samples"] = samples
    row["confidence"] = conf
    return row


def finish_link(ctx: Ctx, row: dict, q: float) -> None:
    samples = row.get("samples")
    if not samples:
        return
    prof = build_profile(samples, ctx.dem)
    row["profile"] = prof
    row["length_km"] = sum(k1 - k0 for c, k0, k1, _ in prof.segs if c != "lake")
    row["drop_m"] = prof.z[0] - prof.z[-1]
    row["tau"] = tau_of(prof, q)
    agg: dict[str, float] = defaultdict(float)
    for c, k0, k1, _ in prof.segs:
        agg[c] += k1 - k0
    row["classes"] = "; ".join(f"{c} {v:.1f} km" for c, v in agg.items() if v >= 0.05)
    row["src"].add("SRTM30m")


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--fetch", action="store_true", help="download missing DEM")
    ap.add_argument("--no-plots", action="store_true")
    ap.add_argument("--out", type=Path, default=OUT_DEFAULT)
    ap.add_argument("--cases-dir", type=Path, default=None)
    ap.add_argument(
        "--profiles-dir",
        type=Path,
        default=PROFILES_DEFAULT,
        help="where the per-link profile PNGs go (default: the data cache, "
        "never the repo; the committed key profiles in docs/ are not touched)",
    )
    ap.add_argument(
        "--ponds-manual",
        type=Path,
        default=MANUAL_PONDS_DEFAULT,
        help="hand-curated, cited pond volumes / production factors (CSV)",
    )
    ap.add_argument(
        "--ponds-only",
        action="store_true",
        help="only regenerate regulation_ponds.csv/md and "
        "real_production_factors.csv (no OSM / DEM pass)",
    )
    args = ap.parse_args()

    cases = args.cases_dir or Path(os.environ.get("GTOPT_CASES_DIR") or CASES_FALLBACK)
    if args.ponds_only:
        ponds_only(cases, args.out, args.ponds_manual)
        return
    src_dir = cases / CASE_REL / "source"
    case = json.loads(
        (cases / CASE_REL / "case" / "gtopt_case_2y.json").read_text(encoding="utf-8")
    )
    cen = parse_plpcnfce(src_dir / "plpcnfce.dat.xz")
    filt = parse_named_pairs(src_dir / "plpfilemb.dat.xz", "Nombre de embalse")
    extr = parse_named_pairs(src_dir / "plpextrac.dat.xz", "central de extraccion")

    geo = load_geo()
    lake_rings = {
        n: geo.lakes[n] for n in {*LAKE_NAMES.values(), *OTHER_LAKES} if n in geo.lakes
    }
    net = Net(geo, lake_rings)
    dem = Dem(args.fetch)

    # points: Infotécnica > OSM plant name > manual
    info = infotec_points()
    osm_by: dict[str, tuple[float, float]] = {}
    for nm, c, _ in geo.plants:
        osm_by.setdefault(norm(nm), c)
    pts: dict[str, tuple[tuple[float, float], str]] = {}
    for name in cen:
        k = norm(OSM_NAME_ALIASES.get(name, name))
        if k in info:
            pts[name] = (info[k], "Infotecnica 11.1.39")
        elif k in osm_by:
            pts[name] = (osm_by[k], "OSM power=plant")
    for name, p in MANUAL.items():
        pts.setdefault(name, (p, "manual (OSM map)"))
    ctx = Ctx(net, dem, pts, lake_rings, cen)

    links = links_from_case(case, cen)
    declared = plp_declared(cen, filt, extr)
    case_set = {(lk.src, lk.dst, lk.ltype) for lk in links}

    pond_rows, pf_rows = regulation_ponds(cen, pts, args.ponds_manual)
    topo_rows, proposed = topology_review(ctx, links, declared)
    links += proposed

    # -------------------------------------------------- travel times
    rows = []
    for lk in links:
        q = cen[lk.src].qmax if lk.src in cen else Q_DEFAULT
        rows.append((lk, q, compute_link(ctx, lk, q)))
    dem.resolve()
    for _, q, row in rows:
        finish_link(ctx, row, q)
    for tr in topo_rows:
        tr["elev_m"] = dem.z((tr["lat"], tr["lon"]))
    _ = case_set

    args.out.mkdir(parents=True, exist_ok=True)
    args.profiles_dir.mkdir(parents=True, exist_ok=True)
    if not args.no_plots:
        for old in args.profiles_dir.glob("L*.png"):
            old.unlink()
    out_rows = []
    for i, (lk, q, row) in enumerate(rows, 1):
        t, tlo, thi = row["tau"]
        lid = f"L{i:03d}"
        if row.get("profile") and not args.no_plots:
            plot_profile(
                args.profiles_dir / f"{lid}_{lk.element}.png",
                f"{lid} {lk.src} -> {lk.dst} ({lk.ltype}, {lk.element}): "
                f"{row['length_km']:.1f} km, tau {t:.1f} h",
                row["profile"],
            )
        L = row["length_km"]
        out_rows.append(
            {
                "basin": basin_of(
                    lk.src, ctx.pts[lk.src][0] if lk.src in ctx.pts else None
                ),
                "link_id": lid,
                "from_element": lk.src,
                "to_element": lk.dst,
                "type": lk.ltype,
                "topology": lk.topology,
                "gtopt_kind": lk.gtopt_kind,
                "waterway": lk.element,
                # plp2gtopt --travel-time-table keys (element + link kind);
                # proposed_fix links do not exist in the converted case, so
                # their tau goes to travel_time_h_proposed only.
                **loader_keys(lk.gtopt_kind, lk.src, lk.element),
                "travel_time_h": (
                    "" if lk.gtopt_kind == "proposed_waterway" else f"{half(t):.1f}"
                ),
                "travel_time_h_proposed": f"{half(t):.1f}",
                **dict(
                    zip(
                        (
                            "relevance",
                            "downstream_plant",
                            "downstream_storage_h_at_qmax",
                            "downstream_rendi_mw_per_m3s",
                            "downstream_qmax_m3s",
                            "mwh_shifted",
                        ),
                        (
                            (rel := relevance(lk.dst, t, ctx.cen, q))[0],
                            rel[1],
                            f"{rel[2]:.0f}",
                            f"{rel[3]:.3f}",
                            f"{rel[4]:.1f}",
                            f"{rel[5]:.0f}" if rel[0] == "relevant" else "",
                        ),
                        strict=True,
                    )
                ),
                "pcp_waterway": lk.pcp,
                "q_ref_m3s": f"{q:.1f}",
                "length_km": f"{L:.1f}",
                "drop_m": f"{row['drop_m']:.0f}",
                "slope_m_per_m": f"{row['drop_m'] / (L * 1000):.4f}"
                if L > 0.05
                else "",
                "segment_classes": row["classes"],
                "v_kmh": f"{L / t:.1f}" if t > 0.01 else "",
                "tau_h": f"{t:.2f}",
                "tau_low_h": f"{tlo:.2f}",
                "tau_high_h": f"{thi:.2f}",
                "source": ";".join(sorted(row["src"] - {""})),
                "confidence": row["confidence"],
                "plp_declared": "yes"
                if (lk.src, lk.dst, lk.ltype) in declared
                else "via gtopt",
                "notes": "; ".join(lk.notes),
            }
        )
    with (args.out / "travel_times.csv").open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=list(out_rows[0]))
        w.writeheader()
        w.writerows(out_rows)
    with (args.out / "topology_review.csv").open(
        "w", newline="", encoding="utf-8"
    ) as fh:
        w = csv.DictWriter(fh, fieldnames=list(topo_rows[0]))
        w.writeheader()
        w.writerows(topo_rows)
    write_reports(args.out, out_rows, topo_rows)
    write_ponds(args.out, pond_rows, pf_rows)
    missing_in_case = sorted(declared - case_set)
    (args.out / "plp_vs_gtopt_links.json").write_text(
        json.dumps({"declared_not_in_gtopt": missing_in_case}, indent=1),
        encoding="utf-8",
    )
    for r in out_rows:
        print(
            r["link_id"],
            r["from_element"],
            "->",
            r["to_element"],
            r["type"],
            r["waterway"],
            r["length_km"],
            r["segment_classes"][:60],
            r["tau_h"],
            r["tau_low_h"],
            r["tau_high_h"],
            r["notes"][:60],
        )


# ------------------------------------------------- regulation ponds
TH_URL = (
    "https://api-infotecnica.coordinador.cl/v1/unidades-generadoras/{id}/"
    "fichas-tecnicas/turbinas-hidraulicas/"
)
POND_FIELD = "13.1.6 En el caso de estanques de regulación Indicar su volumen máximo"
POND_E_FIELD = "13.1.6 En el caso de estanques de reg. indicar el equivalente"


def parse_volume(txt: str) -> float | None:
    t = txt.strip().replace(" ", "")
    if not re.fullmatch(r"[0-9.,]+", t or "x"):
        return None
    if t.count(".") > 1 or re.fullmatch(r"\d{1,3}(\.\d{3})+", t):
        t = t.replace(".", "")
    t = t.replace(",", ".")
    try:
        return float(t)
    except ValueError:
        return None


POND_THRESHOLD_MWH = 0.5  # plp2gtopt --ror-as-reservoirs inclusion bar
PLACEHOLDER_RENDI = 1.0  # PLP pasadas: inflow stored as MW, Rendi = 1.0
MANUAL_PONDS_DEFAULT = OUT_DEFAULT / "ponds_manual.csv"
UNIT_P_FIELD = (
    "11.1.4 Potencia máxima bruta, para cada tipo de combustible que pueda operar"
)
UNIT_Q_FIELD = "13.1.8 Caudal máximo de turbinación"
TURB_P_FIELD = "11.1.36 Potencia nominal de la turbina hidráulica"
PLP_SRC = "PLP plpcnfce.dat Rendi (plp_2y source, the internal case repository)"


@dataclass
class UnitData:
    """First-unit Infotécnica data of a central (hydro-turbine + general)."""

    uid: int
    n_units: int
    central: str
    pond_txt: str = ""
    pond_e_txt: str = ""
    reservoir: str = ""
    q_txt: str = ""
    q_unit: float | None = None  # [m3/s] 13.1.8 of the first unit
    p_unit: float | None = None  # [MW] 11.1.4 (else 11.1.36) of that unit


@dataclass
class PlantPF:
    """Real production factor [MW/(m3/s)] of a plant and its provenance."""

    pf: float | None
    source: str
    qmax: float | None  # [m3/s] plant total


def parse_float(txt: str | None) -> float | None:
    """Plain decimal (dot or a single comma); '' / text -> None."""
    t = (txt or "").strip().replace(" ", "")
    if t.count(",") == 1 and "." not in t:
        t = t.replace(",", ".")
    try:
        v = float(t)
    except ValueError:
        return None
    return v if math.isfinite(v) else None


def load_manual_ponds(path: Path) -> dict[str, dict[str, str]]:
    """Hand-curated ponds / production factors, one cited row per plant."""
    if not path.exists():
        return {}
    with path.open(encoding="utf-8", newline="") as fh:
        rows = [
            r
            for r in csv.DictReader(fh)
            if r.get("plant") and not r["plant"].startswith("#")
        ]
    for r in rows:
        for val, url in (
            ("pond_volume_m3", "pond_source"),
            ("vmin_m3", "pond_source"),
            ("real_production_factor", "pf_source"),
        ):
            if (r.get(val) or "").strip() and not (r.get(url) or "").strip():
                raise ValueError(f"{path}: {r['plant']}: {val} without {url}")
    return {r["plant"]: r for r in rows}


def _read_json(path: Path) -> object | None:
    if not path.exists():
        return None
    try:
        return json.loads(path.read_text(encoding="utf-8"))
    except json.JSONDecodeError:
        return None


def infotec_unit_data(cen: dict[str, Central]) -> dict[str, UnitData]:
    """PLP name -> first hydro unit with a cached turbine sheet."""
    units = _read_json(INFOTEC_DIR / "unidades.json")
    if not isinstance(units, list):
        return {}
    by_central: dict[str, list[dict]] = defaultdict(list)
    for u in units:
        by_central[norm(u.get("central_nombre") or "")].append(u)
    cache = INFOTEC_DIR / "controles" / "cache" / "infotecnica"
    out: dict[str, UnitData] = {}
    for c in cen.values():
        us = by_central.get(norm(OSM_NAME_ALIASES.get(c.name, c.name)), [])
        for u in us:
            uid = u["id"]
            d = _read_json(
                INFOTEC_DIR / "turbinas_hidraulicas" / f"u{uid}.json"
            ) or _read_json(
                cache
                / f"unidadesgeneradoras{uid}fichastecnicasturbinashidraulicas.json"
            )
            if d is None:
                continue
            vals: dict[str, str] = {}
            for kk, vv in sheet_fields(
                d, ("13.1.6", "13.1.8", "Nombre embalse", "11.1.36 Potencia")
            ).items():
                vals.setdefault(kk[:70], vv)
            g = _read_json(
                cache / f"unidadesgeneradoras{uid}fichastecnicasgeneral.json"
            )
            gv = sheet_fields(g, (UNIT_P_FIELD,)) if g is not None else {}
            p_unit = parse_float(gv.get(UNIT_P_FIELD)) or parse_float(
                vals.get(TURB_P_FIELD[:70])
            )
            q_txt = vals.get(UNIT_Q_FIELD, "")
            out[c.name] = UnitData(
                uid=uid,
                n_units=len(us),
                central=u.get("central_nombre") or "",
                pond_txt=vals.get(POND_FIELD[:70], ""),
                pond_e_txt=vals.get(POND_E_FIELD[:70], ""),
                reservoir=vals.get("Nombre embalse", ""),
                q_txt=q_txt,
                q_unit=parse_float(q_txt),
                p_unit=p_unit,
            )
            break
    return out


def real_production_factor(
    c: Central, info: UnitData | None, manual: dict[str, str] | None
) -> PlantPF:
    """MW/(m3/s): cited manual value > PLP Rendi (not the 1.0 placeholder) >
    Infotécnica first-unit Pmax bruta / caudal máximo (Q assumed per unit)."""
    mpf = parse_float((manual or {}).get("real_production_factor"))
    if mpf and mpf > 0:
        return PlantPF(mpf, (manual or {}).get("pf_source", ""), c.pmax / mpf)
    if c.rendi > 0 and abs(c.rendi - PLACEHOLDER_RENDI) > 1e-9:
        return PlantPF(c.rendi, PLP_SRC, c.pmax / c.rendi)
    if info and info.q_unit and info.p_unit and info.q_unit > 0:
        pf = info.p_unit / info.q_unit
        note = (
            "1 unit"
            if info.n_units == 1
            else f"{info.n_units} units, Q assumed per unit: verify"
        )
        return PlantPF(
            pf,
            f"{TH_URL.format(id=info.uid)} (11.1.4 Pmax bruta / 13.1.8 caudal "
            f"máximo, {note})",
            c.pmax / pf,
        )
    return PlantPF(None, "", None)


def cascade_of(
    c: Central, cen: dict[str, Central], pf: dict[str, PlantPF]
) -> list[tuple[str, float]]:
    """The pond plant + every generating plant below it on the PLP SerHid
    chain that turbines the same water, up to (not into) the next embalse."""
    byidx = {x.idx: x for x in cen.values()}
    out: list[tuple[str, float]] = []
    seen: set[str] = set()
    cur: Central | None = c
    while cur is not None and cur.name not in seen:
        if cur is not c and cur.kind == "embalse":
            break
        seen.add(cur.name)
        f = pf.get(cur.name)
        if cur.barra > 0 and f is not None and f.pf:
            out.append((cur.name, f.pf))
        cur = byidx.get(cur.serhid)
    return out


def regulation_ponds(
    cen: dict[str, Central], pts: dict, manual_path: Path = MANUAL_PONDS_DEFAULT
) -> tuple[list[dict], list[dict]]:
    """(pond rows, production-factor rows) of every plp_2y hydro plant.

    Pond volume: cited manual value (``ponds_manual.csv``) > PUBLIC_PONDS >
    Infotécnica 13.1.6.  Energy = V x (pf own + pf of the plants below on
    the PLP SerHid chain) / 3600.
    """
    manual = load_manual_ponds(manual_path)
    info = infotec_unit_data(cen)
    plants = [
        c
        for c in sorted(cen.values(), key=lambda c: c.idx)
        if c.kind in ("embalse", "serie", "pasada")
        and (c.barra > 0 or c.kind == "embalse")
    ]
    pf = {
        c.name: real_production_factor(c, info.get(c.name), manual.get(c.name))
        for c in plants
    }
    plp_type_of = {
        "embalse": "reservoir (vmin/vmax)",
        "serie": "serie (no storage)",
        "pasada": "pasada (no storage)",
    }
    rows: list[dict] = []
    pf_rows: list[dict] = []
    for c in plants:
        ud = info.get(c.name)
        m = manual.get(c.name, {})
        f = pf[c.name]
        pf_rows.append(
            {
                "plant": c.name,
                "plp_type": c.kind,
                "plp_rendi": f"{c.rendi:g}",
                "plp_pmax_mw": f"{c.pmax:g}",
                "qmax_m3s": f"{f.qmax:.2f}" if f.qmax else "",
                "real_production_factor": f"{f.pf:.4f}" if f.pf else "",
                "source": f.source,
            }
        )
        txt = ud.pond_txt if ud else ""
        vol = parse_volume(txt)
        src = TH_URL.format(id=ud.uid) if ud else ""
        pond_src = src if vol is not None else ""
        flag = ""
        if c.name in PUBLIC_PONDS:
            vol, why = PUBLIC_PONDS[c.name]
            src = f"{src} ; override: {why}"
        mvol = parse_float(m.get("pond_volume_m3"))
        if m.get("pond_volume_m3", "").strip():
            vol = mvol
            pond_src = m.get("pond_source", "")
            src = f"{src} ; manual: {m.get('note', '')}".strip(" ;")
        elif vol is not None and vol < 1000.0:
            flag = "implausible volume (unit?)"
        if c.name in PUBLIC_PONDS and not m.get("pond_volume_m3", "").strip():
            pond_src = PUBLIC_PONDS[c.name][1]
        qreal = f.qmax or c.qmax
        hours = vol / (qreal * 3600.0) if vol and qreal > 0 else 0.0
        if c.kind == "embalse":
            prop = "reservoir as is"
        elif vol is None or hours < 1.0 or flag:
            prop = "pasada (as is)"
        elif hours < 36.0:
            prop = "cyclic daily"
        elif hours < 240.0:
            prop = "cyclic weekly"
        else:
            prop = "reservoir"
        if (prop.startswith("cyclic") or prop == "reservoir") and vol:
            POND_HOURS[c.name] = hours
            POND_VOL[c.name] = vol
        casc = cascade_of(c, cen, pf) if c.kind != "embalse" else []
        energy = (
            vol * sum(p for _, p in casc) / 3600.0
            if vol and not flag and casc and c.kind != "embalse"
            else None
        )
        rows.append(
            {
                "basin": basin_of(c.name, pts[c.name][0] if c.name in pts else None),
                "plant": c.name,
                "infotecnica_central": ud.central if ud else "",
                "plp_type": plp_type_of[c.kind],
                "plp_qmax_m3s": f"{c.qmax:.1f}",
                "plp_vmax_hm3": f"{c.vmax_m3 / 1e6:.2f}" if c.vmax_m3 else "",
                "infotecnica_pond_text": txt.strip(),
                "pond_volume_m3": f"{vol:.0f}" if vol is not None else "",
                "pond_energy_mwh_text": (ud.pond_e_txt if ud else "").strip(),
                "infotecnica_reservoir_name": (ud.reservoir if ud else "").strip(),
                "infotecnica_qmax_text": (ud.q_txt if ud else "").strip(),
                "hours_at_qmax": f"{hours:.1f}" if vol else "",
                "proposed_model": prop,
                "flag": flag,
                "infotecnica_field": "13.1.6 (volumen máximo estanque de "
                "regulación) / 13.1.8 / Nombre embalse"
                if ud
                else "",
                "source": src,
                "vmin_m3": m.get("vmin_m3", "").strip(),
                "pond_source": pond_src if vol is not None else "",
                "real_production_factor": f"{f.pf:.4f}" if f.pf else "",
                "pf_source": f.source,
                "cascade_plants": "+".join(n for n, _ in casc),
                "pond_energy_mwh": f"{energy:.1f}" if energy is not None else "",
                "included_at_0_5_mwh": "yes"
                if energy is not None and energy >= POND_THRESHOLD_MWH
                else "no",
            }
        )
    return rows, pf_rows


def md_table(rows: list[dict], cols: list[str]) -> list[str]:
    out = ["| " + " | ".join(cols) + " |", "|" + "---|" * len(cols)]
    for r in rows:
        out.append(
            "| " + " | ".join(str(r.get(c, "")).replace("|", "/") for c in cols) + " |"
        )
    return out


def write_reports(out: Path, rows: list[dict], topo: list[dict]) -> None:
    rel = sorted(
        (r for r in rows if r["relevance"] == "relevant"),
        key=lambda r: -float(r["mwh_shifted"] or 0),
    )
    lines = [
        "# Water travel times of the plp_2y hydro links",
        "",
        (
            "Generated by `tools/estimate_water_travel_times.py` (re-runs offline "
            "from the caches in `~/data/fuentes`).  Topology review in "
            "[topology_review.md](topology_review.md); 5 key profiles in "
            "`profiles/` (PANGUE→ANGOSTURA, CLAJRUCUE/CANRUCUE→RUCUE, "
            "ISLA→CURILLINQUE, BPretilCol→LIRCAY; committed, never rewritten "
            "by the tool); one per link in "
            "`~/data/fuentes/hydro_travel_time/profiles/` (the default "
            "`--profiles-dir`)."
        ),
        "",
        "## Relevant delays (tau >= 1 h into little or no storage)",
        "",
        (
            "Ranked by energy shifted = downstream Rendi [MW/(m3/s)] x "
            "min(upstream Qmax `q_ref_m3s`, downstream Qmax) [m3/s] x tau [h]: "
            "the water in transit is what the upstream element releases, capped "
            "by what the downstream plant can turbine (abstract PLP junctions "
            "without a Qmax use 30 m3/s)."
        ),
        "",
        *md_table(
            rel,
            [
                "link_id",
                "from_element",
                "to_element",
                "type",
                "waterway",
                "topology",
                "tau_h",
                "tau_low_h",
                "tau_high_h",
                "downstream_plant",
                "downstream_storage_h_at_qmax",
                "mwh_shifted",
                "confidence",
            ],
        ),
        "",
        (
            "`marginal` links (tau >= 1 h into a large reservoir, >= 24 h of "
            "storage at Qmax) only shift reservoir inflow; `negligible` = tau < 1 h."
        ),
        "",
        "## Method",
        "",
        (
            "* Links: every gtopt element of plp_2y that moves water between two "
            "junctions (Waterway `_gen_` / `_ver_` / `filt_` / `_extrac_`, Turbine "
            "junction_a -> junction_b, Reservoir.spill_junction), cross-checked "
            "with plpcnfce.dat SerHid / SerVer, plpfilemb.dat, plpextrac.dat; plus "
            "`proposed_fix` links of the topology review (named as the waterway "
            "plp2gtopt would create, `<src>_gen_<i>_<j>` with PLP indices)."
        ),
        (
            "* `gtopt_kind` + `waterway`: exact gtopt element.  `waterway` holds "
            "the Waterway name, or the Turbine / Reservoir name for "
            "turbine-direct links and reservoir spills (no Waterway exists "
            "there today); `proposed_waterway` = created only under the override."
        ),
        (
            "* Locations: CEN Infotécnica unit sheets (11.1.39 UTM WGS84) for "
            "plants, OSM (Geofabrik extract 2026-12-07) dams / intakes / water "
            "polygons, hand-placed points for abstract PLP junctions (flagged)."
        ),
        (
            "* Path: shortest route on the OSM waterway graph (river, canal, "
            "pressurised, water pipelines; gaps <= 1.5 km bridged; reservoirs "
            "joined across their polygon), natural reaches preferred (canal / "
            "tunnel weight 2.5).  Routes > 3 x straight + 5 km are rejected -> "
            "straight-line fallback (low confidence)."
        ),
        (
            "* Profile: SRTM 30 m every 250 m along the path; water surface = "
            "running minimum; slope over a 3 km window; classes river-steep "
            "(S >= 1 %), river-foothill (0.3-1 %), river-valley (< 0.3 %), "
            "lake, canal, tunnel, penstock."
        ),
        (
            "* Velocity: Manning, wide channel, regime width B = 4 Q^0.5, "
            "h = (Q n / (B S^0.5))^0.6, v = Q/(B h); n = 0.045 / 0.040 / 0.035; "
            "Q = PLP Qmax of the upstream element (PotMax / Rendi).  Calibration: "
            "Q = 100 m3/s, S = 0.003 -> 6.8 km/h (Chilean valley rivers "
            "6.5-7.5 km/h).  Canals 2.0 m/s (1.5-2.5), free-surface tunnels as "
            "canals, penstocks and lakes 0."
        ),
        (
            "* tau = sum L_i / v_i.  tau_low: kinematic-wave celerity 5/3 v "
            "(release changes travel faster than the water); tau_high: 0.3 Q and "
            "n x 1.15.  `travel_time_h` = tau rounded to 0.5 h."
        ),
        "",
        "## Angostura storage and the PANGUE -> ANGOSTURA delay",
        "",
        (
            "PLP (and so plp2gtopt) models ANGOSTURA as a `serie` plant with no "
            "storage (a drain junction in gtopt).  The real Angostura lake "
            "floods 641 ha at its normal level 317 m (Colbún EIA via CIPER; "
            "SMA inspection) but is operated as a minimum-regulation reservoir "
            "whose level 'no variará más de un metro' (Colbún via mch.cl): "
            "usable band ~6.4 hm3, i.e. ~2.3 h at the Angostura Qmax "
            "(763 m3/s) and ~3.2 h at the PANGUE release (562 m3/s).  "
            "Infotécnica 13.1.6 reports '6733 [m3]', consistent with "
            "6733 x 10^3 m3 (a unit slip).  The PANGUE -> ANGOSTURA delay "
            "(2.3 h, range 1.4-3.2 h) needs 4.7 hm3 (2.9-6.5 hm3) of buffer "
            "at the PANGUE Qmax, inside the band, so the link is rated "
            "`marginal`: physically the 1 m band absorbs the delay.  This "
            "holds only if ANGOSTURA gets that storage in the model "
            "(`regulation_ponds.csv` proposes it as a cyclic daily pond); "
            "with the PLP topology as is (no storage) the delay is NOT "
            "absorbed and the link behaves as `relevant` (~760 MWh shifted "
            "at full PANGUE release).  The same holds for the upstream "
            "minis that would feed ANGOSTURA under the topology fix."
        ),
        "",
        "## All links",
        "",
        *md_table(
            rows,
            [
                "link_id",
                "from_element",
                "to_element",
                "type",
                "topology",
                "gtopt_kind",
                "waterway",
                "travel_time_h",
                "relevance",
                "length_km",
                "drop_m",
                "segment_classes",
                "tau_h",
                "tau_low_h",
                "tau_high_h",
                "confidence",
                "notes",
            ],
        ),
        "",
        "## Sources and licences",
        "",
        (
            "* OpenStreetMap contributors, ODbL 1.0 (Geofabrik extract "
            "chile-261207; Overpass API) - `~/data/fuentes/geofabrik_chile`, "
            "`~/data/fuentes/osm_overpass`."
        ),
        (
            "* NASA SRTM GL1 30 m (public domain) via OpenTopoData - "
            "`~/data/fuentes/opentopodata`."
        ),
        (
            "* CEN Infotécnica public API, unit technical sheets 11.1.39 (cite; "
            "no explicit licence) - `~/data/fuentes/cen_infotecnica`."
        ),
        "* PLP plp_2y source files (CEN) and the gtopt case, the internal case repository.",
        (
            "* No published Chilean travel-time table was found; CEN PCP PLEXOS "
            "uses Waterway Traversal Time = 0 h everywhere."
        ),
        "",
        "## Caveats",
        "",
        (
            "* Geography-only estimate: no hydraulic model, no measured "
            "hydrographs.  Abstract PLP junctions (B_*, Rie*, CAN*) are placed "
            "by hand; their links are low confidence."
        ),
        (
            "* Flow used = upstream plant Qmax; real river flow includes "
            "tributaries (faster) and low-flow periods (slower) -> see the range."
        ),
        "* SRTM noise (+-10 m) limits slope classes on short reaches.",
    ]
    (out / "travel_times.md").write_text("\n".join(lines) + "\n", encoding="utf-8")

    order = {"missing": 0, "check": 1, "unverified": 2, "OK": 3}
    topo_sorted = sorted(
        topo,
        key=lambda r: (
            r["plant"] not in ("MARIPOSAS", "LIRCAY"),
            min(v for k, v in order.items() if r["verdict"].startswith(k))
            if any(r["verdict"].startswith(k) for k in order)
            else 4,
            r["plant"],
        ),
    )
    tl = [
        "# PLP hydro topology review (plp_2y) against geography",
        "",
        (
            "Generated by `tools/estimate_water_travel_times.py`.  For every PLP "
            "hydro plant with a location, a directed walk follows the OSM "
            "waterways downstream from the restitution (OSM draws waterways in "
            "the flow direction) and reports the first modelled plants / "
            "reservoirs met (<= 1.2 km from the path, up to 250 km).  It is "
            "compared with the PLP declared downstream chain (SerHid / SerVer, "
            "4 hops, abstract junctions mapped to their plant site)."
        ),
        "",
        (
            "Verdicts: `OK`; `missing series` (PLP drains the plant to nothing "
            "while a modelled plant takes the water downstream); `double-count "
            "risk` (the downstream plant has its own inflow series that likely "
            "already contains the upstream water: adding the link requires "
            "subtracting it); `check` (geography differs from PLP: review by "
            "hand); `unverified` (no OSM path).  The PLP data are never "
            "changed; fixes are proposed as plp2gtopt topology overrides "
            "(default: PLP as is)."
        ),
        "",
        (
            "Note: run-of-river plants in series WITHOUT a link are a valid PLP "
            "idiom when the downstream inflow series is the natural flow "
            "(it already contains the upstream water).  Then the missing link "
            "only drops the travel time and the spill coupling; adding it "
            "without subtracting the upstream inflow double counts the water."
        ),
        "",
        *md_table(
            topo_sorted,
            [
                "plant",
                "plp_kind",
                "plp_turbined_to",
                "plp_spill_to",
                "geo_downstream",
                "verdict",
                "evidence",
                "proposed_fix",
            ],
        ),
    ]
    (out / "topology_review.md").write_text("\n".join(tl) + "\n", encoding="utf-8")


def _write_csv(path: Path, rows: list[dict]) -> None:
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)


def short_url(src: str) -> str:
    """First URL of a source string (the md keeps one link per value)."""
    m = re.search(r"https?://\S+", src or "")
    return m[0].rstrip(".,;)") if m else (src or "")


def write_ponds(out: Path, rows: list[dict], pf_rows: list[dict] | None = None) -> None:
    if not rows:
        return
    _write_csv(out / "regulation_ponds.csv", rows)
    if pf_rows:
        _write_csv(out / "real_production_factors.csv", pf_rows)
    pri = {"Maule": 0, "Laja": 1, "Biobío": 2}
    ponds = sorted(
        (
            r
            for r in rows
            if float(r["pond_volume_m3"] or 0) > 0
            and r["plp_type"] != "reservoir (vmin/vmax)"
        ),
        key=lambda r: (
            pri.get(r["basin"], 3),
            r["basin"],
            -float(r["pond_energy_mwh"] or 0),
        ),
    )
    for r in ponds:
        r["V_hm3"] = f"{float(r['pond_volume_m3']) / 1e6:.3f}"
        r["vmin_hm3"] = f"{float(r['vmin_m3']) / 1e6:.3f}" if r["vmin_m3"] else ""
        r["pond_url"] = short_url(r["pond_source"])
        r["pf_url"] = short_url(r["pf_source"])
    n_yes = sum(r["included_at_0_5_mwh"] == "yes" for r in ponds)
    no_pond = [
        r["plant"]
        for r in rows
        if float(r["pond_volume_m3"] or 0) <= 0
        and r["plp_type"] != "reservoir (vmin/vmax)"
    ]
    no_pf = [
        r["plant"]
        for r in rows
        if not r["real_production_factor"] and r["plp_type"] != "reservoir (vmin/vmax)"
    ]
    lines = [
        "# Regulation ponds of the plp_2y hydro plants",
        "",
        (
            "Generated by `tools/estimate_water_travel_times.py --ponds-only` "
            "(offline, from the caches in `~/data/fuentes/cen_infotecnica` and "
            "the hand-curated, cited [ponds_manual.csv](ponds_manual.csv)).  "
            "Feeds the `plp2gtopt --ror-as-reservoirs` whitelist "
            "(`scripts/gtopt_expand/templates/ror_equivalence.csv`).  "
            "Every serie central and every hydro pasada of plp_2y with "
            "a bus (abstract PLP junction nodes, `barra = 0`, are skipped) has "
            "one row in [regulation_ponds.csv](regulation_ponds.csv)."
        ),
        "",
        "## Method",
        "",
        (
            "- **Pond volume V** (usable regulation volume): cited manual value "
            "> Infotécnica field `13.1.6 En el caso de estanques de regulación "
            "Indicar su volumen máximo` [m3] of the first hydro unit.  "
            "`vmin_m3` is the dead / non-usable storage below the usable band "
            "when a source gives it (absolute band = [vmin, vmin + V]); empty "
            "otherwise.  Most Infotécnica answers are `No aplica`; plants "
            "without any public pond figure stay `pasada (as is)`."
        ),
        (
            "- **Real production factor pf** [MW/(m3/s)]: cited manual value "
            "> PLP `Rendi` when it is not the 1.0 placeholder (PLP stores the "
            "pasada inflow as MW, so their Rendi is 1.0) > Infotécnica first "
            "unit `11.1.4 Potencia máxima bruta` / `13.1.8 Caudal máximo de "
            "turbinación`.  Field 13.1.8 is per unit for ~75 % of the "
            "centrals checked against a real PLP Rendi and per plant for the "
            "rest (Cipreses, Pehuenche, Ralco, Pangue, El Toro, Abanico, "
            "Antuco, Los Hierros): multi-unit values without a manual "
            "override are marked `Q assumed per unit: verify`.  All factors in "
            "[real_production_factors.csv](real_production_factors.csv)."
        ),
        (
            "- **Pond energy** E [MWh] = V [m3] x (pf own + sum of the pf of "
            "the generating plants below it on the PLP SerHid chain, up to the "
            "next embalse) / 3600.  The summed plants are in `cascade_plants`.  "
            "PLP drains several tailraces into irrigation nodes "
            "(`RieSur123SCDZ`, `RIEGZACO`, ...): the plants fed from those "
            "nodes outside the SerHid chain (e.g. San Ignacio below Machicura) "
            "are NOT summed."
        ),
        (
            f"- **Included** = E >= {POND_THRESHOLD_MWH} MWh.  Hours at Qmax = "
            "V / (Qmax x 3600) with Qmax = PMax / real pf; `proposed_model`: "
            "`cyclic daily` (1-36 h), `cyclic weekly` (36-240 h), `reservoir` "
            "(> 240 h), `pasada (as is)` (< 1 h / no pond)."
        ),
        "",
        f"## Ponds ({len(ponds)} plants, {n_yes} included at {POND_THRESHOLD_MWH} MWh)",
        "",
        *md_table(
            ponds,
            [
                "basin",
                "plant",
                "plp_type",
                "V_hm3",
                "vmin_hm3",
                "hours_at_qmax",
                "real_production_factor",
                "cascade_plants",
                "pond_energy_mwh",
                "included_at_0_5_mwh",
                "proposed_model",
                "pond_url",
                "pf_url",
            ],
        ),
        "",
        f"## No public pond figure ({len(no_pond)} plants)",
        "",
        ", ".join(no_pond),
        "",
        f"## No real production factor found ({len(no_pf)} plants)",
        "",
        ", ".join(no_pf) if no_pf else "(none)",
        "",
        (
            "Licences: CEN Infotécnica public API, no explicit licence (cite); "
            "SEA / SMA / company documents are cited, never copied into the "
            "repo (caches and SOURCES.txt in `~/data/fuentes/`)."
        ),
    ]
    (out / "regulation_ponds.md").write_text("\n".join(lines) + "\n", encoding="utf-8")


def ponds_only(cases: Path, out: Path, manual_path: Path) -> None:
    """Regenerate regulation_ponds.csv/md + real_production_factors.csv only
    (no OSM / DEM pass)."""
    cen = parse_plpcnfce(cases / CASE_REL / "source" / "plpcnfce.dat.xz")
    info = infotec_points()
    pts: dict[str, tuple[tuple[float, float], str]] = {}
    for name in cen:
        k = norm(OSM_NAME_ALIASES.get(name, name))
        if k in info:
            pts[name] = (info[k], "Infotecnica 11.1.39")
    for name, p in MANUAL.items():
        pts.setdefault(name, (p, "manual (OSM map)"))
    rows, pf_rows = regulation_ponds(cen, pts, manual_path)
    out.mkdir(parents=True, exist_ok=True)
    write_ponds(out, rows, pf_rows)
    for r in rows:
        if r["pond_energy_mwh"]:
            print(
                r["plant"],
                r["pond_volume_m3"],
                r["cascade_plants"],
                r["pond_energy_mwh"],
                r["included_at_0_5_mwh"],
            )


if __name__ == "__main__":
    main()
