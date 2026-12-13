# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Location audit: is every generator / battery on the right case bar?

Port of the central -> bar audit to any gtopt case.
1. **Where is the unit really connected?**  In order: a verified
   connection table (optional), the CNE construction tables for future
   solar / wind / BESS (a new project often shares its name with an
   older plant elsewhere), the Infotécnica central match (its units'
   bus in the infotec2gtopt build), for batteries the Infotécnica BESS
   (compensador activo) at a site named like the battery or the
   co-located PV plant, then the CNE tables by name.
2. **Expected bar** = the anchored case bar nearest to that bus *along
   the reference network* (least reactance, p.u. 100 MVA), among bars
   within ``gate_km``; a unit below 300 kV never maps to a >= 300 kV bar.
3. **Class**: ``OK`` (the case bar is the expected one), ``NEIGHBOUR``
   (same substation at another kV, electrical distance <= 1.5 x the
   minimum + 0.02 p.u., or bars <= ``neighbour_km`` apart),
   ``WRONG_AREA`` (else; the case corridor between both bars is
   reported with its capacity and congestion), ``NOT_DETERMINED``.
4. **Distance check** (haversine unit -> case bar substation):
   ``DISTANCE_SUSPECT`` above the class threshold (distribution 70 km,
   66-154 kV 60 km, >= 220 kV 100 km; #1031 p95 calibration).
"""

from __future__ import annotations

import csv
import re
from collections import defaultdict
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import networkx as nx

from gtopt_check_system._case import SystemCase, kv_from_bus_name
from gtopt_check_system._cne import CneIndex, CneProject
from gtopt_check_system._geo import Place, haversine_km
from gtopt_check_system._names import CentralMatcher, case_keys, case_tech, nrm
from gtopt_check_system._reference import Reference, anchor_bars
from gtopt_check_system._verdict import CASE_WRONG, INFOTEC_SUSPECT, UNRESOLVED


@dataclass
class LocationOptions:
    gate_km: float = 150.0
    neighbour_km: float = 60.0
    conflict_km: float = 50.0
    thresholds_km: dict[str, float] = field(
        default_factory=lambda: {"dx": 70.0, "hv66_154": 60.0, "ehv220": 100.0}
    )


@dataclass
class Geo:
    """Optional geographic inputs."""

    substations: dict[str, Place] = field(default_factory=dict)
    centrals: dict[str, dict[str, Any]] = field(default_factory=dict)
    verified: dict[str, dict[str, str]] = field(default_factory=dict)


def read_verified(path: str | Path) -> dict[str, dict[str, str]]:
    """Verified connections: CSV with ``bess`` (or ``element``),
    ``real_connection``, ``kv``, ``region``, ``comuna``, ``sources``."""
    with Path(path).open(newline="", encoding="utf-8") as fh:
        return {
            (r.get("element") or r.get("bess") or ""): r for r in csv.DictReader(fh)
        }


@dataclass
class _Loc:
    bus: int | None = None
    alt: list[int] = field(default_factory=list)
    lat: float | None = None
    lon: float | None = None
    site: str = ""
    kv: str = ""
    region: str = ""
    infotec: str = ""
    method: str = ""
    confidence: str = ""
    sources: list[str] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)
    dx: bool = False
    conflict: float | None = None
    cne: CneProject | None = None


class _Net:
    """Reference graph + per-bar electrical distances."""

    def __init__(self, ref: Reference, bars: list[str], geo: Geo) -> None:
        self.ref = ref
        self.geo = geo
        self.g = nx.Graph()
        self.g.add_nodes_from(ref.buses)
        for br in ref.branches:
            w = abs(br.x) + 1e-4
            if not self.g.has_edge(br.a, br.b) or self.g[br.a][br.b]["w"] > w:
                self.g.add_edge(br.a, br.b, w=w)
        main = max(nx.connected_components(self.g), key=len)
        self.main: set[int] = set(main)
        self.anchors = {b: ref.anchors[b] for b in bars if ref.anchors.get(b)}
        self.dist = {
            b: nx.multi_source_dijkstra_path_length(self.g, set(us), weight="w")
            for b, us in self.anchors.items()
        }
        self.bar_xy = {b: self._bar_coords(b) for b in self.anchors}
        #: Upper-case site name (:func:`nrm`) -> reference buses.
        self.sites: dict[str, list[int]] = defaultdict(list)
        for uid, bus in ref.buses.items():
            for part in bus.site.split(";"):
                self.sites[nrm(part)].append(uid)

    def bus_coords(self, uid: int, hops: int = 3) -> tuple[float | None, float | None]:
        seen, front = {uid}, [uid]
        for _ in range(hops + 1):
            nxt = []
            for u in front:
                site = self.ref.bus_site(u)
                for part in [site] + site.split(";"):
                    p = self.geo.substations.get(nrm(part))
                    if p:
                        return p.lat, p.lon
                for v in self.g.neighbors(u):
                    if v not in seen:
                        seen.add(v)
                        nxt.append(v)
            front = nxt
        return None, None

    def _bar_coords(self, cbar: str) -> tuple[float | None, float | None]:
        for u in sorted(self.anchors[cbar]):
            xy = self.bus_coords(u)
            if xy[0] is not None:
                return xy
        return None, None

    def same_site(self, a: str, b: str) -> bool:
        if a not in self.anchors or b not in self.anchors:
            return False
        sa = {self.ref.bus_site(u) for u in self.anchors[a]}
        sb = {self.ref.bus_site(u) for u in self.anchors[b]}
        return bool(self.anchors[a] & self.anchors[b] or sa & sb)

    def resolve_se(self, text: str, region: str = "") -> tuple[list[int], str]:
        """Highest-kV bus of each site named in a free-text point of
        connection (``S/E X 220 kV``, ``Alimentador ..., S/E Y``)."""
        m = re.search(
            r"(?:S/E|Subestaci[oó]n|\bSE)\s+(.+?)"
            r"(?=\s+\d+(?:[.,]\d+)?\s*kV|,\s*\D|,\s*$|;|\.\s*$|$)",
            text or "",
            flags=re.I,
        )
        if not m:
            return [], f'no substation named in "{text}"'
        name = re.sub(r"\s*\(?(Dx|Tx)\)?\s*$", "", m.group(1).strip())
        k = nrm(name)
        cands = [
            s
            for s in self.sites
            if s == k or s.startswith(k + " ") or s == "CENTRAL " + k
        ]
        if len(cands) > 1 and region:
            rk = nrm(region).split()
            f = [
                s
                for s in cands
                if self._region_of(s) and set(rk) & set(nrm(self._region_of(s)).split())
            ]
            cands = f or cands
        exact = [s for s in cands if s == k]
        cands = exact if len(exact) == 1 else cands
        if not cands:
            return [], f'S/E "{name}" is not a site of the reference build'
        us = [max(self.sites[c], key=lambda u: self.ref.buses[u].kv) for c in cands]
        return us, f'S/E "{name}" -> ' + " / ".join(cands)

    def _region_of(self, site: str) -> str:
        p = self.geo.substations.get(site)
        return p.region if p else ""


def _kv_class(loc: _Loc, cbar: str) -> str:
    if loc.dx:
        return "dx"
    kv = kv_from_bus_name(cbar) or 0
    return "ehv220" if kv >= 200 else "hv66_154"


class LocationAudit:
    """Runs the location audit of one case."""

    def __init__(
        self,
        case: SystemCase,
        ref: Reference,
        geo: Geo | None = None,
        cne: CneIndex | None = None,
        peer: SystemCase | None = None,
        congestion: dict[str, tuple[float, str]] | None = None,
        opts: LocationOptions | None = None,
    ) -> None:
        self.case, self.ref = case, ref
        self.geo = geo or Geo()
        self.cne, self.peer = cne, peer
        self.opts = opts or LocationOptions()
        bars = list(case.buses) + (list(peer.buses) if peer else [])
        anchor_bars(ref, list(dict.fromkeys(bars)))
        self.net = _Net(ref, list(case.buses), self.geo)
        self.matcher = CentralMatcher(ref)
        self.units_by_central: dict[str, list[Any]] = defaultdict(list)
        for u in ref.units:
            self.units_by_central[u.central].append(u)
        self.statcoms = [u for u in ref.units if u.kind == "statcom"]
        self.gens = {g.name: g for g in case.generators}
        self.peer_bus = {}
        if peer:
            self.peer_bus = {g.name: g.bus for g in peer.generators}
            self.peer_bus.update({b.name: b.bus for b in peer.batteries})
        self.pg = nx.Graph()
        cong = congestion or {}
        for ln in case.lines:
            if not ln.active or not (ln.tmax or 0) > 0:
                continue
            e = self.pg.get_edge_data(ln.bus_a, ln.bus_b)
            item = (ln.name, ln.tmax or 0.0, cong.get(ln.name, (0.0, ""))[0])
            if e:
                e["lines"].append(item)
            else:
                self.pg.add_edge(ln.bus_a, ln.bus_b, lines=[item])

    # -- locate ---------------------------------------------------------
    def locate(self, name: str, tech: str, future: bool, pmax: float | None) -> _Loc:
        loc = _Loc()
        base = name[:-5] if name.endswith("_LOAD") else name
        if base in self.geo.verified:
            return self._from_verified(loc, self.geo.verified[base])
        if future and tech in ("solar", "wind", "battery") and self.cne:
            p = self.cne.lookup(case_keys(base), battery=tech == "battery")
            if p:
                return self._from_cne(loc, p, "CNE construction table")
        if tech == "battery":
            # a battery is located by its own BESS record or its PV
            # plant, never by a generator central of a similar name
            got = self._battery(loc, base)
            if got:
                return got
        else:
            cs, meth, conf = self.matcher.match(base, tech, pmax)
            if cs and conf != "ambiguous":
                return self._from_infotec(loc, cs, meth, conf)
            if cs:
                loc.notes.append("ambiguous Infotécnica match: " + " | ".join(cs))
        if self.cne:
            p = self.cne.lookup(case_keys(base), battery=tech == "battery")
            if p:
                return self._from_cne(loc, p, "CNE construction table")
        loc.method = "NOT MATCHED"
        return loc

    def _from_verified(self, loc: _Loc, r: dict[str, str]) -> _Loc:
        us, how = self.net.resolve_se(r.get("real_connection", ""), r.get("region", ""))
        kv = float(re.sub(r"[^0-9.]", "", r.get("kv", "")) or 0)
        loc.method, loc.confidence = "verified connection table", "high"
        loc.site, loc.kv, loc.region = (
            r.get("real_connection", ""),
            r.get("kv", ""),
            r.get("region", ""),
        )
        loc.dx = 0 < kv <= 36
        loc.sources.append("verified table: " + r.get("sources", "")[:200])
        if us:
            loc.bus, loc.alt = us[0], us
            loc.lat, loc.lon = self.net.bus_coords(us[0])
        loc.notes.append(how)
        return loc

    def _from_cne(self, loc: _Loc, p: CneProject, how: str) -> _Loc:
        us, h = self.net.resolve_se(p.connection, p.region)
        loc.method = f"{how} ({p.sheet}: {p.project})"
        loc.confidence = "medium"
        loc.site, loc.region, loc.cne = p.connection, p.region, p
        loc.dx = "Alimentador" in p.connection or p.sheet == "PMGD" or p.system == "Dx"
        m = re.search(r"(\d+(?:[.,]\d+)?)\s*kV", p.connection)
        loc.kv = m.group(1).replace(",", ".") if m else ""
        loc.sources.append(f"CNE declaración en construcción, hoja {p.sheet}")
        if us:
            loc.bus, loc.alt = us[0], us
            loc.lat, loc.lon = self.net.bus_coords(us[0])
        loc.notes.append(h)
        return loc

    def _from_infotec(self, loc: _Loc, cs: list[str], meth: str, conf: str) -> _Loc:
        loc.infotec, loc.method, loc.confidence = (
            " | ".join(cs),
            "Infotécnica: " + meth,
            conf,
        )
        loc.dx = cs[0].startswith("PMGD")
        ce = self.geo.centrals.get(cs[0])
        if ce:
            loc.lat, loc.lon = ce.get("latitud"), ce.get("longitud")
            loc.region = str(ce.get("region_nombre") or "")
            loc.sources.append(f"Infotécnica central id {ce.get('id')}")
        us = [u for c in cs for u in self.units_by_central.get(c, [])]
        if not us:
            loc.notes.append("central has no unit in the reference build")
            return loc
        top = max(us, key=lambda u: u.pmax)
        loc.bus, loc.site = top.bus, self.ref.bus_site(top.bus)
        loc.kv = f"{self.ref.buses[top.bus].kv:g}"
        sites = sorted({self.ref.bus_site(u.bus) for u in us})
        if len(sites) > 1:
            loc.notes.append("units at several sites: " + "; ".join(sites[:4]))
        sl, so = self.net.bus_coords(top.bus)
        if loc.lat is None:
            loc.lat, loc.lon = sl, so
        elif sl is not None:
            dd = haversine_km(loc.lat, loc.lon, sl, so) or 0.0
            if dd > self.opts.conflict_km:
                loc.conflict = dd
                loc.notes.append(
                    f"COORDINATE CONFLICT: Infotécnica central coordinates are {dd:.0f} km "
                    f"from its connection substation {loc.site}"
                )
        return loc

    def _battery(self, loc: _Loc, base: str) -> _Loc | None:
        keys = [k for k in case_keys(base) if len(k) >= 4]
        for g in self.statcoms:
            words = nrm(re.sub(r"^CA S/E ", "", g.name))
            if any(
                words.rsplit(" ", 1)[0] == k or f" {k} " in f" {words} " for k in keys
            ):
                loc.bus, loc.site = g.bus, self.ref.bus_site(g.bus)
                loc.kv = f"{self.ref.buses[g.bus].kv:g}"
                loc.method, loc.confidence = (
                    "Infotécnica compensador activo " + g.name,
                    "high",
                )
                loc.lat, loc.lon = self.net.bus_coords(g.bus)
                return loc
        pv = base[4:] if base.startswith("BAT_") else ""
        if pv in self.gens:
            pvg = self.gens[pv]
            l2 = self.locate(pv, case_tech(pvg.type, pv), False, pvg.pmax)
            if l2.bus is not None or l2.lat is not None:
                l2.method = f"co-located with {pv} -> {l2.method}"
                l2.confidence = "low"
                l2.notes.append("BESS location assumed = its PV plant")
                return l2
        return None

    # -- classify -------------------------------------------------------
    def expected(self, loc: _Loc) -> tuple[list[str], float, dict[str, float]] | None:
        cands = [
            u
            for u in (loc.alt or ([loc.bus] if loc.bus is not None else []))
            if u in self.net.main
        ]
        res = []
        for u in cands:
            ukv = self.ref.buses[u].kv
            la, lo = (
                (loc.lat, loc.lon) if loc.lat is not None else self.net.bus_coords(u)
            )
            dd = {
                b: d[u]
                for b, d in self.net.dist.items()
                if u in d and ((kv_from_bus_name(b) or 0) < 300 or ukv >= 300)
            }
            if la is not None:
                dd = {
                    b: v
                    for b, v in dd.items()
                    if self.net.bar_xy[b][0] is None
                    or (haversine_km(la, lo, *self.net.bar_xy[b]) or 0)
                    <= self.opts.gate_km
                }
            if not dd:
                return None
            dmin = min(dd.values())
            res.append((tuple(sorted(b for b in dd if dd[b] <= dmin + 1e-9)), dmin, dd))
        if not res or len({r[0] for r in res}) != 1:
            return None
        return list(res[0][0]), res[0][1], res[0][2]

    def corridor(self, a: str, b: str) -> tuple[int | None, str, float]:
        try:
            path = nx.shortest_path(self.pg, a, b)
        except (nx.NetworkXNoPath, nx.NodeNotFound):
            return None, "", 0.0
        segs, mn, worst = [], float("inf"), 0.0
        for x, y in zip(path, path[1:]):
            ls = self.pg[x][y]["lines"]
            cap = sum(t for _, t, _ in ls)
            share = max(s for _, _, s in ls)
            mn, worst = min(mn, cap), max(worst, share)
            segs.append(
                f"{x}-{y} ({cap:.0f} MW"
                + (f", binds {100 * share:.0f}%" if share >= 0.05 else "")
                + ")"
            )
        return len(path) - 1, " > ".join(segs) + f"; min {mn:.0f} MW", worst

    def classify(self, cbar: str, loc: _Loc) -> dict[str, Any]:
        out: dict[str, Any] = {"expected_bar": "", "class": "NOT_DETERMINED", "corridor": "",
                               "corridor_hops": "", "corridor_max_congestion": "",
                               "elec_dist_case_pu": "", "elec_dist_expected_pu": "",
                               "bar_to_bar_km": "", "class_notes": ""}  # fmt: skip
        if cbar not in self.net.anchors:
            out["class_notes"] = (
                f"case bar {cbar}: {self.ref.anchor_note.get(cbar, 'no reference bus')}"
            )
            return out
        exp = self.expected(loc)
        if exp is None:
            out["class_notes"] = (
                "no electrical location (no bus, off the main island or ambiguous)"
            )
            return out
        eq, dmin, dd = exp
        out["expected_bar"] = "/".join(eq)
        out["elec_dist_expected_pu"] = round(dmin, 4)
        if cbar in dd:
            out["elec_dist_case_pu"] = round(dd[cbar], 4)
        if cbar in eq:
            out["class"] = "OK"
        else:
            hops, cs, worst = self.corridor(cbar, eq[0])
            out.update(corridor=cs, corridor_hops=hops if hops is not None else "",
                       corridor_max_congestion=worst)  # fmt: skip
            bb = haversine_km(*self.net.bar_xy[cbar], *self.net.bar_xy[eq[0]])
            out["bar_to_bar_km"] = round(bb, 1) if bb is not None else ""
            near = (
                any(self.net.same_site(cbar, e) for e in eq)
                or (cbar in dd and dd[cbar] <= 1.5 * dmin + 0.02)
                or (bb is not None and bb <= self.opts.neighbour_km)
            )
            out["class"] = "NEIGHBOUR" if near else "WRONG_AREA"
        if loc.conflict:
            out["class_notes"] = (
                f"electrical result {out['class']} kept as information: coordinates conflict"
            )
            out["class"] = "NOT_DETERMINED"
        return out

    # -- run ------------------------------------------------------------
    def run(self) -> list[dict[str, Any]]:
        rows = []
        items = [(g.name, g.bus, case_tech(g.type, g.name), g.pmax, g.pmax_first, "Generator")
                 for g in self.case.generators if not g.name.endswith("_LOAD")]  # fmt: skip
        items += [(b.name, b.bus, "battery", b.pmax_discharge, b.pmax_discharge, "Battery")
                  for b in self.case.batteries]  # fmt: skip
        for name, cbar, tech, pmax, pfirst, klass in items:
            future = not (pfirst or 0) > 0 and (pmax or 0) > 0
            loc = self.locate(name, tech, future, pmax)
            cl = self.classify(cbar, loc)
            rows.append(self._row(name, klass, cbar, tech, pmax, future, loc, cl))
        return rows

    def _row(self, name: str, klass: str, cbar: str, tech: str, pmax: float | None,
             future: bool, loc: _Loc, cl: dict[str, Any]) -> dict[str, Any]:  # fmt: skip
        bxy = self.net.bar_xy.get(cbar, (None, None))
        e1 = cl["expected_bar"].split("/")[0] if cl["expected_bar"] else ""
        exy = self.net.bar_xy.get(e1, (None, None))
        d1 = haversine_km(loc.lat, loc.lon, *bxy)
        d2 = haversine_km(loc.lat, loc.lon, *exy)
        vc = _kv_class(loc, cbar)
        thr = self.opts.thresholds_km[vc]
        dflag = (
            "NOT_DETERMINED"
            if d1 is None or loc.conflict
            else ("DISTANCE_SUSPECT" if d1 > thr else "ok")
        )
        row = {
            "element_class": klass, "element": name, "tech": tech,
            "pmax": "" if pmax is None else round(pmax, 3),
            "status": "future" if future else ("no_power" if not (pmax or 0) > 0 else "operating"),
            "case_bar": cbar, "infotec_central": loc.infotec, "real_connection": loc.site,
            "real_kv": loc.kv, "region": loc.region,
            "reference_bus": self.ref.buses[loc.bus].name if loc.bus is not None else "",
            **cl,
            "unit_lat": "" if loc.lat is None else round(loc.lat, 5),
            "unit_lon": "" if loc.lon is None else round(loc.lon, 5),
            "dist_km_to_case_bar": "" if d1 is None else round(d1, 1),
            "dist_km_to_expected_bar": "" if d2 is None else round(d2, 1),
            "dist_class": vc, "dist_threshold_km": thr, "dist_flag": dflag,
            "match_method": loc.method, "match_confidence": loc.confidence,
            "sources": "; ".join(loc.sources), "notes": " | ".join(loc.notes),
        }  # fmt: skip
        self._verdict(row, loc, e1)
        return row

    def _peer_expected(self, peer_bar: str) -> set[str]:
        """Case bars a peer bar stands for: itself when it is a case bar,
        else the expected case bar of its reference bus."""
        if peer_bar in self.net.anchors:
            return {peer_bar}
        us = sorted(self.ref.anchors.get(peer_bar, set()))
        exp = self.expected(_Loc(bus=us[0], alt=us)) if us else None
        return set(exp[0]) if exp else set()

    def _verdict(self, row: dict[str, Any], loc: _Loc, expected: str) -> None:
        row.update(
            verdict="",
            confidence="",
            sources_against_case="",
            sources_for_case="",
            peer_bar="",
        )
        if row["class"] != "WRONG_AREA":
            return
        against, backing = ["infotecnica"], []
        pb = self.peer_bus.get(row["element"])
        if pb:
            row["peer_bar"] = pb
            if self._peer_expected(pb) & set(row["expected_bar"].split("/")):
                against.append(
                    f"peer:{self.peer.source_format}" if self.peer else "peer"
                )
        if loc.cne is not None and not loc.method.startswith("CNE"):
            us, _ = self.net.resolve_se(loc.cne.connection, loc.cne.region)
            sub = _Loc(bus=us[0] if us else None, alt=us)
            exp = self.expected(sub) if us else None
            if exp and row["case_bar"] in exp[0]:
                backing.append("cne")
            elif exp:
                against.append("cne")
        if loc.method.startswith("CNE") or loc.method.startswith("verified"):
            against[0] = "cne" if loc.method.startswith("CNE") else "verified"
        if backing and len(against) == 1:
            row.update(verdict=INFOTEC_SUSPECT, sources_for_case=";".join(backing))
        elif len(against) >= 2:
            row.update(
                verdict=CASE_WRONG,
                confidence="high",
                sources_against_case=";".join(against),
            )
        elif row["dist_flag"] == "DISTANCE_SUSPECT":
            row.update(verdict=CASE_WRONG, confidence="medium",
                       sources_against_case=";".join(against + ["geography"]))  # fmt: skip
        else:
            row.update(verdict=UNRESOLVED, sources_against_case=";".join(against))
        # a weak location match caps the confidence (homonyms, co-location)
        if row["confidence"] and loc.confidence in ("low", "ambiguous"):
            row["confidence"] = {"high": "medium", "medium": "low"}.get(
                row["confidence"], "low"
            )


def relocation_table(
    rows: list[dict[str, Any]], case: SystemCase
) -> list[dict[str, Any]]:
    """``central,from_bar,to_bar,reason,source,confidence,source_format``
    (the #1031 columns plus the case's source format)."""
    out = []
    for r in rows:
        if r.get("verdict") != CASE_WRONG:
            continue
        out.append(
            {
                "central": r["element"],
                "from_bar": r["case_bar"],
                "to_bar": r["expected_bar"].split("/")[0],
                "reason": f"WRONG_AREA: connected at {r['real_connection']} "
                f"({r['reference_bus']}); {r['dist_km_to_case_bar']} km to {r['case_bar']}",
                "source": r["sources_against_case"],
                "confidence": r["confidence"],
                "source_format": case.source_format,
            }
        )
    return out
