# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reduce the converted OSE2000 network onto the topology of a PLP case.

``ose2gtopt convert --reduce-network plp --plp DIR`` keeps one bus per PLP
bar and folds the rest of the OSE2000 network onto them:

1. **Bus match** (:func:`match_buses`).  Every PLP bar (``plpbar.dat``)
   is matched to an OSE2000 bar: the alias CSV first (bundled
   ``data/plp_bus_aliases.csv`` plus ``--plp-bus-aliases``), then the
   folded name with the voltage (``AltoNorte110`` = ``Alto Norte 110``),
   then the base name at the same voltage (``Atacama220_BP1`` ->
   ``Atacama 220``), then an abbreviation match at the same voltage
   (``PAzucar220`` -> ``Pan de Azucar 220``: every PLP token is a word,
   a word prefix or a known abbreviation, in order).  Several candidates
   are told apart by fewer unmatched words, by auxiliary-bar agreement
   (``_aux``/``Aux``) and finally by the graph distance to the OSE2000
   bars of the PLP bar's neighbours.  Anything still ambiguous or
   unmatched is reported, never guessed.
2. **Kept buses.**  The matched OSE2000 bars are the kept (terminal)
   buses.  Every other bar joins the kept bus nearest in series
   reactance (multi-source Dijkstra over ``|x|`` in per unit); bars of an
   island without a kept bus stay as they are.
3. **Equivalent lines.**  Lines inside one group vanish; the lines
   between two groups become one corridor equivalent (the parallel
   reactance / loss-preserving resistance of
   :func:`gtopt_reduce_network.aggregate_lines`).  Its limit per stage
   and block (``--corridor-capacity``) is, by default, the corridor flow
   at which its first operating member binds when the flow splits by
   susceptance share (``min F_l x_l / x_eq``; unlimited only when every
   operating member is), or with ``sum`` the sum of its members' limits
   (each times its operation, unlimited when a member is); it operates when
   any member operates; it has losses when a member has them, with
   ``loss_envelope`` = the sum of the members' ratings when unlimited.
   ``--plp-line-ratings plp`` uses the PLP limits of the PLP lines of the
   corridor instead.
4. **Elements** (generators, demands, batteries, ...) move to the kept
   bus of their bar; the reference angle moves with its bar.

