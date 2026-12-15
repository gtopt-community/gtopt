# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Sensitivity (participation-factor) locational marginal emissions.

Method (a) of the internal literature review on marginal units
(Ruiz & Rudkevich; Lindberg, Lesieutre & Roald; PJM's marginal
emission rates): with the marginal units ``M`` (strictly between their
bounds, rc ≈ 0) and the binding lines ``K`` of one DC-OPF cell, +1 MWh
at bus ``i`` is served by ``Δg = α_i``, the solution of

.. code-block:: text

    Σ_m α_im                = 1           (energy balance)
    Σ_m PTDF[k, b(m)] α_im  = PTDF[k, i]  (k ∈ K: binding flows stay put)

and ``LME_i = Σ_m α_im e*_m``.  The weights sum to 1 but may be
negative or exceed 1, so a KVL-driven negative LMP can carry a large
positive, small, or negative LME.  Nothing is clipped.

DC links (lines without reactance: a flow variable, no KVL row in
gtopt) are controllable injection pairs (−f at ``bus_a``, +f at
``bus_b``).  The PTDF covers the KVL lines only, so a component joined
by DC links holds several AC islands; the energy balance is written
per AC island and each *free* DC link adds an unknown ``β_d`` (its
flow response) to the system:

.. code-block:: text

    Σ_{m ∈ I} α_im + Σ_d s_dI β_id = [i ∈ I]                (each AC island I)
    Σ_m PTDF[k, b(m)] α_im
      + Σ_d (PTDF[k, b_d] − PTDF[k, a_d]) β_id = PTDF[k, i]  (k ∈ K ∩ AC)

with ``s_dI = +1`` when ``b_d ∈ I`` and ``−1`` when ``a_d ∈ I``.  A free
DC link passes the price across; a binding one (``|flow_cost| > eps``
or at its limit) is fixed (no ``β``) and splits the price.  DC links
emit nothing and carry no cost in the price check, so a DC link with a
transfer cost or losses shows up as a ``price_mismatch`` fallback.

The network is the whole *physical* connected component (binding
lines are kept as constraints, not cut).  ``e*_m`` is the unit's own
emission rate, except for storage marginals (battery / reservoir
hydro), whose rate is the walk-up consequential rate supplied by the
caller.

Validation: ``Σ_m α_im c*_m`` must reproduce the bus dual, where
``c*_m`` is the LP marginal cost of unit ``m`` (its bus dual while
rc ≈ 0).  This holds only when the cell's bus duals follow the PTDF
structure with exactly the binding set ``K`` (no losses, no other
coupling rows), so it doubles as a model check.  Any failure — no
PTDF, no marginal unit, an inconsistent or ill-conditioned system, a
non-unique LME, a price mismatch — is reported as a fallback with a
reason; the caller then keeps the zone (walk-up) attribution.

