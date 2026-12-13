# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Verified full ↔ reduced network map.
The reduction writes three audit artefacts (``busmap``, ``linemap``,
``aggregator``).  :func:`verify_network_map` checks that they form a
complete, unambiguous map between the full and the reduced case, and that
the aggregated parameters of the reduced case are the ones the map
implies:

``M1`` buses
    every full bus maps to exactly one bus of the reduced case.
``M2`` lines
    every full line maps to exactly one reduced line (following
    merge chains: a local parallel / series merge, then the inter-cluster
    corridor), or is declared dropped with a reason (``intra-cluster``);
    a line with no row is accepted only when the reduced case keeps it
    with the same uid (a protected line).
``M3`` components
    every bus-referencing element (generator, demand, battery, ...) of the
    full case is in the reduced case with the same uid, at the reduced bus
    of its full bus, with shares summing to 1.
``A1`` / ``A2`` aggregated injections
    per reduced bus, the summed generator capacity (``capacity`` else
    ``pmax``) and demand ``lmax`` equal the sums of the full elements it
    absorbed, within ``power_tol_mw`` [MW] (scalar fields only).
``A3`` corridors
    an inter-cluster equivalent whose members are all full lines has the
    oriented capacities its rule implies (``power_tol_mw``): for an AC
    corridor under ``corridor_capacity = "share"`` the susceptance-share
    limit ``min_ℓ F_ℓ / s_ℓ`` (``s_ℓ = b_ℓ / Σ b``, ``b = V²/(τ x)``),
    else (DC, ``"sum"``) the summed capacities; and, for an AC corridor,
    the parallel reactance ``1 / Σ V²/x`` in physical units (x / V², so an
    equivalent written on ``PU_LINE_VOLTAGE`` compares with p.u. or Ω
    members; relative ``rel_tol``).

