# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Which binding row makes each negative price.

In a DC network the bus prices of one time cell obey

    ``L λ = Aᵀ B m``,   ``L = Aᵀ B A``

(``A`` line-bus incidence, ``B`` line susceptances ``V² / (x τ)``, ``m``
the duals of the rows on the line flows): the angle rows remove every
other price difference.  The solution is a sum with one term per binding
row, so each price is

    ``λ = system price + Σ rows + residual``.

The *system price* is the load-weighted mean price of the connected
network, and each row is centred on that mean, so the split does not
depend on a reference bus.  The rows are:

* the limit of a line (``Line/flow_cost`` and the limit duals);
* a user constraint with line flows (``UserConstraint/constraint_dual``
  times its coefficients) and a flowgate (``Flowgate/flow_dual`` times
  the coefficients of its lines, with hard or priced limits);
* the overload penalty of a line above its normal rating;
* the marginal losses of all the lines, taken as one term (from the flow
  and the resistance: near a break point of a piecewise loss model it is
  approximate, and the error goes to the residual).

The cause of a negative price is its most negative term.  A negative
*system price* is a surplus of energy: outputs that cannot go down.  An
area of its own (no line with an angle row reaches the rest) with a
negative price takes the binding row on the line that isolates it, if
there is one.  Nothing is
guessed: when the residual is larger than ``RESIDUAL_ABS`` and
``RESIDUAL_REL`` of the cause, the cell is *unexplained*, and the
residual is always reported.
"""

from __future__ import annotations

import math
import re
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import scipy.sparse as sp
from scipy.sparse import csgraph
from scipy.sparse.linalg import splu

from . import _sealed
from ._loss_model import bus_uid_map, resolve_bus, resolve_line_specs
from ._negative_dual_attribution import LIMIT_DUAL_STEMS, resolve_network
from ._partitions import StreamSpec, iter_partitions, open_streams
from ._price_tol import PriceTol
from ._reader import BlockWeights, row_weights
from ._resolve import fields_of, model_options
from ._store import time_key

#: A cell is unexplained when its residual is larger than both limits:
#: [USD/MWh] and a share of the cause.
RESIDUAL_ABS = 0.1
RESIDUAL_REL = 0.1
#: Duals smaller than this do not bind.
_DUAL_TOL = 1e-6
_STB = ["scenario", "stage", "block"]

KIND_LINE = "line limit"
KIND_USER = "user constraint"
KIND_FLOWGATE = "flowgate"
KIND_OVERLOAD = "line overload"
KIND_LOSSES = "marginal losses"
KIND_ENERGY = "energy surplus"
KIND_UNEXPLAINED = "unexplained"

#: What to do about each cause.
ACTIONS = {
    KIND_LINE: "open or reinforce the line, or review its limit",
    KIND_USER: "review the data of the constraint",
    KIND_FLOWGATE: "review its limit, lines and signs, or reinforce its lines",
    KIND_OVERLOAD: "reinforce the line, or review its normal rating",
    KIND_LOSSES: "see the price of the lossless level",
    KIND_ENERGY: "review the minimum outputs, must-run, reserve and water rules "
    "(forced outputs: --full)",
    KIND_UNEXPLAINED: "the written duals do not give the price: review the case",
}

_FLOW_TERM = re.compile(
    r"([+-]?)\s*(?:(\d[\d.]*(?:[eE][+-]?\d+)?)\s*\*\s*)?"
    r"line\(\s*['\"]([^'\"]+)['\"]\s*\)\s*\.\s*flow\b"
)

#: One term of the split: its name and its dual on each line position.
_Terms = dict[tuple[str, str], dict[int, float]]


@dataclass
class _Cause:
    cells: int = 0
    hours: float = 0.0
    mwh: float = 0.0
    usd: float = 0.0
    low: float = 0.0
    where: tuple[int, int, int, int] = (0, 0, 0, 0)


@dataclass
class _Network:
    """The lines as arrays, and what the rows need."""

    uid: np.ndarray
    ends: np.ndarray
    sus: np.ndarray
    position: dict[int, int]
    name: list[str]
    #: rows on line flows, per kind: uid -> (name, line position -> coefficient)
    rows: dict[str, dict[int, tuple[str, dict[int, float]]]]
    slope: np.ndarray
    flat: np.ndarray
    thermal: np.ndarray


@dataclass
class _Totals:
    causes: dict[tuple[str, str], _Cause] = field(default_factory=dict)
    residual: list[np.ndarray] = field(default_factory=list)
    cells: int = 0


def _flow_terms(expression: str) -> list[tuple[str, float]]:
    """``(line, coefficient)`` of the ``.flow`` terms of a user constraint
    (those right of the comparison change side)."""
    out = []
    # A line name may hold "->": look for the comparison outside the quotes.
    bare = re.sub(r"'[^']*'|\"[^\"]*\"", lambda m: "_" * len(m.group()), expression)
    split = re.search(r"[<>=]", bare)
    limit = split.start() if split else len(expression)
    for match in _FLOW_TERM.finditer(expression):
        sign, coef, line = match.groups()
        value = float(coef) if coef else 1.0
        if (sign == "-") != (match.start() > limit):
            value = -value
        out.append((line, value))
    return out


def _user_terms(row: dict) -> list[tuple[str, float]]:
    return _flow_terms(str(row.get("expression", "")))


def _flowgate_terms(row: dict) -> list[tuple[str, float]]:
    """``(line, coefficient)`` of a flowgate (no coefficients: 1 each)."""
    lines = [str(ref) for ref in row.get("lines", []) or []]
    return list(zip(lines, row.get("coefficients") or [1.0] * len(lines)))


def _build_network(planning: dict, results_dir: Path) -> _Network:
    system = planning.get("system", {}) or {}
    fields = fields_of(planning, results_dir)
    net = resolve_network(planning, fields)
    specs = resolve_line_specs(planning, fields)
    rows = {int(r.get("uid", 0)): r for r in system.get("line_array", []) or []}
    uids = list(net.lines)

    def _value(uid: int, key: str, default: float) -> float:
        value = fields.largest("Line", uid, rows[uid].get(key))
        return default if value is None else value

    sus = np.zeros(len(uids))
    for pos, uid in enumerate(uids if net.kirchhoff else []):
        react = _value(uid, "reactance", 0.0)
        if react:
            volt = _value(uid, "voltage", 1.0)
            sus[pos] = volt**2 / (react * _value(uid, "tap_ratio", 1.0))
    position = {uid: pos for pos, uid in enumerate(uids)}
    refs = {str(uid): uid for uid in uids} | {
        line.name: uid for uid, line in net.lines.items()
    }
    flow_rows: dict[str, dict[int, tuple[str, dict[int, float]]]] = {}
    for kind, array, terms_of in (
        (KIND_USER, "user_constraint_array", _user_terms),
        (KIND_FLOWGATE, "flowgate_array", _flowgate_terms),
    ):
        known = flow_rows.setdefault(kind, {})
        for row in system.get(array, []) or []:
            terms: dict[int, float] = {}
            for ref, coef in terms_of(row):
                if ref in refs:
                    pos = position[refs[ref]]
                    terms[pos] = terms.get(pos, 0.0) + coef
            if terms:
                uid = int(row.get("uid", 0))
                known[uid] = (str(row.get("name", f"uid:{uid}")), terms)

    def _loss(attr: str) -> np.ndarray:
        got = [getattr(specs[u], attr) if u in specs else 0.0 for u in uids]
        return np.nan_to_num(np.array(got, dtype=np.float64))

    return _Network(
        uid=np.array(uids, dtype=np.int64),
        ends=np.array(
            [(ln.bus_a, ln.bus_b) for ln in net.lines.values()], dtype=np.int64
        ).reshape(-1, 2),
        sus=sus,
        position=position,
        name=[ln.name for ln in net.lines.values()],
        rows=flow_rows,
        slope=2.0 * _loss("coef"),
        flat=_loss("slope"),
        thermal=_loss("thermal_cost"),
    )


class _Factor:  # pylint: disable=too-few-public-methods
    """Solver of the price split for one set of lines in service."""

    def __init__(self, ends: np.ndarray, sus: np.ndarray) -> None:
        #: buses of the network, and the row of each line end in them.
        self.buses, index = np.unique(ends, return_inverse=True)
        index = index.reshape(-1, 2)
        nline, nbus = len(ends), len(self.buses)
        line = np.arange(nline)
        inc = sp.csr_matrix(
            (
                np.r_[np.ones(nline), -np.ones(nline)],
                (np.r_[line, line], np.r_[index[:, 0], index[:, 1]]),
            ),
            shape=(nline, nbus),
        )
        self.rhs = inc.T @ sp.diags(sus)
        lap = (self.rhs @ inc).tocsc()
        self.count, self.area = csgraph.connected_components(lap)
        # One grounded bus per area; the centring removes the choice.
        ground = np.unique(self.area, return_index=True)[1]
        scale = float(np.abs(lap.diagonal()).mean()) or 1.0
        lap = lap + sp.csc_matrix(
            (np.full(self.count, scale), (ground, ground)), shape=lap.shape
        )
        self._lu = splu(lap.tocsc())

    def solve(self, duals: np.ndarray, load: np.ndarray) -> np.ndarray:
        """Price of each bus due to each column of *duals* (line x term),
        with load-weighted mean 0 in each area."""
        out = self._lu.solve(np.asarray(self.rhs @ duals))
        for area in range(self.count):
            mask = self.area == area
            weight = load[mask]
            if weight.sum() <= 0.0:
                weight = np.ones(mask.sum())
            out[mask] -= weight @ out[mask] / weight.sum()
        return out


def _by_key(frame: pd.DataFrame | None, keys: np.ndarray) -> dict[int, tuple]:
    """``{time key: (uids, values)}`` of the rows of *frame* at *keys*."""
    if frame is None or frame.empty:
        return {}
    tkey = time_key(frame)
    mask = np.isin(tkey, keys)
    tkey, uid, value = (
        tkey[mask],
        frame["uid"].to_numpy()[mask],
        frame["value"].to_numpy()[mask],
    )
    order = np.argsort(tkey, kind="stable")
    tkey, uid, value = tkey[order], uid[order], value[order]
    found, start = np.unique(tkey, return_index=True)
    return {
        int(k): (u, v)
        for k, u, v in zip(found, np.split(uid, start[1:]), np.split(value, start[1:]))
    }


_NONE: tuple = (np.zeros(0, dtype=np.int64), np.zeros(0))


class _Splitter:  # pylint: disable=too-few-public-methods
    """Folds the partitions into :class:`_Totals`."""

    def __init__(self, results_dir: Path, planning: dict, tol: PriceTol) -> None:
        self.net = _build_network(planning, results_dir)
        self.tol = tol
        self.weights = BlockWeights(planning)
        system = planning.get("system", {}) or {}
        self.single_bus = bool(model_options(planning).get("use_single_bus"))
        self.penalty = {
            int(r["uid"]): float(r["overload_penalty"])
            for r in system.get("line_array", []) or []
            if isinstance(r.get("overload_penalty"), (int, float))
        }
        info = resolve_network(planning)
        self.gen_bus = {u: g.bus for u, g in info.gens.items()}
        self.totals = _Totals()
        #: A cell with several prices and no line flow was found.
        self.no_flow = False
        self._factors: dict[bytes, _Factor] = {}
        self._loads = _demand_buses(planning)

    def __call__(self, frames: dict[str, pd.DataFrame | None]) -> None:
        dual = frames["dual"]
        if dual is None:
            return
        neg = dual[dual["value"].to_numpy() < -self.tol.limit(dual)]
        neg = neg.assign(
            tk=time_key(neg),
            hours=neg["block"].map(self.weights).fillna(1.0),
            energy=row_weights(neg, self.weights),
        )
        keys = np.unique(neg["tk"].to_numpy())
        cells = {alias: _by_key(frame, keys) for alias, frame in frames.items()}
        for key, group in neg.groupby("tk"):
            self._cell(
                group, {a: c.get(int(str(key)), _NONE) for a, c in cells.items()}
            )

    def _cell(self, neg: pd.DataFrame, cell: dict[str, tuple]) -> None:
        price = dict(zip(cell["dual"][0].tolist(), cell["dual"][1].tolist()))
        buses = neg["uid"].tolist()
        self.totals.cells += len(buses)
        made: dict[int, float] = {}
        for uid, mw in zip(*cell["gen"]):
            bus = self.gen_bus.get(int(uid))
            if bus is not None:
                made[bus] = made.get(bus, 0.0) + float(mw)
        found = self._split(buses, price, cell)
        for row, (cause, residual) in zip(neg.itertuples(index=False), found):
            acc = self.totals.causes.setdefault(cause, _Cause())
            mwh = made.get(int(row.uid), 0.0) * float(row.energy)
            acc.cells += 1
            acc.hours += float(row.hours)
            acc.mwh += mwh
            acc.usd -= mwh * float(row.value)
            if row.value < acc.low:
                acc.low = float(row.value)
                acc.where = (row.uid, row.scenario, row.stage, row.block)
            self.totals.residual.append(np.float64(residual))

    def _split(
        self, buses: list[int], price: dict[int, float], cell: dict[str, tuple]
    ) -> list[tuple[tuple[str, str], float]]:
        """``(cause, residual)`` of each bus of *buses*."""
        net = self.net
        if self.single_bus or net.uid.size == 0 or len(price) == 1:
            return [((KIND_ENERGY, "system"), 0.0)] * len(buses)
        if not cell["flow"][0].size:
            self.no_flow = True
            return [((KIND_UNEXPLAINED, ""), math.nan)] * len(buses)
        terms, flow = self._terms(cell, price)
        served: dict[int, float] = {}
        for uid, mw in zip(*cell["load"]):
            bus = self._loads.get(int(uid))
            if bus is not None:
                served[bus] = served.get(bus, 0.0) + float(mw)
        lam = np.array(
            [[price.get(a, 0.0), price.get(b, 0.0)] for a, b in net.ends.tolist()]
        )
        on = self._in_service(flow, lam)
        if not on.any():
            return [
                (self._area_cause({bus}, terms, served, (flow, lam)), 0.0)
                for bus in buses
            ]
        factor = self._factors.get(on.tobytes())
        if factor is None:
            factor = _Factor(net.ends[on], net.sus[on])
            self._factors[on.tobytes()] = factor
        load = np.array([served.get(int(b), 0.0) for b in factor.buses])
        column = np.cumsum(on) - 1
        names = list(terms)
        duals = np.zeros((int(on.sum()), len(names)))
        for j, name in enumerate(names):
            for pos, value in terms[name].items():
                if on[pos]:
                    duals[column[pos], j] = value
        parts = factor.solve(duals, load) if names else np.zeros((len(load), 0))
        seen = np.array([price.get(int(b), 0.0) for b in factor.buses])
        rest = seen - parts.sum(axis=1)
        main = int(np.bincount(factor.area, load, factor.count).argmax())
        level = np.zeros(factor.count)
        for area in range(factor.count):
            level[area] = np.median(rest[factor.area == area])
        out = []
        for bus in buses:
            at = int(np.searchsorted(factor.buses, bus))
            if at >= len(seen) or factor.buses[at] != bus:
                out.append((self._area_cause({bus}, terms, served, (flow, lam)), 0.0))
                continue
            area = int(factor.area[at])
            residual = float(rest[at] - level[area])
            best = int(parts[at].argmin()) if names else -1
            low = float(parts[at, best]) if names else 0.0
            if level[area] < min(low, 0.0):
                low = float(level[area])
                members = set(factor.buses[factor.area == area].tolist())
                cause = (
                    (KIND_ENERGY, "system")
                    if area == main
                    else self._area_cause(members, terms, served, (flow, lam))
                )
            elif low < 0.0:
                cause = names[best]
            else:
                cause = (KIND_UNEXPLAINED, "")
            if abs(residual) > max(RESIDUAL_ABS, RESIDUAL_REL * abs(low)):
                cause = (KIND_UNEXPLAINED, "")
            out.append((cause, residual))
        return out

    def _in_service(self, flow: np.ndarray, lam: np.ndarray) -> np.ndarray:
        """Lines whose angle row links their ends: those with a flow, plus
        a line without flow that joins two areas at one price (the output
        does not tell a line out of service from one at 0 MW)."""
        net = self.net
        on = (net.sus != 0.0) & (np.abs(flow) > 1e-9)
        idle = np.flatnonzero((net.sus != 0.0) & ~on)
        if not idle.size:
            return on
        buses, index = np.unique(net.ends, return_inverse=True)
        index = index.reshape(-1, 2)
        graph = sp.csr_matrix(
            (np.ones(int(on.sum())), (index[on, 0], index[on, 1])),
            shape=(len(buses), len(buses)),
        )
        area = csgraph.connected_components(graph, directed=False)[1]
        for pos in idle.tolist():
            left, right = area[index[pos, 0]], area[index[pos, 1]]
            if left != right and abs(lam[pos, 0] - lam[pos, 1]) <= _DUAL_TOL * max(
                1.0, abs(lam[pos, 0])
            ):
                on[pos] = True
                area[area == right] = left
        return on

    def _terms(
        self, cell: dict[str, tuple], price: dict[int, float]
    ) -> tuple[_Terms, np.ndarray]:
        """The binding rows of one time cell, and the line flows."""
        net = self.net
        flow = np.zeros(len(net.uid))
        for uid, mw in zip(*cell["flow"]):
            pos = net.position.get(int(uid))
            if pos is not None:
                flow[pos] = mw
        terms: _Terms = {}

        def _add(kind: str, uid: int, value: float) -> None:
            pos = net.position.get(uid)
            if pos is not None and abs(value) > _DUAL_TOL:
                term = terms.setdefault((kind, net.name[pos]), {})
                term[pos] = term.get(pos, 0.0) + value

        for stem in LIMIT_DUAL_STEMS:
            # A limit on the flow a -> b lowers the price at a.
            sign = {"p_dual": -1.0, "n_dual": 1.0}.get(stem[-6:])
            for uid, value in zip(*cell[stem]):
                _add(KIND_LINE, int(uid), sign * abs(value) if sign else value)
        for kind, rows in net.rows.items():
            for uid, value in zip(*cell[kind]):
                name, coefs = rows.get(int(uid), ("", {}))
                if coefs and abs(value) > _DUAL_TOL:
                    term = terms.setdefault((kind, name), {})
                    for pos, coef in coefs.items():
                        term[pos] = term.get(pos, 0.0) + coef * float(value)
        for side, sign in (("p", -1.0), ("n", 1.0)):
            reduced = dict(zip(*(a.tolist() for a in cell[f"over{side}_cost"])))
            over = dict(zip(*(a.tolist() for a in cell[f"over{side}_sol"])))
            for uid, cost in self.penalty.items():
                # A sparse output drops the zero reduced cost of an overload.
                if uid in reduced or over.get(uid, 0.0) > _DUAL_TOL:
                    paid = cost - reduced.get(uid, 0.0)
                    if paid > 1e-3:
                        _add(KIND_OVERLOAD, uid, sign * paid)
        marginal = net.slope * flow + net.flat * np.sign(flow)
        lossy = np.flatnonzero(marginal)
        if lossy.size:
            terms[(KIND_LOSSES, "all lines")] = {
                int(pos): -marginal[pos]
                * (
                    0.5
                    * (
                        price.get(int(net.ends[pos, 0]), 0.0)
                        + price.get(int(net.ends[pos, 1]), 0.0)
                    )
                    + net.thermal[pos]
                )
                for pos in lossy
            }
        return terms, flow

    def _area_cause(
        self,
        members: set[int],
        terms: _Terms,
        load: dict[int, float],
        lines: tuple[np.ndarray, np.ndarray],
    ) -> tuple[str, str]:
        """Cause of a negative price in the area of the buses *members*,
        which no angle row links to the rest.  The area grows through the
        lines without a price difference.  The cause is the row on its boundary with
        the largest price difference; without one it is a surplus of
        energy in the main area or in an island, else not explained."""
        net = self.net
        flow, lam = lines
        gap = np.abs(lam[:, 0] - lam[:, 1])
        bound: dict[int, tuple[str, str]] = {
            pos: name
            for name, term in terms.items()
            if name[0] != KIND_LOSSES
            for pos in term
        }
        # A free line moves power at one price, but for its marginal loss.
        slack = np.full(len(gap), RESIDUAL_ABS)
        for pos, loss in terms.get((KIND_LOSSES, "all lines"), {}).items():
            slack[pos] += abs(loss)
        free = ((np.abs(flow) > 1e-9) & (gap <= slack)) | (gap <= _DUAL_TOL)
        free[list(bound)] = False
        area = np.array(sorted(members))
        while True:
            inside = np.isin(net.ends, area)
            cross = inside[:, 0] != inside[:, 1]
            if not (cross & free).any():
                break
            area = np.union1d(area, net.ends[cross & free])
        limits = [pos for pos in bound if cross[pos]]
        if not limits:
            if 2.0 * sum(load.get(int(b), 0.0) for b in area) >= sum(load.values()):
                return (KIND_ENERGY, "system")
            if not cross.any():
                return (KIND_ENERGY, f"island of {len(area)} bus(es)")
            return (KIND_UNEXPLAINED, "")
        return bound[max(limits, key=lambda pos: float(gap[pos]))]


def _demand_buses(planning: dict) -> dict[int, int]:
    """Demand uid -> bus uid."""
    names = bus_uid_map(planning)
    out = {}
    for row in planning.get("system", {}).get("demand_array", []) or []:
        bus = resolve_bus(row.get("bus"), names)
        if bus is not None:
            out[int(row.get("uid", 0))] = bus
    return out


def compute_price_split(
    results_dir: Path, planning: Mapping[str, Any], *, tol: float | None = None
) -> dict:
    """Causes of the negative bus prices, as a JSON-ready dict: ``status``
    is ``N/A`` without prices or without a negative one, else ``OK``."""
    if _sealed.current().info.confidential:
        return {"status": "N/A", "message": "not computed in confidential mode"}
    plan = dict(planning)
    streams: StreamSpec = {
        "dual": ("Bus/balance_dual", None),
        "gen": ("Generator/generation_sol", None),
        "load": ("Demand/load_sol", None),
        "flow": ("Line/flow_sol", None),
        KIND_USER: ("UserConstraint/constraint_dual", None),
        KIND_FLOWGATE: ("Flowgate/flow_dual", None),
        "overp_cost": ("Line/overloadp_cost", None),
        "overn_cost": ("Line/overloadn_cost", None),
        "overp_sol": ("Line/overloadp_sol", None),
        "overn_sol": ("Line/overloadn_sol", None),
        **{stem: (stem, None) for stem in LIMIT_DUAL_STEMS},
    }
    datasets = open_streams(results_dir, streams)
    if datasets["dual"] is None:
        return {"status": "N/A", "message": "Bus/balance_dual not written"}
    splitter = _Splitter(results_dir, plan, PriceTol(plan, tol))
    for frames in iter_partitions(datasets, streams, "dual", splitter.tol.any_negative):
        splitter(frames)
    if splitter.no_flow:
        return {"status": "N/A", "message": "Line/flow_sol not written"}
    return _summary(splitter.totals, plan)


def _summary(totals: _Totals, planning: dict) -> dict:
    if not totals.cells:
        return {"status": "N/A", "message": "no negative bus price", "causes": []}
    names = {
        int(b.get("uid", 0)): str(b.get("name", b.get("uid", 0)))
        for b in planning.get("system", {}).get("bus_array", []) or []
    }
    residual = np.abs(np.array(totals.residual))
    causes: list[dict[str, Any]] = []
    for (kind, element), acc in sorted(
        totals.causes.items(), key=lambda kv: (-kv[1].hours, kv[0])
    ):
        bus, scenario, stage, block = (int(v) for v in acc.where)
        causes.append(
            {
                "kind": kind,
                "element": element,
                "cells": acc.cells,
                "bus_hours": acc.hours,
                "mwh": acc.mwh,
                "usd": acc.usd,
                "min": acc.low,
                "min_at": {
                    "bus": names.get(bus, str(bus)),
                    "scenario": scenario,
                    "stage": stage,
                    "block": block,
                },
                "action": ACTIONS[kind],
            }
        )
    return {
        "status": "OK",
        "cells": totals.cells,
        "bus_hours": math.fsum(c["bus_hours"] for c in causes),
        "causes": causes,
        "residual": {
            "p50": float(np.quantile(residual, 0.5)),
            "p95": float(np.quantile(residual, 0.95)),
            "max": float(residual.max()),
            "limit_abs": RESIDUAL_ABS,
            "limit_rel": RESIDUAL_REL,
        },
    }


def format_split_lines(split: dict, top_n: int = 10) -> list[str]:
    """One line per cause, then the residual (empty when N/A)."""
    if split.get("status") != "OK":
        return []
    lines = []
    for cause in split["causes"][:top_n]:
        at = cause["min_at"]
        label = f"{cause['kind']} {cause['element']}".strip()
        lines.append(
            f"negative price cause: {label}: {cause['bus_hours']:.1f} bus-hours, "
            f"{cause['mwh']:.0f} MWh produced at these prices "
            f"({-cause['usd'] + 0.0:.0f} USD), min {cause['min']:.4g} USD/MWh at "
            f"{at['bus']} s{at['scenario']}/t{at['stage']}/b{at['block']} -> "
            f"{cause['action']}"
        )
    if len(split["causes"]) > top_n:
        rest = split["causes"][top_n:]
        lines.append(
            f"negative price cause: {len(rest)} more, "
            f"{sum(c['bus_hours'] for c in rest):.1f} bus-hours"
        )
    res = split["residual"]
    lines.append(
        f"negative price causes: residual p50 {res['p50']:.2g}, p95 "
        f"{res['p95']:.2g}, max {res['max']:.2g} USD/MWh over {split['cells']} "
        f"bus-block(s); unexplained above {res['limit_abs']:g} USD/MWh and "
        f"{100 * res['limit_rel']:g} % of the cause"
    )
    return lines
