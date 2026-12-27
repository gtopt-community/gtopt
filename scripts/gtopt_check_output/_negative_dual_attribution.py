# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Attribution of negative bus duals (LMPs): KVL coupling vs other causes.

Every negative ``(bus, time cell)`` of ``Bus/balance_dual`` (below the
limit of :mod:`._price_tol`) is put in exactly one class:

* **A -- KVL angular coupling** (a known, open source of negatives): the
  network runs a DC-OPF with Kirchhoff (``use_kirchhoff`` on, not
  ``use_single_bus``), and in the same time cell a line that lies on a
  loop (a non-bridge line of the planning graph) in the bus's connected
  component is at its thermal limit with a nonzero limit dual, or a user
  constraint or a flowgate on the flow of such a line binds.  The KVL
  angle rows are equalities, so under Kirchhoff they are always active;
  their duals (``Line/theta`` rows) are not written by gtopt, so the
  coupling is inferred from the congested loop.
* **B -- other** (actionable: every one of these must be fixed), named
  by the binding element read from the written output:

  - ``storage``: a battery (``Battery/fout_sol``) or a converter
    generator discharging into the negative bus;
  - ``negative-cost injection``: a generator with ``gcost < 0`` producing;
  - ``user constraint``: a ``UserConstraint/constraint_dual`` nonzero in
    the cell for a constraint whose expression names an element at the
    bus (generator, battery, demand, converter, line end or the bus);
  - ``flowgate``: the same for a ``Flowgate/flow_dual`` with a line at
    the bus;
  - ``reserve-driven must-run``: a generator producing at a negative
    price while a reserve requirement it provides to binds
    (``ReserveZone/{u,d}requirement_dual`` nonzero), or held up by the
    ``output_min`` of its reserve (``ReserveProvision/range_lower_dual``);
  - ``must-run / pmin``: any other generator producing at or below its
    minimum (``Generator.pmin``, or the ``pmin`` of its commitment);
  - ``forced output``: any other generator producing.  With a cost
    ``≥ 0`` it loses money at a negative price, so another row holds it
    there (ramp, water, energy limit, user constraint): the output does
    not say which one;
  - ``loss segments`` (lowest priority, only when no A evidence): a line
    incident to the bus books a loss (``Line/loss_sol``) in the cell.

  When a cell has a direct B cause (all but ``loss segments``) it is B,
  even when the KVL condition also holds (counted as ``kvl_also``).
* **unattributed**: neither.
* **unattributed (sealed inputs)** (confidential market mode only): a
  stream that could decide the cell is sealed without a key or omitted
  (``ReserveZone`` / ``UserConstraint`` duals, ``Line/flow_cost``), so
  the cell is not forced into a class it may not belong to: a cell with
  no direct B cause at a bus a sealed user constraint names; a cell whose
  only B evidence is a reserve-zone generator while the requirement duals
  are sealed (must-run or reserve-driven?); a cell neither A nor direct
  B while a limit-dual stream is sealed.

Congestion of a looped line: a nonzero ``Line/flow_cost`` (reduced cost
of the flow column), ``Line/{thermal,capacity}{p,n}_dual`` or a per-part
rating-limit dual, confirmed by ``|flow| ≥ tmax`` when ``Line/flow_sol``
and a scalar ``tmax`` are known (segment-loss modes put a reduced cost on
segment bounds below the thermal limit).  Without any limit-dual stream
the flow-at-``tmax`` test alone is used (``congestion_basis``).

Cost: per (scene, phase) partition of ``Bus/balance_dual`` the negative
rows are selected first; a partition without one costs one dual read.
The other streams are read for that partition only and restricted to the
elements at, incident to, or looped near the negative buses -- the same
bounded-memory pattern as :mod:`._loss_exposure`.  Nothing is re-solved.