Cost: the PTDF is built once per topology (``_zones.build_ptdf``) and
the least-squares solve is cached per (component, binding set,
marginal set), for every bus of the component at once.
"""

from __future__ import annotations

import logging
import math
from collections.abc import Callable, Iterable, Mapping
from dataclasses import dataclass, field
from typing import Optional

import numpy as np

from gtopt_canonical_feed import Generator, Topology
from gtopt_marginal_units._zones import build_ptdf, dc_link_uids, partition_zones
from gtopt_marginal_units.constants import STORAGE_KINDS, Tolerances
from gtopt_marginal_units.errors import InputValidationError

_LOG = logging.getLogger(__name__)

# ---------------------------------------------------------------------------
# Option values.
# ---------------------------------------------------------------------------

#: ``--lme-method``: how the LME of a (non-negative-LMP) cell is built.
LME_METHODS = ("zone", "sensitivity")
LME_METHOD_DEFAULT = "zone"

# ``lme_status`` values on the emission recipe rows.
LME_STATUS_EXACT = "exact"  # unique α (square or full column rank)
LME_STATUS_DEGENERATE_UNIQUE = "degenerate_unique"  # α not unique, LME is
LME_STATUS_FALLBACK = "fallback"  # walk-up kept, see lme_fallback_reason
LME_OK_STATUSES = frozenset({LME_STATUS_EXACT, LME_STATUS_DEGENERATE_UNIQUE})

# ``lme_fallback_reason`` values.
REASON_NO_PTDF = "no_ptdf"
REASON_NO_PRICE = "no_bus_price"
REASON_NO_MARGINAL = "no_marginal_units"
REASON_INFEASIBLE = "inconsistent_system"
REASON_ILL_CONDITIONED = "ill_conditioned"
REASON_DEGENERATE = "degenerate"
REASON_PRICE_MISMATCH = "price_mismatch"

# Relative residual of ``S α = r`` above which the system is declared
# inconsistent (too few marginal units for the binding set).
_RESIDUAL_TOL = 1.0e-7
# Condition number of ``S`` (on its numerical rank) above which the
# solve is not trusted.
_COND_MAX = 1.0e10
# Relative tolerance for "the LME does not depend on the null-space
# component of α" (degenerate but unique LME).
_NULL_TOL = 1.0e-9
# Entries of a DC link column below this are structural zeros.
_DC_COL_EPS = 1.0e-12


@dataclass(frozen=True, slots=True)
class LmeResult:
    """Sensitivity LME of one bus in one cell."""

    status: str
    lme: float = math.nan
    marginal_uids: tuple[int, ...] = ()
    weights: tuple[float, ...] = ()
    rates: tuple[float, ...] = ()
    costs: tuple[float, ...] = ()
    fallback_reason: str = ""
    price: float = math.nan  # Σ α c*, the reproduced bus price

    @property
    def ok(self) -> bool:
        return self.status in LME_OK_STATUSES


@dataclass(frozen=True, slots=True)
class _Solve:
    """Cached least-squares solve for one (component, K, M) key."""

    alpha: np.ndarray  # (|M| + n_dc, n_comp_buses); unit rows first
    residual: np.ndarray  # (n_comp_buses,) relative residual per bus
    null_basis: np.ndarray  # (|M| + n_dc, |M| + n_dc − rank)
    cond: float
    n_dc: int = 0  # free DC link flow unknowns (trailing rows of alpha)


@dataclass(frozen=True, slots=True)
class LmeCellInputs:
    """Per-cell inputs of the sensitivity LME beyond the recipe basics.

    ``method`` is ``--lme-method``; the maps are the signed
    ``Line/flow_cost`` (binding set), the generator reduced costs
    (``None`` when the stream is absent) and the primal line flows.
    """

    method: str = LME_METHOD_DEFAULT
    line_rc_by_uid: Mapping[int, float] = field(default_factory=dict)
    gen_rc_by_uid: Optional[Mapping[int, float]] = None
    line_flow_by_uid: Mapping[int, float] = field(default_factory=dict)


_ENGINE_LAST: tuple[Topology, "SensitivityLme"] | None = None


@dataclass(slots=True)
class SensitivityLme:
    """PTDF model of one topology plus a solve cache.

    Build with :meth:`for_topology` (cached per topology object).
    """

    topology: Topology
    ptdf: Optional[np.ndarray]
    line_row: dict[int, int]
    bus_col: dict[int, int]
    comp_of_bus: dict[int, int]
    comp_buses: dict[int, list[int]]
    gens_by_comp: dict[int, list[Generator]]
    comp_of_line: dict[int, int] = field(default_factory=dict)
    # AC (KVL) island of every bus; DC links join islands into ``comp``.
    island_of_bus: dict[int, int] = field(default_factory=dict)
    # DC link uid -> (bus_a, bus_b), per component.
    dc_links_by_comp: dict[int, dict[int, tuple[int, int]]] = field(
        default_factory=dict
    )
    # line uid -> (tmax_ab, tmax_ba), for the primal saturation test.
    line_limits: dict[int, tuple[float, float]] = field(default_factory=dict)
    error: str = ""
    _cache: dict[tuple, _Solve] = field(default_factory=dict)
    max_cache: int = 4096

    @classmethod
    def for_topology(cls, topology: Topology) -> "SensitivityLme":
        global _ENGINE_LAST  # noqa: PLW0603
        last = _ENGINE_LAST
        if last is not None and last[0] is topology:
            return last[1]
        engine = cls._build(topology)
        if engine.error:
            # Without a PTDF every bus of every cell falls back to the
            # walk-up (lme_fallback_reason == no_ptdf): say so once.
            _LOG.warning(
                "sensitivity LME: no PTDF (%s) — every bus falls back to "
                "the zone / walk-up attribution (lme_fallback_reason "
                "'no_ptdf').",
                engine.error,
            )
        _ENGINE_LAST = (topology, engine)
        return engine

    @classmethod
    def _build(cls, topology: Topology) -> "SensitivityLme":
        comp_of_bus = partition_zones(topology)
        comp_buses: dict[int, list[int]] = {}
        for bus_uid, comp in sorted(comp_of_bus.items()):
            comp_buses.setdefault(comp, []).append(bus_uid)
        gens_by_comp: dict[int, list[Generator]] = {}
        for g in topology.generators:
            g_comp = comp_of_bus.get(int(g.bus_uid))
            if g_comp is not None:
                gens_by_comp.setdefault(g_comp, []).append(g)
        comp_of_line: dict[int, int] = {}
        line_limits: dict[int, tuple[float, float]] = {}
        for ln in topology.lines:
            l_comp = comp_of_bus.get(int(ln.bus_a_uid))
            if l_comp is not None and ln.active:
                comp_of_line.setdefault(int(ln.uid), l_comp)
                line_limits.setdefault(
                    int(ln.uid), (float(ln.tmax_ab), float(ln.tmax_ba))
                )
        dc_uids = dc_link_uids(topology)
        island_of_bus = partition_zones(topology, inactive_line_uids=dc_uids)
        dc_links_by_comp: dict[int, dict[int, tuple[int, int]]] = {}
        for ln in topology.lines:
            if ln.uid is None or int(ln.uid) not in dc_uids:
                continue
            a, b = int(ln.bus_a_uid), int(ln.bus_b_uid)
            l_comp = comp_of_bus.get(a)
            if l_comp is None or b not in island_of_bus:
                continue
            dc_links_by_comp.setdefault(l_comp, {}).setdefault(int(ln.uid), (a, b))
        try:
            ptdf, line_uids, bus_uids = build_ptdf(topology, skip_dc_links=True)
        except InputValidationError as exc:
            return cls(
                topology=topology,
                ptdf=None,
                line_row={},
                bus_col={},
                comp_of_bus=comp_of_bus,
                comp_buses=comp_buses,
                gens_by_comp=gens_by_comp,
                comp_of_line=comp_of_line,
                line_limits=line_limits,
                island_of_bus=island_of_bus,
                dc_links_by_comp=dc_links_by_comp,
                error=str(exc),
            )
        line_row: dict[int, int] = {}
        for row, uid in enumerate(line_uids):
            line_row.setdefault(int(uid), row)
        return cls(
            topology=topology,
            ptdf=ptdf,
            line_row=line_row,
            bus_col={int(u): j for j, u in enumerate(bus_uids)},
            comp_of_bus=comp_of_bus,
            comp_buses=comp_buses,
            gens_by_comp=gens_by_comp,
            comp_of_line=comp_of_line,
            line_limits=line_limits,
            island_of_bus=island_of_bus,
            dc_links_by_comp=dc_links_by_comp,
        )

    # ------------------------------------------------------------------
    # Per-cell entry point.
    # ------------------------------------------------------------------

    def compute(
        self,
        *,
        buses: Iterable[int],
        lmp_by_bus: Mapping[int, float],
        dispatch_by_uid: Mapping[int, float],
        line_rc_by_uid: Mapping[int, float],
        gen_rc_by_uid: Optional[Mapping[int, float]] = None,
        gen_srmc_by_uid: Optional[Mapping[int, float]] = None,
        line_flow_by_uid: Optional[Mapping[int, float]] = None,
        rationing_cost_by_bus: Optional[Mapping[int, float]] = None,
        storage_rate: Optional[Callable[[list[Generator], set[int]], float]] = None,
        rate_by_uid: Optional[Mapping[int, float]] = None,
        tol: Tolerances = Tolerances.default(),
    ) -> dict[int, LmeResult]:
        """Sensitivity LME for every bus in ``buses`` (one cell).

        * ``line_rc_by_uid``: signed ``Line/flow_cost``; ``|rc| >
          eps_rc`` defines the binding set ``K``.
        * ``line_flow_by_uid``: optional primal flows.  Lines at their
          limit without a reported dual are added to ``K`` on a retry
          for the buses whose first solve fails or is not unique (some
          outputs report the rc of one flow direction only).
        * ``rationing_cost_by_bus``: per-bus demand-fail cost; a bus
          whose dual equals it carries a rationing marginal (uid
          ``-bus_uid``, rate 0).
        * ``storage_rate(component_gens, marginal_uids)`` returns ``e*``
          of a storage marginal (the walk-up consequential rate); 0
          when not given.
        * ``rate_by_uid``: per-unit ``e*`` overrides for this cell, e.g.
          the consequential rate of an LNG tank-fed plant
          (:func:`gtopt_marginal_units.lng.tank_fed_rates`); they win
          over the unit's own rate and over ``storage_rate``.
        """
        out: dict[int, LmeResult] = {}
        by_comp: dict[int, list[int]] = {}
        for b in buses:
            comp = self.comp_of_bus.get(int(b))
            if comp is None or self.ptdf is None or int(b) not in self.bus_col:
                out[int(b)] = _fallback(REASON_NO_PTDF)
                continue
            by_comp.setdefault(comp, []).append(int(b))
        cell = _CellInputs(
            lmp_by_bus=lmp_by_bus,
            dispatch_by_uid=dispatch_by_uid,
            line_rc_by_uid=line_rc_by_uid,
            gen_rc_by_uid=gen_rc_by_uid,
            gen_srmc_by_uid=gen_srmc_by_uid,
            line_flow_by_uid=line_flow_by_uid or {},
            rationing_cost_by_bus=rationing_cost_by_bus or {},
            storage_rate=storage_rate or _zero_rate,
            rate_by_uid=rate_by_uid or {},
            tol=tol,
        )
        for comp, targets in by_comp.items():
            out.update(self._compute_component(comp, targets, cell))
        return out

    def _binding_lines(self, comp: int, cell: "_CellInputs") -> tuple[set, set]:
        """(dual-binding, primal-saturated) line uids of one component."""
        eps_rc = max(cell.tol.tol_price, cell.tol.tol_rc_floor)
        k_dual = {
            int(uid)
            for uid, rc in cell.line_rc_by_uid.items()
            if abs(float(rc)) > eps_rc and self.comp_of_line.get(int(uid)) == comp
        }
        eps_sat = max(cell.tol.tol_flow, cell.tol.tol_sat_floor)
        k_primal = set()
        for uid, flow in cell.line_flow_by_uid.items():
            uid = int(uid)
            limit = self.line_limits.get(uid)
            if limit is None or self.comp_of_line.get(uid) != comp:
                continue
            cap = limit[0] if float(flow) >= 0.0 else limit[1]
            if cap > 0.0 and abs(float(flow)) >= (1.0 - eps_sat) * cap:
                k_primal.add(uid)
        return k_dual, k_primal

    def _compute_component(
        self, comp: int, targets: list[int], cell: "_CellInputs"
    ) -> dict[int, LmeResult]:
        k_dual, k_primal = self._binding_lines(comp, cell)
        gens = self.gens_by_comp.get(comp, [])
        marginal = select_marginal_set(
            gens,
            dispatch_by_uid=cell.dispatch_by_uid,
            lmp_by_bus=cell.lmp_by_bus,
            gen_rc_by_uid=cell.gen_rc_by_uid,
            gen_srmc_by_uid=cell.gen_srmc_by_uid,
            tol=cell.tol,
        )
        m_set = {int(g.uid) for g in marginal}
        units: list[tuple[int, int]] = []
        rates: list[float] = []
        for g in marginal:
            units.append((int(g.uid), int(g.bus_uid)))
            if int(g.uid) in cell.rate_by_uid:
                rates.append(float(cell.rate_by_uid[int(g.uid)]))
            elif g.kind in _STORAGE_KIND_VALUES:
                rates.append(float(cell.storage_rate(gens, m_set)))
            else:
                rates.append(float(g.emission_rate or 0.0))
        # Rationing marginals: the unserved-load column of a bus whose
        # dual sits at its demand-fail cost.
        for b in self.comp_buses[comp]:
            dfc = cell.rationing_cost_by_bus.get(b)
            lmp = cell.lmp_by_bus.get(b)
            if dfc is None or lmp is None or float(dfc) <= 0.0:
                continue
            band = max(cell.tol.tol_price, cell.tol.tol_price * float(dfc))
            if abs(float(lmp) - float(dfc)) <= band:
                units.append((-b, b))
                rates.append(0.0)
        if not units:
            return {b: _fallback(REASON_NO_MARGINAL) for b in targets}
        costs = tuple(float(cell.lmp_by_bus.get(bus, math.nan)) for _uid, bus in units)
        out = self._attribute(
            comp, tuple(sorted(k_dual)), units, rates, costs, targets, cell
        )
        extra = k_primal - k_dual
        retry = [b for b in targets if out[b].fallback_reason in _RETRY_REASONS]
        if extra and retry:
            k_all = tuple(sorted(k_dual | extra))
            again = self._attribute(comp, k_all, units, rates, costs, retry, cell)
            out.update({b: r for b, r in again.items() if r.ok})
        return out

    def _attribute(
        self,
        comp: int,
        binding: tuple[int, ...],
        units: list[tuple[int, int]],
        rates_list: list[float],
        costs: tuple[float, ...],
        targets: list[int],
        cell: "_CellInputs",
    ) -> dict[int, LmeResult]:
        comp_bus_list = self.comp_buses[comp]
        solve = self._solve(comp, binding, units, comp_bus_list)
        rates = np.array(rates_list, dtype=float)
        cost_vec = np.array(costs, dtype=float)
        col_of = {b: j for j, b in enumerate(comp_bus_list)}
        degenerate = solve.null_basis.shape[1] > 0
        lme_null_free = True
        if degenerate:
            scale = max(1.0, float(np.max(np.abs(rates))))
            # Free DC link flows (the trailing unknowns) emit nothing.
            rates_ext = np.concatenate([rates, np.zeros(solve.n_dc)])
            lme_null_free = bool(
                np.all(np.abs(rates_ext @ solve.null_basis) <= _NULL_TOL * scale)
            )
        status = LME_STATUS_DEGENERATE_UNIQUE if degenerate else LME_STATUS_EXACT
        m_uids = tuple(uid for uid, _bus in units)

        out: dict[int, LmeResult] = {}
        for b in targets:
            lmp = cell.lmp_by_bus.get(b)
            if lmp is None or not math.isfinite(float(lmp)):
                out[b] = _fallback(REASON_NO_PRICE)
                continue
            j = col_of[b]
            alpha = solve.alpha[: len(units), j]
            if solve.residual[j] > _RESIDUAL_TOL:
                out[b] = _fallback(REASON_INFEASIBLE)
                continue
            if solve.cond > _COND_MAX:
                out[b] = _fallback(REASON_ILL_CONDITIONED)
                continue
            if not lme_null_free:
                out[b] = _fallback(REASON_DEGENERATE)
                continue
            price = float(cost_vec @ alpha)
            lmp_f = float(lmp)
            scaled_tol = max(cell.tol.tol_price, cell.tol.tol_price * abs(lmp_f))
            if not math.isfinite(price) or abs(price - lmp_f) > scaled_tol:
                out[b] = LmeResult(
                    status=LME_STATUS_FALLBACK,
                    fallback_reason=REASON_PRICE_MISMATCH,
                    price=price,
                )
                continue
            out[b] = LmeResult(
                status=status,
                lme=float(rates @ alpha),
                marginal_uids=m_uids,
                weights=tuple(float(a) for a in alpha),
                rates=tuple(float(r) for r in rates),
                costs=costs,
                price=price,
            )
        return out

    def _solve(
        self,
        comp: int,
        binding: tuple[int, ...],
        units: list[tuple[int, int]],
        comp_bus_list: list[int],
    ) -> _Solve:
        key = (comp, binding, tuple(units))
        hit = self._cache.get(key)
        if hit is not None:
            return hit
        assert self.ptdf is not None  # noqa: S101 - checked by compute()
        s_mat, r_mat, n_dc = self._system(comp, binding, units, comp_bus_list)
        alpha, _res, rank, sv = np.linalg.lstsq(s_mat, r_mat, rcond=None)
        resid = np.linalg.norm(s_mat @ alpha - r_mat, axis=0) / np.maximum(
            1.0, np.linalg.norm(r_mat, axis=0)
        )
        rank = int(rank)
        # Every unit column has a 1 in its island row, so rank ≥ 1.
        cond = float(sv[0] / sv[rank - 1])
        # Null space of S (non-unique α): right singular vectors past
        # the numerical rank.
        _u, _s, vt = np.linalg.svd(s_mat)
        null_basis = vt[rank:, :].T
        solve = _Solve(
            alpha=alpha, residual=resid, null_basis=null_basis, cond=cond, n_dc=n_dc
        )
        if len(self._cache) >= self.max_cache:
            self._cache.clear()
        self._cache[key] = solve
        return solve

    def _system(
        self,
        comp: int,
        binding: tuple[int, ...],
        units: list[tuple[int, int]],
        comp_bus_list: list[int],
    ) -> tuple[np.ndarray, np.ndarray, int]:
        """``(S, R, n_dc)`` of ``S [α; β] = R`` for one component.

        Rows: one energy balance per AC island, then one per binding
        KVL line.  Columns of ``S``: the marginal units, then the free
        DC links; columns of ``R``: the component buses.
        """
        assert self.ptdf is not None  # noqa: S101 - checked by compute()
        dc_links = self.dc_links_by_comp.get(comp, {})
        bound = set(binding)
        free_dc = [ends for uid, ends in sorted(dc_links.items()) if uid not in bound]
        rows = [self.line_row[k] for k in binding if k not in dc_links]
        islands = sorted({self.island_of_bus[b] for b in comp_bus_list})
        isl_row = {isl: r for r, isl in enumerate(islands)}
        n_isl = len(islands)
        ptdf_k = self.ptdf[rows, :]

        def column(bus: int) -> np.ndarray:
            """Unit injection at ``bus``: island indicator + PTDF rows."""
            col = np.zeros(n_isl + len(rows), dtype=float)
            col[isl_row[self.island_of_bus[bus]]] = 1.0
            col[n_isl:] = ptdf_k[:, self.bus_col[bus]]
            return col

        cols = [column(bus) for _uid, bus in units]
        # DC link a → b at flow f: −f at a, +f at b.  A link inside one
        # AC island that no binding row sees has a zero column (its flow
        # changes nothing the system constrains): leave it out rather
        # than report a spurious null space.
        dc_cols = [column(b) - column(a) for a, b in free_dc]
        dc_cols = [c for c in dc_cols if np.any(np.abs(c) > _DC_COL_EPS)]
        s_mat = np.column_stack(cols + dc_cols)
        r_mat = np.column_stack([column(b) for b in comp_bus_list])
        return s_mat, r_mat, len(dc_cols)


@dataclass(frozen=True, slots=True)
class _CellInputs:
    """Per-cell data handed to the component solves."""

    lmp_by_bus: Mapping[int, float]
    dispatch_by_uid: Mapping[int, float]
    line_rc_by_uid: Mapping[int, float]
    gen_rc_by_uid: Optional[Mapping[int, float]]
    gen_srmc_by_uid: Optional[Mapping[int, float]]
    line_flow_by_uid: Mapping[int, float]
    rationing_cost_by_bus: Mapping[int, float]
    storage_rate: Callable[[list[Generator], set[int]], float]
    rate_by_uid: Mapping[int, float]
    tol: Tolerances


def _zero_rate(_gens: list[Generator], _marginal: set[int]) -> float:
    return 0.0


# Fallbacks that a missing binding line can explain (retry with the
# primal-saturated lines added to K).
_RETRY_REASONS = frozenset(
    {REASON_INFEASIBLE, REASON_PRICE_MISMATCH, REASON_DEGENERATE}
)
_STORAGE_KIND_VALUES = frozenset(k.value for k in STORAGE_KINDS)


def _fallback(reason: str) -> LmeResult:
    return LmeResult(status=LME_STATUS_FALLBACK, fallback_reason=reason)


def select_marginal_set(
    gens: Iterable[Generator],
    *,
    dispatch_by_uid: Mapping[int, float],
    lmp_by_bus: Mapping[int, float],
    gen_rc_by_uid: Optional[Mapping[int, float]] = None,
    gen_srmc_by_uid: Optional[Mapping[int, float]] = None,
    tol: Tolerances = Tolerances.default(),
) -> list[Generator]:
    """Marginal units ``M`` of one cell (sorted by uid).

    A unit is marginal when it is strictly between its bounds
    (``pmin + eps < dispatch < pmax − eps``) and its column is basic:

    * ``|rc| ≤ eps_rc`` when the reduced-cost stream is present (gtopt
      drops all-zero rows, so a missing entry reads as 0);
    * for non-storage units, also ``|MC − bus LMP| ≤ band`` with MC =
      ``Generator/srmc_sol`` (else the declared MC).  This drops units
      held by a row rather than a column bound (a profile unit at its
      per-block profile cap has rc = 0 but MC ≠ LMP).  Storage units
      price on their stored-energy value, so they rely on rc alone.
    """
    eps = max(tol.eps, tol.tol_headroom_mw)
    eps_rc = max(tol.tol_price, tol.tol_rc_floor)
    out: list[Generator] = []
    for g in gens:
        d = float(dispatch_by_uid.get(int(g.uid), 0.0))
        if not float(g.pmin) + eps < d < float(g.pmax) - eps:
            continue
        if gen_rc_by_uid is not None:
            rc = gen_rc_by_uid.get(int(g.uid), 0.0)
            if abs(float(rc)) > eps_rc:
                continue
        if g.kind not in _STORAGE_KIND_VALUES:
            lmp = lmp_by_bus.get(int(g.bus_uid))
            mc = (gen_srmc_by_uid or {}).get(int(g.uid), g.declared_MC)
            if lmp is not None and mc is not None:
                band = max(tol.tol_price, tol.tol_price * abs(float(lmp)))
                if abs(float(mc) - float(lmp)) > band:
                    continue
            elif gen_rc_by_uid is None:
                # Neither rc nor an MC / price pair: cannot tell a basic
                # column from a row-held one.
                continue
        out.append(g)
    out.sort(key=lambda g: int(g.uid))
    return out


__all__ = [
    "LME_METHODS",
    "LME_METHOD_DEFAULT",
    "LME_OK_STATUSES",
    "LME_STATUS_DEGENERATE_UNIQUE",
    "LME_STATUS_EXACT",
    "LME_STATUS_FALLBACK",
    "LmeCellInputs",
    "LmeResult",
    "REASON_DEGENERATE",
    "REASON_ILL_CONDITIONED",
    "REASON_INFEASIBLE",
    "REASON_NO_MARGINAL",
    "REASON_NO_PRICE",
    "REASON_NO_PTDF",
    "REASON_PRICE_MISMATCH",
    "SensitivityLme",
    "select_marginal_set",
]
