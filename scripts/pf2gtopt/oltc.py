# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Automatic tap changers moved to their voltage band (``--oltc-adjust``).

A DGS export holds the tap positions as stored in the project;
PowerFactory's load flow moves the automatic on-load tap changers
(``ntrcn`` = 1) until the controlled bus sits in its band
[``usp_low``, ``usp_up``] around ``usetp``.  This step does the same on
the converted network, around an AC Newton (:mod:`pf2gtopt.acflow`):

- every round solves the load flow, then moves each tap changer whose
  controlled bus is outside its band ONE discrete step in the direction
  that brings it back, within the type's tap range;
- a tap that reverses direction is frozen (no hunting between two
  positions); the loop stops when no tap moves.

Off by default: the exported positions are the converter's behaviour.
"""

from __future__ import annotations

import logging
from dataclasses import dataclass
from typing import Any

from gtopt_shared.acflow import AcResult, solve

from .network import Branch, Network, Oltc

logger = logging.getLogger(__name__)


@dataclass
class TapMove:
    """The adjustment of one tap changer."""

    branch: str
    bus: str
    v_low: float
    v_up: float
    v_before: float
    v_after: float = 0.0
    pos_before: int = 0
    pos_after: int = 0
    status: str = ""  #: in_band | at_limit | frozen | out_of_band

    @property
    def steps(self) -> int:
        """Positions moved (signed)."""
        return self.pos_after - self.pos_before


@dataclass
class OltcResult:
    """All tap changers, the rounds and the load-flow state."""

    moves: list[TapMove]
    rounds: int
    converged: bool

    @property
    def moved(self) -> list[TapMove]:
        """The tap changers whose position changed."""
        return [m for m in self.moves if m.steps]


def _direction(o: Oltc, raise_v: bool) -> int:
    """Position step (+1 / -1) that raises (``raise_v``) or lowers the
    controlled voltage.  The branch ratio ``t`` sits at ``bus_a``
    (V_b ~ V_a / t): a larger ``t`` raises the ``bus_a`` side and lowers
    the ``bus_b`` side."""
    dt = 1 if o.side_a == raise_v else -1  # wanted sign of d t
    dt_dpos = (1 if o.du_pct > 0 else -1) * (1 if o.tap_at_a else -1)
    return dt * dt_dpos


def _set_pos(br: Branch, o: Oltc, pos: int) -> None:
    ratio = o.factor(pos) / o.factor(o.pos)
    br.tap_ratio *= ratio if o.tap_at_a else 1.0 / ratio
    o.pos = pos


class _TapLoop:
    """The OLTC rounds as an :class:`gtopt_shared.acflow.OuterLoop`."""

    def __init__(
        self,
        net: Network,
        case: dict[str, Any],
        bus_uid: dict[str, int],
    ) -> None:
        self.net = net
        self.bus_uid = bus_uid
        self.branches = [
            (br, br.oltc)
            for br in net.branches
            if br.oltc is not None and br.oltc.bus in bus_uid
        ]
        self.lines = {int(ln["uid"]): ln for ln in case.get("line_array", [])}
        self.moves: list[TapMove] = []
        self.last: dict[int, int] = {}
        self.frozen: set[int] = set()
        self.before: list[tuple[Branch, Oltc, int]] = []
        self.rounds = 0

    def _set(self, br: Branch, o: Oltc, pos: int) -> None:
        _set_pos(br, o, pos)
        line = self.lines.get(br.uid)
        if line is not None:
            line["tap"] = br.tap_ratio

    def step(self, result: AcResult) -> bool:
        """One discrete step of every tap whose bus is out of its band."""
        self.rounds += 1
        self.before = [(br, o, o.pos) for br, o in self.branches]
        moved = 0
        for k, (br, o) in enumerate(self.branches):
            v = result.vm(self.bus_uid[o.bus])
            if self.rounds == 1:
                self.moves.append(
                    TapMove(
                        br.name,
                        self.net.buses[o.bus].name,
                        o.v_low,
                        o.v_up,
                        v,
                        pos_before=o.pos,
                    )
                )
            if k in self.frozen or o.v_low <= v <= o.v_up:
                continue
            step = _direction(o, raise_v=v < o.v_low)
            if self.last.get(k, step) != step:
                self.frozen.add(k)
                continue
            pos = o.pos + step
            if not o.pos_min <= pos <= o.pos_max:
                continue
            self._set(br, o, pos)
            self.last[k] = step
            moved += 1
        return moved > 0

    def undo(self) -> None:
        """Back to the positions before the last step."""
        logger.warning(
            "oltc: round %d does not converge; its tap moves are undone",
            self.rounds,
        )
        for br, o, pos in self.before:
            self._set(br, o, pos)

    def finish(self, result: AcResult) -> None:
        """Positions, voltages and status after the last round."""
        for k, ((_, o), mv) in enumerate(zip(self.branches, self.moves, strict=True)):
            mv.pos_after = o.pos
            mv.v_after = result.vm(self.bus_uid[o.bus])
            if o.v_low <= mv.v_after <= o.v_up:
                mv.status = "in_band"
            elif k in self.frozen:
                mv.status = "frozen"
            elif o.pos in (o.pos_min, o.pos_max):
                mv.status = "at_limit"
            else:
                mv.status = "out_of_band"


def adjust_taps(
    net: Network,
    case: dict[str, Any],
    bus_uid: dict[str, int],
    max_rounds: int = 60,
) -> OltcResult:
    """Move the tap changers of ``net`` (``Branch.tap_ratio`` and
    ``Branch.oltc.pos``) and the ``tap`` of the matching ``case`` lines
    (by ``Branch.uid``).  ``bus_uid`` maps bus keys to the case uids."""
    loop = _TapLoop(net, case, bus_uid)
    result = solve(case, outer=loop, max_outer=max_rounds)
    if not result.converged:
        logger.warning(
            "oltc: the exported taps do not converge (mismatch %.3g p.u.): "
            "nothing adjusted",
            result.mismatch,
        )
        return OltcResult([], 0, False)
    loop.finish(result)
    return OltcResult(loop.moves, loop.rounds, True)


def describe(move: TapMove) -> str:
    """One-line provenance of a moved tap."""
    return (
        f"OLTC tap {move.pos_before} -> {move.pos_after} "
        f"({move.steps:+d} steps, --oltc-adjust): controlled bus "
        f"{move.v_before:.4f} -> {move.v_after:.4f} p.u., band "
        f"[{move.v_low:g}, {move.v_up:g}]"
    )