Every finding is a :class:`MapIssue` with ``severity`` ``error`` (the map
is wrong) or ``warning`` (a value the check cannot compare, e.g. a
schedule-valued field).
"""

from __future__ import annotations

import json
import math
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable

from gtopt_reduce_network._aggregate import share_capacity
from gtopt_reduce_network._busmap import AggregatorRow, BusmapRow, LinemapRow
from gtopt_reduce_network._io import Case, iter_bus_referencing_elements
from gtopt_reduce_network._topology import (
    _line_voltage,
    default_line_voltage,
    line_tap_ratio,
)

#: linemap rules that declare a line dropped (no reduced element)
DROP_REASONS = frozenset({"intra-cluster"})

#: default tolerances
POWER_TOL_MW = 1e-6
REL_TOL = 1e-9


@dataclass(slots=True, frozen=True)
class MapIssue:
    """One finding of :func:`verify_network_map`."""

    rule: str  # "M1" .. "M3", "A1" .. "A3"
    severity: str  # "error" | "warning"
    element_class: str  # "Bus", "Line", "Generator", ...
    uid: int
    message: str


def _scalar(value: Any) -> float | None:
    """A plain number, else ``None`` (schedules, files, missing)."""
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)):
        return float(value)
    return None


def _uid_of_bus(case: Case, ref: Any) -> int | None:
    if isinstance(ref, bool) or ref is None:
        return None
    if isinstance(ref, int):
        return ref if ref in case.bus_name_by_uid else None
    if isinstance(ref, str):
        return case.bus_uid_by_name.get(ref)
    return None


def _check_buses(
    full: Case, reduced: Case, busmap: Iterable[BusmapRow], out: list[MapIssue]
) -> dict[int, int]:
    """M1: return ``full bus uid → reduced bus uid`` for the valid rows."""
    targets: dict[int, set[int]] = defaultdict(set)
    for row in busmap:
        targets[row.original_bus_uid].add(row.cluster_bus_uid)
    reduced_buses = set(reduced.bus_name_by_uid)
    cluster_of: dict[int, int] = {}
    for uid in sorted(full.bus_name_by_uid):
        tgt = targets.get(uid, set())
        if not tgt:
            out.append(
                MapIssue("M1", "error", "Bus", uid, f"bus {uid} has no busmap row")
            )
        elif len(tgt) > 1:
            out.append(
                MapIssue(
                    "M1",
                    "error",
                    "Bus",
                    uid,
                    f"bus {uid} maps to several buses {sorted(tgt)}",
                )
            )
        elif (only := next(iter(tgt))) not in reduced_buses:
            out.append(
                MapIssue(
                    "M1",
                    "error",
                    "Bus",
                    uid,
                    f"bus {uid} maps to bus {only}, not in the reduced case",
                )
            )
        else:
            cluster_of[uid] = only
    return cluster_of


def resolve_line(
    uid: int,
    by_orig: dict[int, list[LinemapRow]],
    reduced_lines: set[int],
    _seen: frozenset[int] = frozenset(),
) -> set[int | str]:
    """Final targets of full line *uid*: reduced line uids and drop reasons.

    A merge chain (``a → b`` by a local merge, ``b → c`` by aggregation)
    is followed to its end; a cycle yields ``"cycle"``.
    """
    if uid in _seen:
        return {"cycle"}
    rows = by_orig.get(uid, [])
    if not rows:
        return {uid} if uid in reduced_lines else set()
    out: set[int | str] = set()
    for row in rows:
        eq = row.equivalent_line_uid
        if eq is None:
            out.add(f"dropped:{row.rule}")
        elif eq in reduced_lines and eq not in by_orig:
            out.add(eq)
        elif eq == uid:
            if eq in reduced_lines:
                out.add(eq)
        else:
            out |= resolve_line(eq, by_orig, reduced_lines, _seen | {uid})
    return out


def _check_lines(
    full: Case, reduced: Case, linemap: Iterable[LinemapRow], out: list[MapIssue]
) -> None:
    """M2."""
    by_orig: dict[int, list[LinemapRow]] = defaultdict(list)
    for row in linemap:
        by_orig[row.original_line_uid].append(row)
    reduced_lines = {int(ln["uid"]) for ln in reduced.array("line_array")}
    for line in full.array("line_array"):
        uid = int(line["uid"])
        targets = resolve_line(uid, by_orig, reduced_lines)
        drops = {t for t in targets if isinstance(t, str)}
        bad = {d for d in drops if d.removeprefix("dropped:") not in DROP_REASONS}
        if not targets:
            out.append(
                MapIssue(
                    "M2",
                    "error",
                    "Line",
                    uid,
                    f"line {uid} has no linemap row and is not kept in the "
                    "reduced case",
                )
            )
        elif len(targets) > 1 or bad:
            out.append(
                MapIssue(
                    "M2",
                    "error",
                    "Line",
                    uid,
                    f"line {uid} maps to {sorted(map(str, targets))}"
                    + (" (no declared drop reason)" if bad else " (ambiguous)"),
                )
            )


def _components(case: Case) -> dict[tuple[str, int], tuple[dict[str, Any], str]]:
    """``(array, uid) → (element, bus field)`` of the bus-referencing ones."""
    out: dict[tuple[str, int], tuple[dict[str, Any], str]] = {}
    for arr, elem, fld in iter_bus_referencing_elements(case):
        out.setdefault((arr, int(elem.get("uid", 0))), (elem, fld))
    return out


def _check_components(
    full: Case,
    reduced: Case,
    cluster_of: dict[int, int],
    aggregator: Iterable[AggregatorRow],
    out: list[MapIssue],
) -> None:
    """M3."""
    shares: dict[tuple[str, int], float] = defaultdict(float)
    for row in aggregator:
        shares[row.component_kind, row.component_uid] += row.share
    red = _components(reduced)
    for (arr, uid), (elem, fld) in sorted(_components(full).items()):
        kind = arr.removesuffix("_array")
        full_bus = _uid_of_bus(full, elem.get(fld))
        if full_bus is None or full_bus not in cluster_of:
            continue  # M1 reports the bus
        got = red.get((arr, uid))
        if got is None:
            out.append(
                MapIssue(
                    "M3",
                    "error",
                    kind,
                    uid,
                    f"{kind} {uid} is missing in the reduced case",
                )
            )
            continue
        red_bus = _uid_of_bus(reduced, got[0].get(got[1]))
        if red_bus != cluster_of[full_bus]:
            out.append(
                MapIssue(
                    "M3",
                    "error",
                    kind,
                    uid,
                    f"{kind} {uid} is at bus {red_bus}, its full bus "
                    f"{full_bus} maps to {cluster_of[full_bus]}",
                )
            )
        share = shares.get((kind, uid))
        if share is not None and not math.isclose(share, 1.0, abs_tol=1e-12):
            out.append(
                MapIssue(
                    "M3",
                    "error",
                    kind,
                    uid,
                    f"{kind} {uid} shares sum to {share:.12g}, not 1",
                )
            )


def _sum_by_bus(
    case: Case,
    arr: str,
    fields: tuple[str, ...],
    bus_of: dict[int, int] | None,
    out: list[MapIssue],
    rule: str,
) -> dict[int, float]:
    """Σ of the first present scalar field per (mapped) bus [MW]."""
    sums: dict[int, float] = defaultdict(float)
    for elem in case.array(arr):
        bus = _uid_of_bus(case, elem.get("bus"))
        if bus is None:
            continue
        if bus_of is not None:
            if bus not in bus_of:
                continue
            bus = bus_of[bus]
        present = [f for f in fields if f in elem]
        if not present:
            continue
        value = _scalar(elem[present[0]])
        if value is None:
            out.append(
                MapIssue(
                    rule,
                    "warning",
                    arr.removesuffix("_array"),
                    int(elem.get("uid", 0)),
                    f"{arr.removesuffix('_array')} {elem.get('uid')} "
                    f"{present[0]} is not a scalar: not compared",
                )
            )
            continue
        sums[bus] += value
    return sums


def _check_injections(
    full: Case,
    reduced: Case,
    cluster_of: dict[int, int],
    tol: float,
    out: list[MapIssue],
) -> None:
    """A1 (generation capacity) / A2 (demand)."""
    for rule, arr, fields in (
        ("A1", "generator_array", ("capacity", "pmax")),
        ("A2", "demand_array", ("lmax",)),
    ):
        expect = _sum_by_bus(full, arr, fields, cluster_of, out, rule)
        got = _sum_by_bus(reduced, arr, fields, None, out, rule)
        for bus in sorted(set(expect) | set(got)):
            a = expect.get(bus, 0.0)
            b = got.get(bus, 0.0)
            if abs(a - b) > tol:
                out.append(
                    MapIssue(
                        rule,
                        "error",
                        "Bus",
                        bus,
                        f"bus {bus}: {arr.removesuffix('_array')} "
                        f"{'/'.join(fields)} sum {b:.6f} MW, the absorbed "
                        f"full elements give {a:.6f} MW (tolerance {tol:g} MW)",
                    )
                )


def _check_corridors(
    full: Case,
    reduced: Case,
    cluster_of: dict[int, int],
    linemap: Iterable[LinemapRow],
    power_tol: float,
    rel_tol: float,
    out: list[MapIssue],
    *,
    check_reactance: bool = True,
    corridor_capacity: str = "share",
) -> None:
    """A3 (``check_reactance = False``: capacities only, for fitted
    reactances, ``reactance_rule = "ptdf-fit"``)."""
    full_lines = {int(ln["uid"]): ln for ln in full.array("line_array")}
    v_full = default_line_voltage(full)
    v_red = default_line_voltage(reduced)
    members: dict[int, list[int]] = defaultdict(list)
    for row in linemap:
        if row.rule == "inter-cluster" and row.equivalent_line_uid is not None:
            members[row.equivalent_line_uid].append(row.original_line_uid)
    for eq in reduced.array("line_array"):
        uid = int(eq["uid"])
        mem = members.get(uid)
        if not mem or any(m not in full_lines for m in mem):
            continue  # a kept line, or members built by a local merge
        a = _uid_of_bus(reduced, eq.get("bus_a"))
        caps_ab: list[float] = []
        caps_ba: list[float] = []
        bs: list[float] = []
        scalars = True
        for m in mem:
            ln = full_lines[m]
            tab = _scalar(ln.get("tmax_ab"))
            tba = _scalar(ln.get("tmax_ba"))
            if tab is None or tba is None:
                scalars = False
                break
            forward = cluster_of.get(_uid_of_bus(full, ln.get("bus_a")) or -1) == a
            caps_ab.append(tab if forward else tba)
            caps_ba.append(tba if forward else tab)
            # physical units: τ · x / V² (gtopt's x_tau; a p.u. line has
            # V = 1, τ the tap ratio)
            x = _scalar(ln.get("reactance"))
            bs.append(
                _line_voltage(ln, default=v_full) ** 2 / (line_tap_ratio(ln) * x)
                if x
                else 0.0
            )
        if not scalars:
            continue
        inv_x = sum(bs)
        is_ac = eq.get("type") != "dc"
        if corridor_capacity == "share" and is_ac and all(b > 0.0 for b in bs):
            # susceptance share s = b / Σb: x_i ∝ 1 / b_i
            xs = [1.0 / b for b in bs]
            fab = share_capacity(caps_ab, xs)
            fba = share_capacity(caps_ba, xs)
            rule = "share-limit"
        else:
            fab = float(sum(caps_ab))
            fba = float(sum(caps_ba))
            rule = "sum"
        for fld, want in (("tmax_ab", fab), ("tmax_ba", fba)):
            got = _scalar(eq.get(fld))
            if got is not None and abs(got - want) > power_tol:
                out.append(
                    MapIssue(
                        "A3",
                        "error",
                        "Line",
                        uid,
                        f"line {uid} {fld} = {got:.6f} MW, its members "
                        f"{sorted(mem)} give {want:.6f} MW ({rule})",
                    )
                )
        x_raw = _scalar(eq.get("reactance"))
        x_eq = None if x_raw is None else x_raw / _line_voltage(eq, default=v_red) ** 2
        if check_reactance and x_eq is not None and inv_x > 0.0:
            want_x = 1.0 / inv_x
            if not math.isclose(x_eq, want_x, rel_tol=rel_tol):
                out.append(
                    MapIssue(
                        "A3",
                        "error",
                        "Line",
                        uid,
                        f"line {uid} reactance / V² {x_eq:.9e}, the parallel "
                        f"members {sorted(mem)} give {want_x:.9e}",
                    )
                )


def verify_network_map(
    full: Case,
    reduced: Case,
    busmap: Iterable[BusmapRow],
    linemap: Iterable[LinemapRow],
    aggregator: Iterable[AggregatorRow],
    *,
    power_tol_mw: float = POWER_TOL_MW,
    rel_tol: float = REL_TOL,
    check_reactance: bool = True,
    corridor_capacity: str = "share",
) -> list[MapIssue]:
    """Check the full ↔ reduced map; return every finding (empty = valid).
    ``check_reactance = False`` skips the parallel-reactance part of A3
    (PTDF-fitted corridors); ``corridor_capacity`` is the rule the
    equivalents were built with (``ReduceConfig.corridor_capacity``)."""
    linemap = list(linemap)
    out: list[MapIssue] = []
    cluster_of = _check_buses(full, reduced, busmap, out)
    _check_lines(full, reduced, linemap, out)
    _check_components(full, reduced, cluster_of, aggregator, out)
    _check_injections(full, reduced, cluster_of, power_tol_mw, out)
    _check_corridors(
        full,
        reduced,
        cluster_of,
        linemap,
        power_tol_mw,
        rel_tol,
        out,
        check_reactance=check_reactance,
        corridor_capacity=corridor_capacity,
    )
    return out


def errors(issues: Iterable[MapIssue]) -> list[MapIssue]:
    """The ``error`` findings of *issues*."""
    return [i for i in issues if i.severity == "error"]


# --- network_map.json (gtopt-stability's reduced -> full projection) -------


def network_map_document(
    full: Case,
    reduced: Case,
    busmap: Iterable[BusmapRow],
    linemap: Iterable[LinemapRow],
    *,
    name: str | None = None,
) -> dict[str, Any]:
    """The uid-keyed ``network_map.json`` of a reduction.

    The map gtopt-stability's projection reads
    (``include/gtopt_stability/network_projection.hpp``; design in its
    ``docs/gtopt-integration.md`` §4.7): every full bus to its reduced
    bus; every full line to the reduced corridor whose flow it carries,
    or to none when both ends fall in one reduced bus (an intra-cluster
    line, or a piece of a series-merged chain inside a group: only the
    piece that crosses the group boundary measures the corridor's
    flow); units and demands to the reduced element of the same uid (the
    reducer keeps uids and moves buses).  A controllable PST
    (``phase_shift_mode = "controllable"``) is marked ``pst``: it takes
    its corridor's solved angle.  DC links (lines without ``reactance``)
    are left out: the AC networks do not have them as branches.

    Raises ``ValueError`` when the artefacts are not a map (run
    :func:`verify_network_map` for the full diagnosis).
    """
    cluster_of = {r.original_bus_uid: r.cluster_bus_uid for r in busmap}
    by_orig: dict[int, list[LinemapRow]] = defaultdict(list)
    for row in linemap:
        by_orig[row.original_line_uid].append(row)
    reduced_lines = {int(ln["uid"]) for ln in reduced.array("line_array")}

    buses = []
    for uid in sorted(full.bus_name_by_uid):
        if uid not in cluster_of:
            raise ValueError(f"network map: bus {uid} has no busmap row")
        buses.append({"full_uid": uid, "reduced_uid": cluster_of[uid]})

    lines = []
    for line in sorted(full.array("line_array"), key=lambda ln: int(ln["uid"])):
        uid = int(line["uid"])
        if line.get("reactance") is None:
            continue  # a DC link: not a branch of the AC networks
        a = _uid_of_bus(full, line.get("bus_a"))
        b = _uid_of_bus(full, line.get("bus_b"))
        if a not in cluster_of or b not in cluster_of:
            raise ValueError(f"network map: line {uid} has an unmapped end")
        targets = resolve_line(uid, by_orig, reduced_lines)
        kept = sorted(t for t in targets if isinstance(t, int))
        entry: dict[str, Any] = {"full_uid": uid}
        if cluster_of[a] != cluster_of[b]:
            if len(kept) != 1 or len(targets) != 1:
                raise ValueError(
                    f"network map: line {uid} crosses reduced buses "
                    f"{cluster_of[a]} -> {cluster_of[b]} and maps to "
                    f"{sorted(map(str, targets))}"
                )
            entry["reduced_uid"] = kept[0]
            if line.get("phase_shift_mode") == "controllable":
                entry["pst"] = True
        lines.append(entry)

    red = _components(reduced)

    def _elements(arr: str) -> list[dict[str, int]]:
        out = []
        for elem in sorted(full.array(arr), key=lambda e: int(e.get("uid", 0))):
            uid = int(elem.get("uid", 0))
            if (arr, uid) in red:
                out.append({"full_uid": uid, "reduced_uid": uid})
        return out

    doc: dict[str, Any] = {}
    if name:
        doc["name"] = name
    doc["bus_array"] = buses
    doc["line_array"] = lines
    doc["generator_array"] = _elements("generator_array")
    doc["demand_array"] = _elements("demand_array")
    return doc


def save_network_map(doc: dict[str, Any], path: str | Path) -> None:
    """Write :func:`network_map_document` as JSON."""
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("w", encoding="utf-8") as f:
        json.dump(doc, f, indent=1)
        f.write("\n")