The report lists every PLP line as ``represented`` (an equivalent line
joins its two kept buses), ``internal`` (both ends on one kept bus),
``unmatched`` (an end has no OSE2000 bar) or ``no_corridor`` (no OSE2000
line joins the two groups directly).
"""

from __future__ import annotations

import csv
import heapq
import json
import logging
import math
import re
from collections import defaultdict, deque
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any


from gtopt_reduce_network import (
    BusmapRow,
    LinemapRow,
    save_busmap,
    save_linemap,
)
from gtopt_shared.resources import package_data_file
from ose2gtopt.builder import CaseBuild
from ose2gtopt.equivalents import (
    _MIN_X_PU,
    STATION_X_PU,
    GroupedNetwork,
    apply_groups,
    nearest_groups,
    drop_inactive_lines,
    network_edges,
)
from ose2gtopt.reader import fold
from ose2gtopt.reduction import (
    EquivalentOptions,
    finish_reduction,
    limited_line_buses,
)

__all__ = [
    "BusMatch",
    "PlpLine",
    "PlpNetwork",
    "GroupedNetwork",
    "ReductionReport",
    "apply_groups",
    "load_aliases",
    "match_buses",
    "nearest_groups",
    "network_edges",
    "read_plp_network",
    "reduce_to_plp",
    "write_reduction",
]

logger = logging.getLogger(__name__)

#: PLP abbreviations (folded) -> the OSE2000 word
_ABBREV = {
    "nva": "nueva",
    "nvo": "nuevo",
    "sta": "santa",
    "sto": "santo",
    "fco": "francisco",
    "pto": "puerto",
    "gral": "general",
    "sn": "san",
}
_STOP = frozenset({"de", "del", "la", "las", "los", "el", "y"})
#: section / unit words: ``A``, ``B2``, ``I``, ``II``, ``1``
_SECTION = re.compile(r"[a-z]\d?|i{1,3}|iv|\d")
#: ``AltoNorte110`` / ``Tuniche154_II``; the voltage is a 2-3 digit run
#: not embedded in a longer number, so the tail of a 4-digit run
#: (``X2200``) is not read as 200 kV.
_PLP_NAME = re.compile(r"(.*?)(?<!\d)(\d{2,3})(?!\d)(\D.*)?")
_KV_WORD = re.compile(r"\d{2,}|\d+\.\d+")
_TOKENS = re.compile(r"[A-Z]+(?![a-z])|[A-Z]?[a-z]+|\d+")


# ---------------------------------------------------------------------------
# PLP network
# ---------------------------------------------------------------------------


@dataclass(frozen=True, slots=True)
class PlpLine:
    """One ``plpcnfli.dat`` line, ends by bar name."""

    name: str
    bus_a: str
    bus_b: str
    tmax_ab: float
    tmax_ba: float
    operational: bool


@dataclass(frozen=True, slots=True)
class PlpNetwork:
    """The bars and lines of a PLP case."""

    buses: tuple[str, ...]
    lines: tuple[PlpLine, ...]

    def neighbours(self) -> dict[str, set[str]]:
        """Bar -> bars joined to it by an operational line."""
        out: dict[str, set[str]] = defaultdict(set)
        for ln in self.lines:
            if ln.operational:
                out[ln.bus_a].add(ln.bus_b)
                out[ln.bus_b].add(ln.bus_a)
        return out


def read_plp_network(plp_dir: str | Path) -> PlpNetwork:
    """Read ``plpbar.dat`` and ``plpcnfli.dat`` with the plp2gtopt parsers."""
    # plp2gtopt pulls pandas & co.; import only when the option is used.
    from plp2gtopt.bus_parser import BusParser  # noqa: PLC0415
    from plp2gtopt.line_parser import LineParser  # noqa: PLC0415

    root = Path(plp_dir)
    if not root.is_dir():
        raise ValueError(f"--plp: {root} is not a directory")
    bars = BusParser(root / "plpbar.dat")
    bars.parse()
    by_num = {int(b["number"]): str(b["name"]) for b in bars.buses}
    lines = LineParser(root / "plpcnfli.dat")
    lines.parse()
    out = []
    for ln in lines.get_all():
        a, b = by_num.get(int(ln["bus_a"])), by_num.get(int(ln["bus_b"]))
        if a is None or b is None:
            raise ValueError(f"PLP line {ln['name']!r}: unknown bar number")
        out.append(
            PlpLine(
                name=str(ln["name"]),
                bus_a=a,
                bus_b=b,
                tmax_ab=float(ln["tmax_ab"]),
                tmax_ba=float(ln["tmax_ba"]),
                operational=bool(ln["operational"]),
            )
        )
    return PlpNetwork(buses=tuple(by_num[n] for n in sorted(by_num)), lines=tuple(out))


# ---------------------------------------------------------------------------
# Bus matching
# ---------------------------------------------------------------------------


@dataclass(frozen=True, slots=True)
class BusMatch:
    """The OSE2000 bar of one PLP bar (``None``: no counterpart)."""

    ose: str | None
    method: (
        str  # alias | exact | name | abbrev | sections | proximity | none | ambiguous
    )
    candidates: tuple[str, ...] = ()
    #: section bars of the same station (``Coronel A 066`` / ``Coronel B
    #: 066``) folded into the kept bus of ``ose``
    sections: tuple[str, ...] = ()


def _key(text: str) -> str:
    return re.sub(r"[^a-z0-9]", "", fold(text))


def _plp_parts(name: str) -> tuple[list[str], list[str], float | None, bool]:
    """``Tuniche154_II`` -> (["tuniche"], ["ii"], 154.0, False).

    Returns the name tokens, the suffix tokens after the voltage, the
    voltage and whether the bar is auxiliary (``aux`` in the suffix).
    """
    match = _PLP_NAME.fullmatch(name)
    if match is None:
        return [fold(t) for t in _TOKENS.findall(name)], [], None, False
    base, kv, suffix = match.group(1), match.group(2), match.group(3) or ""
    tokens = [fold(t) for t in _TOKENS.findall(base.replace("_", " "))]
    extra = [w for w in re.findall(r"[a-z0-9]+", fold(suffix)) if "aux" not in w]
    return tokens, extra, float(kv), "aux" in suffix.casefold()


def _ose_parts(name: str) -> tuple[list[str], float | None, bool]:
    """``Pan de Azucar Aux 220`` -> (["pan", "de", "azucar"], 220.0, True).

    The voltage is the last number of two or more digits (or with a
    decimal point): ``Talca 1 066`` -> (["talca", "1"], 66.0, False).
    """
    words = re.findall(r"[a-z0-9]+(?:\.[0-9]+)?", fold(name))
    kv_pos = [i for i, w in enumerate(words) if _KV_WORD.fullmatch(w)]
    kv = float(words.pop(kv_pos[-1])) if kv_pos else None
    aux = "aux" in words
    return [w for w in words if w != "aux"], kv, aux


def _token_fits(token: str, word: str) -> int | None:
    """0 = same word, 2 = prefix / abbreviation, None = no fit."""
    if token == word:
        return 0
    if _ABBREV.get(token) == word or word.startswith(token):
        return 2
    return None


def _extra(words: Sequence[str]) -> int:
    """Unmatched words: 2 each, 1 for a section word, 0 for a stop word."""
    return sum(0 if w in _STOP else 1 if _SECTION.fullmatch(w) else 2 for w in words)


def _abbrev_score(tokens: Sequence[str], words: Sequence[str]) -> int | None:
    """Cost of the best in-order alignment of PLP tokens to OSE2000 words."""
    if "".join(tokens) == "".join(words):
        return 0
    best: int | None = None

    def walk(ti: int, wi: int, cost: int) -> None:
        nonlocal best
        if best is not None and cost >= best:
            return
        if ti == len(tokens):
            rest = _extra(words[wi:])
            if best is None or cost + rest < best:
                best = cost + rest
            return
        for wj in range(wi, len(words)):
            skipped = _extra(words[wi:wj])
            fit = _token_fits(tokens[ti], words[wj])
            if fit is not None:
                walk(ti + 1, wj + 1, cost + skipped + fit)

    walk(0, 0, 0)
    return best


def load_aliases(paths: Iterable[str | Path | None]) -> dict[str, str | None]:
    """PLP bar -> OSE2000 bar (empty = no counterpart); later files win.

    ``None`` entries are the bundled table ``data/plp_bus_aliases.csv``.
    """
    out: dict[str, str | None] = {}
    for path in paths:
        if path is None:
            path = package_data_file(
                "ose2gtopt", "data", "plp_bus_aliases.csv", purpose="PLP bar aliases"
            )
        text = Path(path).read_text(encoding="utf-8")
        rows = csv.DictReader(line for line in text.splitlines() if line.strip())
        if not {"plp_bus", "ose_bus"} <= set(rows.fieldnames or ()):
            raise ValueError(f"alias table {path}: needs plp_bus,ose_bus columns")
        for row in rows:
            plp = (row["plp_bus"] or "").strip()
            if plp and not plp.startswith("#"):
                out[plp] = (row["ose_bus"] or "").strip() or None
    return out


def _sections_of_one_station(words: Sequence[Sequence[str]]) -> bool:
    """The names differ only in section words (``A`` / ``B``, ``1`` / ``2``)."""
    cores = {tuple(w for w in ws if not _SECTION.fullmatch(w)) for ws in words}
    return len(cores) == 1


def _hops(adj: Mapping[str, set[str]], start: str, goals: set[str]) -> int:
    """Edges from ``start`` to the nearest of ``goals`` (large if none)."""
    seen, queue = {start}, deque([(start, 0)])
    while queue:
        node, dist = queue.popleft()
        if node in goals:
            return dist
        for nxt in adj.get(node, ()):
            if nxt not in seen:
                seen.add(nxt)
                queue.append((nxt, dist + 1))
    return 1 << 20


def match_buses(
    plp: PlpNetwork,
    ose_buses: Sequence[str],
    ose_adj: Mapping[str, set[str]],
    aliases: Mapping[str, str | None],
) -> dict[str, BusMatch]:
    """Match every PLP bar to an OSE2000 bar (see the module docstring)."""
    ose_set = set(ose_buses)
    by_key = {_key(b): b for b in ose_buses}
    parts = {b: _ose_parts(b) for b in ose_buses}
    out: dict[str, BusMatch] = {}
    pending: dict[str, list[str]] = {}
    for name in plp.buses:
        if name in aliases:
            target = aliases[name]
            if target is not None and target not in ose_set:
                raise ValueError(
                    f"alias {name!r} -> {target!r}: no such bar in the OSE2000 case"
                )
            out[name] = BusMatch(target, "alias" if target else "none")
            continue
        if _key(name) in by_key:
            out[name] = BusMatch(by_key[_key(name)], "exact")
            continue
        tokens, suffix, kv, aux = _plp_parts(name)
        scored = []
        for b in ose_buses:
            words, b_kv, b_aux = parts[b]
            if kv is None or b_kv != kv:
                continue
            score = None
            if suffix:  # ``Tuniche154_II`` -> ``Tap Tuniche II 154`` first
                score = _abbrev_score(tokens + suffix, words)
            if score is None:
                score = _abbrev_score(tokens, words)
                score = None if score is None else score + 2 * bool(suffix)
            if score is not None:
                scored.append((score + 3 * (b_aux != aux), b))
        if not scored:
            out[name] = BusMatch(None, "none")
            continue
        low = min(s for s, _ in scored)
        best = sorted(b for s, b in scored if s == low)
        if len(best) == 1:
            out[name] = BusMatch(best[0], "name" if low == 0 else "abbrev")
        elif _sections_of_one_station([parts[b][0] for b in best]):
            out[name] = BusMatch(best[0], "sections", tuple(best), tuple(best[1:]))
        else:
            pending[name] = best
    plp_adj = plp.neighbours()
    for name, cands in pending.items():
        goals = {
            m.ose
            for n in plp_adj.get(name, ())
            if (m := out.get(n)) is not None and m.ose is not None
        }
        dist = {c: _hops(ose_adj, c, goals) for c in cands} if goals else {}
        near = min(dist.values(), default=None)
        best = [c for c in cands if dist.get(c) == near] if near is not None else cands
        if len(best) == 1:
            out[name] = BusMatch(best[0], "proximity", tuple(cands))
        else:
            out[name] = BusMatch(None, "ambiguous", tuple(cands))
    return {n: out[n] for n in plp.buses}


# ---------------------------------------------------------------------------
# Grouping
# ---------------------------------------------------------------------------


def _shortest_path(
    adj: Mapping[str, Sequence[tuple[str, float]]], src: str, dst: str
) -> list[tuple[str, float]]:
    """``[(bus, distance from src), ...]`` from ``src`` to ``dst`` (or [])."""
    dist, prev = {src: 0.0}, {}
    heap = [(0.0, src)]
    while heap:
        d, node = heapq.heappop(heap)
        if node == dst:
            break
        if d > dist[node]:
            continue
        for nxt, w in adj.get(node, ()):
            nd = d + max(w, _MIN_X_PU)
            if nd < dist.get(nxt, math.inf):
                dist[nxt], prev[nxt] = nd, node
                heapq.heappush(heap, (nd, nxt))
    if dst not in dist:
        return []
    path = [dst]
    while path[-1] != src:
        path.append(prev[path[-1]])
    return [(b, dist[b]) for b in reversed(path)]


def pin_plp_paths(
    plp: PlpNetwork,
    matches: Mapping[str, BusMatch],
    group: dict[str, str],
    edges: Sequence[tuple[str, str, float]],
) -> tuple[int, dict[str, list[str]]]:
    """Give every PLP line a direct corridor.

    Returns the number of paths pinned and, per PLP line left without a
    corridor, the kept bars its OSE2000 path runs through (empty: no
    path, or a bar pinned by an earlier path).

    A PLP line whose two kept buses have no OSE2000 line between their
    groups gets the shortest OSE2000 path (in reactance) between them:
    its inner bars join the group of the nearer end (split at half the
    path reactance).  Paths through a third kept bus or its station (a
    bar joined to it by a jumper, X <= 1e-4 p.u.), or through a bar an
    earlier path already pinned to another group, are left alone.
    """
    adj: dict[str, list[tuple[str, float]]] = defaultdict(list)
    for a, b, w in edges:
        adj[a].append((b, w))
        adj[b].append((a, w))
    kept = {m.ose for m in matches.values() if m.ose is not None}
    kept |= {
        jumper
        for a, b, w in edges
        if w <= STATION_X_PU
        for jumper, other in ((a, b), (b, a))
        if other in kept
    }
    pinned = 0
    via: dict[str, list[str]] = {}
    locked: set[str] = set()
    for ln in plp.lines:
        end_a, end_b = matches[ln.bus_a].ose, matches[ln.bus_b].ose
        if not ln.operational or end_a is None or end_b is None:
            continue
        ga, gb = group[end_a], group[end_b]
        if ga == gb or any({group[u], group[v]} == {ga, gb} for u, v, _w in edges):
            continue
        path = _shortest_path(adj, end_a, end_b)
        inner = path[1:-1]
        if not path or any(
            bus in kept or (bus in locked and group[bus] not in (ga, gb))
            for bus, _d in inner
        ):
            via[ln.name] = sorted({group[bus] for bus, _d in inner} - {ga, gb})
            continue
        half = path[-1][1] / 2.0
        for bus, dist in inner:
            if bus not in locked:
                group[bus] = ga if dist <= half else gb
                locked.add(bus)
        pinned += 1
    return pinned, via


# ---------------------------------------------------------------------------
# Reduction
# ---------------------------------------------------------------------------


@dataclass
class ReductionReport:
    """What the reduction kept, merged and could not represent."""

    buses_full: int
    lines_full: int
    buses: int
    lines: int
    plp_buses: int
    plp_lines: int
    kept_buses: int
    island_buses: int
    match_methods: dict[str, int]
    unmatched_plp_buses: list[str]
    shared_ose_buses: dict[str, list[str]]
    plp_line_status: dict[str, int]
    plp_lines_not_represented: list[dict[str, str]]
    lossless_unlimited_equivalents: int
    pinned_paths: int = 0
    #: inactive lines dropped, Kron / loss-fold / aux-section reports
    equivalents: dict[str, Any] = field(default_factory=dict)
    matches: dict[str, dict[str, Any]] = field(default_factory=dict)
    busmap: list[BusmapRow] = field(default_factory=list, repr=False)
    linemap: list[LinemapRow] = field(default_factory=list, repr=False)

    def as_dict(self) -> dict[str, Any]:
        out = asdict(self)
        del out["busmap"], out["linemap"]
        return out


def reduce_to_plp(
    build: CaseBuild,
    plp: PlpNetwork,
    *,
    aliases: Mapping[str, str | None] | None = None,
    line_ratings: str = "corridor",
    options: EquivalentOptions | None = None,
) -> ReductionReport:
    """Reduce ``build`` in place onto the bars of ``plp``."""
    if line_ratings not in ("corridor", "plp"):
        raise ValueError(f"line_ratings must be corridor|plp, got {line_ratings!r}")
    options = options or EquivalentOptions()
    system = build.planning["system"]
    line_items = list(system.get("line_array", []))
    inactive = drop_inactive_lines(build)
    buses = [str(b["name"]) for b in system["bus_array"]]
    edges = network_edges(build)
    adj: dict[str, set[str]] = defaultdict(set)
    for a, b, _w in edges:
        adj[a].add(b)
        adj[b].add(a)

    matches = match_buses(plp, buses, adj, aliases or {})
    kept = sorted({m.ose for m in matches.values() if m.ose is not None})
    section_of = {sec: m.ose for m in matches.values() if m.ose for sec in m.sections}
    group = {
        b: section_of.get(g, g)
        for b, g in nearest_groups(buses, edges, [*kept, *section_of]).items()
    }
    limited = None
    added: list[str] = []
    if options.keep_limited:
        added, limited = limited_line_buses(
            build,
            group,
            options.keep_limited,
            threshold=options.limited_threshold,
            margin=options.limited_margin,
        )
        if added:
            section_of = {s: k for s, k in section_of.items() if s not in added}
            group = {
                b: section_of.get(g, g)
                for b, g in nearest_groups(
                    buses, edges, [*kept, *section_of, *added]
                ).items()
            }
    pinned, via = pin_plp_paths(plp, matches, group, edges)
    group.update({b: b for b in added})  # a pinned path never takes them
    plp_limits = _plp_corridors(plp, matches, group) if line_ratings == "plp" else None
    ends = [(matches[ln.bus_a].ose, matches[ln.bus_b].ose) for ln in plp.lines]
    forced = [
        (group[ea], group[eb])
        for (ea, eb), ln in zip(ends, plp.lines)
        if ln.operational
        and ea is not None
        and eb is not None
        and group[ea] != group[eb]
    ]
    net, extra = finish_reduction(
        build,
        group,
        options,
        inactive=inactive,
        forced=forced,
        corridor_limits=plp_limits,
    )
    report = _report(
        plp,
        matches,
        group,
        buses,
        line_items,
        net.lines,
        net.reps,
        kept,
        net.lossless,
        via,
    )
    report.pinned_paths = pinned
    if limited is not None:
        extra["limited_lines"] = asdict(limited)
    report.equivalents = extra
    report.busmap = net.busmap
    report.linemap = net.linemap
    _issues(build, report)
    return report


def _plp_corridors(
    plp: PlpNetwork, matches: Mapping[str, BusMatch], group: Mapping[str, str]
) -> dict[tuple[str, str], tuple[float, float]]:
    """(kept A, kept B) -> summed PLP limits A->B, B->A of its PLP lines."""
    out: dict[tuple[str, str], tuple[float, float]] = {}
    for ln in plp.lines:
        a, b = matches[ln.bus_a].ose, matches[ln.bus_b].ose
        if not ln.operational or a is None or b is None:
            continue
        ga, gb = group[a], group[b]
        if ga == gb:
            continue
        for key, ab, ba in (
            ((ga, gb), ln.tmax_ab, ln.tmax_ba),
            ((gb, ga), ln.tmax_ba, ln.tmax_ab),
        ):
            old = out.get(key, (0.0, 0.0))
            out[key] = (old[0] + ab, old[1] + ba)
    return out


def _report(
    plp: PlpNetwork,
    matches: Mapping[str, BusMatch],
    group: Mapping[str, str],
    buses: Sequence[str],
    old_lines: Sequence[Mapping[str, Any]],
    new_lines: Sequence[Mapping[str, Any]],
    reps: Sequence[str],
    kept: Sequence[str],
    lossless: int,
    via: Mapping[str, list[str]],
) -> ReductionReport:
    corridors = {frozenset((ln["bus_a"], ln["bus_b"])) for ln in new_lines}
    status: dict[str, int] = defaultdict(int)
    missing = []
    for ln in plp.lines:
        if not ln.operational:
            status["not_operational"] += 1
            continue
        a, b = matches[ln.bus_a].ose, matches[ln.bus_b].ose
        if a is None or b is None:
            kind = "unmatched"
        elif group[a] == group[b]:
            kind = "internal"
        elif frozenset((group[a], group[b])) in corridors:
            kind = "represented"
        else:
            kind = "no_corridor"
        status[kind] += 1
        if kind in ("unmatched", "no_corridor"):
            missing.append(
                {
                    "line": ln.name,
                    "status": kind,
                    "ose_a": a or "",
                    "ose_b": b or "",
                    "via": " / ".join(via.get(ln.name, [])),
                }
            )
    shared: dict[str, list[str]] = defaultdict(list)
    for name, m in matches.items():
        if m.ose is not None:
            shared[m.ose].append(name)
    methods: dict[str, int] = defaultdict(int)
    for m in matches.values():
        methods[m.method] += 1
    return ReductionReport(
        buses_full=len(buses),
        lines_full=len(old_lines),
        buses=len(reps),
        lines=len(new_lines),
        plp_buses=len(plp.buses),
        plp_lines=len(plp.lines),
        kept_buses=len(kept),
        island_buses=len(reps) - len(kept),
        match_methods=dict(sorted(methods.items())),
        unmatched_plp_buses=[n for n, m in matches.items() if m.ose is None],
        shared_ose_buses={k: v for k, v in sorted(shared.items()) if len(v) > 1},
        plp_line_status=dict(sorted(status.items())),
        plp_lines_not_represented=missing,
        lossless_unlimited_equivalents=lossless,
        matches={
            n: {"ose": m.ose, "method": m.method, "candidates": list(m.candidates)}
            for n, m in matches.items()
        },
    )


def _issues(build: CaseBuild, report: ReductionReport) -> None:
    msgs = [
        f"--reduce-network plp: {report.buses_full} -> {report.buses} buses "
        f"({report.kept_buses} kept for {report.plp_buses} PLP bars, "
        f"{report.island_buses} island), {report.lines_full} -> {report.lines} "
        f"lines; PLP lines: "
        + ", ".join(f"{k}={v}" for k, v in report.plp_line_status.items())
    ]
    if report.unmatched_plp_buses:
        msgs.append(
            f"--reduce-network plp: {len(report.unmatched_plp_buses)} PLP bar(s) "
            "without an OSE2000 bar (add them to --plp-bus-aliases): "
            + ", ".join(report.unmatched_plp_buses)
        )
    msgs += [
        f"--reduce-network plp: PLP line {row['line']!r} not represented "
        f"({row['status']}"
        + (f"; its OSE2000 path runs through {row['via']}" if row["via"] else "")
        + ")"
        for row in report.plp_lines_not_represented
    ]
    for msg in msgs:
        logger.warning("%s", msg)
    build.issues.extend(msgs)


def write_reduction(report: ReductionReport, out_dir: str | Path) -> None:
    """``reduce_plp_report.json`` + ``busmap.csv`` / ``linemap.csv``."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    (out / "reduce_plp_report.json").write_text(
        json.dumps(report.as_dict(), indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    save_busmap(report.busmap, out / "busmap.csv")
    save_linemap(report.linemap, out / "linemap.csv")
