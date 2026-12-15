# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Line audit: R, X and capacity of every case line vs Infotécnica.

Each case line A-B is compared with the reference corridor between the
reference buses of A and B that crosses no other case bar
(:func:`gtopt_check_system._electrical.two_terminal`).  Case lines
between the same two bars (or alias bars, ``X220_BP2``) are a parallel
group and are compared together.  Classes: ``OK``, ``DIFF_R``,
``DIFF_X``, ``DIFF_CAP`` (several may apply), ``NO_MATCH``.
"""

from __future__ import annotations

import math
from collections import defaultdict
from dataclasses import dataclass
from typing import Any

from gtopt_check_system._case import CaseLine, SystemCase
from gtopt_check_system._electrical import Branch, Equivalent, two_terminal
from gtopt_check_system._reference import Reference, anchor_bars
from gtopt_check_system._verdict import (
    CASE_WRONG,
    INFOTEC_SUSPECT,
    UNRESOLVED,
    Opinion,
    agrees,
    line_plausible,
    rel_err,
    trafo_plausible,
)

#: Standard SEN voltages [kV] for the kV-base error detector.
STD_KV = (13.8, 23.0, 33.0, 66.0, 110.0, 154.0, 220.0, 345.0, 500.0)
#: Reactance below which a corridor is a tie (bus coupler, short tap) [p.u.].
TIE_PU = 5e-4
#: Relative closeness of a ratio to a suspicious factor.
FACTOR_TOL = 0.08


@dataclass
class LineOptions:
    """Tolerances (relative, symmetric in log terms).

    Defaults calibrated on the CEN PLP 2026-10 case (method: the p95 of
    the matched elements that agree within 50 %)."""

    x_tol: float = 0.35
    r_tol: float = 0.40
    cap_tol: float = 0.10
    n1: bool = True


@dataclass
class _Group:
    lines: list[CaseLine]
    a: str
    b: str

    @property
    def active(self) -> list[CaseLine]:
        return [ln for ln in self.lines if ln.active and (ln.tmax or 0) > 0]

    def z(self) -> tuple[float | None, float | None]:
        """Parallel R, X [p.u.] of the active lines (all if none active)."""
        use = self.active or self.lines
        ys = []
        for ln in use:
            if ln.x_pu is None:
                return None, None
            z = complex(ln.r_pu or 0.0, ln.x_pu)
            if abs(z) == 0:
                return 0.0, 0.0
            ys.append(1.0 / z)
        if not ys:
            return None, None
        z = 1.0 / sum(ys)
        return z.real, z.imag

    def cap(self, normal: bool = False) -> float | None:
        vals = []
        for ln in self.active:
            if normal:
                v = max(ln.tmax_normal_ab or 0.0, ln.tmax_normal_ba or 0.0) or None
            else:
                v = ln.tmax
            if v is None:
                return None
            vals.append(v)
        return sum(vals) if vals else None


def _bar_maps(
    case: SystemCase, ref: Reference
) -> tuple[dict[str, frozenset[int]], set[int]]:
    anch = {b: frozenset(ref.anchors[b]) for b in case.buses if ref.anchors.get(b)}
    allu = set().union(*anch.values()) if anch else set()
    return anch, allu


def _case_branches(case: SystemCase) -> list[Branch]:
    out = []
    for ln in case.lines:
        if ln.x_pu is None or not ln.active or not (ln.tmax or 0) > 0:
            continue
        out.append(
            Branch(
                ln.uid, ln.name, ln.bus_a, ln.bus_b, ln.r_pu or 0.0, ln.x_pu, ln.tmax
            )
        )
    return out


class _Peer:
    """Another gtopt case of the same system as an independent source."""

    def __init__(self, peer: SystemCase, ref: Reference, case_bars: list[str]) -> None:
        self.case = peer
        self.branches = _case_branches(peer)
        self.label = f"peer:{peer.source_format}"
        anchors = {b: ref.anchors.get(b, set()) for b in case_bars}
        self.of_bar: dict[str, set[str]] = defaultdict(set)
        for pb in peer.buses:
            if pb in anchors:
                self.of_bar[pb].add(pb)
                continue
            pa = ref.anchors.get(pb, set())
            for cb, ca in anchors.items():
                if pa and ca and pa & ca:
                    self.of_bar[cb].add(pb)

    def equivalent(self, a: str, b: str, n1: bool) -> Equivalent | None:
        ta, tb = self.of_bar.get(a, set()), self.of_bar.get(b, set())
        other: set[Any] = set()
        for cbar, pbs in self.of_bar.items():
            if cbar not in (a, b):
                other |= pbs
        return two_terminal(self.branches, set(ta), set(tb), other - ta - tb, n1=n1)


def _near(value: float | None, target: float) -> bool:
    return value is not None and target > 0 and abs(value / target - 1.0) <= FACTOR_TOL


def pattern_flags(
    x_ratio: float | None, kv: float | None, length_km: float | None
) -> list[str]:
    """Known error signatures of a case/reference reactance ratio."""
    out: list[str] = []
    if x_ratio is None:
        return out
    for f, lab in ((3.0, "FACTOR_3"), (math.sqrt(3.0), "FACTOR_SQRT3")):
        if _near(x_ratio, f) or _near(x_ratio, 1.0 / f):
            out.append(lab)
    if kv:
        for k in STD_KV:
            if abs(k - kv) / kv < 0.1:
                continue
            f = (kv / k) ** 2
            if _near(x_ratio, f) or _near(x_ratio, 1.0 / f):
                out.append(f"KV_BASE({kv:g}/{k:g})")
    if length_km and length_km > 3.0 and _near(x_ratio, 1.0 / length_km):
        out.append("PER_KM_WITHOUT_LENGTH")
    return out


def _cap_check(
    grp: _Group, eq: Equivalent, tol: float
) -> tuple[bool | None, str, float | None, float | None]:
    """(agrees, matched rating, case cap, reference cap of the match)."""
    cands = [("forced/summer", eq.cap), ("nominal", eq.cap_alt), ("n-1", eq.cap_n1)]
    caps = [("tmax", grp.cap()), ("tmax_normal", grp.cap(normal=True))]
    misses: list[tuple[float, str, float | None, float | None]] = []
    for cl, cv in caps:
        for rl, rv in cands:
            if agrees(cv, rv, tol):
                return True, f"{cl}={rl}", cv, rv
            e = rel_err(cv, rv)
            if e is not None:
                misses.append((abs(e), f"{cl}~{rl}", cv, rv))
    if not misses:
        return None, "", grp.cap(), eq.cap
    _, label, cv, rv = min(misses, key=lambda t: t[0])
    return False, label, cv, rv


def _fmt(v: float | None, nd: int = 4) -> Any:
    return "" if v is None else round(v, nd)


def audit_lines(
    case: SystemCase,
    ref: Reference,
    opts: LineOptions | None = None,
    peer: SystemCase | None = None,
    congestion: dict[str, tuple[float, str]] | None = None,
) -> list[dict[str, Any]]:
    """One row per case line."""
    opts = opts or LineOptions()
    bars = list(case.buses) + (list(peer.buses) if peer else [])
    anchor_bars(ref, list(dict.fromkeys(bars)))
    anch, allu = _bar_maps(case, ref)
    pe = _Peer(peer, ref, list(case.buses)) if peer else None
    groups: dict[Any, _Group] = {}
    rows = []
    for ln in case.lines:
        a, b = anch.get(ln.bus_a), anch.get(ln.bus_b)
        if not a or not b:
            missing = [x for x, s in ((ln.bus_a, a), (ln.bus_b, b)) if not s]
            notes = [
                f"{m}: {ref.anchor_note.get(m, 'no reference bus')}" for m in missing
            ]
            rows.append(_row(ln, None, None, "NO_MATCH", notes=notes))
            continue
        key = tuple(sorted((a, b), key=min))
        groups.setdefault(key, _Group([], ln.bus_a, ln.bus_b)).lines.append(ln)
    for key, grp in groups.items():
        a, b = key
        eq = (
            None
            if a & b
            else two_terminal(ref.branches, set(a), set(b), allu - a - b, opts.n1)
        )
        peq = pe.equivalent(grp.a, grp.b, n1=False) if pe else None
        for ln in grp.lines:
            if eq is None:
                if a & b:
                    rows.append(
                        _row(
                            ln,
                            grp,
                            None,
                            "NO_MATCH",
                            ["both bars on the same reference bus"],
                        )
                    )
                    continue
                via = crossed_bars(ref, a, b, anch)
                row = _row(
                    ln,
                    grp,
                    None,
                    "NO_MATCH",
                    [
                        "no reference path between the bars without crossing another case bar"
                        + (
                            f"; the shortest reference path crosses {', '.join(via)}"
                            if via
                            else "; the bars are not connected in the reference build"
                        )
                    ],
                )
                row["flags"] = "TOPOLOGY_DIFF" if via else "REFERENCE_ISLAND"
                rows.append(row)
                continue
            row = _compare(ln, grp, eq, peq, opts, pe.label if pe else "peer")
            caps = series_caps_at(ref, a | b, ln.kv)
            if caps:
                _series_comp(row, caps)
            rows.append(row)
    cong = congestion or {}
    for r in rows:
        share, runs = cong.get(r["line"], (None, ""))
        r["congestion_share"] = "" if share is None else share
        r["congestion_runs"] = runs
    rows.sort(key=lambda r: r["uid"])
    return rows


def _row(
    ln: CaseLine,
    grp: _Group | None,
    eq: Equivalent | None,
    klass: str,
    notes: list[str],
) -> dict[str, Any]:
    return {
        "uid": ln.uid,
        "line": ln.name,
        "bus_a": ln.bus_a,
        "bus_b": ln.bus_b,
        "kv": _fmt(ln.kv, 1),
        "active": ln.active and (ln.tmax or 0) > 0,
        "use_losses": ln.use_losses,
        "parallel_group": ";".join(x.name for x in grp.lines)
        if grp and len(grp.lines) > 1
        else "",
        "r_pu": _fmt(ln.r_pu, 5),
        "x_pu": _fmt(ln.x_pu, 5),
        "r_ohm": _fmt(ln.ohm(ln.r_pu), 3),
        "x_ohm": _fmt(ln.ohm(ln.x_pu), 3),
        "tmax_ab": _fmt(ln.tmax_ab, 1),
        "tmax_ba": _fmt(ln.tmax_ba, 1),
        "tmax_normal": _fmt(
            max(ln.tmax_normal_ab or 0, ln.tmax_normal_ba or 0) or None, 1
        ),
        "class": klass,
        "flags": "",
        "verdict": "",
        "confidence": "",
        "sources_against_case": "",
        "sources_for_case": "",
        "notes": " | ".join(notes),
    }


def _compare(
    ln: CaseLine,
    grp: _Group,
    eq: Equivalent,
    peq: Equivalent | None,
    opts: LineOptions,
    peer_label: str,
) -> dict[str, Any]:
    r_c, x_c = grp.z()
    row = _row(ln, grp, eq, "OK", notes=[])
    trafo = bool(eq.kinds & {"transformer", "transformer3w"})
    row.update(
        group_r_pu=_fmt(r_c, 5),
        group_x_pu=_fmt(x_c, 5),
        group_tmax=_fmt(grp.cap(), 1),
        ref_r_pu=_fmt(eq.r, 5),
        ref_x_pu=_fmt(eq.x, 5),
        ref_cap=_fmt(eq.cap, 1),
        ref_cap_nominal=_fmt(eq.cap_alt, 1),
        ref_cap_n1=_fmt(eq.cap_n1, 1),
        ref_length_km=_fmt(eq.length_km, 1),
        ref_kind="transformer" if trafo else "line",
        ref_elements="; ".join(f"{n} ({s:.2f})" for n, s in eq.elements[:5]),
        ref_n_elements=eq.n_elements,
        peer_x_pu=_fmt(peq.x if peq else None, 5),
        peer_r_pu=_fmt(peq.r if peq else None, 5),
        peer_cap=_fmt(peq.cap if peq else None, 1),
        err_x=_fmt(rel_err(x_c, eq.x), 3),
        err_r=_fmt(rel_err(r_c, eq.r), 3),
    )
    classes, flags, verdicts = [], [], []

    def plaus(r: float | None, x: float | None) -> bool | None:
        if trafo:
            return trafo_plausible(x, eq.cap_alt or eq.cap)
        return line_plausible(r, x, ln.kv, eq.length_km)

    tie = (x_c is not None and abs(x_c) < TIE_PU) and abs(eq.x) < TIE_PU
    x_ok = True if tie else agrees(x_c, eq.x, opts.x_tol)
    if x_ok is False:
        classes.append("DIFF_X")
        op = Opinion(x_c, {"infotecnica": eq.x, peer_label: peq.x if peq else None})
        op.case_plausible, op.infotec_plausible = plaus(r_c, x_c), plaus(eq.r, eq.x)
        verdicts.append(("reactance", op.verdict(opts.x_tol)))
        flags += pattern_flags(
            x_c / eq.x if x_c and eq.x else None, ln.kv, eq.length_km
        )
    lossy = ln.use_losses or (r_c or 0) > 0
    if ln.use_losses and not (ln.r_pu or 0) > 0:
        flags.append("R0_LOSSY")
    if lossy and not tie and eq.r > 0 and agrees(r_c, eq.r, opts.r_tol) is False:
        classes.append("DIFF_R")
        op = Opinion(r_c, {"infotecnica": eq.r, peer_label: peq.r if peq else None})
        verdicts.append(("resistance", op.verdict(opts.r_tol)))
    if any(x.soft_cap for x in grp.lines):
        flags.append("SOFT_CAP")
        ok, which, cv, rv = _cap_check(grp, eq, opts.cap_tol)
        row.update(matched_rating=which, err_cap=_fmt(rel_err(cv, rv), 3))
    elif grp.active:
        ok, which, cv, rv = _cap_check(grp, eq, opts.cap_tol)
        row.update(matched_rating=which, err_cap=_fmt(rel_err(cv, rv), 3))
        if ok is False:
            classes.append("DIFF_CAP")
            op = Opinion(cv, {"infotecnica": rv, peer_label: peq.cap if peq else None})
            verdicts.append(("tmax", op.verdict(opts.cap_tol)))
            if _near(rel_err(cv, rv), math.sqrt(3.0) - 1.0):
                flags.append("CAP_FACTOR_SQRT3")
    else:
        flags.append("INACTIVE")
    if ln.tmax_ab and ln.tmax_ba and abs(ln.tmax_ab / ln.tmax_ba - 1.0) > 0.05:
        flags.append("ASYMMETRIC_RATING")
    if (
        not trafo
        and r_c
        and x_c
        and (rng := _xr(ln.kv))
        and not rng[0] <= x_c / r_c <= rng[1]
    ):
        flags.append("XR_ANOMALY")
    row["class"] = ";".join(classes) or "OK"
    row["flags"] = ";".join(dict.fromkeys(flags))
    _set_verdict(row, verdicts)
    return row


def crossed_bars(
    ref: Reference,
    a: frozenset[int],
    b: frozenset[int],
    anch: dict[str, frozenset[int]],
) -> list[str]:
    """Case bars on the least-reactance reference path from A to B
    (empty when B is unreachable)."""
    # pylint: disable-next=import-outside-toplevel
    import networkx as nx

    g = nx.Graph()
    for br in ref.branches:
        w = abs(br.x) + 1e-4
        if not g.has_edge(br.a, br.b) or g[br.a][br.b]["w"] > w:
            g.add_edge(br.a, br.b, w=w)
    src, dst = ("A",), ("B",)
    g.add_edges_from((src, u, {"w": 0.0}) for u in a if u in g)
    g.add_edges_from((u, dst, {"w": 0.0}) for u in b if u in g)
    try:
        path = nx.shortest_path(g, src, dst, weight="w")
    except (nx.NetworkXNoPath, nx.NodeNotFound):
        return []
    by_bus: dict[int, list[str]] = defaultdict(list)
    for cbar, us in anch.items():
        for u in us:
            by_bus[u].append(cbar)
    out: list[str] = []
    for u in path[1:-1]:
        if u in a or u in b:
            continue
        for cbar in by_bus.get(u, []):
            if cbar not in out:
                out.append(cbar)
    return out


def series_caps_at(ref: Reference, buses: set[int], kv: float | None) -> list[str]:
    """Series capacitors at the sites of the terminal buses (same kV)."""
    # pylint: disable-next=import-outside-toplevel
    from infotec2gtopt._parse import norm

    sites = {norm(p) for u in buses for p in ref.bus_site(u).split(";")}
    out = []
    for site, ckv, xc, name in ref.series_caps:
        if site in sites and (ckv is None or not kv or abs(ckv / kv - 1.0) < 0.1):
            out.append(f"{name} ({xc:g} ohm)" if xc else name)
    return out


def _series_comp(row: dict[str, Any], caps: list[str]) -> None:
    """The reference build omits series capacitors: a lower case X on a
    compensated corridor is not evidence against the case."""
    row["flags"] = ";".join(x for x in (row["flags"], "SERIES_COMPENSATION") if x)
    row["notes"] = " | ".join(
        x
        for x in (
            row["notes"],
            "series capacitors not in the reference build: " + ", ".join(caps),
        )
        if x
    )
    if (
        "DIFF_X" in row["class"]
        and str(row.get("verdict_fields", "")).find("reactance:") >= 0
    ):
        fields = [
            "reactance:unresolved" if f.startswith("reactance:") else f
            for f in str(row["verdict_fields"]).split(";")
        ]
        row["verdict_fields"] = ";".join(fields)
        others = [f.split(":")[1] for f in fields]
        for order in (CASE_WRONG, INFOTEC_SUSPECT, UNRESOLVED):
            if order in others:
                row["verdict"] = order
                if order != CASE_WRONG:
                    row["confidence"] = ""
                break


def _xr(kv: float | None) -> tuple[float, float] | None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_system._verdict import xr_range

    return xr_range(kv)


def _set_verdict(
    row: dict[str, Any], verdicts: list[tuple[str, tuple[str, str, list[str]]]]
) -> None:
    if not verdicts:
        return
    for order in (CASE_WRONG, INFOTEC_SUSPECT, UNRESOLVED):
        hit = [(f, v) for f, v in verdicts if v[0] == order]
        if hit:
            row["verdict"] = order
            row["confidence"] = hit[0][1][1]
            src = sorted({s for _, v in hit for s in v[2]})
            key = (
                "sources_for_case"
                if order == INFOTEC_SUSPECT
                else "sources_against_case"
            )
            row[key] = ";".join(src)
            row["verdict_fields"] = ";".join(f"{f}:{v[0]}" for f, v in verdicts)
            return


def line_corrections(
    rows: list[dict[str, Any]], case: SystemCase
) -> list[dict[str, Any]]:
    """Parameter-correction rows of the ``case_wrong`` lines."""
    by = {ln.name: ln for ln in case.lines}
    out = []
    for r in rows:
        if r.get("verdict") != CASE_WRONG:
            continue
        ln = by[r["line"]]
        fields = dict(
            f.split(":") for f in str(r.get("verdict_fields", "")).split(";") if f
        )
        for fld, (cur, refv, grpv) in {
            "reactance": (ln.x_raw, r.get("ref_x_pu"), r.get("group_x_pu")),
            "resistance": (ln.r_raw, r.get("ref_r_pu"), r.get("group_r_pu")),
        }.items():
            if fields.get(fld) != CASE_WRONG or cur is None or not refv or not grpv:
                continue
            out.append(
                _corr(
                    r,
                    case,
                    fld,
                    cur,
                    cur * float(refv) / float(grpv),
                    "ohm" if ln.voltage else "pu",
                )
            )
        if (
            fields.get("tmax") == CASE_WRONG
            and r.get("group_tmax")
            and r.get("ref_cap")
        ):
            scale = float(r["ref_cap"]) / float(r["group_tmax"])
            for fld, cur in (("tmax_ab", ln.tmax_ab), ("tmax_ba", ln.tmax_ba)):
                if cur:
                    out.append(_corr(r, case, fld, cur, cur * scale, "MW"))
    return out


def _corr(
    r: dict[str, Any], case: SystemCase, fld: str, cur: float, new: float, unit: str
) -> dict[str, Any]:
    return {
        "element_class": "Line",
        "element": r["line"],
        "uid": r["uid"],
        "field": fld,
        "from_value": round(cur, 5),
        "to_value": round(new, 5),
        "unit": unit,
        "reason": f"{r['class']} {r.get('flags', '')}".strip()
        + f"; reference {r.get('ref_elements', '')}",
        "source": r.get("sources_against_case", ""),
        "confidence": r.get("confidence", ""),
        "source_format": case.source_format,
    }


def calibrate(rows: list[dict[str, Any]], col: str, loose: float = 0.5) -> float | None:
    """p95 of ``|col|`` over matched rows that agree within ``loose``
    (the #1031 rule: thresholds from the matched OK population)."""
    vals = sorted(
        abs(float(r[col]))
        for r in rows
        if r.get(col) not in ("", None) and abs(float(r[col])) <= loose
    )
    if not vals:
        return None
    return vals[min(len(vals) - 1, int(math.ceil(0.95 * len(vals))) - 1)]
