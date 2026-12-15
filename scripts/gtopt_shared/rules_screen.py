# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Perfect-operation feasibility screen of hydro rules on a gtopt case.

Owner policy (2026-12-06, "hard first"): a binding hydro rule is a HARD
row; SDDP feasibility cuts handle the dry states.  A rule that even a
perfect operation cannot meet in some hydrology of the case is not made
feasible by a penalty, so it is clipped to the deliverable level
(``adjust``) or kept hard at that level with a small tie-breaker cost on
the undeliverable remainder (``split``).  This module computes the
deliverable level; the converters decide what to write.

The screen is the generic form of the study screens
(``pe_rules_screen.py`` on study/cl-pe-interconnect): a block-resolution
water balance per hydrology (scenario), starting at ``eini``.

* **Volume floor** of a reservoir (``emin`` schedule, ``soft_emin``,
  ``efin``): the reservoir releases nothing it is not forced to (seepage
  and the forced releases of downstream flow floors), every upstream
  natural inflow arrives (upstream reservoirs pass their inflow through)
  and what does not fit under ``emax`` spills.  The stage-end volume of
  that path is the highest volume any operation reaches; a floor above
  it in some hydrology is infeasible by construction.  Deliverable floor
  of stage *t* = ``min(floor_t, min over hydrologies of reach_t)``; the
  storing path meets every deliverable floor at once, so the clipped
  schedule is jointly feasible across stages.
* **Flow floor** at a junction (hydro ``pmin`` / production factor,
  waterway minimum flows): the upstream reservoirs act as one tank that
  releases exactly what the floor needs beyond the upstream natural
  inflow, stores the surplus up to its ``emax`` and never goes below its
  ``emin``.  The shortfall of block *b* in the worst hydrology is the
  undeliverable part.  Arc capacities and other uses of the water are
  ignored (optimistic, i.e. a "perfect operation" upper bound), so a
  rule this screen keeps can still bind jointly with others: those
  states are what the feasibility cuts are for.

