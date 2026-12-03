# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Topology repairs: user overrides, island joins, the islands report.

Run after the build, in this order:

1. :func:`apply_overrides` -- the user's ``merge`` / ``tie`` rows (an
   editable CSV, see ``templates/overrides.csv``) win over any heuristic;
2. :func:`join_islands` -- a bus of a small island is merged into the
   main-island bus of the same voltage whose substation name matches
   (:func:`name_score`, reported with its score);
3. :func:`add_level_transformers` -- an island that is one voltage level
   of a substation whose other level is in the main island gets a
   typical transformer between them (flagged);
4. :func:`island_rows` -- what is still apart, with its best candidates,
   for manual ``merge`` / ``tie`` overrides.

Every repair is counted in the quality events.
"""

from __future__ import annotations

import csv
import functools
import re
from collections import defaultdict
from collections.abc import Callable
from dataclasses import dataclass
from difflib import SequenceMatcher
from pathlib import Path
from typing import Any

from infotec2gtopt import _typical as typ
from infotec2gtopt._network import Branch, Bus, Network
from infotec2gtopt._parse import norm, norm_words, parse_number
from infotec2gtopt._quality import Quality

#: Override actions: ``merge`` bus a into bus b; ``tie`` a short line
#: a-b; ``map_bus`` / ``map_unit`` gtopt name a -> Infotécnica name b
#: (``oppoint``); ``drop`` (ignore a gtopt bus's load and generation).
ACTIONS = ("merge", "tie", "map_bus", "map_unit", "drop")
OVERRIDE_COLUMNS = ("action", "a", "b", "share", "r_ohm", "x_ohm", "rate_mva", "note")

_DROP_WORDS = {"central", "s", "e", "se", "seccionadora", "subestacion", "tap", "off"}
_ROMAN_TAIL = re.compile(r"(i{1,3}|iv|v)$")


@dataclass
class Override:
    """One row of the overrides file."""

    action: str
    a: str
    b: str = ""
    share: float | None = None
    r_ohm: float | None = None
    x_ohm: float | None = None
    rate_mva: float | None = None
    note: str = ""


def read_overrides(path: Path | None) -> list[Override]:
    """Overrides CSV (``#`` comment lines allowed); unknown actions raise."""
    if path is None:
        return []
    out: list[Override] = []
    with path.open(newline="", encoding="utf-8") as fh:
        lines = [ln for ln in fh if ln.strip() and not ln.lstrip().startswith("#")]
    for r in csv.DictReader(lines):
        action = (r.get("action") or "").strip().lower()
        if action not in ACTIONS:
            raise ValueError(f"overrides: unknown action {action!r}")
        out.append(
            Override(
                action=action,
                a=(r.get("a") or "").strip(),
                b=(r.get("b") or "").strip(),
                share=parse_number(r.get("share")),
                r_ohm=parse_number(r.get("r_ohm")),
                x_ohm=parse_number(r.get("x_ohm")),
                rate_mva=parse_number(r.get("rate_mva")),
                note=(r.get("note") or "").strip(),
            )
        )
    return out


# -- names -------------------------------------------------------------------


def core_words(site: str) -> list[str]:
    """Words of a substation name without owner, ``central``, ``tap off``
    and the like (``CENTRAL RAPEL (ENEL GENERACION)`` -> [``rapel``]); a
    structure named after its tap keeps the tap's name (``EST. N°129A
    (TAP MISTRAL)`` -> [``mistral``])."""
    tap = re.search(r"\(\s*TAP\s+(?:OFF\s+)?([^)]*)\)", site, re.IGNORECASE)
    text = tap.group(1) if tap else re.sub(r"\([^)]*\)", " ", site)
    return [w for w in norm_words(text).split() if w not in _DROP_WORDS]


def core_name(site: str) -> str:
    """:func:`core_words` joined."""
    return "".join(core_words(site))


def _contains(long_: list[str], short: list[str]) -> bool:
    n = len(short)
    return any(long_[i : i + n] == short for i in range(len(long_) - n + 1))


def name_score(a: str, b: str) -> float:
    """Similarity of two substation names in [0, 1].

    1.0 same core name; 0.92 the words of one are a run of the other's
    (two words or 7+ letters: ``LOS VIENTOS`` in ``VALLE DE LOS
    VIENTOS``, not ``TALCA`` in ``TALCAHUANO`` nor ``MOVIL`` in ``TAP
    VITOR N°2 MOVIL``); 0.9 same core but a trailing roman
    numeral (``MALGARIDA I``) or a one-word name cut short (7+ letters:
    ``PETROQUIM`` / ``PETROQUIMICAS``); else 0.8 x the difflib ratio (spelling
    variants stay below the default threshold 0.85 unless near-equal)."""
    wa, wb = core_words(a), core_words(b)
    ca, cb = "".join(wa), "".join(wb)
    if not ca or not cb:
        return 0.0
    if ca == cb:
        return 1.0
    short, long_ = sorted((wa, wb), key=lambda w: len("".join(w)))
    letters = len("".join(short))
    if (letters >= 7 or (len(short) >= 2 and letters >= 5)) and _contains(long_, short):
        return 0.92
    if len(ca) >= 5 and _ROMAN_TAIL.sub("", ca) == _ROMAN_TAIL.sub("", cb):
        return 0.9
    if (
        len(short) == len(long_) == 1
        and len(short[0]) >= 7
        and long_[0].startswith(short[0])
    ):
        return 0.9
    return round(0.8 * SequenceMatcher(None, ca, cb).ratio(), 3)


# -- components --------------------------------------------------------------


def components(net: Network) -> tuple[dict[int, int], int]:
    """Bus uid -> component root over in-service branches, and the root
    of the main island (most unit Pmax, then most buses)."""
    parent = list(range(len(net.buses) + 1))

    def find(a: int) -> int:
        while parent[a] != a:
            parent[a] = parent[parent[a]]
            a = parent[a]
        return a

    for br in net.branches:
        if br.in_service:
            parent[find(br.bus_a)] = find(br.bus_b)
    root = {b.uid: find(b.uid) for b in net.buses}
    pmax: dict[int, float] = defaultdict(float)
    size: dict[int, int] = defaultdict(int)
    for b in net.buses:
        size[root[b.uid]] += 1
    for u in net.units:
        pmax[root[u.bus]] += u.pmax
    main = max(size, key=lambda r: (pmax[r], size[r])) if size else 0
    return root, main


def move_buses(net: Network, moved: dict[int, int]) -> None:
    """Redirect branches, units and shunts from ``moved`` keys to values.

    A moved bus stays in the list (uids are positions) as kind
    ``merged``; ``checks["merged_into"]`` keeps where it went, so a case
    bus matched by name to it lands on the bus that took its elements."""
    into: dict[int, int] = net.checks.setdefault("merged_into", {})
    for src, dst in moved.items():
        into[src] = dst
        net.bus(src).kind = "merged"
    for src in list(into):
        seen = {src}
        while into[src] in into and into[src] not in seen:
            seen.add(into[src])
            into[src] = into[into[src]]
    for br in net.branches:
        br.bus_a = moved.get(br.bus_a, br.bus_a)
        br.bus_b = moved.get(br.bus_b, br.bus_b)
    for u in net.units:
        u.bus = moved.get(u.bus, u.bus)
    for src, dst in moved.items():
        fr, to = net.bus(src), net.bus(dst)
        to.shunt_q += fr.shunt_q
        to.charging_q += fr.charging_q
        fr.shunt_q = fr.charging_q = 0.0
    net.branches[:] = [br for br in net.branches if br.bus_a != br.bus_b]


def _by_name(net: Network) -> dict[str, Bus]:
    return {norm(b.name): b for b in net.buses}


# -- 1. overrides --------------------------------------------------------------


def apply_overrides(
    net: Network,
    q: Quality,
    overrides: list[Override],
    new_branch: Callable[..., Branch],
) -> None:
    """Apply the ``merge`` and ``tie`` rows (by bus name, ``SITE kV``)."""
    names = _by_name(net)
    for ov in overrides:
        if ov.action not in ("merge", "tie"):
            continue
        a, b = names.get(norm(ov.a)), names.get(norm(ov.b))
        if a is None or b is None or a.uid == b.uid:
            q.event("override_bus_not_found", f"{ov.action}: {ov.a} / {ov.b}")
            continue
        if ov.action == "merge":
            move_buses(net, {a.uid: b.uid})
            q.event("override_merge", f"{a.name} -> {b.name}")
        else:
            cls = typ.line_class(a.kv)
            new_branch(
                name=f"TIE {a.name} - {b.name}",
                kind="line",
                bus_a=a.uid,
                bus_b=b.uid,
                kv=a.kv,
                r_ohm=ov.r_ohm if ov.r_ohm is not None else cls.r_ohm_km,
                x_ohm=ov.x_ohm if ov.x_ohm is not None else cls.x_ohm_km,
                rate_mva=ov.rate_mva or 1.732 * a.kv * cls.ampacity_ka,
                length_km=1.0,
                notes=["override"],
            )
            q.event("override_tie", f"{a.name} - {b.name}")


def _relevant(net: Network, root: dict[int, int], hv_kv: float = 66.0) -> set[int]:
    """Islands worth joining: with units, or with a bus >= ``hv_kv`` (a
    load bus of a PLP / PLEXOS case); bare MV islands stay apart."""
    out = {root[u.bus] for u in net.units}
    out |= {
        root[b.uid]
        for b in net.buses
        if b.kv >= hv_kv and b.kind not in ("star", "merged")
    }
    return out


# -- 2. fuzzy joins -------------------------------------------------------------


def _candidates(
    bus: Bus, pool: list[Bus], tol: float, k: int = 3
) -> list[tuple[float, Bus]]:
    got = [
        (name_score(bus.site_name, c.site_name), c)
        for c in pool
        if c.site != bus.site
        and c.kind != "merged"
        and abs(c.kv - bus.kv) <= tol * max(bus.kv, 1e-3)
    ]
    got.sort(key=lambda t: (-t[0], t[1].uid))
    return got[:k]


def join_islands(
    net: Network, q: Quality, min_score: float, tol: float
) -> list[dict[str, Any]]:
    """Merge one bus of each small island into its best-named main-island
    bus of the same voltage (score >= ``min_score``, a unique best).
    Repeats until nothing changes; returns the merges with scores."""
    done: list[dict[str, Any]] = []
    for _ in range(5):
        root, main = components(net)
        relevant = _relevant(net, root)
        pool = [b for b in net.buses if root[b.uid] == main and b.kind != "star"]
        best: dict[int, tuple[float, Bus, Bus]] = {}
        for b in net.buses:
            r = root[b.uid]
            if r == main or b.kind in ("star", "merged") or r not in relevant:
                continue
            cands = _candidates(b, pool, tol, 2)
            if not cands or cands[0][0] < min_score:
                continue
            if len(cands) > 1 and cands[1][0] == cands[0][0]:
                continue  # ambiguous
            if r not in best or cands[0][0] > best[r][0]:
                best[r] = (cands[0][0], b, cands[0][1])
        if not best:
            break
        moved = {b.uid: c.uid for _, b, c in best.values()}
        for score, b, c in best.values():
            q.event("island_joined_by_name", f"{b.name} -> {c.name} ({score:.2f})")
            done.append({"bus": b.name, "into": c.name, "score": score})
        move_buses(net, moved)
    return done


# -- 3. typical transformers between levels of one substation -----------------


def add_level_transformers(
    net: Network, q: Quality, new_branch: Callable[..., Branch]
) -> int:
    """One typical transformer per island that is a voltage level of a
    substation with another level in the main island (the transformer
    is missing from the registry or was dropped)."""
    root, main = components(net)
    at_site: dict[tuple[str, Any], list[Bus]] = defaultdict(list)
    for b in net.buses:
        if root[b.uid] == main and b.kind == "substation":
            at_site[b.site].append(b)
    pmax: dict[int, float] = defaultdict(float)
    for u in net.units:
        pmax[root[u.bus]] += u.pmax
    added: set[int] = set()
    relevant = _relevant(net, root)
    for b in net.buses:
        r = root[b.uid]
        if (
            r == main
            or r not in relevant
            or r in added
            or b.kind != "substation"
            or not at_site.get(b.site)
        ):
            continue
        other = min(at_site[b.site], key=functools.partial(_kv_gap, b.kv))
        hv, lv = (b, other) if b.kv >= other.kv else (other, b)
        sn = max(1.25 * pmax[r], 30.0)
        z = typ.transformer_z_pct(hv.kv) / 100.0 * hv.kv**2 / sn
        xr = typ.transformer_x_over_r(hv.kv)
        x = z * xr / (1.0 + xr * xr) ** 0.5
        new_branch(
            name=f"TYPICAL {hv.name}/{lv.name}",
            kind="transformer",
            bus_a=hv.uid,
            bus_b=lv.uid,
            kv=hv.kv,
            r_ohm=x / xr,
            x_ohm=x,
            rate_mva=sn,
            sn_mva=sn,
            notes=["typical"],
        )
        added.add(r)
        q.event("typical_transformer_added", f"{hv.name} / {lv.name}")
    return len(added)


def open_small_loops(net: Network, q: Quality, max_mva: float) -> list[str]:
    """Open every in-service transformer rated below ``max_mva`` whose two
    ends stay connected without it (it closes a loop).  Smallest first;
    a radial one (station service feeding its own bus) stays.  Returns
    the names opened (event ``small_transformer_loop_opened``)."""
    adj: dict[int, list[tuple[int, int]]] = defaultdict(list)
    for i, br in enumerate(net.branches):
        if br.in_service:
            adj[br.bus_a].append((br.bus_b, i))
            adj[br.bus_b].append((br.bus_a, i))
    small = sorted(
        (
            i
            for i, br in enumerate(net.branches)
            if br.in_service
            and br.kind.startswith("transformer")
            and br.rate_mva is not None
            and br.rate_mva < max_mva
        ),
        key=lambda i: net.branches[i].rate_mva or 0.0,
    )
    opened: set[int] = set()

    def linked(a: int, b: int, skip: int) -> bool:
        seen, stack = {a}, [a]
        while stack:
            u = stack.pop()
            for v, e in adj[u]:
                if e == skip or e in opened or v in seen:
                    continue
                if v == b:
                    return True
                seen.add(v)
                stack.append(v)
        return False

    names = []
    for i in small:
        br = net.branches[i]
        if linked(br.bus_a, br.bus_b, i):
            opened.add(i)
            br.in_service = False
            names.append(br.name)
            q.event("small_transformer_loop_opened", br.name)
    return names


def _kv_gap(kv: float, bus: Bus) -> float:
    return abs(bus.kv - kv)


# -- 4. what is left -------------------------------------------------------------


ISLAND_COLUMNS = (
    "island", "buses", "units", "pmax_mw", "kv", "sites", "cause",
    "bus", "candidate_1", "score_1", "candidate_2", "score_2",
)  # fmt: skip


def island_rows(net: Network, tol: float) -> list[dict[str, Any]]:
    """Islands other than the main one that hold units, with a cause and
    the two best main-island candidates of their highest-voltage bus."""
    root, main = components(net)
    members: dict[int, list[Bus]] = defaultdict(list)
    for b in net.buses:
        members[root[b.uid]].append(b)
    units: dict[int, list[float]] = defaultdict(list)
    for u in net.units:
        units[root[u.bus]].append(u.pmax)
    pool = [b for b in members[main] if b.kind != "star"]
    main_sites = {b.site for b in pool}
    problems = net.checks.get("line_problems", [])
    rows = []
    for r, bs in members.items():
        if r == main or not units.get(r):
            continue
        top = max(
            (b for b in bs if b.kind != "star"), key=lambda b: b.kv, default=bs[0]
        )
        sites = sorted({b.site_name for b in bs if b.kind != "star"})
        cores = {core_name(s) for s in sites} - {""}
        if any(b.site in main_sites for b in bs):
            cause = "level_not_linked"
        elif any(any(c and c in core_name(p["line"]) for c in cores) for p in problems):
            cause = "line_lost"
        else:
            cause = "no_line_in_registry"
        cands = _candidates(top, pool, tol, 2)
        row: dict[str, Any] = {
            "island": r,
            "buses": len(bs),
            "units": len(units[r]),
            "pmax_mw": round(sum(units[r]), 1),
            "kv": " ".join(f"{k:g}" for k in sorted({b.kv for b in bs}, reverse=True)),
            "sites": "; ".join(sites[:4]),
            "cause": cause,
            "bus": top.name,
        }
        for i, (score, c) in enumerate(cands, 1):
            row[f"candidate_{i}"] = c.name
            row[f"score_{i}"] = score
        rows.append(row)
    rows.sort(key=lambda w: -float(w["pmax_mw"]))
    return rows


def write_rows(
    path: Path, columns: tuple[str, ...], rows: list[dict[str, Any]]
) -> None:
    """CSV with the given columns."""
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=columns)
        w.writeheader()
        for r in rows:
            w.writerow({k: r.get(k, "") for k in columns})
