# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Negative-price pockets: what drives them and what they cost (full tier).

Negative bus prices are never harmless: they buy fictitious losses and
push inflexible injections into the network.  For the set
``N = {(cell, bus): λ < −tol}`` of ``Bus/balance_dual`` this reports:

* **pockets**: per time cell, the connected groups of negative buses
  (graph of the planning lines): count, size and lowest price, the worst
  ``top_n`` listed with their buses;
* **drivers** (forced injection vs network): an injection at a negative
  bus that produces *below its own cost* (``Generator/srmc_sol``, else the
  ``gcost`` of the planning) is one the LP cannot back down -- must-run,
  ``pmin``, forced water, a binding user row.  Each negative
  ``(cell, bus)`` is ``forced`` when such a generator produces there, else
  ``network`` (the price is set through the KVL coupling of a congested
  loop, or by an injection elsewhere in the pocket).  The forced
  injections are listed with their MWh and the money they lose,
  ``(gcost − λ)·MWh``;
* **losses** (needs ``Line/loss_sol``, written with
  ``--write-out ...,extras:Line``): the loss energy of the lossy lines
  with a negative end, the part the loss model explains and the excess
  (the fictitious loss the negative price paid for).

The attribution of each negative cell to a binding element (class A,
KVL coupling / class B, an element named by the output) is the cheap
tier's ``negative_duals`` attribution (:mod:`._negative_dual_attribution`);
this module adds the pocket view and the impacts.  Cost: one streaming
pass over the bus duals, the generation and (when written) the line flow
and loss, one (scene, phase) partition at a time -- more pandas work per
negative cell than the cheap tier, hence opt-in
(``--output-checks full`` / ``gtopt_check_output --full``).
"""

from __future__ import annotations

import math
from dataclasses import dataclass, field
from pathlib import Path

import numpy as np
import pandas as pd

from ._loss_exposure import _STB
from ._loss_model import expected_loss, resolve_line_specs
from ._negative_dual_attribution import resolve_network
from ._partitions import StreamSpec, iter_partitions, open_streams
from ._price_tol import PriceTol
from ._reader import BlockWeights, row_weights
from ._resolve import fields_of, model_options
from ._store import time_key

CHECK_ID = "negative_lmp_impacts"
STATUS_PREFIX = "negative-price impacts: "

DEFAULT_ABS_TOL = 1e-3
#: A generator is "below its cost" when ``λ < cost − margin`` [USD/MWh].
DEFAULT_COST_MARGIN = 0.01
DEFAULT_TOP_N = 10


@dataclass
class _GenAcc:
    cells: int = 0
    mwh: float = 0.0
    lost_usd: float = 0.0
    #: largest marginal cost of the forced rows [USD/MWh]
    cost: float = 0.0
    worst_lambda: float = math.inf


@dataclass
class _LineAcc:
    cells: int = 0
    loss_mwh: float = 0.0
    phys_mwh: float = 0.0


@dataclass
class _State:
    neg_cells: int = 0
    forced_cells: int = 0
    pockets: int = 0
    pocket_sizes: list[int] = field(default_factory=list)
    worst_pockets: list[dict] = field(default_factory=list)
    gens: dict[int, _GenAcc] = field(default_factory=dict)
    lines: dict[int, _LineAcc] = field(default_factory=dict)
    has_loss: bool = False


def _pockets_of_cell(buses: list[int], adj: dict[int, set[int]]) -> list[list[int]]:
    """Connected components of *buses* in the line graph *adj*."""
    left = set(buses)
    out: list[list[int]] = []
    while left:
        seed = left.pop()
        comp = [seed]
        stack = [seed]
        while stack:
            for nxt in adj.get(stack.pop(), ()):
                if nxt in left:
                    left.discard(nxt)
                    comp.append(nxt)
                    stack.append(nxt)
        out.append(sorted(comp))
    return out


class _Folder:  # pylint: disable=too-few-public-methods
    """Folds one partition into the running :class:`_State`."""

    def __init__(
        self,
        results_dir: Path,
        planning: dict,
        tols: tuple[PriceTol, float, float],
        top_n: int,
    ):
        self.fields = fields_of(planning, results_dir)
        self.net = resolve_network(planning, self.fields)
        self.specs = resolve_line_specs(planning, self.fields)
        self.gcost = {
            int(g.get("uid", 0)): (0.0 if g.get("gcost") is None else g["gcost"])
            for g in planning.get("system", {}).get("generator_array", []) or []
        }
        self.single_bus = bool(model_options(planning).get("use_single_bus"))
        self.durations = BlockWeights(planning)
        self.price_tol, self.abs_tol, self.margin = tols
        self.top_n = top_n
        self.adj: dict[int, set[int]] = {}
        for line in self.net.lines.values():
            self.adj.setdefault(line.bus_a, set()).add(line.bus_b)
            self.adj.setdefault(line.bus_b, set()).add(line.bus_a)
        self.state = _State()

    def __call__(self, frames: dict[str, pd.DataFrame | None]) -> None:
        dual = frames.get("dual")
        if dual is None:
            return
        neg = dual[dual["value"] < -self.price_tol.limit(dual)].rename(
            columns={"uid": "bus", "value": "lam"}
        )
        if neg.empty:
            return
        self.state.neg_cells += len(neg)
        forced = self._forced(neg, frames.get("gen"), frames.get("cost"))
        self._pockets(neg, forced)
        self._losses(neg, frames)

    def _forced(
        self,
        neg: pd.DataFrame,
        gen: pd.DataFrame | None,
        cost: pd.DataFrame | None,
    ) -> set[tuple]:
        """Fold the forced injections; returns the forced ``(cell, bus)``."""
        if gen is None:
            return set()
        gens = self.net.gens
        info = pd.DataFrame(
            {
                "generator": list(gens),
                "bus": [g.bus for g in gens.values()],
            }
        )
        grid = neg.merge(info, on="bus").merge(
            gen.rename(columns={"uid": "generator", "value": "mw"}),
            on=_STB + ["generator"],
        )
        grid = grid[grid["mw"] > self.abs_tol]
        grid["gcost"] = self._cost(grid, cost)
        grid = grid[grid["gcost"].notna() & (grid["lam"] < grid["gcost"] - self.margin)]
        if grid.empty:
            return set()
        hours = row_weights(grid, self.durations)
        grid = grid.assign(mwh=grid["mw"] * hours)
        grid = grid.assign(lost=(grid["gcost"] - grid["lam"]) * grid["mwh"])
        for uid, rows in grid.groupby("generator"):
            acc = self.state.gens.setdefault(int(str(uid)), _GenAcc())
            acc.cells += len(rows)
            acc.mwh += float(rows["mwh"].sum())
            acc.lost_usd += float(rows["lost"].sum())
            acc.cost = float(rows["gcost"].max())
            acc.worst_lambda = min(acc.worst_lambda, float(rows["lam"].min()))
        return set(zip(grid["scenario"], grid["stage"], grid["block"], grid["bus"]))

    def _cost(self, grid: pd.DataFrame, cost: pd.DataFrame | None) -> np.ndarray:
        """Marginal cost of each row [USD/MWh]: ``Generator/srmc_sol``
        (fuel + variable cost; a missing row of a sparse stream is 0), else
        the ``gcost`` of the planning, schedules and tables included."""
        rows = grid[[*_STB, "generator"]].rename(columns={"generator": "uid"})
        if cost is not None:
            found = rows.merge(cost, on=[*_STB, "uid"], how="left")["value"]
            return found.fillna(0.0).to_numpy(dtype=np.float64)
        return self.fields.at("Generator", self.gcost, rows)

    def _pockets(self, neg: pd.DataFrame, forced: set[tuple]) -> None:
        state = self.state
        state.forced_cells += sum(
            (s, t, b, u) in forced
            for s, t, b, u in zip(
                neg["scenario"], neg["stage"], neg["block"], neg["bus"]
            )
        )
        for (sc, st, bk), rows in neg.groupby(_STB):
            lam = dict(zip(rows["bus"], rows["lam"]))
            for comp in _pockets_of_cell(list(lam), self.adj):
                state.pockets += 1
                state.pocket_sizes.append(len(comp))
                n_forced = sum((sc, st, bk, b) in forced for b in comp)
                state.worst_pockets.append(
                    {
                        "scenario": int(sc),
                        "stage": int(st),
                        "block": int(bk),
                        "buses": [self.net.bus_names.get(b, str(b)) for b in comp],
                        "min_lambda": float(min(lam[b] for b in comp)),
                        "forced_buses": n_forced,
                        "driver": (
                            "forced injection"
                            if n_forced
                            else "other element"
                            if self.single_bus
                            else "network"
                        ),
                    }
                )
        state.worst_pockets.sort(key=lambda p: p["min_lambda"])
        del state.worst_pockets[self.top_n :]

    def _losses(
        self, neg: pd.DataFrame, frames: dict[str, pd.DataFrame | None]
    ) -> None:
        loss, flow = frames.get("loss"), frames.get("flow")
        if loss is None or flow is None or not self.specs:
            return
        self.state.has_loss = True
        lam = pd.Series(1.0, index=[time_key(neg), neg["bus"].to_numpy()])
        times = np.unique(time_key(neg))
        loss = loss[np.isin(time_key(loss), times)]
        flow = flow[np.isin(time_key(flow), times)]
        grid = loss.rename(columns={"value": "loss"}).merge(
            flow.rename(columns={"value": "flow"}), on=_STB + ["uid"]
        )
        specs = self.specs
        grid = grid[grid["uid"].isin(specs)]
        if grid.empty:
            return
        keys = time_key(grid)
        ends = np.zeros(len(grid), dtype=bool)
        for side in ("bus_a", "bus_b"):
            bus = grid["uid"].map({u: getattr(s, side) for u, s in specs.items()})
            at = pd.MultiIndex.from_arrays([keys, bus.fillna(-1).astype("int64")])
            ends |= at.isin(lam.index)
        grid = grid[ends]
        if grid.empty:
            return
        hours = row_weights(grid, self.durations)
        allow = grid["uid"].map({u: s.allowance for u, s in specs.items()})
        model = expected_loss(grid["flow"], grid["uid"], specs) + allow
        grid = grid.assign(
            loss_mwh=grid["loss"] * hours,
            phys_mwh=np.fmin(grid["loss"], model) * hours,
        )
        for uid, rows in grid.groupby("uid"):
            acc = self.state.lines.setdefault(int(str(uid)), _LineAcc())
            acc.cells += len(rows)
            acc.loss_mwh += float(rows["loss_mwh"].sum())
            acc.phys_mwh += float(rows["phys_mwh"].sum())


def compute_negative_lmp_impacts(
    results_dir: Path,
    planning: dict,
    *,
    dual_tol: float | None = None,
    abs_tol: float = DEFAULT_ABS_TOL,
    cost_margin: float = DEFAULT_COST_MARGIN,
    top_n: int = DEFAULT_TOP_N,
) -> dict:
    """Pockets, drivers and loss impacts of the negative bus prices."""
    streams: StreamSpec = {
        "dual": ("Bus/balance_dual", None),
        "gen": ("Generator/generation_sol", None),
        "flow": ("Line/flow_sol", None),
        "loss": ("Line/loss_sol", None),
        "cost": ("Generator/srmc_sol", None),
    }
    datasets = open_streams(results_dir, streams)
    if datasets["dual"] is None:
        return {
            "status": "N/A",
            "message": STATUS_PREFIX + "not available (Bus/balance_dual not written)",
        }
    folder = _Folder(
        results_dir,
        planning,
        (PriceTol(planning, dual_tol), abs_tol, cost_margin),
        top_n,
    )
    for frames in iter_partitions(
        datasets, streams, "dual", folder.price_tol.any_negative
    ):
        folder(frames)
    return _summarise(folder, top_n)


def _summarise(folder: _Folder, top_n: int) -> dict:
    state = folder.state
    net = folder.net
    gens = sorted(state.gens.items(), key=lambda ga: (-ga[1].lost_usd, ga[0]))
    lines = sorted(
        state.lines.items(),
        key=lambda la: (-(la[1].loss_mwh - la[1].phys_mwh), la[0]),
    )
    loss_mwh = sum(a.loss_mwh for a in state.lines.values())
    phys_mwh = sum(a.phys_mwh for a in state.lines.values())
    forced_mwh = sum(a.mwh for a in state.gens.values())
    out = {
        "negative_cells": state.neg_cells,
        "forced_cells": state.forced_cells,
        "network_cells": state.neg_cells - state.forced_cells,
        "pockets": state.pockets,
        "max_pocket_buses": max(state.pocket_sizes, default=0),
        "worst_pockets": state.worst_pockets,
        "forced_mwh": forced_mwh,
        "forced_lost_usd": sum(a.lost_usd for a in state.gens.values()),
        "forced_generators": [
            {
                "uid": uid,
                "name": net.gens[uid].name,
                "bus": net.bus_names.get(net.gens[uid].bus, str(net.gens[uid].bus)),
                "gcost": acc.cost,
                "cells": acc.cells,
                "mwh": acc.mwh,
                "lost_usd": acc.lost_usd,
                "worst_lambda": acc.worst_lambda,
            }
            for uid, acc in gens[:top_n]
        ],
        "losses_available": state.has_loss,
        "loss_mwh": loss_mwh if state.has_loss else None,
        "physical_loss_mwh": phys_mwh if state.has_loss else None,
        "excess_loss_mwh": loss_mwh - phys_mwh if state.has_loss else None,
        "loss_lines": [
            {
                "uid": uid,
                "name": folder.specs[uid].name,
                "cells": acc.cells,
                "loss_mwh": acc.loss_mwh,
                "physical_mwh": acc.phys_mwh,
                "excess_mwh": acc.loss_mwh - acc.phys_mwh,
            }
            for uid, acc in lines[:top_n]
        ],
    }
    if state.neg_cells == 0:
        out["status"] = "OK"
        out["message"] = STATUS_PREFIX + "OK (no negative bus price)"
        return out
    loss_txt = (
        f"; {out['excess_loss_mwh']:.3f} MWh loss above the loss model "
        "on lines with a negative end"
        if state.has_loss
        else (
            "; Line/loss_sol not written (--write-out ...,extras:Line)"
            if folder.specs
            else "; no lossy line"
        )
    )
    out["status"] = "WARN"
    out["message"] = STATUS_PREFIX + (
        f"WARN ({state.pockets} pocket(s), largest {out['max_pocket_buses']} "
        f"bus(es); {state.forced_cells}/{state.neg_cells} negative bus-block(s) "
        f"with a forced injection ({forced_mwh:.3f} MWh below cost, "
        f"{out['forced_lost_usd']:.2f} USD), {out['network_cells']} set "
        f"by {'another element' if folder.single_bus else 'the network'}{loss_txt})"
    )
    return out


def format_impact_lines(stats: dict) -> list[str]:
    """Human-readable detail lines (no status line)."""
    if stats.get("status") != "WARN":
        return []
    lines = ["worst pockets:"]
    for p in stats["worst_pockets"]:
        lines.append(
            f"  scenario {p['scenario']} stage {p['stage']} block {p['block']}: "
            f"{p['min_lambda']:.4g} USD/MWh at {', '.join(p['buses'])} "
            f"({p['driver']})"
        )
    if stats["forced_generators"]:
        lines.append("forced injections (producing below their cost):")
        for g in stats["forced_generators"]:
            lines.append(
                f"  {g['name']} at {g['bus']} (gcost {g['gcost']:.4g} USD/MWh): "
                f"{g['mwh']:.3f} MWh in {g['cells']} block(s), "
                f"{g['lost_usd']:.2f} USD below cost, lowest price "
                f"{g['worst_lambda']:.4g} USD/MWh"
            )
    if stats["loss_lines"]:
        lines.append("loss on lines with a negative end (MWh):")
        for ln in stats["loss_lines"]:
            lines.append(
                f"  {ln['name']}: loss {ln['loss_mwh']:.3f}, physical "
                f"{ln['physical_mwh']:.3f}, excess {ln['excess_mwh']:.3f}"
            )
    return lines