Units: flows m³/s, volumes hm³, durations h; ``flow_conversion_rate``
(default 0.0036 hm³ per m³/s·h) converts between them.
"""

from __future__ import annotations

import logging
from collections import defaultdict, deque
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Iterable, Mapping

import numpy as np
import pandas as pd

from gtopt_shared.dataframe import INDEX_COLS, to_long_layout

_logger = logging.getLogger(__name__)

#: hm³ per (m³/s · h)
DEFAULT_FCR: float = 0.0036
#: Tolerance below which a clip is treated as no change [m³/s or hm³].
TOL: float = 1e-6


@dataclass
class ScreenResult:
    """Deliverable level of one rule.

    ``rule`` / ``deliverable`` are per block (flow floors) or per stage
    (volume floors), in the case's simulation order.  ``worst`` maps the
    position of each clipped entry to the hydrology (scenario uid) that
    limits it.
    """

    rule: np.ndarray
    deliverable: np.ndarray
    worst: dict[int, int] = field(default_factory=dict)

    @property
    def clipped(self) -> bool:
        """True when perfect operation misses the rule somewhere."""
        return bool(np.any(self.rule - self.deliverable > TOL))

    @property
    def max_gap(self) -> float:
        """Largest undeliverable remainder."""
        if self.rule.size == 0:
            return 0.0
        return float(np.max(self.rule - self.deliverable))

    def clipped_positions(self) -> list[int]:
        """Positions (block or stage index) where the rule is clipped."""
        return [int(i) for i in np.nonzero(self.rule - self.deliverable > TOL)[0]]


class ScreenCase:
    """Read access to the hydro data of a gtopt case for the screen.

    *planning* is the case JSON (``options`` / ``system`` /
    ``simulation``); *input_dir* holds the ``<Class>/<field>`` tables
    that string-valued fields reference (Parquet or CSV, long or wide).
    """

    def __init__(self, planning: Mapping[str, Any], input_dir: Path) -> None:
        self.system: Mapping[str, Any] = planning.get("system", {}) or {}
        sim = planning.get("simulation", {}) or {}
        self.input_dir = Path(input_dir)
        blocks = list(sim.get("block_array", []) or [])
        self.block_uids = [int(b.get("uid", i + 1)) for i, b in enumerate(blocks)]
        self.durations = np.array(
            [float(b.get("duration", 1.0)) for b in blocks], dtype=float
        )
        # stage uid and simulation stage index of every block
        self.stage_uids: list[int] = []
        self.block_stage_pos = np.zeros(len(blocks), dtype=int)
        for pos, stage in enumerate(sim.get("stage_array", []) or []):
            self.stage_uids.append(int(stage.get("uid", pos + 1)))
            first = int(stage.get("first_block", 0))
            count = int(stage.get("count_block", 0))
            self.block_stage_pos[first : first + count] = pos
        self.scenario_uids = [
            int(s.get("uid", i + 1))
            for i, s in enumerate(sim.get("scenario_array", []) or [])
        ] or [1]
        self._tables: dict[tuple[str, str], dict[tuple[int, ...], float]] = {}
        self._keys: dict[tuple[str, str], tuple[str, ...]] = {}
        self.reservoirs = {
            str(r["name"]): r
            for r in self.system.get("reservoir_array", []) or []
            if isinstance(r, dict) and "name" in r
        }
        self._res_by_junction = {
            str(r.get("junction")): r for r in self.reservoirs.values()
        }
        self._upstream_edges = self._build_edges()
        self._inflow_cache: dict[str, np.ndarray] = {}

    # ------------------------------------------------------------------
    # tables
    # ------------------------------------------------------------------
    @property
    def num_blocks(self) -> int:
        """Number of blocks of the case."""
        return len(self.block_uids)

    @property
    def num_stages(self) -> int:
        """Number of stages of the case."""
        return len(self.stage_uids)

    def _read(self, cls: str, ref: str) -> pd.DataFrame | None:
        for ext in (".parquet", ".csv"):
            path = self.input_dir / cls / f"{ref}{ext}"
            if not path.exists():
                continue
            df = pd.read_parquet(path) if ext == ".parquet" else pd.read_csv(path)
            if "uid" in df.columns and "value" in df.columns:
                return df
            return to_long_layout(df)
        return None

    def _table(self, cls: str, ref: str) -> dict[tuple[int, ...], float]:
        key = (cls, ref)
        if key not in self._tables:
            df = self._read(cls, ref)
            data: dict[tuple[int, ...], float] = {}
            cols: tuple[str, ...] = ()
            if df is None:
                _logger.warning("rules screen: no table %s/%s", cls, ref)
            else:
                cols = tuple(c for c in INDEX_COLS if c in df.columns)
                arrays = [df[c].to_numpy(dtype=int) for c in cols]
                uids = df["uid"].to_numpy(dtype=int)
                vals = df["value"].to_numpy(dtype=float)
                for i, (uid, val) in enumerate(zip(uids, vals, strict=True)):
                    data[tuple(int(a[i]) for a in arrays) + (int(uid),)] = float(val)
            self._tables[key] = data
            self._keys[key] = cols
        return self._tables[key]

    def value(
        self,
        cls: str,
        ref: Any,
        uid: int,
        *,
        scenario: int,
        block_pos: int,
        default: float = 0.0,
    ) -> float:
        """Value of field *ref* (scalar, 1-D per stage, or table name)."""
        if ref is None:
            return default
        if isinstance(ref, bool):
            return float(ref)
        if isinstance(ref, (int, float)):
            return float(ref)
        stage_pos = int(self.block_stage_pos[block_pos])
        if isinstance(ref, list):
            if not ref:
                return default
            item = ref[min(stage_pos, len(ref) - 1)]
            if isinstance(item, list):
                item = item[min(block_pos, len(item) - 1)] if item else default
            return float(item)
        table = self._table(cls, str(ref))
        cols = self._keys[(cls, str(ref))]
        index = {
            "scenario": scenario,
            "stage": self.stage_uids[stage_pos] if self.stage_uids else 1,
            "block": self.block_uids[block_pos],
        }
        return table.get(tuple(index[c] for c in cols) + (int(uid),), default)

    def series(
        self, cls: str, ref: Any, uid: int, *, scenario: int, default: float = 0.0
    ) -> np.ndarray:
        """Per-block values of *ref* for one scenario."""
        return np.array(
            [
                self.value(
                    cls, ref, uid, scenario=scenario, block_pos=b, default=default
                )
                for b in range(self.num_blocks)
            ],
            dtype=float,
        )

    # ------------------------------------------------------------------
    # topology
    # ------------------------------------------------------------------
    def _build_edges(self) -> dict[str, set[str]]:
        """``junction -> junctions that send water into it``."""
        up: dict[str, set[str]] = defaultdict(set)
        for key in ("waterway_array", "turbine_array"):
            for arc in self.system.get(key, []) or []:
                if not isinstance(arc, dict):
                    continue
                a, b = arc.get("junction_a"), arc.get("junction_b")
                if a and b:
                    up[str(b)].add(str(a))
        for res in self.reservoirs.values():
            spill = res.get("spill_junction")
            if spill:
                up[str(spill)].add(str(res.get("junction")))
        return up

    def upstream(self, junction: str) -> set[str]:
        """*junction* and every junction that drains into it."""
        seen = {junction}
        queue = deque([junction])
        while queue:
            j = queue.popleft()
            for a in self._upstream_edges.get(j, ()):
                if a not in seen:
                    seen.add(a)
                    queue.append(a)
        return seen

    def reservoir_at(self, junction: str) -> Mapping[str, Any] | None:
        """The reservoir sitting on *junction*, if any."""
        return self._res_by_junction.get(junction)

    def reservoirs_at(self, junctions: Iterable[str]) -> list[Mapping[str, Any]]:
        """Reservoirs sitting on *junctions*."""
        return [
            self._res_by_junction[j] for j in junctions if j in self._res_by_junction
        ]

    def junction_inflow(self, junction: str) -> np.ndarray:
        """Natural net inflow of one junction [m³/s], shape (S, B)."""
        if junction not in self._inflow_cache:
            out = np.zeros((len(self.scenario_uids), self.num_blocks))
            for flow in self.system.get("flow_array", []) or []:
                if not isinstance(flow, dict) or flow.get("junction") != junction:
                    continue
                sign = float(flow.get("direction", 1) or 1)
                ref = flow.get("discharge")
                uid = int(flow.get("uid", 0))
                for s, scen in enumerate(self.scenario_uids):
                    out[s] += sign * self.series("Flow", ref, uid, scenario=scen)
            self._inflow_cache[junction] = out
        return self._inflow_cache[junction]

    def inflow(self, junctions: Iterable[str]) -> np.ndarray:
        """Summed natural inflow of *junctions* [m³/s], shape (S, B)."""
        total = np.zeros((len(self.scenario_uids), self.num_blocks))
        for j in junctions:
            total += self.junction_inflow(j)
        return total

    def res_bound(
        self, res: Mapping[str, Any], name: str, default: float
    ) -> np.ndarray:
        """Per-block ``emin`` / ``emax`` of a reservoir (scenario 1)."""
        scen = self.scenario_uids[0]
        return self.series(
            "Reservoir",
            res.get(name),
            int(res.get("uid", 0)),
            scenario=scen,
            default=default,
        )

    def seepage(self, res: Mapping[str, Any]) -> tuple[float, float]:
        """``(constant, slope)`` of the reservoir's seepage [m³/s, m³/s/hm³].

        Only scalar curves are read (first segment otherwise); a missing
        curve is ``(0, 0)``.
        """
        const = slope = 0.0
        for seep in self.system.get("reservoir_seepage_array", []) or []:
            if not isinstance(seep, dict) or seep.get("reservoir") != res.get("name"):
                continue
            c, s = seep.get("constant"), seep.get("slope")
            segs = seep.get("segments")
            if not isinstance(c, (int, float)) and isinstance(segs, list) and segs:
                c, s = segs[0].get("constant"), segs[0].get("slope")
            const += float(c) if isinstance(c, (int, float)) else 0.0
            slope += float(s) if isinstance(s, (int, float)) else 0.0
        return const, slope


def _fcr(res: Mapping[str, Any]) -> float:
    rate = res.get("flow_conversion_rate")
    return float(rate) if isinstance(rate, (int, float)) and rate > 0 else DEFAULT_FCR


def reach_volume(
    case: ScreenCase,
    reservoir: str,
    *,
    forced_release: np.ndarray | None = None,
) -> np.ndarray:
    """Stage-end volume of the storing path, shape (S, T) [hm³].

    Every upstream natural inflow arrives, and the upstream reservoirs
    also hand over their storage above their ``emin`` whenever this one
    is below ``emax``: the highest volume any operation can hold, stage
    by stage.  Not clipped at ``emin``: a hard floor above this path is
    infeasible too, and the screen must see it.
    """
    res = case.reservoirs[reservoir]
    fcr = _fcr(res)
    emax = case.res_bound(res, "emax", float("inf"))
    eini = float(res.get("eini", 0.0) or 0.0)
    const, slope = case.seepage(res)
    ups = case.upstream(str(res.get("junction")))
    q_in = case.inflow(ups)
    others = [str(r.get("junction")) for r in case.reservoirs_at(ups) if r is not res]
    u_ini, u_min, _u_max, _fcr_u, _names = tank(case, others, {})
    n_s, n_b = q_in.shape
    out = np.zeros((n_s, case.num_stages))
    for s in range(n_s):
        v, u = eini, u_ini
        for b in range(n_b):
            rel = 0.0 if forced_release is None else float(forced_release[s, b])
            seep = max(0.0, const + slope * v)
            v += (q_in[s, b] - rel - seep) * case.durations[b] * fcr
            if v < emax[b] and u > u_min[b]:
                give = min(emax[b] - v, u - u_min[b])
                v += give
                u -= give
            v = max(0.0, min(emax[b], v))
            out[s, case.block_stage_pos[b]] = v
    return out


def screen_volume_floor(
    case: ScreenCase,
    reservoir: str,
    floor: Iterable[float],
    *,
    forced_release: np.ndarray | None = None,
) -> ScreenResult:
    """Deliverable per-stage volume floor of *reservoir* (see module doc)."""
    rule = np.asarray(list(floor), dtype=float)
    reach = reach_volume(case, reservoir, forced_release=forced_release)
    n_t = min(rule.size, reach.shape[1])
    worst_s = np.argmin(reach[:, :n_t], axis=0) if n_t else np.array([], dtype=int)
    best = np.min(reach[:, :n_t], axis=0) if n_t else np.array([])
    deliverable = rule.copy()
    deliverable[:n_t] = np.minimum(rule[:n_t], best)
    worst = {
        t: case.scenario_uids[int(worst_s[t])]
        for t in range(n_t)
        if rule[t] - deliverable[t] > TOL
    }
    return ScreenResult(rule=rule, deliverable=deliverable, worst=worst)


def tank(
    case: ScreenCase, junctions: Iterable[str], extra_floor: Mapping[str, np.ndarray]
) -> tuple[float, np.ndarray, np.ndarray, float, list[str]]:
    """Aggregate reservoirs of *junctions*: eini, emin(b), emax(b), fcr, names."""
    res_list = case.reservoirs_at(junctions)
    eini = 0.0
    emin = np.zeros(case.num_blocks)
    emax = np.zeros(case.num_blocks)
    fcr = DEFAULT_FCR
    names = []
    for res in res_list:
        name = str(res["name"])
        names.append(name)
        eini += float(res.get("eini", 0.0) or 0.0)
        lo = case.res_bound(res, "emin", 0.0)
        if name in extra_floor:
            lo = np.maximum(lo, extra_floor[name])
        emin += lo
        emax += case.res_bound(res, "emax", 0.0)
        fcr = _fcr(res)
    return eini, emin, emax, fcr, names


def screen_flow_floor(
    case: ScreenCase,
    junction: str,
    floor: Iterable[float],
    *,
    tank_floor: Mapping[str, np.ndarray] | None = None,
) -> ScreenResult:
    """Deliverable per-block flow floor at *junction* [m³/s].

    *tank_floor* adds per-block volume floors (``{reservoir: emin_b}``)
    the upstream tank must respect on top of the hard ``emin``.
    """
    rule = np.asarray(list(floor), dtype=float)
    ups = case.upstream(junction)
    q_in = case.inflow(ups)
    eini, emin, emax, fcr, _names = tank(case, ups, tank_floor or {})
    n_s, n_b = q_in.shape
    n_b = min(n_b, rule.size)
    short = np.zeros((n_s, rule.size))
    for s in range(n_s):
        v = eini
        for b in range(n_b):
            need = rule[b] - q_in[s, b]
            dv = case.durations[b] * fcr
            if need <= 0.0:
                v = max(v, min(emax[b], v - need * dv))
                continue
            draw = min(need * dv, max(0.0, v - emin[b]))
            v -= draw
            short[s, b] = need - (draw / dv if dv > 0 else 0.0)
    worst_s = np.argmax(short, axis=0)
    deliverable = np.maximum(0.0, rule - np.max(short, axis=0))
    worst = {
        b: case.scenario_uids[int(worst_s[b])]
        for b in range(rule.size)
        if rule[b] - deliverable[b] > TOL
    }
    return ScreenResult(rule=rule, deliverable=deliverable, worst=worst)


def nearest_reservoir(case: ScreenCase, junction: str) -> str | None:
    """The single reservoir closest upstream of *junction*, if any.

    A reservoir is nearest when no other upstream reservoir lies between
    it and *junction*.  ``None`` when there is none or more than one
    (parallel branches: the release cannot be attributed).
    """
    ups = case.upstream(junction)
    res = case.reservoirs_at(ups)
    if len(res) == 1:
        return str(res[0]["name"])
    nearest = [
        str(r["name"])
        for r in res
        if not any(
            other is not r
            and str(r.get("junction")) in case.upstream(str(other.get("junction")))
            for other in res
        )
    ]
    return nearest[0] if len(nearest) == 1 else None


def own_release(
    case: ScreenCase, reservoir: str, junction: str, floor: np.ndarray
) -> np.ndarray | None:
    """Release *reservoir* must make for a flow floor at *junction*.

    Defined only when *reservoir* is the nearest reservoir upstream of
    *junction* (:func:`nearest_reservoir`): the floor minus the natural
    inflow that joins below the reservoir, per (scenario, block).  The
    reservoirs further up pass their inflow into it in the volume screen.
    ``None`` otherwise.
    """
    if nearest_reservoir(case, junction) != reservoir:
        return None
    ups = case.upstream(junction)
    res = case.reservoirs[reservoir]
    above = case.upstream(str(res.get("junction")))
    side = case.inflow(ups - above)
    n_b = min(side.shape[1], floor.size)
    out = np.zeros_like(side)
    out[:, :n_b] = np.maximum(0.0, floor[None, :n_b] - side[:, :n_b])
    return out
