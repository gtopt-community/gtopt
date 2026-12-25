# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Battery self-discharge: the lithium default and where it cannot hold.

:data:`LITHIUM_ANNUAL_STANDING_LOSS` is gtopt's own default
(``model_options.battery_annual_standing_loss``, 0.24 p.u./year =
2 %/month), read from the built-in defaults file: the converters never
write the number, they leave ``Battery.annual_standing_loss`` unset.

A data set written for lossless batteries may hold the state of charge at
a level the losses do not allow (CEN PCP ``BAT_ANDES_2A_FV_Export``: SoC
>= Capacity while the battery cannot charge).  :func:`soc_hold_conflicts`
finds those batteries from the highest SoC the battery can reach: full
charge in every block, only the forced discharge.  A SoC floor above it is
infeasible whatever the dispatch.
"""

from __future__ import annotations

import math
import re
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

from gtopt_shared.builtin_defaults import builtin_default

#: gtopt's default battery self-discharge [p.u./year] (2 %/month, lithium
#: cell; protection electronics and auxiliary consumption not included).
LITHIUM_ANNUAL_STANDING_LOSS = float(
    builtin_default("model_options", "battery_annual_standing_loss")
)

#: ``Battery.type`` of a pumped-storage plant written as a Battery.
PUMPED_STORAGE_TYPE = "pumped_hydro"

#: Key of the converter's decision per battery in ``<case>.provenance.json``.
SELF_DISCHARGE_RECORD = "battery_self_discharge"

HOURS_PER_YEAR = 8760.0

#: SoC shortfall [MWh] below which a floor counts as met.
_TOL = 1e-6

_NUM = r"[-+]?\s*\d+(?:\.\d*)?(?:[eE][-+]?\d+)?"
#: ``c * battery("B").energy >= r``: one battery term against a number.
_BATTERY_ROW_RX = re.compile(
    r"^\s*(?:(?P<coef>" + _NUM + r")\s*\*\s*)?"
    r"battery\((?P<q>[\"'])(?P<name>[^\"']+)(?P=q)\)\."
    r"(?P<attr>energy|charge|discharge)\s*"
    r"(?P<op><=|>=|=)\s*(?P<rhs>" + _NUM + r")\s*;?\s*$"
)


def _number(value: Any) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def block_values(value: Any, n_blocks: int, default: float) -> list[float]:
    """*value* (scalar or inline ``[[stage blocks], ...]``) per block.

    A longer list is cut at *n_blocks* (a week read for its first days).
    Anything else (absent, a file name, a shorter list) gives *default*.
    """
    if _number(value):
        return [float(value)] * n_blocks
    if isinstance(value, list):
        flat: list[Any] = []
        for row in value:
            flat.extend(row if isinstance(row, list) else [row])
        if len(flat) >= n_blocks and all(_number(v) for v in flat):
            return [float(v) for v in flat[:n_blocks]]
    return [default] * n_blocks


@dataclass
class _Limits:
    """Per-block limits that hard single-term rows put on one battery."""

    energy_lo: list[float]
    energy_hi: list[float]
    charge_hi: list[float]
    discharge_lo: list[float]


def _row_limits(rows: Iterable[Mapping[str, Any]], n_blocks: int) -> dict[str, _Limits]:
    out: dict[str, _Limits] = {}
    for row in rows:
        if (
            row.get("active") in (False, 0)
            or row.get("penalty")
            or row.get("penalty_mode") == "soft"
            or row.get("daily_sum")
            or row.get("scope")
        ):
            continue
        m = _BATTERY_ROW_RX.match(str(row.get("expression", "")))
        if m is None:
            continue
        coef = float((m["coef"] or "1").replace(" ", ""))
        if coef == 0.0:
            continue
        rhs = block_values(row.get("rhs"), n_blocks, float(m["rhs"].replace(" ", "")))
        op = m["op"]
        if coef < 0.0 and op != "=":
            op = "<=" if op == ">=" else ">="
        lim = out.setdefault(
            m["name"],
            _Limits(
                [0.0] * n_blocks,
                [math.inf] * n_blocks,
                [math.inf] * n_blocks,
                [0.0] * n_blocks,
            ),
        )
        for b, r in enumerate(rhs):
            v = r / coef
            if op != "<=" and m["attr"] == "energy":
                lim.energy_lo[b] = max(lim.energy_lo[b], v)
            if op != "<=" and m["attr"] == "discharge":
                lim.discharge_lo[b] = max(lim.discharge_lo[b], v)
            if op != ">=" and m["attr"] == "energy":
                lim.energy_hi[b] = min(lim.energy_hi[b], v)
            if op != ">=" and m["attr"] == "charge":
                lim.charge_hi[b] = min(lim.charge_hi[b], v)
    return out


@dataclass
class SocHold:
    """A battery whose SoC floors do not hold with the standing loss."""

    name: str
    #: 0-based blocks whose floor is above the reachable SoC
    blocks: list[int]
    #: 0-based stages whose loss must be 0 for the floors to hold
    stages: list[int] = field(default_factory=list)

    @property
    def hours(self) -> str:
        """Block ranges, 1-based: ``13-19, 37``."""
        runs: list[list[int]] = []
        for b in self.blocks:
            if runs and b == runs[-1][1] + 1:
                runs[-1][1] = b
            else:
                runs.append([b, b])
        return ", ".join(f"{a + 1}" if a == b else f"{a + 1}-{b + 1}" for a, b in runs)


@dataclass
class _Trajectory:
    """Highest reachable SoC of one battery, block by block."""

    durations: Sequence[float]
    stage_of: Sequence[int]
    gain: list[float]
    floor: list[float]
    ceil: list[float]
    loss: float

    def run(
        self, start: float, lossless: set[int] | frozenset[int] = frozenset()
    ) -> tuple[float, list[int]]:
        """End SoC and the blocks whose floor is missed (then set to it)."""
        e, missed = start, []
        for b, dur in enumerate(self.durations):
            rate = 0.0 if self.stage_of[b] in lossless else self.loss
            e = min(
                self.ceil[b], e * (1.0 - rate / HOURS_PER_YEAR * dur) + self.gain[b]
            )
            if e < self.floor[b] - _TOL:
                missed.append(b)
                e = self.floor[b]
        return e, missed

    def cyclic_start(self, emax: float, lossless: set[int] | frozenset[int]) -> float:
        """Highest start level the cycle can return to (concave map)."""
        hi = emax
        for _ in range(8):  # one pass is enough when the cycle can recharge
            end = self.run(hi, lossless)[0]
            if end >= hi - _TOL:
                return hi
            hi = end
        lo = 0.0
        for _ in range(60):
            mid = 0.5 * (lo + hi)
            if self.run(mid, lossless)[0] >= mid:
                lo = mid
            else:
                hi = mid
        return lo


def soc_hold_conflicts(
    system: Mapping[str, Any],
    simulation: Mapping[str, Any],
    rows: Iterable[Mapping[str, Any]],
    names: Iterable[str],
    *,
    loss: float = LITHIUM_ANNUAL_STANDING_LOSS,
    cyclic: bool = False,
) -> list[SocHold]:
    """Batteries of *names* whose hard SoC floors fail only with *loss*.

    *rows* are user constraints (JSON shape, every one the case keeps);
    only hard rows with one ``battery(...)`` term and no ``for`` clause are
    read.  The other floors are ``emin``, a hard ``efin`` (no
    ``efin_cost``) and the daily close ``efin == eini``.  The charge is
    bounded by ``pmax_charge`` and the ``charge_source`` plant's ``pmax``.
    *cyclic*: the horizon is one circular cycle with a free start, instead
    of a start pinned at ``eini``.  Schedules in files count as no limit.

    ``SocHold.stages`` is the smallest run of stages, back from each missed
    floor, whose loss must be 0.  A battery infeasible without any loss is
    not returned: its self-discharge is not the cause.
    """
    durations = [float(b["duration"]) for b in simulation["block_array"]]
    n = len(durations)
    stage_of = [0] * n
    last_block = []
    for s, st in enumerate(simulation["stage_array"]):
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", n - first))
        stage_of[first : first + count] = [s] * count
        last_block.append(first + count - 1)
    limits = _row_limits(rows, n)
    gens = {str(g.get("name")): g for g in system.get("generator_array", [])}
    gens |= {str(g.get("uid")): g for g in system.get("generator_array", [])}
    wanted = set(names)
    out = []
    for bat in system.get("battery_array", []):
        name = str(bat.get("name"))
        if name not in wanted:
            continue
        free = _Limits([0.0] * n, [math.inf] * n, [math.inf] * n, [0.0] * n)
        lim = limits.get(name, free)
        charge = block_values(bat.get("pmax_charge"), n, math.inf)
        src = gens.get(str(bat.get("charge_source")))
        if src is not None:
            plant = block_values(src.get("pmax"), n, math.inf)
            charge = [min(a, b) for a, b in zip(charge, plant, strict=True)]
        eta_in = float(bat.get("input_efficiency", 1.0))
        eta_out = float(bat.get("output_efficiency", 1.0))
        emax = block_values(bat.get("emax"), n, math.inf)
        ceil = [min(a, b) for a, b in zip(emax, lim.energy_hi, strict=True)]
        floor = [
            max(a, b)
            for a, b in zip(
                block_values(bat.get("emin"), n, 0.0), lim.energy_lo, strict=True
            )
        ]
        eini = bat.get("eini")
        start = float(eini) if _number(eini) else ceil[0]
        if not cyclic:
            if bat.get("daily_cycle") is not False and _number(eini):
                for b in last_block:
                    floor[b] = max(floor[b], start)
            elif _number(bat.get("efin")) and "efin_cost" not in bat:
                floor[-1] = max(floor[-1], float(bat["efin"]))
        if not any(f > 0.0 for f in floor) and not any(lim.discharge_lo):
            continue
        traj = _Trajectory(
            durations,
            stage_of,
            [
                (eta_in * min(c, cr) - d / eta_out) * h
                for c, cr, d, h in zip(
                    charge, lim.charge_hi, lim.discharge_lo, durations, strict=True
                )
            ],
            floor,
            ceil,
            loss,
        )

        def missed(
            lossless: set[int],
            traj: _Trajectory = traj,
            start: float = start,
            top: float = max(ceil),
        ) -> list[int]:
            s = traj.cyclic_start(top, lossless) if cyclic else start
            return traj.run(s, lossless)[1]

        blocks = missed(set())
        if not blocks or missed(set(range(len(last_block)))):
            continue
        lossless: set[int] = set()
        while bad := missed(lossless):
            s = stage_of[bad[0]]
            while s in lossless and s > 0:
                s -= 1
            if s in lossless:  # a cycle: the loss of the later stages counts
                s = max(set(range(len(last_block))) - lossless)
            lossless.add(s)
        out.append(SocHold(name, blocks, sorted(lossless)))
    return out
