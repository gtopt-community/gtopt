# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Penalties and undelivered water of the water rights (FlowRight).

The penalties of the irrigation agreements are model terms, not costs that
anybody pays.  They are reported apart from the operating cost, next to the
water behind them.
"""

from __future__ import annotations

from collections.abc import Callable
from typing import Any

import pandas as pd

HM3_PER_M3S_H = 0.0036
#: Flows below this are solver noise [m3/s].
_NOISE = 1e-6
#: Right whose ``fmax`` is the curve of the agreement (Resolution 105).
_CURVE_RIGHT = "maule_resolucion_105"


class _Grid:
    """Position of every stage and block, for the ``[stage][block]`` fields."""

    def __init__(self, simulation: dict[str, Any]) -> None:
        blocks = [int(b["uid"]) for b in simulation["block_array"]]
        self.stage: dict[int, int] = {}
        self.block: dict[int, int] = {}
        cells = []
        for i, st in enumerate(simulation["stage_array"]):
            first = int(st.get("first_block", 0))
            count = int(st.get("count_block", -1))
            last = len(blocks) if count < 0 else first + count
            self.stage[int(st["uid"])] = i
            for j, uid in enumerate(blocks[first:last]):
                self.block[uid] = j
                cells.append((int(st["uid"]), uid))
        scenarios = [int(s["uid"]) for s in simulation.get("scenario_array") or []]
        self.cells = pd.DataFrame(
            [(sc, *cell) for sc in scenarios for cell in cells],
            columns=["scenario", "stage", "block"],
        )

    def dense(self, rows: pd.DataFrame) -> pd.DataFrame:
        """One row per scenario, stage and block: the output skips zeros."""
        keys = ["scenario", "stage", "block"]
        found = rows[[*keys, "value"]].apply(pd.to_numeric)
        out = self.cells.merge(found, on=keys, how="left")
        return out.assign(value=out["value"].fillna(0.0))

    def values(self, field: Any, rows: pd.DataFrame) -> pd.Series | None:
        """*field* (number, ``[stage]`` or ``[stage][block]``) per row."""
        if isinstance(field, (int, float)):
            return pd.Series(float(field), index=rows.index)
        if not isinstance(field, list):
            return None  # not set, or kept in a file
        out = []
        for stage, block in zip(rows["stage"], rows["block"], strict=True):
            value = field[self.stage[int(stage)]]
            if isinstance(value, list):
                value = value[self.block[int(block)]]
            out.append(float(value))
        return pd.Series(out, index=rows.index)


def _stage_mean(rows: pd.DataFrame, values: pd.Series, hours: pd.Series) -> pd.Series:
    """Duration-weighted stage mean, repeated on every row of the stage."""
    keys = [rows["scenario"], rows["stage"]]
    total = hours.groupby(keys).transform("sum")
    return (values * hours).groupby(keys).transform("sum") / total


def right_penalties(
    planning: dict[str, Any],
    flow: pd.DataFrame,
    weights: Callable[..., pd.Series],
) -> dict[str, dict[str, float]]:
    """``{"penalty": {name: USD}, "undelivered": {name: hm3}}``.

    ``flow`` is ``FlowRight/flow_sol`` (long layout); ``weights(rows,
    discount=)`` gives hours x probability (x discount).  Both results are
    expected values over the scenarios.  Undelivered water is what is missing
    to a priced ``target``.  The Res. 105 flow may have no target (hard
    requirement): then what is missing to its ``fmax``, the agreement curve.
    """
    penalty: dict[str, float] = {}
    undelivered: dict[str, float] = {}
    grid = _Grid(planning["simulation"])
    if not {"scenario", "stage", "block"} <= set(flow.columns):
        return {"penalty": {}, "undelivered": {}}
    by_uid = dict(tuple(flow.groupby(pd.to_numeric(flow["uid"]))))
    for right in (planning.get("system") or {}).get("flow_right_array") or []:
        if right.get("uvalue") is None and right.get("fcost") is None:
            if right.get("name") != _CURVE_RIGHT:
                continue
        name = str(right["name"])
        rows = grid.dense(by_uid.get(right.get("uid"), flow.iloc[:0]))
        value = rows["value"]
        hours = weights(rows)
        worth = weights(rows, discount=True)
        price = grid.values(right.get("uvalue"), rows)
        if price is not None:
            used = -price.clip(upper=0.0) * value.where(value > _NOISE, 0.0)
            penalty[name] = float((used * worth).sum())
        cost = grid.values(right.get("fcost"), rows)
        field = "target" if cost is not None else "fmax"
        if cost is None and name != _CURVE_RIGHT:
            continue
        wanted = grid.values(right.get(field), rows)
        if wanted is None:
            continue
        served = _stage_mean(rows, value, hours) if right.get("use_average") else value
        gap = wanted - served
        gap = gap.where(gap > _NOISE, 0.0)
        undelivered[name] = float((gap * hours).sum() * HM3_PER_M3S_H)
        if cost is not None:
            penalty[name] = penalty.get(name, 0.0) + float((gap * cost * worth).sum())
    return {
        "penalty": {k: v for k, v in penalty.items() if v > 0.0},
        "undelivered": {k: v for k, v in undelivered.items() if v > 0.0},
    }