Parallel (``workers`` > 1): the partitions are cut into contiguous
chunks, each folded into its own state by a worker, and the chunk states
are merged in partition order.  The float hour sums are REPLAYED term by
term in partition order (:attr:`_State.log`), so the result is
bit-identical to the serial fold.  Pool type: PROCESSES when the run has
no decrypt key -- the per-partition work is pandas merges / groupbys /
row loops that hold the GIL -- and THREADS when a key is loaded, so the
key bytes never leave this process (sealed streams are decrypted in
memory by each thread).
"""

from __future__ import annotations

import math
import re
from array import array
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa

from ._battery_simultaneity import resolve_battery_specs
from ._loss_exposure import (
    _STB,
    _group_fragments,
    _read_long,
)
from . import _sealed
from ._loss_model import bus_uid_map, resolve_bus
from ._partition_pool import map_chunks
from ._price_tol import PriceTol
from ._reader import dataset_layout, get_block_durations, open_dataset
from ._resolve import CaseFields, fields_of, number

#: ``|dual| > tol`` of a limit, constraint or reserve row that binds.
DEFAULT_DUAL_TOL = 1e-6
#: Absolute flow / generation / loss tolerance [MW].
DEFAULT_ABS_TOL = 1e-3
#: Lines and causes listed.
DEFAULT_TOP_N = 10

KIND_STORAGE = "storage"
KIND_NEG_COST = "negative-cost injection"
KIND_USER = "user constraint"
KIND_FLOWGATE = "flowgate"
KIND_RESERVE = "reserve-driven must-run"
KIND_MUST_RUN = "must-run / pmin"
KIND_FORCED = "forced output"
KIND_LOSS = "loss segments"
#: A reserve-zone generator while the requirement duals are sealed.
KIND_SEALED = "sealed inputs"
#: Class key and label of the cells the sealed streams leave undecided.
SEALED_CLASS = "sealed"
SEALED_LABEL = "unattributed (sealed inputs)"
#: Direct B causes win over the KVL condition; ``loss segments`` does not.
DIRECT_KINDS = (
    KIND_STORAGE,
    KIND_NEG_COST,
    KIND_USER,
    KIND_FLOWGATE,
    KIND_RESERVE,
    KIND_MUST_RUN,
    KIND_FORCED,
)

LIMIT_DUAL_STEMS = (
    "Line/flow_cost",
    "Line/thermalp_dual",
    "Line/thermaln_dual",
    "Line/capacityp_dual",
    "Line/capacityn_dual",
    *(
        f"Line/{part}{side}_dual"
        for part in ("conductor", "rating", "outage", "equipment", "security")
        for side in ("p", "n")
    ),
    "Line/flowlimitp_dual",
    "Line/flowlimitn_dual",
)
RESERVE_DUAL_STEMS = (
    "ReserveZone/urequirement_dual",
    "ReserveZone/drequirement_dual",
)
RANGE_DUAL_STEM = "ReserveProvision/range_lower_dual"
USER_DUAL_STEM = "UserConstraint/constraint_dual"
FLOWGATE_DUAL_STEM = "Flowgate/flow_dual"
#: Rows that may hold several line flows: dual stream and kind.
FLOW_ROWS = {USER_DUAL_STEM: KIND_USER, FLOWGATE_DUAL_STEM: KIND_FLOWGATE}

#: Duals the A test would use but gtopt does not write.
NOT_WRITTEN = (
    "Line theta (KVL angle row) duals are not written by gtopt; under "
    "use_kirchhoff the angle rows are equalities (always active), so A is "
    "inferred from a congested looped line"
)

_REF_RE = re.compile(r"\b([a-z_]+)\(\s*['\"]([^'\"]+)['\"]\s*\)")


# ── planning resolution ──────────────────────────────────────────────


@dataclass(frozen=True)
class _Gen:
    name: str
    bus: int
    gcost: float | None
    storage: bool
    zones: tuple[str, ...]
    #: Largest minimum output of the horizon [MW]; NaN when it is unknown.
    pmin: float = 0.0


@dataclass(frozen=True)
class _Line:
    name: str
    bus_a: int
    bus_b: int
    tmax_ab: float | None
    tmax_ba: float | None


@dataclass
class _Net:
    """Resolved planning data the attribution needs."""

    kirchhoff: bool = True
    bus_names: dict[int, str] = field(default_factory=dict)
    gens: dict[int, _Gen] = field(default_factory=dict)
    lines: dict[int, _Line] = field(default_factory=dict)
    loop_lines: set[int] = field(default_factory=set)
    comp: dict[int, int] = field(default_factory=dict)
    batteries: dict[int, tuple[str, int]] = field(default_factory=dict)
    ucs: dict[int, tuple[str, frozenset[int]]] = field(default_factory=dict)
    zone_names: dict[int, str] = field(default_factory=dict)
    #: flowgate -> (name, buses at the ends of its lines).
    flowgates: dict[int, tuple[str, frozenset[int]]] = field(default_factory=dict)
    #: dual stream of :data:`FLOW_ROWS` -> row -> its looped lines.
    loop_rows: dict[str, dict[int, frozenset[int]]] = field(default_factory=dict)
    #: reserve provision -> its generator.
    provisions: dict[int, int] = field(default_factory=dict)

    def flow_rows(self, stem: str) -> dict[int, tuple[str, frozenset[int]]]:
        """``{uid: (name, buses)}`` of the rows of a stream of
        :data:`FLOW_ROWS`."""
        return self.ucs if stem == USER_DUAL_STEM else self.flowgates


def _kirchhoff_on(planning: dict) -> bool:
    opts = planning.get("options", {}) or {}
    mopts = opts.get("model_options", {}) or {}

    def _opt(key: str, default: bool) -> bool:
        for src in (mopts, opts):
            if key in src and src[key] is not None:
                return bool(src[key])
        return default

    return _opt("use_kirchhoff", True) and not _opt("use_single_bus", False)


def _ref_map(rows: list, names_to: dict[str, int] | None = None) -> dict[str, int]:
    """``{str(uid) | name: uid}`` of an element array."""
    out: dict[str, int] = dict(names_to or {})
    for row in rows:
        uid = int(row.get("uid", 0))
        out[str(uid)] = uid
        if row.get("name") is not None:
            out[str(row["name"])] = uid
    return out


def _bridges(edges: dict[int, tuple[int, int]]) -> set[int]:
    """Bridge edge ids of the multigraph *edges* (iterative Tarjan)."""
    adj: dict[int, list[tuple[int, int]]] = {}
    for eid, (a, b) in edges.items():
        adj.setdefault(a, []).append((b, eid))
        adj.setdefault(b, []).append((a, eid))
    disc: dict[int, int] = {}
    low: dict[int, int] = {}
    out: set[int] = set()
    counter = 0
    for root in adj:
        if root in disc:
            continue
        disc[root] = low[root] = counter
        counter += 1
        stack: list[tuple[int, int, int]] = [(root, -1, 0)]
        while stack:
            node, via, idx = stack[-1]
            if idx < len(adj[node]):
                stack[-1] = (node, via, idx + 1)
                nxt, eid = adj[node][idx]
                if eid == via:
                    continue
                if nxt in disc:
                    low[node] = min(low[node], disc[nxt])
                else:
                    disc[nxt] = low[nxt] = counter
                    counter += 1
                    stack.append((nxt, eid, 0))
                continue
            stack.pop()
            if stack:
                parent = stack[-1][0]
                low[parent] = min(low[parent], low[node])
                if low[node] > disc[parent]:
                    out.add(via)
    return out


def _components(nodes: set[int], edges: dict[int, tuple[int, int]]) -> dict[int, int]:
    parent = {n: n for n in nodes}

    def find(n: int) -> int:
        while parent[n] != n:
            parent[n] = parent[parent[n]]
            n = parent[n]
        return n

    for a, b in edges.values():
        parent[find(a)] = find(b)
    return {n: find(n) for n in nodes}


def _min_outputs(
    system: dict, gen_ref: dict[str, int], fields: CaseFields
) -> dict[int, float]:
    """Largest ``pmin`` per generator: its own and that of its commitment."""
    out: dict[int, float] = {}
    rows = [("Generator", r.get("uid"), r) for r in system["generator_array"]]
    rows += [
        ("Commitment", r.get("generator"), r)
        for r in system.get("commitment_array", []) or []
    ]
    for cls, ref, row in rows:
        uid = gen_ref.get(str(ref))
        if uid is None or row.get("pmin") is None:
            continue
        pmin = fields.largest(cls, int(row.get("uid", 0)), row["pmin"])
        out[uid] = max(out.get(uid, 0.0), math.nan if pmin is None else pmin)
    return out


def _resolve_gens(
    system: dict, buses: dict[str, int], fields: CaseFields
) -> dict[int, _Gen]:
    gens_rows = system.get("generator_array", []) or []
    gen_ref = _ref_map(gens_rows)
    storage = {
        gen_ref[str(c.get("generator"))]
        for c in system.get("converter_array", []) or []
        if str(c.get("generator")) in gen_ref
    }
    zone_ref = _ref_map(system.get("reserve_zone_array", []) or [])
    zone_name = {
        int(z.get("uid", 0)): str(z.get("name", z.get("uid", 0)))
        for z in system.get("reserve_zone_array", []) or []
    }
    zones: dict[int, list[str]] = {}
    for prov in system.get("reserve_provision_array", []) or []:
        guid = gen_ref.get(str(prov.get("generator")))
        if guid is None:
            continue
        for zref in prov.get("reserve_zones", []) or []:
            zuid = zone_ref.get(str(zref))
            if zuid is not None:
                zones.setdefault(guid, []).append(zone_name[zuid])
    pmins = _min_outputs(system, gen_ref, fields) if gens_rows else {}
    out: dict[int, _Gen] = {}
    for row in gens_rows:
        uid = int(row.get("uid", 0))
        bus = resolve_bus(row.get("bus"), buses)
        if bus is None:
            continue
        out[uid] = _Gen(
            name=str(row.get("name", f"uid:{uid}")),
            bus=bus,
            gcost=number(row.get("gcost", 0.0)),
            storage=uid in storage,
            zones=tuple(zones.get(uid, ())),
            pmin=pmins.get(uid, 0.0),
        )
    return out


def _resolve_lines(system: dict, buses: dict[str, int]) -> dict[int, _Line]:
    out: dict[int, _Line] = {}
    for row in system.get("line_array", []) or []:
        uid = int(row.get("uid", 0))
        bus_a = resolve_bus(row.get("bus_a"), buses)
        bus_b = resolve_bus(row.get("bus_b"), buses)
        if bus_a is None or bus_b is None or bus_a == bus_b:
            continue
        tmax = number(row.get("tmax"))
        tab = number(row.get("tmax_ab"))
        tba = number(row.get("tmax_ba"))
        out[uid] = _Line(
            name=str(row.get("name", f"uid:{uid}")),
            bus_a=bus_a,
            bus_b=bus_b,
            tmax_ab=tab if tab is not None else tmax,
            tmax_ba=tba if tba is not None else tmax,
        )
    return out


def _resolve_ucs(
    system: dict, buses: dict[str, int], net: _Net
) -> dict[int, tuple[str, frozenset[int]]]:
    """UserConstraint uid -> (name, buses named by its expression)."""
    by_class: dict[str, dict[str, set[int]]] = {"bus": {}}
    for ref, uid in buses.items():
        by_class["bus"][ref] = {uid}

    def _add(cls: str, ref: object, bus_set: set[int]) -> None:
        by_class.setdefault(cls, {})[str(ref)] = bus_set

    for guid, gen in net.gens.items():
        _add("generator", guid, {gen.bus})
        _add("generator", gen.name, {gen.bus})
    for buid, (bname, bbus) in net.batteries.items():
        _add("battery", buid, {bbus})
        _add("battery", bname, {bbus})
    for luid, line in net.lines.items():
        _add("line", luid, {line.bus_a, line.bus_b})
        _add("line", line.name, {line.bus_a, line.bus_b})
    for row in system.get("demand_array", []) or []:
        bus = resolve_bus(row.get("bus"), buses)
        if bus is not None:
            _add("demand", row.get("uid", 0), {bus})
            if row.get("name") is not None:
                _add("demand", row["name"], {bus})
    gen_ref = _ref_map(system.get("generator_array", []) or [])
    for row in system.get("converter_array", []) or []:
        conv_gen = net.gens.get(gen_ref.get(str(row.get("generator")), -1))
        if conv_gen is not None:
            _add("converter", row.get("uid", 0), {conv_gen.bus})
            if row.get("name") is not None:
                _add("converter", row["name"], {conv_gen.bus})

    out: dict[int, tuple[str, frozenset[int]]] = {}
    for row in system.get("user_constraint_array", []) or []:
        uid = int(row.get("uid", 0))
        found: set[int] = set()
        for cls, ref in _REF_RE.findall(str(row.get("expression", ""))):
            found |= by_class.get(cls, {}).get(ref, set())
        if found:
            out[uid] = (str(row.get("name", f"uid:{uid}")), frozenset(found))
    return out


def _resolve_flowgates(
    system: dict, line_ref: dict[str, int], net: _Net
) -> dict[int, frozenset[int]]:
    """Fill :attr:`_Net.flowgates`; ``{flowgate uid: its lines}``."""
    out: dict[int, frozenset[int]] = {}
    for row in system.get("flowgate_array", []) or []:
        uid = int(row.get("uid", 0))
        named = {line_ref.get(str(ref)) for ref in row.get("lines", []) or []}
        lines = frozenset(u for u in named if u in net.lines)
        if lines:
            ends = {b for u in lines for b in (net.lines[u].bus_a, net.lines[u].bus_b)}
            net.flowgates[uid] = (str(row.get("name", f"uid:{uid}")), frozenset(ends))
            out[uid] = lines
    return out


def resolve_network(planning: dict, fields: CaseFields | None = None) -> _Net:
    """Planning data of the attribution: topology (loops, components),
    generators, batteries, user constraints, flowgates and reserve zones."""
    system = planning.get("system", {}) or {}
    buses = bus_uid_map(planning)
    net = _Net(kirchhoff=_kirchhoff_on(planning))
    net.bus_names = {
        int(b.get("uid", 0)): str(b.get("name", b.get("uid", 0)))
        for b in system.get("bus_array", []) or []
    }
    net.gens = _resolve_gens(system, buses, fields or CaseFields(planning))
    net.lines = _resolve_lines(system, buses)
    edges = {uid: (ln.bus_a, ln.bus_b) for uid, ln in net.lines.items()}
    net.loop_lines = set(edges) - _bridges(edges)
    nodes = set(net.bus_names) | {b for e in edges.values() for b in e}
    net.comp = _components(nodes, edges)
    net.batteries = {
        uid: (spec.name, spec.bus)
        for uid, spec in resolve_battery_specs(planning).items()
        if spec.bus is not None
    }
    net.ucs = _resolve_ucs(system, buses, net)
    line_ref = _ref_map(system.get("line_array", []) or [])
    named_by: dict[str, dict[int, frozenset]] = {
        USER_DUAL_STEM: {},
        FLOWGATE_DUAL_STEM: _resolve_flowgates(system, line_ref, net),
    }
    for row in system.get("user_constraint_array", []) or []:
        named_by[USER_DUAL_STEM][int(row.get("uid", 0))] = frozenset(
            line_ref.get(ref)
            for cls, ref in _REF_RE.findall(str(row.get("expression", "")))
            if cls == "line"
        )
    net.loop_rows = {
        stem: {u: lines & net.loop_lines for u, lines in rows.items()}
        for stem, rows in named_by.items()
    }
    gen_ref = _ref_map(system.get("generator_array", []) or [])
    net.provisions = {
        int(p.get("uid", 0)): gen_ref[str(p.get("generator"))]
        for p in system.get("reserve_provision_array", []) or []
        if str(p.get("generator")) in gen_ref
    }
    net.zone_names = {
        int(z.get("uid", 0)): str(z.get("name", z.get("uid", 0)))
        for z in system.get("reserve_zone_array", []) or []
    }
    return net


# ── streaming ────────────────────────────────────────────────────────


@dataclass
class _ClassAcc:
    cells: int = 0
    hours: float = 0.0
    min_dual: float = math.inf
    buses: set[int] = field(default_factory=set)


@dataclass
class _CauseAcc:
    cells: int = 0
    hours: float = 0.0
    min_dual: float = math.inf
    buses: set[int] = field(default_factory=set)


@dataclass
class _State:
    classes: dict[str, _ClassAcc] = field(
        default_factory=lambda: {
            k: _ClassAcc() for k in ("A", "B", "unattributed", SEALED_CLASS)
        }
    )
    kvl_also: int = 0
    causes: dict[tuple[str, str], _CauseAcc] = field(default_factory=dict)
    a_lines: dict[int, int] = field(default_factory=dict)
    #: ``(dual stream, uid)`` of the rows on looped flows, as ``a_lines``.
    a_rows: dict[tuple[str, int], int] = field(default_factory=dict)
    used: set[str] = field(default_factory=set)
    #: streams sealed without a key / omitted that a cell needed.
    sealed: set[str] = field(default_factory=set)
    dual_basis: bool = False
    flow_basis: bool = False
    #: stem -> fragment groups (``None`` = not written), opened once.
    streams: dict[str, tuple[Any, dict[str, list[Any]]] | None] = field(
        default_factory=dict
    )
    #: Parallel chunks only: ``("class" | "cause", key)`` -> the hour
    #: increments in fold order, replayed by :func:`_merge_state`.
    log: dict[tuple[str, Any], array] | None = None

    def add_hours(self, acc: _ClassAcc | _CauseAcc, key: tuple, hours: float) -> None:
        """``acc.hours += hours``, logged for the merge when chunked."""
        acc.hours += hours
        if self.log is not None:
            self.log.setdefault(key, array("d")).append(hours)


class _Partition:  # pylint: disable=too-few-public-methods
    """Reader of the streams of one (scene, phase) partition key."""

    def __init__(self, results_dir: Path, key: str, state: _State) -> None:
        self.results_dir = results_dir
        self.key = key
        self.state = state
        #: streams of this partition that are sealed / omitted.
        self.missing: set[str] = set()

    def read(self, stem: str, uids: set[int]) -> pd.DataFrame | None:
        if not uids:
            return None
        if stem not in self.state.streams:
            dataset = open_dataset(self.results_dir, stem)
            self.state.streams[stem] = (
                None if dataset is None else (dataset, _group_fragments(dataset))
            )
        entry = self.state.streams[stem]
        if entry is None:
            if _sealed.current().unavailable_reason(stem) is not None:
                self.missing.add(stem)
                self.state.sealed.add(stem)
            return None
        dataset, groups = entry
        frags = groups.get(self.key)
        if not frags:
            return None
        frame = _read_long(dataset, frags, uids)
        if frame is None:
            return None
        self.state.used.add(stem)
        return frame


def _bus_of(net: _Net, gen: int) -> int | None:
    return net.gens[gen].bus if gen in net.gens else None


def _cause_rows(
    part: _Partition, neg: pd.DataFrame, net: _Net, tols: tuple[float, float]
) -> pd.DataFrame:
    """``(STB, bus, kind, element)`` rows of the B evidence at *neg*."""
    dual_tol, abs_tol = tols
    neg_buses = set(neg["bus"].astype(int))
    keys = neg[_STB + ["bus"]]
    rows: list[pd.DataFrame] = []

    def _join(frame: pd.DataFrame | None, bus_of: dict[int, int], label) -> None:
        if frame is None or frame.empty:
            return
        frame = frame[frame["value"] > abs_tol].copy()
        frame["bus"] = frame["uid"].map(bus_of)
        frame = frame.dropna(subset=["bus"])
        frame["bus"] = frame["bus"].astype("int64")
        frame = frame.merge(keys, on=_STB + ["bus"])
        if frame.empty:
            return
        labels = frame.apply(label, axis=1, result_type="expand")
        labels.columns = ["kind", "element"]
        rows.append(pd.concat([frame[_STB + ["bus"]], labels], axis=1))

    bat_bus = {u: b for u, (_, b) in net.batteries.items() if b in neg_buses}
    _join(
        part.read("Battery/fout_sol", set(bat_bus)),
        bat_bus,
        lambda r: (KIND_STORAGE, f"battery {net.batteries[int(r['uid'])][0]}"),
    )

    active_zones: set[tuple] = set()
    for stem in RESERVE_DUAL_STEMS:
        frame = part.read(stem, set(net.zone_names))
        if frame is not None:
            hot = frame[frame["value"].abs() > dual_tol]
            for stb, zuid in zip(
                hot[_STB].itertuples(index=False, name=None), hot["uid"]
            ):
                active_zones.add((*stb, net.zone_names.get(int(zuid), "")))

    reserve_sealed = any(s in part.missing for s in RESERVE_DUAL_STEMS)

    held: set[tuple] = set()
    at_neg = {p for p, g in net.provisions.items() if _bus_of(net, g) in neg_buses}
    frame = part.read(RANGE_DUAL_STEM, at_neg)
    if frame is not None:
        hot = frame[frame["value"].abs() > dual_tol]
        for stb, puid in zip(hot[_STB].itertuples(index=False, name=None), hot["uid"]):
            held.add((*stb, net.provisions[int(puid)]))

    def _gen_label(r: pd.Series) -> tuple[str, str]:
        gen = net.gens[int(r["uid"])]
        name = f"generator {gen.name}"
        if gen.storage:
            return KIND_STORAGE, name
        if gen.gcost is not None and gen.gcost < 0.0:
            return KIND_NEG_COST, name
        stb = (int(r["scenario"]), int(r["stage"]), int(r["block"]))
        if (*stb, int(r["uid"])) in held:
            return KIND_RESERVE, f"{name} (output_min of its reserve)"
        hot = [z for z in gen.zones if (*stb, z) in active_zones]
        if hot:
            return KIND_RESERVE, f"{name} (zone {hot[0]})"
        if gen.zones and reserve_sealed:
            return KIND_SEALED, name
        if float(r["value"]) > gen.pmin * (1.0 + 1e-6) + abs_tol:
            return KIND_FORCED, name
        return KIND_MUST_RUN, name

    gen_bus = {u: g.bus for u, g in net.gens.items() if g.bus in neg_buses}
    _join(part.read("Generator/generation_sol", set(gen_bus)), gen_bus, _gen_label)

    for stem, kind in FLOW_ROWS.items():
        known = net.flow_rows(stem)
        ids = {u for u, (_, b) in known.items() if b & neg_buses}
        duals = part.read(stem, ids)
        if duals is None and stem in part.missing:
            for uid in ids:
                name, bus_set = known[uid]
                for bus in bus_set & neg_buses:
                    hit = keys[keys["bus"] == bus]
                    if not hit.empty:
                        rows.append(hit.assign(kind=KIND_SEALED, element=name))
        if duals is not None:
            duals = duals[duals["value"].abs() > dual_tol]
            for row_uid, grp in duals.groupby("uid"):
                name, bus_set = known[int(str(row_uid))]
                for bus in bus_set & neg_buses:
                    hit = grp[_STB].assign(bus=bus).merge(keys, on=_STB + ["bus"])
                    if not hit.empty:
                        rows.append(hit.assign(kind=kind, element=name))
    if not rows:
        return pd.DataFrame(columns=[*_STB, "bus", "kind", "element"])
    return pd.concat(rows, ignore_index=True)


def _congested(
    part: _Partition, net: _Net, comps: set[int], tols: tuple[float, float]
) -> pd.DataFrame:
    """``(STB, line, comp)`` of the congested looped lines in *comps*."""
    dual_tol, abs_tol = tols
    uids = {u for u in net.loop_lines if net.comp.get(net.lines[u].bus_a) in comps}
    empty = pd.DataFrame(columns=[*_STB, "uid", "comp"])
    if not uids:
        return empty
    hot: pd.DataFrame | None = None
    for stem in LIMIT_DUAL_STEMS:
        frame = part.read(stem, uids)
        if frame is None:
            continue
        frame = frame.loc[frame["value"].abs() > dual_tol, _STB + ["uid"]]
        hot = frame if hot is None else pd.concat([hot, frame])
    flow = part.read("Line/flow_sol", uids)
    at_limit: pd.DataFrame | None = None
    unknown: pd.DataFrame | None = None
    if flow is not None:
        t_ab = flow["uid"].map({u: ln.tmax_ab for u, ln in net.lines.items()})
        t_ba = flow["uid"].map({u: ln.tmax_ba for u, ln in net.lines.items()})
        tmax = pd.Series(
            np.where(flow["value"] >= 0.0, t_ab, t_ba),
            index=flow.index,
            dtype="float64",
        )
        known = tmax.notna() & (tmax > 0.0)
        limit = known & (flow["value"].abs() >= tmax * (1.0 - 1e-6) - abs_tol)
        at_limit = flow.loc[limit, _STB + ["uid"]]
        unknown = flow.loc[~known, _STB + ["uid"]]
    if hot is not None:
        part.state.dual_basis = True
        hot = hot.drop_duplicates()
        if at_limit is not None:
            part.state.flow_basis = True
            hot = hot.merge(pd.concat([at_limit, unknown]), on=_STB + ["uid"])
    elif at_limit is not None:
        part.state.flow_basis = True
        hot = at_limit
    if hot is None or hot.empty:
        return empty
    hot = hot.copy()
    hot["comp"] = hot["uid"].map({u: net.comp[ln.bus_a] for u, ln in net.lines.items()})
    return hot


def _binding_flow_rows(
    part: _Partition, net: _Net, stem: str, comps: set[int], dual_tol: float
) -> pd.DataFrame:
    """``(STB, uid, comp)`` of the binding rows of *stem*
    (:data:`FLOW_ROWS`) on the flow of a looped line in *comps*."""
    comp_of = {
        uid: net.comp[net.lines[min(lines)].bus_a]
        for uid, lines in net.loop_rows[stem].items()
        if lines
    }
    uids = {uid for uid, comp in comp_of.items() if comp in comps}
    frame = part.read(stem, uids)
    if frame is None:
        return pd.DataFrame(columns=[*_STB, "uid", "comp"])
    frame = frame.loc[frame["value"].abs() > dual_tol, [*_STB, "uid"]]
    return frame.assign(comp=frame["uid"].map(comp_of))


def _loss_rows(
    part: _Partition, neg: pd.DataFrame, net: _Net, abs_tol: float
) -> pd.DataFrame:
    """``(STB, bus, element)`` of incident lines booking a loss."""
    neg_buses = set(neg["bus"].astype(int))
    uids = {
        u
        for u, ln in net.lines.items()
        if ln.bus_a in neg_buses or ln.bus_b in neg_buses
    }
    frame = part.read("Line/loss_sol", uids)
    if frame is None:
        return pd.DataFrame(columns=[*_STB, "bus", "element"])
    frame = frame[frame["value"] > abs_tol]
    ends = pd.DataFrame(
        [(u, net.lines[u].bus_a) for u in uids]
        + [(u, net.lines[u].bus_b) for u in uids],
        columns=["uid", "bus"],
    )
    frame = frame.merge(ends, on="uid").merge(neg[_STB + ["bus"]], on=_STB + ["bus"])
    frame["element"] = frame["uid"].map(lambda u: f"line {net.lines[int(u)].name}")
    return frame[_STB + ["bus", "element"]]


def _fold(state: _State, neg: pd.DataFrame, causes: pd.DataFrame) -> None:
    """Fold the per-cause tallies of the non-empty *causes* (joined to *neg*)."""
    joined = causes.merge(neg, on=_STB + ["bus"])
    for (kind, element), grp in joined.groupby(["kind", "element"]):
        acc = state.causes.setdefault((str(kind), str(element)), _CauseAcc())
        acc.cells += len(grp)
        state.add_hours(
            acc, ("cause", (str(kind), str(element))), float(grp["w"].sum())
        )
        acc.min_dual = min(acc.min_dual, float(grp["lam"].min()))
        acc.buses.update(int(b) for b in grp["bus"])


def _process(
    part: _Partition,
    neg: pd.DataFrame,
    net: _Net,
    tols: tuple[float, float],
) -> None:
    state = part.state
    rows = _cause_rows(part, neg, net, tols)
    sealed_rows = rows[rows["kind"] == KIND_SEALED]
    direct = rows[rows["kind"] != KIND_SEALED]
    neg["direct"] = False
    if not direct.empty:
        _fold(state, neg, direct)
        keys = set(direct[_STB + ["bus"]].itertuples(index=False, name=None))
        neg["direct"] = [
            k in keys for k in neg[_STB + ["bus"]].itertuples(index=False, name=None)
        ]
    undecided = set(sealed_rows[_STB + ["bus"]].itertuples(index=False, name=None))

    neg["comp"] = neg["bus"].map(lambda b: net.comp.get(int(b), -1))
    neg["kvl"] = False
    if net.kirchhoff:
        comps = set(neg["comp"])
        hot = pd.concat(
            [
                _congested(part, net, comps, tols).assign(stem=""),
                *(
                    _binding_flow_rows(part, net, stem, comps, tols[0]).assign(
                        stem=stem
                    )
                    for stem in FLOW_ROWS
                ),
            ],
            ignore_index=True,
        )
        if not hot.empty:
            tc = hot[_STB + ["comp"]].drop_duplicates()
            neg = neg.drop(columns="kvl").merge(
                tc.assign(kvl=True), on=_STB + ["comp"], how="left"
            )
            neg["kvl"] = neg["kvl"].eq(True)
            a_cells = neg[neg["kvl"] & ~neg["direct"].astype(bool)]
            found = hot.merge(a_cells[_STB + ["comp"]].drop_duplicates())
            for stem, grp in found.groupby("stem"):
                for row_uid, count in grp["uid"].value_counts().items():
                    uid = int(str(row_uid))
                    if stem:
                        key = (str(stem), uid)
                        state.a_rows[key] = state.a_rows.get(key, 0) + int(count)
                    else:
                        state.a_lines[uid] = state.a_lines.get(uid, 0) + int(count)

    limit_sealed = any(s in part.missing for s in LIMIT_DUAL_STEMS)
    rest = neg[~neg["direct"] & ~neg["kvl"]]
    loss = _loss_rows(part, rest, net, tols[1]) if not rest.empty else None
    loss_keys = set()
    if loss is not None and not loss.empty:
        _fold(state, neg, loss.assign(kind=KIND_LOSS))
        loss_keys = set(loss[_STB + ["bus"]].itertuples(index=False, name=None))

    for row in neg.itertuples(index=False):
        cell = (row.scenario, row.stage, row.block, row.bus)
        if not row.direct and (cell in undecided or (limit_sealed and not row.kvl)):
            # A sealed / omitted stream could change the class: say so
            # instead of guessing (confidential market mode).
            cls = SEALED_CLASS
        elif row.direct or cell in loss_keys:
            cls = "B"
            if row.kvl:
                state.kvl_also += 1
        elif row.kvl:
            cls = "A"
        else:
            cls = "unattributed"
        acc = state.classes[cls]
        acc.cells += 1
        state.add_hours(acc, ("class", cls), float(row.w))
        acc.min_dual = min(acc.min_dual, float(row.lam))
        acc.buses.add(int(row.bus))


def read_negative_cells(dataset: Any, frags: list[Any], tol: PriceTol) -> pd.DataFrame:
    """Long ``(scenario, stage, block, uid, value)`` frame of the cells of
    *frags* with a negative price (:mod:`._price_tol`) only, built batch by batch (the wide
    table is never melted).  Missing time columns become 1."""
    names = list(dataset.schema.names)
    tcols = [c for c in _STB if c in names]
    long = dataset_layout(dataset) == "long"
    ucols = ["uid", "value"] if long else [n for n in names if n.startswith("uid:")]
    parts: list[pd.DataFrame] = []

    def _np(arr: Any) -> np.ndarray:
        return arr.cast(pa.float64()).to_numpy(zero_copy_only=False)

    for frag in frags:
        for batch in frag.to_batches(columns=tcols + ucols):
            limit = tol.limit(batch)
            times = {c: batch[c].to_numpy(zero_copy_only=False) for c in tcols}
            pairs = (
                [(_np(batch["uid"]), _np(batch["value"]))]
                if long
                else [
                    (np.full(batch.num_rows, float(c.split(":", 1)[1])), _np(batch[c]))
                    for c in ucols
                ]
            )
            for uid, vals in pairs:
                mask = np.nan_to_num(vals, nan=0.0) < -limit
                if mask.any():
                    parts.append(
                        pd.DataFrame(
                            {
                                **{c: times[c][mask] for c in tcols},
                                "uid": uid[mask],
                                "value": vals[mask],
                            }
                        )
                    )
    if not parts:
        return pd.DataFrame(columns=[*_STB, "uid", "value"])
    frame = pd.concat(parts, ignore_index=True)
    for col in _STB:
        if col not in frame.columns:
            frame[col] = 1
        frame[col] = (
            pd.to_numeric(frame[col], errors="coerce").fillna(1).astype("int64")
        )
    frame["uid"] = frame["uid"].astype("int64")
    return frame[[*_STB, "uid", "value"]].reset_index(drop=True)


def compute_negative_dual_attribution(
    results_dir: Path,
    planning: dict,
    *,
    dual_tol: float | None = None,
    abs_tol: float = DEFAULT_ABS_TOL,
    top_n: int = DEFAULT_TOP_N,
    workers: int = 1,
) -> dict:
    """A / B / unattributed split of the negative bus duals, as a
    JSON-serialisable dict (``status`` ``N/A`` without ``Bus/balance_dual``
    or without a negative cell, else ``OK``).  ``workers`` > 1 folds the
    partitions in parallel (module doc); the result is identical."""
    dual_ds = open_dataset(results_dir, "Bus/balance_dual")
    if dual_ds is None:
        return {"status": "N/A", "message": "Bus/balance_dual not written"}
    prices = PriceTol(planning, dual_tol)
    net = resolve_network(planning, fields_of(planning, results_dir))
    durations = get_block_durations(planning)
    groups = _group_fragments(dual_ds)
    if workers > 1 and len(groups) > 1:
        state = _parallel_fold(
            results_dir, list(groups), net, durations, (prices, abs_tol), workers
        )
        return _summarise(state, net, top_n)
    state = _State()
    for key, frags in groups.items():
        neg = read_negative_cells(dual_ds, frags, prices)
        if neg.empty:
            continue
        neg = neg.rename(columns={"uid": "bus", "value": "lam"})
        neg["w"] = neg["block"].map(durations).fillna(1.0).astype("float64")
        _process(
            _Partition(results_dir, key, state), neg, net, (DEFAULT_DUAL_TOL, abs_tol)
        )
    return _summarise(state, net, top_n)


def _fold_chunk(
    keys: list[str],
    results_dir: Path,
    net: _Net,
    durations: dict[int, float],
    tols: tuple[PriceTol, float],
) -> _State:
    """Worker (:func:`._partition_pool.map_chunks`): fold the partitions
    *keys* (in order) into a fresh logged state; returns it without the
    open datasets."""
    state = _State(log={})
    dual_ds = open_dataset(results_dir, "Bus/balance_dual")
    groups = _group_fragments(dual_ds) if dual_ds is not None else {}
    for key in keys:
        frags = groups.get(key)
        if not frags:
            continue
        neg = read_negative_cells(dual_ds, frags, tols[0])
        if neg.empty:
            continue
        neg = neg.rename(columns={"uid": "bus", "value": "lam"})
        neg["w"] = neg["block"].map(durations).fillna(1.0).astype("float64")
        _process(
            _Partition(results_dir, key, state), neg, net, (DEFAULT_DUAL_TOL, tols[1])
        )
    state.streams = {}
    return state


def _merge_state(into: _State, part: _State) -> None:
    """Fold chunk state *part* into *into* as the serial loop would."""
    log = part.log or {}
    for name, acc in part.classes.items():
        mine = into.classes[name]
        mine.cells += acc.cells
        mine.min_dual = min(mine.min_dual, acc.min_dual)
        mine.buses.update(acc.buses)
        for hours in log.get(("class", name), ()):
            mine.hours += hours
    into.kvl_also += part.kvl_also
    for key, cacc in part.causes.items():
        cmine = into.causes.setdefault(key, _CauseAcc())
        cmine.cells += cacc.cells
        cmine.min_dual = min(cmine.min_dual, cacc.min_dual)
        cmine.buses.update(cacc.buses)
        for hours in log.get(("cause", key), ()):
            cmine.hours += hours
    for uid, count in part.a_lines.items():
        into.a_lines[uid] = into.a_lines.get(uid, 0) + count
    for row, count in part.a_rows.items():
        into.a_rows[row] = into.a_rows.get(row, 0) + count
    into.used |= part.used
    into.sealed |= part.sealed
    into.dual_basis = into.dual_basis or part.dual_basis
    into.flow_basis = into.flow_basis or part.flow_basis


def _parallel_fold(
    results_dir: Path,
    keys: list[str],
    net: _Net,
    durations: dict[int, float],
    tols: tuple[PriceTol, float],
    workers: int,
) -> _State:
    """The partitions *keys* folded by a pool (module doc: processes
    without a key, threads with one), merged in partition order."""
    state = _State()
    for part in map_chunks(
        "negative-dual attribution",
        _fold_chunk,
        keys,
        workers,
        results_dir,
        net,
        durations,
        tols,
    ):
        _merge_state(state, part)
    return state


def _pct(num: float, den: float) -> float:
    return 100.0 * num / den if den > 0 else 0.0


def _summarise(state: _State, net: _Net, top_n: int) -> dict:
    cells = sum(c.cells for c in state.classes.values())
    if cells == 0:
        return {"status": "N/A", "message": "no negative bus dual"}
    hours = sum(c.hours for c in state.classes.values())

    def _bus_list(buses: set[int]) -> list[str]:
        return sorted(net.bus_names.get(b, str(b)) for b in buses)[:5]

    classes = {
        name: {
            "cells": acc.cells,
            "hours": acc.hours,
            "pct_hours": _pct(acc.hours, hours),
            "min_dual": acc.min_dual if acc.cells else None,
            "buses": _bus_list(acc.buses),
            "n_buses": len(acc.buses),
        }
        for name, acc in state.classes.items()
        if name != SEALED_CLASS or acc.cells
    }
    classes["B"]["kvl_also"] = state.kvl_also
    causes = sorted(
        state.causes.items(), key=lambda kv: (-kv[1].hours, kv[1].min_dual, kv[0])
    )
    lines = sorted(state.a_lines.items(), key=lambda kv: (-kv[1], kv[0]))
    rows = sorted(state.a_rows.items(), key=lambda kv: (-kv[1], kv[0]))

    def _rows_of(stem: str) -> list[dict]:
        known = net.flow_rows(stem)
        return [
            {"uid": uid, "name": known[uid][0], "cells": n}
            for (of, uid), n in rows
            if of == stem
        ][:top_n]

    if state.dual_basis and state.flow_basis:
        basis = "limit duals + flow at tmax"
    elif state.dual_basis:
        basis = "limit duals"
    elif state.flow_basis:
        basis = "flow at tmax (no limit dual written)"
    else:
        basis = "n/a"
    return {
        "status": "OK",
        "kirchhoff": net.kirchhoff,
        "congestion_basis": basis,
        "neg_cells": cells,
        "neg_hours": hours,
        "classes": classes,
        "a_lines": [
            {"uid": uid, "name": net.lines[uid].name, "cells": n}
            for uid, n in lines[:top_n]
        ],
        "a_user_constraints": _rows_of(USER_DUAL_STEM),
        "a_flowgates": _rows_of(FLOWGATE_DUAL_STEM),
        "b_causes": [
            {
                "kind": kind,
                "element": element,
                "cells": acc.cells,
                "hours": acc.hours,
                "min_dual": acc.min_dual,
                "buses": _bus_list(acc.buses),
            }
            for (kind, element), acc in causes[:top_n]
        ],
        "streams_used": sorted(state.used),
        **({"streams_sealed": sorted(state.sealed)} if state.sealed else {}),
        "not_written": [NOT_WRITTEN],
    }


def format_attribution_lines(attr: dict) -> list[str]:
    """``A`` / ``B`` / ``unattributed`` status lines (empty when N/A)."""
    if attr.get("status") != "OK":
        return []
    cls = attr["classes"]

    def _head(name: str, label: str) -> str:
        c = cls[name]
        return (
            f"negative duals {label}: {c['cells']} bus-block(s) at "
            f"{c['n_buses']} bus(es), {c['pct_hours']:.2f}% of the negative "
            "bus-hours"
        )

    a_line = _head("A", "A (KVL angular coupling: open or reinforce the line)")
    if not attr["kirchhoff"]:
        a_line += " [Kirchhoff off: A impossible]"
    elif attr["a_lines"]:
        named = ", ".join(f"{x['name']} ({x['cells']})" for x in attr["a_lines"])
        a_line += f"; congested looped lines: {named}"
    for key, label in (
        ("a_user_constraints", "user constraints"),
        ("a_flowgates", "flowgates"),
    ):
        if attr[key]:
            named = ", ".join(f"{x['name']} ({x['cells']})" for x in attr[key])
            a_line += f"; {label} on looped flows: {named}"
    a_line += f" [congestion: {attr['congestion_basis']}]"
    b_line = _head("B", "B (other, actionable)")
    if attr["b_causes"]:
        named = ", ".join(
            f"{x['kind']} {x['element']} ({x['cells']})" for x in attr["b_causes"]
        )
        b_line += f"; causes: {named}"
    if cls["B"]["kvl_also"]:
        b_line += f"; {cls['B']['kvl_also']} of them also KVL-coupled"
    lines = [a_line, b_line]
    if cls["unattributed"]["cells"]:
        lines.append(
            _head("unattributed", "unattributed")
            + f" (buses: {', '.join(cls['unattributed']['buses'])})"
        )
    if SEALED_CLASS in cls:
        lines.append(
            _head(SEALED_CLASS, SEALED_LABEL)
            + f" (buses: {', '.join(cls[SEALED_CLASS]['buses'])}; sealed: "
            + f"{', '.join(attr.get('streams_sealed', []))})"
        )
    return lines
