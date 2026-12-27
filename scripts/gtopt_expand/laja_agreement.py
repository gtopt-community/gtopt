# -*- coding: utf-8 -*-

"""Laja irrigation agreement → gtopt entities.

Reads a canonical ``laja.json`` agreement description (the Stage-1 product
of ``plp2gtopt`` or hand-authored) and produces:

* ``FlowRight`` entries (irrigation, electric, mixed, anticipated, district
  withdrawals).
* ``VolumeRight`` entries (rights buckets + economy trackers).
* ``UserConstraint`` entries (flow partition balance).
* A companion ``laja.pampl`` file containing the named sets and parameters.

This is the canonical Stage-2 transform in the irrigation pipeline (see
``project_irrigation_pipeline.md``).  Stage 1 (``plp2gtopt``) converts
``plplajam.dat`` to ``laja.json``; Stage 3 (``gtopt``) consumes the
entities the same way it consumes any other JSON/PAMPL input.

``laja.json`` schema
--------------------

A flat dict mirroring the field set produced by ``LajaParser`` (see
``scripts/plp2gtopt/laja_parser.py``).  Required keys:

* ``central_laja`` (str), ``vol_max`` (float), ``vol_muerto`` (float).
* ``zone_widths`` (list[float]) — width of each volume zone.
* ``irr_base`` / ``elec_base`` / ``mixed_base`` (float) and matching
  ``*_factors`` (list[float]) — one factor per zone.
* ``max_irr`` / ``max_elec`` / ``max_mixed`` / ``max_anticipated`` (float).
* ``qmax_*`` flow caps (m³/s) for each rights category.
* ``cost_irr_ns`` (retiro deficit penalty base) plus the four usage
  costs ``cost_irr_uso`` / ``cost_elec_uso`` / ``cost_mixed_uso`` /
  ``cost_antic_uso`` (float, positive PLP objective coefficients on
  the rights flows; ``cost_mixed`` is accepted as a legacy alias for
  ``cost_mixed_uso``).
* ``monthly_cost_*`` and ``monthly_usage_*`` arrays (12 floats, hydro
  year Apr-Mar) for each category.
* ``ini_*`` initial bucket levels for each category and economy tracker.
* ``districts`` (list[dict]) with ``name``, ``injection``, ``cost_factor``,
  and ``pct_*`` shares.
* ``demand_*`` and ``seasonal_*`` arrays for the four irrigation classes.

Stages can be supplied via a ``stage_parser``-shaped object whose
``get_all()`` returns dicts containing ``number`` and ``month``; if no
stage_parser is given the schedules stay in raw hydro-year form.
"""

from __future__ import annotations

import logging
from typing import Any

from gtopt_expand._base import (
    HYDRO_TO_CALENDAR,
    MONTH_NAMES,
    PLP_UNBOUNDED_FLOW,
    _RightsAgreementBase,
    hydro_month_name,
)
from gtopt_expand.available_requirement import (
    LAJA_ORDER,
    LAJA_TABLE,
    carrier,
    laja_table,
)
from gtopt_expand.operation_table_lp import (
    apply_laja_tables,
    laja_tables_ready,
    table_entity,
)

_logger = logging.getLogger(__name__)


# Back-compat aliases — the canonical definitions live in ``_base``
# (shared with the Maule agreement).
_HYDRO_TO_CALENDAR = HYDRO_TO_CALENDAR
_MONTH_NAMES = MONTH_NAMES
_hydro_month_name = hydro_month_name


def _zones_to_bound_rule_segments(
    base: float,
    factors: list[float],
    widths: list[float],
    vol_muerto: float = 0.0,
    transfer_base: float = 0.0,
    transfer_factors: list[float] | None = None,
) -> list[dict[str, float]]:
    """Convert PLP volume zone factors to bound_rule segments.

    PLP formula: Rights = base + Sum_i(factor_i * min(Vi, width_i))
    where Vi is the volume within zone i.

    This is piecewise-linear in total volume V:
      Zone 0: V in [vol_muerto, vol_muerto + width[0])
        rights(V) = base + factor[0] * (V - vol_muerto)
      Zone 1: V in [vol_muerto + width[0], vol_muerto + width[0] + width[1])
        rights(V) = base + factor[0]*width[0] + factor[1]*(V - vol_muerto - width[0])
      etc.

    Each bound_rule segment stores {volume, slope, constant} where
    rights(V) = constant + slope * V for V >= volume.

    Mixed-rights transfer (irrigation only): PLP adds the UNUSED
    share of the mixed base to the irrigation provision in each zone
    -- ``DerRiego += DerMixtoBase * (1 - FactDerMixtoColchon(zone))``
    (genpdlajam.f:647-649).  Passing ``transfer_base`` /
    ``transfer_factors`` applies that per-zone constant, which makes
    the emitted rights match the 2017 Acuerdo's Tabla 1 exactly
    (e.g. V=1500 -> 668 + 0.40*(V-1370) = 720, not 690).  The
    transfer makes the function DISCONTINUOUS at the zone breakpoints
    -- a real feature of the agreement (570 -> 600 at 1200 hm3).

    Args:
        base: Base rights level (rights at vol_muerto)
        factors: Incremental factor per volume zone
        widths: Width of each volume zone [hm3]
        vol_muerto: Dead volume below which no extraction
        transfer_base: Mixed-rights base transferred per zone [hm3]
        transfer_factors: Mixed retention factor per zone (the zone
            keeps ``transfer_base * factor`` as mixed rights and
            transfers the complement to irrigation)

    Returns:
        List of bound_rule segments sorted by volume q_knee
    """
    segments: list[dict[str, float]] = []
    cumulative_vol = vol_muerto
    cumulative_rights = base

    for i, (factor, width) in enumerate(zip(factors, widths)):
        # At volume = cumulative_vol, rights = cumulative_rights
        # and slope = factor
        # So: rights(V) = cumulative_rights + factor * (V - cumulative_vol)
        #                = (cumulative_rights - factor * cumulative_vol) + factor * V
        constant = cumulative_rights - factor * cumulative_vol
        if transfer_factors is not None:
            constant += transfer_base * (1.0 - transfer_factors[i])
        segments.append(
            {
                "volume": cumulative_vol,
                "slope": factor,
                "constant": constant,
            }
        )
        # Advance to next zone boundary
        cumulative_rights += factor * width
        cumulative_vol += width

    # If no zones, just emit a flat segment
    if not segments:
        segments.append({"volume": vol_muerto, "slope": 0, "constant": base})

    return segments


def _qdefm_value(
    qp: float,
    qn: float,
    qe: float,
    qs: float,
    q_hoya: float,
    qfilt: float,
) -> float:
    """Net Lago requirement for one stage (PLP GetQsLajaM).

    ``max(min(QP − QHoya − QFilt, 0) + QN + QS + QE, 0)`` under the
    static-filtration approximation (QFiltLaja = QFiltHist, so
    QDefAbanico = 0 and the min() reduces to min(QDefTucapel, 0)).
    Pure — unit-testable without an agreement instance.
    """
    return max(min(qp - q_hoya - qfilt, 0.0) + qn + qs + qe, 0.0)


def _qdefm_base(
    qp: float,
    qn: float,
    qe: float,
    qs: float,
    q_hoya: float,
    qfilt_hist: float,
) -> float:
    """Filtration-free part of the net Lago requirement (PLP GetQsLajaM).

    PLP's ``QTLajaMin = min(QP − QHoya − QFilt, QFiltHist − QFilt)``
    factors as ``min(QP − QHoya, QFiltHist) − QFilt``, so

        qdefm(V) = max(C − QFilt(V), 0),
        C = min(QP − QHoya, QFiltHist) + QN + QS + QE.

    Returns ``max(C, 0)``: the ``laja_qdefm`` carrier value.  The
    volume-dependent ``QFilt(V)`` (filtration at the stage-initial
    volume) is applied by the ``laja_qfilt`` carrier's bound_rule,
    clamped to this same value so ``qdefm − qfilt >= 0``.  Pure —
    unit-testable without an agreement instance.
    """
    return max(min(qp - q_hoya, qfilt_hist) + qn + qs + qe, 0.0)


def _netted_primary(gross: float, q_hoya: float, qfilt: float) -> float:
    """Netted primary delivery (PLP GetQsLajaM's QPRiego re-set).

    ``min(gross, QHoya + QFilt)`` under the static-filtration
    approximation: Lago releases only cover the tributary/filtration
    deficit.  Pure — unit-testable.
    """
    return min(gross, q_hoya + qfilt)


def _zones_to_step_segments(
    base: float,
    factors: list[float],
    widths: list[float],
    vol_muerto: float = 0.0,
) -> list[dict[str, float]]:
    """Convert PLP per-zone SELECTOR factors to step-function segments.

    PLP treats the mixed-rights factors as a selector, not cumulative
    slopes: ``DerMixto = DerMixtoBase * FactDerMixtoColchon(active
    zone)`` (genpdlajam.f:647-648).  With the CEN data ``[1, 0, 0, 0]``
    the mixed right is 30 hm3 in the lower cushion and 0 above it (the
    base transfers to irrigation — see
    ``_zones_to_bound_rule_segments``).

    Returns one zero-slope segment per zone with
    ``constant = base * factor``.
    """
    segments: list[dict[str, float]] = []
    cumulative_vol = vol_muerto
    for factor, width in zip(factors, widths):
        segments.append(
            {
                "volume": cumulative_vol,
                "slope": 0.0,
                "constant": base * factor,
            }
        )
        cumulative_vol += width
    if not segments:
        segments.append({"volume": vol_muerto, "slope": 0.0, "constant": base})
    return segments


#: hm³ per (m³/s · h).
_HM3_PER_M3S_H = 0.0036
#: Hours of a period without stage metadata (one hydro month).
_MONTH_HOURS = 730.0
#: Priority of the lake-charged district categories under the hard-first
#: screen (2017 Acuerdo: the first irrigators' emergency volume comes
#: first, then the second irrigators, then Saltos del Laja).  The primary
#: (1o_reg) category is netted by the tributary inflows and filtration
#: (PLP GetQsLajaM) and never charges the lake in the qdefm accounting.
_SCREEN_PRIORITY = ("emergencia", "2o_reg", "saltos")


def _riego_right_floor(cfg: dict[str, Any]) -> float:
    """Riego-side seasonal right at the LOWEST lake state [hm³].

    The irrigation right (with the mixed-base transfer) plus the mixed
    right, both evaluated at the dead volume (bottom of the lower
    cushion): 570 + 30 = 600 hm³ with the CEN data, the 2017 Acuerdo's
    "<= 600 hm³ per season" of the lower cushion.  The anticipado is a
    loan on the next season and is not counted.  The rights only grow
    with the lake volume, so a requirement under this floor is
    deliverable in every lake state.
    """
    vol_muerto = float(cfg["vol_muerto"])
    irr = _zones_to_bound_rule_segments(
        cfg["irr_base"],
        cfg["irr_factors"],
        cfg["zone_widths"],
        vol_muerto,
        transfer_base=cfg["mixed_base"],
        transfer_factors=cfg["mixed_factors"],
    )[0]
    mixed = _zones_to_step_segments(
        cfg["mixed_base"], cfg["mixed_factors"], cfg["zone_widths"], vol_muerto
    )[0]
    return float(irr["constant"] + irr["slope"] * vol_muerto) + float(mixed["constant"])


def _lake_requirement(
    periods: list[dict[str, float]], factors: dict[str, float]
) -> float:
    """Net lake requirement of one season [hm³] (PLP qdefm, scaled).

    ``periods`` carry the gross category flows ``1o_reg`` / ``2o_reg`` /
    ``emergencia`` / ``saltos``, the tributary inflow ``hoya``, the
    filtration ``filt`` [m³/s], the ``hours`` and ``netted`` (hoya data
    present: the primary is netted, else charged gross like the LP's
    fallback cap); ``factors`` scales the lake-charged categories.  The
    result is the most the season can charge against the riego-side
    rights, whatever order the LP spends them in.
    """
    total = 0.0
    for p in periods:
        if not p.get("usable", 1.0):
            continue
        # The cap the LP actually carries (laja_retiro_maximo): netted
        # by the tributaries + filtration with hoya-intermedia data,
        # else the GROSS deliveries, the primary included.
        primary = (
            min(p["1o_reg"] - p["hoya"] - p["filt"], 0.0)
            if p.get("netted", 1.0)
            else p["1o_reg"]
        )
        lake = primary + sum(factors.get(c, 1.0) * p[c] for c in _SCREEN_PRIORITY)
        total += max(lake, 0.0) * p["hours"] * _HM3_PER_M3S_H
    return total


def _screen_season(periods: list[dict[str, float]], right: float) -> dict[str, float]:
    """Deliverable share of each lake-charged category in one season.

    Greedy in :data:`_SCREEN_PRIORITY` order: a category keeps share 1
    while the requirement fits under *right*; the first that does not
    gets the largest share that fits (bisection, the requirement is
    monotone in it) and the later ones 0.
    """
    factors = {c: 1.0 for c in _SCREEN_PRIORITY}
    if _lake_requirement(periods, factors) <= right + 1e-9:
        return factors
    for c in _SCREEN_PRIORITY:
        factors[c] = 0.0
    for c in _SCREEN_PRIORITY:
        factors[c] = 1.0
        if _lake_requirement(periods, factors) <= right + 1e-9:
            continue
        lo, hi = 0.0, 1.0
        for _ in range(60):
            mid = 0.5 * (lo + hi)
            factors[c] = mid
            if _lake_requirement(periods, factors) <= right + 1e-9:
                lo = mid
            else:
                hi = mid
        factors[c] = lo
        break
    return factors


class LajaAgreement(_RightsAgreementBase):
    """Stage-2 transform: laja.json → FlowRight/VolumeRight/UserConstraint.

    The JSON entity structure is defined in ``templates/laja.tson``.
    This class pre-computes all dynamic values (segments, schedules,
    costs) and passes them as template context parameters.

    Args:
        laja_config: Canonical Laja configuration dict (see module docstring
            for the schema).
        stage_parser: Optional stage-parser-shaped object whose ``get_all()``
            yields per-stage dicts with ``number`` and ``month``.  When
            omitted, monthly schedules stay in raw hydro-year form.
        options: Conversion options dict (e.g. ``last_stage``,
            ``blocks_per_stage``).
    """

    #: Fixed stage-average El Toro flow (PLP CaudalToro), when applied.
    _toro_forced: Any = None

    _ARTIFACT = "laja"
    _UID_START = 2000  # avoid collisions with Maule (1000..)
    #: Per-stage demands of the operation table (None: rules are used).
    _table_demand: dict[str, list[float]] | None = None
    #: Gross demand of each category, for the hard deliveries (same condition).
    _requirement_demand: dict[str, list[float]] | None = None
    #: Per-stage deliverable share of each district category (hard_first
    #: screen); ``None`` under legacy.
    _district_factors: dict[str, list[float]] | None = None

    def __init__(
        self,
        laja_config: dict[str, Any],
        stage_parser: Any = None,
        options: dict[str, Any] | None = None,
        water_value_resolver: Any = None,
    ):
        super().__init__(
            laja_config,
            stage_parser=stage_parser,
            options=options,
            water_value_resolver=water_value_resolver,
        )

    # ----------------------------------------------------- water-value helpers
    def _resolved_central_number(self, central_name: str) -> int | None:
        """Look up *central_name* in the resolver's by-name index.

        Returns the central's PLP ``number`` field or ``None`` when the
        resolver is not configured or the name is unknown.  Used both for
        the main Laja central and for per-district injection lookups.
        """
        resolver = self._water_value_resolver
        if resolver is None:
            return None
        # ``WaterValueResolver`` exposes ``_by_name``: a private dict of
        # ``{name: central}``.  We could expose a public accessor on the
        # resolver, but the current API uses ``cascade_lost_pf(number)``
        # — so we must look up the number ourselves here.  Keep the
        # lookup defensive: the dict is built from parsed PLP data which
        # may legitimately omit names this agreement references.
        by_name = getattr(resolver, "_by_name", None) or {}
        central = by_name.get(central_name)
        if central is None:
            return None
        try:
            return int(central.get("number", -1))
        except (TypeError, ValueError):
            return None

    def _override_main_costs(
        self,
        cfg: dict[str, Any],
        legacy_irr_ns: float,
    ) -> float:
        """Return ``cost_irr_ns`` after resolver substitution.

        When the resolver is active and the Laja main central is known,
        the retiro non-served base is replaced by
        ``resolver.fail_cost(cascade_pf)`` (units: ``$/(m³/s·h)``).
        Logs the substitution at INFO so the change is auditable in
        full-CEN-PLP-style end-to-end runs.

        Falls through to the legacy PLP value otherwise.  (The former
        ``cost_elec_ns`` override is gone: PLP has no electric
        non-served cost — that key was a parser column-shift misread;
        the electric field is a positive *usage* cost handled via
        ``use_value_elec``.)
        """
        resolver = self._water_value_resolver
        if self._pin_plp_costs():
            # PLP plplajam.dat costs are agreement data, not water
            # values: keep them (opt out with pin_plp_costs: false /
            # --no-pin-agreement-costs).
            return legacy_irr_ns
        if resolver is None or not resolver.is_active:
            return legacy_irr_ns
        central_name = cfg["central_laja"]
        number = self._resolved_central_number(central_name)
        if number is None:
            _logger.info(
                "auto-water-fail-cost: laja central %r not found in"
                " WaterValueResolver index; keeping legacy costs.",
                central_name,
            )
            return legacy_irr_ns
        cascade_pf = resolver.cascade_lost_pf(number)
        new_value = resolver.fail_cost(cascade_pf)
        _logger.info(
            "auto-water-fail-cost: laja %s = %g (was %g, cascade_pf=%g at %s)",
            "cost_irr_ns",
            new_value,
            legacy_irr_ns,
            cascade_pf,
            central_name,
        )
        return new_value

    def _category_stage_demand(
        self, category: str, default: list[float]
    ) -> list[float]:
        """Per-stage category delivery with PLP manual withdrawals.

        ``plplajam.dat`` "Retiro manuales de riego por etapa" (PLP
        NumRetiros, leelajam.f) replaces the stage's QPRiego / QNRiego /
        QERiego / QSRiego (the IQPR..IQSR values) for the listed stages.
        """
        manual = self._cfg.get("manual_withdrawals") or []
        if not manual:
            return list(default)
        key = {
            "1o_reg": "q_1o_reg",
            "2o_reg": "q_2o_reg",
            "emergencia": "q_emergencia",
            "saltos": "q_saltos",
        }[category]
        by_stage = {int(m["stage"]): float(m[key]) for m in manual}
        values = list(default)
        stages = self._get_stages() if self._stage_parser is not None else []
        for i, stg in enumerate(stages[: len(values)]):
            number = int(stg.get("number", i + 1))
            if number in by_stage:
                values[i] = by_stage[number]
        return values

    def _warn_forced_flows(self) -> None:
        """Warn when plplajam's forced El Toro flows are present.

        PLP NumCaudalToro (genpdlajam.f): stages ``<= N`` cap the El
        Toro generation at CaudalToro and drop the retiro-max row.  Not
        agreement terms: dropped unless ``laja_forced_flows = apply``.
        """
        forced = [
            f for f in (self._cfg.get("forced_flows") or []) if float(f["flow"]) != 0
        ]
        if forced:
            _logger.warning(
                "laja: %d forced El Toro flow stage(s) in plplajam.dat"
                " (PLP NumCaudalToro) are NOT modelled and are DROPPED"
                " (irrigation option laja_forced_flows=apply keeps them): %s",
                len(forced),
                forced[:5],
            )

    def _forced_flows_context(self) -> tuple[Any, list[int] | None]:
        """El Toro block ``fmax`` and the riego-cap stages under forced flows.

        ``laja_forced_flows = apply`` reproduces PLP NumCaudalToro: for
        the first N stages of the run (PLP indexes CaudalToro by the
        stage position, genpdlajam.f:761-766) the El Toro generation is
        fixed at CaudalToro and the retiro-max row is not emitted
        (genpdlajam.f:290).  PLP fixes the stage-average IQGTH (upper and
        lower bound, genpdlajam.f:761-780) and leaves the blocks free: the
        ``laja_toro_forzado_prom`` row does the same.  Returns
        ``(vol_max, None)`` when not applied.
        """
        cfg = self._cfg
        self._toro_forced = None
        cfg.pop("laja_forced_stages", None)
        vol_max = cfg["vol_max"]
        if self._variant["laja_forced_flows"] != "apply":
            self._warn_forced_flows()
            return vol_max, None
        forced = list(cfg.get("forced_flows") or [])
        if not forced:
            return vol_max, None
        if self._stage_parser is None:
            _logger.warning(
                "laja: laja_forced_flows=apply needs stage metadata; the"
                " %d forced El Toro flow(s) are DROPPED.",
                len(forced),
            )
            return vol_max, None
        stages = self._get_stages()
        self._toro_forced = self._to_tb_sched(
            [
                float(forced[i]["flow"]) if i < len(forced) else 0.0
                for i in range(len(stages))
            ]
        )
        cfg["laja_forced_stages"] = [
            int(st.get("number", i + 1))
            for i, st in enumerate(stages)
            if i < len(forced)
        ]
        cap_stages = [
            int(st.get("number", i + 1))
            for i, st in enumerate(stages)
            if i >= len(forced)
        ]
        _logger.info(
            "laja: applying %d forced El Toro flow stage(s) (PLP NumCaudalToro)",
            min(len(forced), len(stages)),
        )
        return vol_max, cap_stages

    def _convenio_1958(self) -> bool:
        """True when the 1958 convenio (economy accumulators) is modelled.

        PLP's 2017 ``plplajam`` model (genpdlajam.f) has no economy
        ledgers; only the 1958 ``plplaja`` model (genpdlaja.f) does.
        Default ``convenio_mode`` is ``"2017"``; non-zero ``ini_econ_*``
        values are then dropped with a warning.
        """
        mode = str(self._cfg.get("convenio_mode", "2017"))
        if mode == "1958":
            return True
        dropped = {
            k: self._cfg.get(k)
            for k in ("ini_econ_endesa", "ini_econ_reserve", "ini_econ_polcura")
            if float(self._cfg.get(k, 0) or 0) != 0.0
        }
        if dropped:
            _logger.warning(
                "laja: convenio_mode=%s has no economy ledgers — the"
                " non-zero initial economies %s are DROPPED (set"
                ' convenio_mode: "1958" to model them).',
                mode,
                dropped,
            )
        return False

    def _pin_plp_costs(self) -> bool:
        """True when the PLP agreement costs must not be overridden.

        The deficit / non-served costs of ``plplajam.dat`` (CostoRiegoNS
        and the per-district factors) are part of the agreement
        economics, not cascade water values; the auto fail-cost
        resolver must not replace them unless explicitly asked
        (``pin_plp_costs: false``).
        """
        return bool(self._cfg.get("pin_plp_costs", True))

    def _fmax_schedule(
        self,
        qmax: float,
        usage: list[float],
    ) -> float | list[list[float]]:
        """Return a per-stage-block fmax schedule = ``qmax * usage[stage]``.

        Emits a TBRealFieldSched (scalar or 2D ``[[v]*nblocks for v in
        values]``) — the post-2026-05 FlowRight `fmax` field type
        (re-widened from 1D in the type-widening agent).
        """
        return self._to_tb_sched([qmax * u for u in usage])

    def _monthly_cost_schedule(
        self,
        base_cost: float,
        monthly_factors: list[float],
    ) -> float | list[list[float]]:
        """Return a per-stage cost schedule modulated by a hydro-year factor.

        Emits a TBRealFieldSched (2D per-stage × per-block) or scalar —
        the current C++ ``FlowRight.fcost`` / ``uvalue`` schema type.
        The post-2026-05 narrowing to a 1D ``TRealFieldSched`` was the
        intended direction but the C++ migration (schema → LP accessors
        → tests) was not landed, so the writer continues to emit 2D for
        now to keep ``daw::json`` happy.  ``CostHelper::block_ecost``
        still applies the block-duration weight uniformly at LP build
        time, so broadcasting the per-stage value across all blocks
        (what ``_to_tb_sched`` does) is loss-less.
        """
        modulated = self._hydro_to_stage_schedule(monthly_factors)
        return self._to_tb_sched([base_cost * f for f in modulated])

    def _prepare_context(self) -> dict[str, Any]:
        """Prepare the template context with all pre-computed values.

        Returns a dict of parameters that the laja.tson template uses
        via @param@ substitution.
        """
        cfg = self._cfg
        self._select_districts()

        central = cfg["central_laja"]
        vol_muerto = cfg["vol_muerto"]

        # ── Auto water-fail-cost overrides ─────────────────────────────
        # When a WaterValueResolver is wired and active, replace the
        # legacy PLP retiro penalty base with an energy-equivalent price
        # derived from max(falla.gcost) × cascade_lost_pf at the Laja
        # main central.  The usage costs (``cost_*_uso``) are NOT
        # touched — those are operation-ordering costs on the rights
        # flows, not shortage penalties.
        cost_irr_ns = self._override_main_costs(
            cfg,
            legacy_irr_ns=float(cfg["cost_irr_ns"]),
        )

        # Usage costs on the four rights flows (PLP: CQVar(IQDR..IQGA),
        # applied as POSITIVE objective coefficients on qdr/qde/qdm/qga
        # in genpdlajam.f:163-165).  Accept the legacy hand-authored
        # keys (`cost_mixed`) as fallback for old canonical JSONs.
        cost_irr_uso = float(cfg.get("cost_irr_uso", 0.0))
        cost_elec_uso = float(cfg.get("cost_elec_uso", 0.0))
        monthly_cost_elec = list(cfg["monthly_cost_elec"])
        explicit_elec = self._variant.get("laja_electric_cost_usd_hm3")
        if explicit_elec is not None:
            # Explicit uniform cost [USD/hm3] -> USD/(m3/s*h), every month
            # (a physical / opportunity value the modeller states; wins
            # over laja_electric_cost and the rules mode).
            cost_elec_uso = float(explicit_elec) * _HM3_PER_M3S_H
            monthly_cost_elec = [1.0] * 12
        elif cost_elec_uso != 0.0 and (
            self._rules.hard_first or self._variant["laja_electric_cost"] == "none"
        ):
            # CQVar(IQDE) x monthly factors (1150 x 1.5 USD/(m3/s*h) =
            # 479,167 USD/hm3 in Dec-Jan in the CEN data) is PLP
            # steering: the 1958 Convenio and the 2017 Acuerdo fix volumes
            # and zones for the electric rights (Art. 3 c: no restriction
            # on rates or months), never a cost of using them.
            # laja_electric_cost = none (agreement default) drops it in
            # every rules mode; hard_first drops it even under plp.
            if self._rules.hard_first:
                self.rules_report.append(
                    {
                        "kind": "laja_electric_use_cost",
                        "element": "laja_der_electrico",
                        "action": "dropped",
                        "legacy_value": cost_elec_uso,
                        "note": "PLP CQVar(IQDE); no cost in the agreement text",
                    }
                )
            else:
                _logger.info(
                    "laja: laja_electric_cost = none drops the PLP electric"
                    " usage cost CQVar(IQDE) %g USD/(m3/s*h) (2017 Acuerdo"
                    " Art. 3 c); --irrigation-option laja_electric_cost=plp"
                    " keeps it",
                    cost_elec_uso,
                )
            cost_elec_uso = 0.0
        cost_mixed_uso = float(cfg.get("cost_mixed_uso", cfg.get("cost_mixed", 0.0)))
        cost_antic_uso = float(cfg.get("cost_antic_uso", 0.0))

        # --- Bound_rule segments for each rights category ---
        # Irrigation receives the unused mixed share per zone
        # (DerRiego += DerMixtoBase*(1-FMixto), genpdlajam.f:647-649);
        # mixed itself is a per-zone step (base*factor selector).
        irr_segments = _zones_to_bound_rule_segments(
            cfg["irr_base"],
            cfg["irr_factors"],
            cfg["zone_widths"],
            vol_muerto,
            transfer_base=cfg["mixed_base"],
            transfer_factors=cfg["mixed_factors"],
        )
        elec_segments = _zones_to_bound_rule_segments(
            cfg["elec_base"], cfg["elec_factors"], cfg["zone_widths"], vol_muerto
        )
        mixed_segments = _zones_to_step_segments(
            cfg["mixed_base"], cfg["mixed_factors"], cfg["zone_widths"], vol_muerto
        )

        # --- Monthly usage schedules (hydro year → stage) ---
        usage_irr = self._hydro_to_stage_schedule(cfg["monthly_usage_irr"])
        usage_elec = self._hydro_to_stage_schedule(cfg["monthly_usage_elec"])
        usage_mixed = self._hydro_to_stage_schedule(cfg["monthly_usage_mixed"])
        usage_antic = self._hydro_to_stage_schedule(cfg["monthly_usage_anticipated"])

        # fmax = qmax * monthly_usage_factor
        fmax_irr = self._fmax_schedule(cfg["qmax_irr"], usage_irr)
        fmax_elec = self._fmax_schedule(cfg["qmax_elec"], usage_elec)
        fmax_mixed = self._fmax_schedule(cfg["qmax_mixed"], usage_mixed)
        fmax_antic = self._fmax_schedule(cfg["qmax_anticipated"], usage_antic)

        # --- Monthly cost modulation ---
        # PLP applies its usage costs as POSITIVE objective coefficients
        # on the rights flows.  gtopt's FlowRight expresses a per-unit
        # flow cost as a NEGATIVE ``uvalue`` on a target-0 kink (uvalue
        # rewards flow above target; a negative value therefore charges
        # for it — see flow_right_lp.cpp `attach_flow`).  Hence every
        # `cost_*_uso` is negated on emission.
        #
        # There are NO fail costs on the main rights flows: PLP's only
        # non-served penalties live on the per-retiro (district) deficit
        # variables — `CRiegoNSEta × FRiegoCost` (genpdlajam.f:355-358).
        use_value_irr = (
            self._monthly_cost_schedule(-cost_irr_uso, cfg["monthly_cost_irr"])
            if cost_irr_uso != 0
            else None
        )
        use_value_elec = (
            self._monthly_cost_schedule(-cost_elec_uso, monthly_cost_elec)
            if cost_elec_uso != 0
            else None
        )
        use_value_mixed = (
            self._monthly_cost_schedule(-cost_mixed_uso, cfg["monthly_cost_mixed"])
            if cost_mixed_uso != 0
            else None
        )
        use_value_antic = (
            self._monthly_cost_schedule(
                -cost_antic_uso, cfg["monthly_cost_anticipated"]
            )
            if cost_antic_uso != 0
            else None
        )

        # --- Reset months (PLP: TipoEtaGM, genpdlajam.f:624-661) ---
        # Rights buckets are re-provisioned at the start of the
        # irrigation season (MesIniTempRiego, hydro month 9 = december
        # per the 2017 Acuerdo Art. 1); the anticipado counter resets at
        # the start of the anticipos window (MesIniTempAntic, hydro
        # month 6 = september).
        reset_month_rights = _hydro_month_name(cfg.get("mes_inicio_riego", 9))
        reset_month_antic = _hydro_month_name(cfg.get("mes_inicio_anticipos", 6))

        turbinado_fmax, cap_stages = self._forced_flows_context()
        if cap_stages is None:
            self._cfg.pop("laja_cap_stages", None)
        else:
            self._cfg["laja_cap_stages"] = cap_stages
        self._mixed_generation_context()

        # --- 1958 reserve economies (cl. 6, PLP FijaLaja IVERF) ---
        # cancel: the reserve economies vanish when the lake rises above
        # the lower cushion — a stage-start gate carrier caps the ledger
        # at 0 there (free disposal drops the balance).
        convenio_1958 = self._convenio_1958()
        econ_reserve_cancel = (
            convenio_1958 and self._variant["laja_reserve_economy"] == "cancel"
        )
        self._cfg["econ_reserve_cancel"] = econ_reserve_cancel
        widths = list(cfg.get("zone_widths") or [])
        colchon_top = float(vol_muerto) + (float(widths[0]) if widths else 0.0)

        # --- District flow rights (pre-computed) ---
        self._district_factors = (
            self._screen_districts() if self._rules.hard_first else None
        )
        district_flow_rights = self._compute_district_flow_rights(cost_irr_ns)

        # --- qdefm netting (PLP GetQsLajaM, genpdlajam.f:403-473) ---
        # Net irrigation requirement from the Lago: the attribution cap
        # subtracts the hoya-intermedia inflows and filtration from the
        # primary demand.  STATIC-FILTRATION approximation: PLP's
        # QFiltLaja is a per-stage volume-dependent estimate; here
        # QFiltLaja = QFiltHist, so QDefAbanico = 0 and the min() rule
        # reduces to min(QDefTucapel, 0).  Available only when
        # plp2gtopt injected `q_hoya_inter` (aflce data) and stages are
        # materialized; otherwise the cap falls back to the gross
        # district deliveries.
        self._table_demand = None
        self._requirement_demand = None
        self._cfg["requirement_rows"] = []
        self._cfg["use_operation_tables"] = False
        self._cfg["grant_volume_slope"] = self._variant["grant_volume_slope"] == "cut"
        qdefm_sched: Any = None
        qdefm_layers: list[dict[str, Any]] = []
        filtration_segments = cfg.get("filtration_segments") or []
        q_hoya = self._hoya_series()
        if (
            q_hoya
            and self._stage_parser is not None
            and cfg.get("enable_attribution_cap", True)
        ):
            seas_p = self._hydro_to_stage_schedule(cfg["seasonal_1o_reg"])
            seas_n = self._hydro_to_stage_schedule(cfg["seasonal_2o_reg"])
            seas_e = self._hydro_to_stage_schedule(cfg["seasonal_emergencia"])
            seas_s = self._hydro_to_stage_schedule(cfg["seasonal_saltos"])
            qfilt = float(cfg.get("filtracion_laja", 0.0))
            gross_p = self._category_stage_demand(
                "1o_reg", [cfg["demand_1o_reg"] * v for v in seas_p]
            )
            gross_n = self._category_stage_demand(
                "2o_reg", [cfg["demand_2o_reg"] * v for v in seas_n]
            )
            gross_e = self._category_stage_demand(
                "emergencia", [cfg["demand_emergencia"] * v for v in seas_e]
            )
            gross_s = self._category_stage_demand(
                "saltos", [cfg["demand_saltos"] * v for v in seas_s]
            )

            def qdefm_series(hoya_series: list[float]) -> list[float]:
                vals: list[float] = []
                for i, stg in enumerate(self._get_stages()):
                    idx = int(stg.get("number", i + 1)) - 1
                    qp = gross_p[i]
                    qn = gross_n[i]
                    qe = gross_e[i]
                    qs = gross_s[i]
                    qh = float(hoya_series[idx]) if idx < len(hoya_series) else 0.0
                    # PLP's cap is NUMERIC: the filtration enters as a
                    # value evaluated at the stage-initial volume, never
                    # as a column — a seepage column in the row would
                    # make the reservoir water value negative when the
                    # cap binds (more volume -> more seepage -> less
                    # chargeable riego).
                    if filtration_segments:
                        vals.append(_qdefm_base(qp, qn, qe, qs, qh, qfilt))
                    else:
                        vals.append(_qdefm_value(qp, qn, qe, qs, qh, qfilt))
                return vals

            use_tables = self._variant[
                "operation_tables"
            ] == "tables" and laja_tables_ready(cfg)
            if use_tables:
                self._cfg["use_operation_tables"] = True
                self._requirement_demand = {
                    "1o_reg": list(gross_p),
                    "2o_reg": list(gross_n),
                    "emergencia": list(gross_e),
                    "saltos": list(gross_s),
                }
                self._table_demand = {
                    "q_prim": list(gross_p),
                    "q_resto": [
                        sum(q) for q in zip(gross_n, gross_e, gross_s, strict=True)
                    ],
                }
                filtration_segments = []
            qdefm_sched = self._to_tb_sched(qdefm_series(q_hoya))
            # The table sets the requirement net of the seepage: one carrier.
            qdefm_layers = (
                []
                if use_tables
                else self._qdefm_layers(
                    [gross_p, gross_n, gross_e, gross_s],
                    qfilt,
                    netted_base=bool(filtration_segments),
                )
            )
            # Expose to the .tampl renderer (it renders from the raw
            # config) so the cap switches to the netted carrier.
            self._cfg["use_qdefm_carrier"] = True
            # Volume-dependent filtration (PLP FiltVals at VolIni): the
            # laja_qfilt carrier is fixed at min(C, F(V0)) through a
            # bound_rule on the lake volume, so the cap row reads
            # qdefm - qfilt = max(C - F(V0), 0) with no volume column.
            self._cfg["use_qfilt_carrier"] = bool(filtration_segments)
        self._cfg["qdefm_layers"] = qdefm_layers

        # --- User constraint expressions ---
        expression_partition = (
            "flow_right('laja_q_turbinado').flow = "
            "flow_right('laja_der_riego').flow "
            "+ flow_right('laja_der_electrico').flow "
            "+ flow_right('laja_der_mixto').flow "
            "+ flow_right('laja_gasto_anticipado').flow"
        )
        description_partition = (
            "Flow partition: total generation equals sum of extractions"
        )

        return {
            # FlowRight: laja_q_turbinado
            "vol_max": cfg["vol_max"],
            "turbinado_fmax": turbinado_fmax,
            "toro_forced": self._toro_forced,
            "rights_forfeit": self._rights_forfeit(),
            # irrigation_sign_form = balance_cost: the anticipado ledger
            # is the remaining allowance a = A - g (A = max_anticipated).
            "balance_cost": self.balance_cost,
            # FlowRight: laja_der_riego
            "fmax_irr": fmax_irr,
            "use_value_irr": use_value_irr,
            # FlowRight: laja_der_electrico
            "fmax_elec": fmax_elec,
            "use_value_elec": use_value_elec,
            # FlowRight: laja_der_mixto
            "fmax_mixed": fmax_mixed,
            "use_value_mixed": use_value_mixed,
            # FlowRight: laja_gasto_anticipado
            "fmax_antic": fmax_antic,
            "use_value_antic": use_value_antic,
            # VolumeRight reset months (hydro → calendar)
            "reset_month_rights": reset_month_rights,
            "reset_month_antic": reset_month_antic,
            # FlowRight: districts
            "district_flow_rights": district_flow_rights,
            # laja_primary_target = hydrology: QPRiego carriers
            "primary_layers": self._cfg.get("primary_layers", []),
            # VolumeRight common
            "central": central,
            # VolumeRight: irrigation
            "ini_irr": cfg["ini_irr"],
            "max_irr": cfg["max_irr"],
            "irr_segments": irr_segments,
            # VolumeRight: electric
            "ini_elec": cfg["ini_elec"],
            "max_elec": cfg["max_elec"],
            "elec_segments": elec_segments,
            # VolumeRight: mixed
            "ini_mixed": cfg["ini_mixed"],
            "max_mixed": cfg["max_mixed"],
            "mixed_segments": mixed_segments,
            # VolumeRight: anticipated (up-counter; saving inflow
            # capped at the anticipado flow limit)
            "ini_anticipated": cfg["ini_anticipated"],
            "max_anticipated": cfg["max_anticipated"],
            "qmax_anticipated": cfg.get("qmax_anticipated", 0.0),
            # balance_cost: remaining allowance eini = A - spent so far.
            "ini_anticipated_remaining": float(cfg["max_anticipated"])
            - float(cfg["ini_anticipated"]),
            # VolumeRight: economy
            "convenio_1958": convenio_1958,
            "econ_reserve_cancel": econ_reserve_cancel,
            "colchon_top": colchon_top,
            "ini_econ_endesa": cfg.get("ini_econ_endesa", 0),
            "ini_econ_reserve": cfg.get("ini_econ_reserve", 0),
            "ini_econ_polcura": cfg.get("ini_econ_polcura", 0),
            "saving_rate_econ": cfg.get("qmax_elec", 200),
            # qdefm netting carrier (None -> omitted; gross cap fallback)
            "qdefm_sched": qdefm_sched,
            "qdefm_layers": qdefm_layers,
            # volume-dependent filtration carrier (empty -> static
            # QFiltHist approximation folded into qdefm_sched)
            "filtration_segments": (
                filtration_segments if qdefm_sched is not None else []
            ),
            # UserConstraint: partition balance
            "expression_partition": expression_partition,
            "description_partition": description_partition,
        }

    def _operation_tables(self) -> list[dict[str, Any]]:
        if self._table_demand is None:
            return []
        cfg = self._cfg
        tables = apply_laja_tables(
            cfg,
            self._table_demand,
            self.flow_rights,
            self.volume_rights,
            months={
                "mes_riego": HYDRO_TO_CALENDAR[int(cfg.get("mes_inicio_riego", 9)) - 1],
                "mes_anticipo": HYDRO_TO_CALENDAR[
                    int(cfg.get("mes_inicio_anticipos", 6)) - 1
                ],
            },
            remaining_allowance=self.balance_cost,
        )
        if self._offtakes_available:
            tables.append(self._requirement_table())
        return tables

    @property
    def _offtakes_available(self) -> bool:
        """The district deliveries are hard requirements, with no price."""
        if self._variant["offtake_requirement"] != "available" or not self.balance_cost:
            return False
        if self._table_demand is None:
            _logger.warning(
                "laja: offtake_requirement = available needs the operation tables"
                " and the inflows of the basin; the deficits keep their price"
            )
            return False
        return True

    def _requirement_table(self) -> dict[str, Any]:
        """``laja_exigible``: carriers, rows and unpriced district rights.

        Every ``<district>_<category>`` right loses its target and its
        deficit cost; its stage delivery equals what the table allows.
        """
        cfg = self._cfg
        demand = self._requirement_demand or {}
        rights = {str(fr["name"]): fr for fr in self.flow_rights}
        numbers = [
            int(st.get("number", i + 1)) for i, st in enumerate(self._get_stages())
        ]
        offtakes: list[dict[str, Any]] = []
        rows: list[dict[str, Any]] = []
        for district in cfg["districts"]:
            anchor = district.get("anchor_flow_right")
            for category in LAJA_ORDER:
                name = f"{district['name']}_{category}"
                right = rights.get(name)
                if right is None:
                    continue
                for key in ("target", "fcost", "uvalue", "fmin", "use_average"):
                    right.pop(key, None)
                pct = float(district[f"pct_{category}"])
                flows = [pct * v for v in demand[category]]
                right["fmax"] = self._to_tb_sched(
                    [PLP_UNBOUNDED_FLOW if v > 0.0 else 0.0 for v in flows]
                )
                open_stages = [n for n, v in zip(numbers, flows) if v > 0.0]
                if not open_stages:
                    continue
                offtakes.append(
                    {
                        "name": name,
                        "category": category,
                        "pct": pct,
                        "inflows": district.get("upstream_flow_refs"),
                        "capacity": district.get("anchor_capacity") if anchor else None,
                    }
                )
                rows.append(
                    {
                        "name": name,
                        "carrier": f"{name}_exigible",
                        "stages": open_stages,
                    }
                )
        self.flow_rights = [
            fr
            for fr in self.flow_rights
            if not str(fr["name"]).startswith("laja_qpr")
            and not str(fr["name"]).endswith("_1o_reg_deficit")
        ]
        for i, row in enumerate(rows, start=1):
            self.flow_rights.append(
                carrier(row["carrier"], f"{LAJA_TABLE}.entrega_{i}")
            )
        cfg.update(primary_layers=[], primary_rows=[], requirement_rows=rows)
        usage = self._hydro_to_stage_schedule(cfg["monthly_usage_irr"])
        n = len(demand["1o_reg"])
        return table_entity(
            laja_table(
                cfg,
                demand,
                offtakes,
                season_open=[
                    float(i < len(usage) and float(usage[i]) > 0.0) for i in range(n)
                ],
                remaining_allowance=self.balance_cost,
                outlet=self._stage_list("laja_outlet_stages", n),
                floor=self._stage_list("laja_floor_stages", n),
            )
        )

    def _stage_list(self, key: str, n: int) -> list[float] | None:
        """``cfg[key]`` (a value per stage of the case) for *n* stages."""
        caps = [float(v) for v in self._cfg.get(key) or []]
        return (caps + caps[-1:] * n)[:n] if caps else None

    def _qdefm_layers(
        self,
        gross: list[list[float]],
        qfilt: float,
        *,
        netted_base: bool,
    ) -> list[dict[str, Any]]:
        """Carriers of PLP ``qdefm`` driven by each hydrology's inflow.

        ``laja_qdefm_inflow = hydrology``: GetQsLajaM (genpdlajam.f:
        403-473) nets the primary demand by the hoya-intermedia inflow
        of the simulation, ``min(QP - QHoya, K) + QN + QS + QE - F``
        floored at 0 (``K = QFiltHist``, ``F = 0`` when the
        ``laja_qfilt`` carrier subtracts the volume-dependent
        filtration; ``K = F = QFiltLaja`` otherwise).  As a function of
        the inflow ``q`` it is flat up to ``QP - K`` and falls with
        slope -1 after: an inflow rule (stage mean of the hoya Flows),
        one pair of pieces per calendar month, so every scenario and
        aperture gets its own requirement.  A carrier with no ``fmax``
        is pinned at its rule value.  Stages of one month with other
        demands go to another carrier, whose cap row covers only them.
        Empty with the ``mean`` variant or without the Flow references.
        """
        cfg = self._cfg
        refs = list(cfg.get("hoya_flow_refs") or [])
        if (
            self._variant["laja_qdefm_inflow"] != "hydrology"
            or self._stage_parser is None
            or not refs
        ):
            return []
        knee = qfilt
        shift = 0.0 if netted_base else qfilt
        stages = self._get_stages()
        layers: list[tuple[dict[int, tuple[float, float]], list[int]]] = []
        for i, stage in enumerate(stages):
            month = int(stage["month"])
            number = int(stage.get("number", i + 1))
            qp = gross[0][i] if i < len(gross[0]) else 0.0
            rest = sum(g[i] if i < len(g) else 0.0 for g in gross[1:]) - shift
            key = (round(qp, 9), round(rest, 9))
            for months, numbers in layers:
                if months.setdefault(month, key) == key:
                    numbers.append(number)
                    break
            else:
                layers.append(({month: key}, [number]))
        out: list[dict[str, Any]] = []
        for k, (months, numbers) in enumerate(layers, start=1):
            segments: list[dict[str, Any]] = []
            for m in sorted(months):
                qp, rest = months[m]
                when = [MONTH_NAMES[m - 1]]
                q_knee = qp - knee
                if q_knee > 0.0:
                    segments.append(
                        {
                            "volume": 0.0,
                            "slope": 0.0,
                            "constant": knee + rest,
                            "months": when,
                        }
                    )
                segments.append(
                    {
                        "volume": max(q_knee, 0.0),
                        "slope": -1.0,
                        "constant": qp + rest,
                        "months": when,
                    }
                )
            # gtopt requires the whole list sorted by breakpoint (months
            # ignored); a stable sort keeps each month's pieces in order,
            # and the evaluator reads a month's pieces in list order.
            segments.sort(key=lambda seg: seg["volume"])
            suffix = f"_{k}" if k > 1 else ""
            out.append(
                {
                    "suffix": suffix,
                    "stages": numbers,
                    "rule": {
                        "axis": "inflow",
                        "flows": refs,
                        "aggregate": "stage_mean",
                        "floor": 0.0,
                        "segments": segments,
                    },
                }
            )
        return out

    def _primary_layers(self, qfilt_hist: float) -> list[dict[str, Any]]:
        """Carriers of PLP's re-set first-irrigators demand ``QPRiego``.

        ``laja_primary_target = hydrology``: GetQsLajaM
        (genpdlajam.f:448-467) re-sets ``QPRiego = QTLajaMin + QHoya +
        QFiltLaja = min(QP, QFiltHist + QHoya)`` per simulation (the
        volume-dependent filtration cancels).  As a function of the
        hoya-intermedia inflow ``q`` it rises with slope 1 from
        ``QFiltHist`` and is flat at ``QP`` from ``QP - QFiltHist`` on:
        an inflow rule (stage mean of the hoya Flows), one pair of pieces
        per calendar month.  A carrier with no ``fmax`` is pinned at the
        rule value.  Stages of one month with another ``QP`` go to
        another carrier.  ``stages`` lists only the stages with a
        primary demand.  Empty with the ``mean`` variant or without the
        Flow references.
        """
        cfg = self._cfg
        refs = list(cfg.get("hoya_flow_refs") or [])
        if (
            self._variant["laja_primary_target"] != "hydrology"
            or self._stage_parser is None
            or not refs
        ):
            return []
        demand = float(cfg["demand_1o_reg"])
        gross = self._category_stage_demand(
            "1o_reg",
            [demand * v for v in self._hydro_to_stage_schedule(cfg["seasonal_1o_reg"])],
        )
        layers: list[tuple[dict[int, float], list[int]]] = []
        for i, stage in enumerate(self._get_stages()):
            qp = gross[i] if i < len(gross) else 0.0
            if qp <= 0.0:
                continue
            month = int(stage["month"])
            number = int(stage.get("number", i + 1))
            key = round(qp, 9)
            for months, numbers in layers:
                if months.setdefault(month, key) == key:
                    numbers.append(number)
                    break
            else:
                layers.append(({month: key}, [number]))
        out: list[dict[str, Any]] = []
        for k, (months, numbers) in enumerate(layers, start=1):
            segments: list[dict[str, Any]] = []
            for m in sorted(months):
                qp = months[m]
                when = [MONTH_NAMES[m - 1]]
                q_knee = qp - qfilt_hist
                if q_knee > 0.0:
                    segments.append(
                        {
                            "volume": 0.0,
                            "slope": 1.0,
                            "constant": qfilt_hist,
                            "months": when,
                        }
                    )
                segments.append(
                    {
                        "volume": max(q_knee, 0.0),
                        "slope": 0.0,
                        "constant": qp,
                        "months": when,
                    }
                )
            # sorted by breakpoint across months (gtopt requirement);
            # the stable sort keeps each month's pieces in order.
            segments.sort(key=lambda seg: seg["volume"])
            out.append(
                {
                    "suffix": f"_{k}" if k > 1 else "",
                    "stages": numbers,
                    "rule": {
                        "axis": "inflow",
                        "flows": refs,
                        "aggregate": "stage_mean",
                        "floor": 0.0,
                        "segments": segments,
                    },
                }
            )
        return out

    def _hoya_series(self) -> list[float] | None:
        """Per-stage hoya-intermedia inflow used by the qdefm netting.

        The carriers and the district targets are FlowRight
        ``fmin``/``fmax``/``target`` schedules, which gtopt samples per
        (stage, block) only — the LP has no scenario axis for them.  So
        the net Lago requirement, though it truly varies with each
        hydrology's tributary inflows, must be a single
        scenario-invariant series: the per-stage MEAN across the
        forward scenarios (the least-biased representative of PLP's
        per-simulation value), or the single series when only one was
        injected.  The SAME series feeds the cap carrier and the netted
        primary targets.
        """
        cfg = self._cfg
        by_scenario = cfg.get("q_hoya_inter_by_scenario")
        if by_scenario and len(by_scenario) > 1:
            n = min(len(series) for series in by_scenario)
            return [
                sum(float(series[i]) for series in by_scenario) / len(by_scenario)
                for i in range(n)
            ]
        q_hoya = cfg.get("q_hoya_inter")
        return [float(v) for v in q_hoya] if q_hoya else None

    # --------------------------------------------- hard-first district screen
    def _screen_periods(self) -> list[tuple[int, dict[str, float]]]:
        """``(season, period)`` of every stage (or hydro month) [m³/s, h].

        Seasons start at the rights re-provision month
        (``mes_inicio_riego``, December in the 2017 regime).  Without a
        stage parser the 12 hydro months form one season of 730 h each.
        """
        cfg = self._cfg
        seasonal = {
            c: self._hydro_to_stage_schedule(cfg[f"seasonal_{c}"])
            for c in ("1o_reg", "2o_reg", "emergencia", "saltos")
        }
        gross = {
            c: self._category_stage_demand(
                c, [float(cfg[f"demand_{c}"]) * v for v in seasonal[c]]
            )
            for c in seasonal
        }
        n = len(gross["1o_reg"])
        usage = self._hydro_to_stage_schedule(cfg["monthly_usage_irr"])
        hoya = self._hoya_series() if self._stage_parser is not None else None
        stages = self._get_stages() if self._stage_parser is not None else []
        reset_cal = (int(cfg.get("mes_inicio_riego", 9)) + 2) % 12 + 1
        out: list[tuple[int, dict[str, float]]] = []
        season = 0
        prev_month: int | None = None
        for i in range(n):
            hours = _MONTH_HOURS
            if i < len(stages):
                stg = stages[i]
                month = int(stg.get("month", 0) or 0)
                if i > 0 and month == reset_cal and prev_month != reset_cal:
                    season += 1
                prev_month = month
                hours = float(stg.get("duration") or _MONTH_HOURS)
            q_h = 0.0
            if hoya and i < len(stages):
                idx = int(stages[i].get("number", i + 1)) - 1
                q_h = float(hoya[idx]) if 0 <= idx < len(hoya) else 0.0
            period = {c: float(gross[c][i]) for c in gross}
            period.update(
                hoya=q_h,
                filt=float(cfg.get("filtracion_laja", 0.0)),
                hours=hours,
                netted=1.0 if hoya else 0.0,
                usable=1.0 if i < len(usage) and float(usage[i]) > 0.0 else 0.0,
            )
            out.append((season, period))
        return out

    def _screen_districts(self) -> dict[str, list[float]]:
        """Per-stage deliverable share of each district category.

        The district deliveries charge the lake's riego-side rights
        (attribution cap, PLP ``qdrh + qdmh + qgah <= qdefm``).  Those
        rights scale with the lake volume (bound_rule), so the lowest
        lake state gives the smallest one (:func:`_riego_right_floor`).
        A category whose seasonal net lake requirement fits under that
        floor is deliverable in every lake state: hard.  Otherwise the
        lake-charged categories are shared out in priority order
        (:data:`_SCREEN_PRIORITY`) and the remainder is undeliverable.
        The requirement is the most the season can charge (the LP's
        own attribution cap, the primary included when there is no
        hoya-intermedia data), so a hard row cannot be starved by
        earlier charging in any spending order (SDDP forward passes
        included).  Physical water at the
        district junctions is not screened here (plp2gtopt's
        ``rules_policy`` screens the junction flows).
        """
        right = _riego_right_floor(self._cfg)
        periods = self._screen_periods()
        by_season: dict[int, list[dict[str, float]]] = {}
        for season, period in periods:
            by_season.setdefault(season, []).append(period)
        # A season already running at the first stage (the case starts
        # after the re-provision) has only the ledger balances left.
        first_right = right
        first = periods[0][1] if periods else None
        stages = self._get_stages() if self._stage_parser is not None else []
        reset_cal = (int(self._cfg.get("mes_inicio_riego", 9)) + 2) % 12 + 1
        if first is not None and (
            not stages or int(stages[0].get("month", 0) or 0) != reset_cal
        ):
            first_right = float(self._cfg.get("ini_irr", right) or 0.0) + float(
                self._cfg.get("ini_mixed", 0.0) or 0.0
            )
        season_factors = {
            season: _screen_season(ps, first_right if season == 0 else right)
            for season, ps in by_season.items()
        }
        # Outside the riego usage months (monthly_usage_irr = 0, e.g.
        # Sep-Nov before the December provision) no riego right can be
        # charged: those deliveries depend on the natural flow or the
        # electric rights, which this screen cannot prove -> share 0
        # (the category keeps its deficit accounting there).
        factors = {
            c: [
                season_factors[season][c] if p.get("usable", 1.0) else 0.0
                for season, p in periods
            ]
            for c in _SCREEN_PRIORITY
        }
        # The primary (1o_reg) is served by the tributaries and the
        # lake's filtration (PLP nets it to min(gross, hoya + filt)): it
        # charges no lake right, and whether the natural flow carries it
        # is a physical question this screen cannot answer, so it keeps
        # its deficit accounting (not hardened).
        self.rules_report.append(
            {
                "kind": "laja_district_category",
                "element": "1o_reg",
                "action": "kept_accounting",
                "note": (
                    "natural-flow category (tributaries + filtration), not a"
                    " lake right: physical delivery not screened here"
                ),
            }
        )
        for season, ps in by_season.items():
            need = _lake_requirement(ps, {})
            avail = first_right if season == 0 else right
            entry: dict[str, Any] = {
                "kind": "laja_district_season",
                "element": f"season_{season + 1}",
                "right_floor_hm3": round(first_right if season == 0 else right, 6),
                "requirement_hm3": round(need, 6),
                "shares": {c: round(v, 6) for c, v in season_factors[season].items()},
            }
            entry["action"] = (
                "hard"
                if all(v >= 1.0 for v in season_factors[season].values())
                else ("split" if self._rules.split else "adjusted")
            )
            self.rules_report.append(entry)
            if entry["action"] != "hard":
                _logger.info(
                    "laja (hard_first): season %d lake requirement %.1f hm3 >"
                    " right floor %.1f hm3; shares %s (%s)",
                    season + 1,
                    need,
                    avail,
                    entry["shares"],
                    entry["action"],
                )
        return factors

    def _apply_district_rule(
        self, fr: dict[str, Any], category: str, target_values: list[float]
    ) -> None:
        """Make one district category hard (hard_first), per the screen.

        ``target`` (the full demand) and the deficit ``fcost`` stay in
        every case, so the deficit column is still reported.
        """
        factors = (self._district_factors or {}).get(category)
        if factors is None:
            return
        shares = [
            factors[i] if i < len(factors) else 1.0 for i in range(len(target_values))
        ]
        if all(
            f >= 1.0 or v <= 0.0 for f, v in zip(shares, target_values, strict=True)
        ):
            # Deliverable in every lake state: hard.  target / fcost stay
            # so the deficit column (bounded at 0) is still reported.
            fr["fmin"] = fr["target"]
            return
        if self._rules.split:
            # the undeliverable remainder is priced at the tie-breaker
            fr["fcost"] = self._rules.split_cost
        if not any(
            f > 0.0 and v > 0.0 for f, v in zip(shares, target_values, strict=True)
        ):
            return  # nothing provable: deficit accounting only
        deliverable = self._to_tb_sched(
            [v * f for v, f in zip(target_values, shares, strict=True)]
        )
        # Hard at the share every lake state delivers.  The remainder
        # stays a deficit of the right holders: the rights grow with
        # the lake, so wetter states deliver it.  ``adjust`` keeps the
        # agreement's deficit accounting on it (CRiegoNS x factor, the
        # compensation the district is owed, as for Maule); ``split``
        # prices it at the small tie-breaker instead.
        fr["fmin"] = deliverable

    #: Calendar months (stage ``month``, 1 = January) in which the unused
    #: mixed volume may go to generation: May to November, 2017 Acuerdo
    #: Art. 1 b.
    _MIXED_GENERATION_MONTHS = frozenset(range(5, 12))

    def _mixed_generation_context(self) -> None:
        """Stages where ``laja_der_mixto`` leaves the riego-side cap.

        2017 Acuerdo Art. 1 b: the mixed volume not used by irrigation by
        the end of the season (1 May, or 20 May when the March demand
        needs it) may go to generation until 30 November.  PLP keeps
        ``qdmh`` inside ``qdrh + qdmh + qgah <= qdefm`` in every stage
        (genpdlajam.f:289-296); with qdefm = 0 from May to August the
        mixed volume can then never be used for generation.

        * ``until_november`` (agreement default) sets
          ``laja_mixto_libre_stages`` (the May-Nov stages) and
          ``laja_all_stages`` for the template, which emits the cap of
          those stages without the mixed term;
        * ``riego_cap`` (PLP) leaves the cap unchanged.

        Nothing changes when there is no mixed right or no stage data.
        """
        cfg = self._cfg
        cfg.pop("laja_mixto_libre_stages", None)
        cfg.pop("laja_all_stages", None)
        if self._variant["laja_mixed_generation"] != "until_november":
            return
        if float(cfg.get("max_mixed", 0.0) or 0.0) <= 0.0:
            return
        stages = self._get_stages() if self._stage_parser is not None else []
        if not stages:
            return
        numbers = [int(st.get("number", i + 1)) for i, st in enumerate(stages)]
        free = [
            n
            for n, st in zip(numbers, stages, strict=True)
            if int(st.get("month", 0)) in self._MIXED_GENERATION_MONTHS
        ]
        if not free:
            return
        cfg["laja_all_stages"] = numbers
        cfg["laja_mixto_libre_stages"] = free

    def _select_districts(self) -> None:
        """Apply ``laja_districts`` to ``cfg["districts"]`` in place.

        PLP's reader skips every retiro whose injection central is blank
        (``IF (NumCen.eq.0 .or. NumIny.eq.0) CYCLE``, leelajam.f:290),
        although the LP builder supports retiros without one
        (``ICenInyRiego = 0``, genpdlajam.f:111): a reader bug.  In the
        CEN ``plplajam.dat`` it drops RIEGZACO and RieTucapel, leaving
        only RieSaltos.

        * ``all`` (default) keeps every district and warns about the
          ones PLP drops;
        * ``plp`` drops them, as PLP does (``--legacy-profile cen``).

        The parsed list is kept as ``districts_data`` so a rebuild from
        the same configuration starts from the data again.
        """
        cfg = self._cfg
        data = cfg.setdefault("districts_data", list(cfg.get("districts") or []))
        blank = [str(d.get("name")) for d in data if not d.get("injection")]
        if self._variant["laja_districts"] == "plp":
            cfg["districts"] = [d for d in data if d.get("injection")]
            if blank:
                _logger.info(
                    "laja: laja_districts = plp — districts %s dropped (blank"
                    " injection, as PLP leelajam.f:290)",
                    ", ".join(blank),
                )
            return
        cfg["districts"] = list(data)
        if blank:
            _logger.warning(
                "laja: districts %s have no injection central; PLP drops them"
                " (leelajam.f:290 skips a blank injection) and models only"
                " the others.  gtopt keeps them (laja_districts = all); use"
                " --irrigation-option laja_districts=plp for PLP parity.",
                ", ".join(blank),
            )

    def _compute_district_flow_rights(
        self,
        cost_irr_ns: float,
    ) -> list[dict[str, Any]]:
        """Pre-compute district withdrawal FlowRight entities.

        Returns a list of dicts ready for JSON serialization.
        Districts × categories, skipping zero-allocation entries.

        ``cost_irr_ns`` is the (possibly auto-derived) Laja-main fail
        cost in ``$/(m³/s·h)``.  Per-district fail costs are then
        computed as either:

        * ``resolver.fail_cost(cascade_pf(district_injection))`` when the
          resolver is active and the district has an explicit
          ``injection`` central, or
        * the legacy ``cost_irr_ns × district["cost_factor"]`` fallback
          (which under the resolver still uses the auto-derived
          ``cost_irr_ns`` value rather than the PLP one — so the
          per-district scaling composes coherently with the energy
          anchor).
        """
        cfg = self._cfg
        resolver = self._water_value_resolver
        resolver_active = (
            resolver is not None and resolver.is_active and not self._pin_plp_costs()
        )
        demands = {
            "1o_reg": cfg["demand_1o_reg"],
            "2o_reg": cfg["demand_2o_reg"],
            "emergencia": cfg["demand_emergencia"],
            "saltos": cfg["demand_saltos"],
        }
        seasonal_keys = {
            "1o_reg": "seasonal_1o_reg",
            "2o_reg": "seasonal_2o_reg",
            "emergencia": "seasonal_emergencia",
            "saltos": "seasonal_saltos",
        }
        pct_keys = {
            "1o_reg": "pct_1o_reg",
            "2o_reg": "pct_2o_reg",
            "emergencia": "pct_emergencia",
            "saltos": "pct_saltos",
        }

        # Netted primary demand (PLP GetQsLajaM re-sets QPRiego):
        # with the static-filtration approximation (QDefAbanico = 0)
        # the primary delivery collapses to
        # min(gross primary, hoya-intermedia + filtration) — Lago
        # releases only cover the tributary/filtration deficit.
        # Applied to the 1o_reg category only (PLP nets QPRiego;
        # QN/QE/QS stay gross), and only when plp2gtopt supplied the
        # inflow means.
        q_hoya = self._hoya_series()
        qfilt = float(cfg.get("filtracion_laja", 0.0))
        primary_layers = self._primary_layers(qfilt)
        primary_rows: list[dict[str, Any]] = []

        result: list[dict[str, Any]] = []
        categories_by_district: dict[str, list[str]] = {}
        for district in cfg["districts"]:
            for category, demand_base in demands.items():
                pct = district[pct_keys[category]]
                if pct <= 0 and demand_base <= 0:
                    continue

                seasonal = self._hydro_to_stage_schedule(cfg[seasonal_keys[category]])
                gross_values = self._category_stage_demand(
                    category, [demand_base * s for s in seasonal]
                )
                seasonal = [
                    (g / demand_base) if demand_base else 0.0 for g in gross_values
                ]
                target_values = [pct * g for g in gross_values]
                if (
                    category == "1o_reg"
                    and q_hoya
                    and self._stage_parser is not None
                    and cfg.get("enable_netted_targets", True)
                ):
                    stages = self._get_stages()
                    for i, stg in enumerate(stages[: len(target_values)]):
                        idx = int(stg.get("number", i + 1)) - 1
                        qh = float(q_hoya[idx]) if idx < len(q_hoya) else 0.0
                        gross = demand_base * seasonal[i]
                        target_values[i] = pct * _netted_primary(gross, qh, qfilt)
                # `target` is the soft kink of the FlowRight; emit scalar
                # or 2D (matches the C++ jvtl_TBRealFieldSched variant).
                target_sched = self._to_tb_sched(target_values)

                fr_name = f"{district['name']}_{category}"
                injection = district.get("injection")
                fail_cost_base = self._district_fail_cost(
                    cost_irr_ns=cost_irr_ns,
                    cost_factor=district["cost_factor"],
                    injection=injection,
                    resolver_active=resolver_active,
                    fr_name=fr_name,
                )
                # PLP modulates the retiro deficit penalty by month:
                # CRiegoNSEta = CRiegoNS × FactMenCRiegoNS(mes)
                # (leelajam.f:221-229) before the per-retiro FRiegoCost
                # factor is applied — so the emitted fcost is a stage
                # schedule, not a flat scalar.
                fail_cost = self._monthly_cost_schedule(
                    fail_cost_base, cfg["monthly_cost_irr_ns"]
                )
                # Emit the canonical `target` / `fcost` keys (the gtopt
                # FlowRight binding still accepts the legacy `discharge` /
                # `fail_cost` aliases, but only re-emits the canonical
                # names on round-trip).
                fr_district: dict[str, Any] = {
                    "name": fr_name,
                    "purpose": "irrigation",
                    "direction": -1,
                    "target": target_sched,
                    "fcost": fail_cost,
                }
                uniform = self._variant["laja_delivery_shape"] == "stage_uniform"
                if uniform:
                    # One delivery flow for the whole stage; its deficit is
                    # the same in every block and on the average.
                    fr_district["flow_mode"] = "stage_uniform"
                elif self._variant["laja_district_deficit"] == "stage_average":
                    # PLP books one deficit per retiro on the stage
                    # average (genpdlajam.f:302-303, cost :356): the
                    # average is capped by the target, the blocks are
                    # free.  No demand: the right stays closed.
                    fr_district["use_average"] = True
                    fr_district["fmax"] = self._to_tb_sched(
                        [PLP_UNBOUNDED_FLOW if v > 0.0 else 0.0 for v in target_values]
                    )
                if category == "1o_reg" and primary_layers and pct > 0:
                    # laja_primary_target = hydrology: PLP re-sets QPRiego
                    # = min(QP, QFiltHist + QHoya) per simulation
                    # (genpdlajam.f:448-467) and books the retiro deficit
                    # qrhr against it (rows :302-309).  The demand moves
                    # with each scenario's inflow, so it is a row on the
                    # laja_qpr carrier, not a fixed target: delivered +
                    # deficit >= pct x qpr, the deficit priced like the
                    # target's fcost (target 0 + negative uvalue).
                    open_sched = self._to_tb_sched(
                        [PLP_UNBOUNDED_FLOW if v > 0.0 else 0.0 for v in target_values]
                    )
                    for key in ("target", "fcost", "use_average"):
                        fr_district.pop(key, None)
                    fr_district["fmax"] = open_sched
                    deficit_name = f"{fr_name}_deficit"
                    fail_values = [
                        fail_cost_base * f
                        for f in self._hydro_to_stage_schedule(
                            cfg["monthly_cost_irr_ns"]
                        )
                    ]
                    result.append(
                        {
                            "name": deficit_name,
                            "purpose": "irrigation",
                            "direction": -1,
                            "target": 0.0,
                            "uvalue": self._to_tb_sched([-v for v in fail_values]),
                            "fmax": open_sched,
                        }
                    )
                    primary_rows.append(
                        {
                            "name": fr_name,
                            "deficit": deficit_name,
                            "pct": float(pct),
                        }
                    )
                else:
                    self._apply_district_rule(fr_district, category, target_values)
                anchor_junction = district.get("anchor_junction")
                if anchor_junction and cfg.get("enable_physical_anchoring", True):
                    # Pure irrigation withdrawal (no diversion central,
                    # e.g. RieTucapel): each category withdraws
                    # consumptively at the district's own junction.
                    fr_district["junction_a"] = anchor_junction
                elif injection and "anchor_flow_right" not in district:
                    # Legacy junction coupling — superseded by the
                    # dist_anclaje_* physical-offtake anchor when the
                    # converter found the district's diversion.
                    fr_district["junction_a"] = injection
                result.append(fr_district)
                categories_by_district.setdefault(district["name"], []).append(fr_name)

        # Expose the emitted names to the .tampl renderer (it renders
        # from the raw config): the attribution cap sums exactly the
        # district FlowRights that were actually created, and the
        # dist_anclaje_* constraints need the per-district breakdown.
        deficits = {row["deficit"] for row in primary_rows}
        self._cfg["district_fr_names"] = [
            fr["name"] for fr in result if fr["name"] not in deficits
        ]
        self._cfg["district_categories"] = categories_by_district
        self._cfg["primary_layers"] = primary_layers if primary_rows else []
        self._cfg["primary_rows"] = primary_rows

        return result

    def _district_fail_cost(
        self,
        *,
        cost_irr_ns: float,
        cost_factor: float,
        injection: Any,
        resolver_active: bool,
        fr_name: str,
    ) -> float:
        """Compute the fail_cost for one district FlowRight.

        Resolution order:

        1. **Resolver active + injection set** — look up the injection
           central by name.  When found, return
           ``resolver.fail_cost(cascade_pf(injection_number))``.
        2. **Resolver active + no injection** — fall back to the
           ``cost_irr_ns × cost_factor`` formula (where ``cost_irr_ns``
           was already auto-derived from the Laja main cascade).
        3. **Resolver inactive / unset** — pure legacy
           ``cost_irr_ns × cost_factor`` (PLP value × per-district factor).
        """
        legacy = float(cost_irr_ns) * float(cost_factor)
        if not resolver_active or not injection:
            return legacy
        resolver = self._water_value_resolver
        number = self._resolved_central_number(str(injection))
        if number is None:
            _logger.info(
                "auto-water-fail-cost: laja district %s injection %r"
                " not in resolver index; falling back to factor=%g.",
                fr_name,
                injection,
                cost_factor,
            )
            return legacy
        cascade_pf = resolver.cascade_lost_pf(number)
        new_value = float(resolver.fail_cost(cascade_pf))
        _logger.info(
            "auto-water-fail-cost: laja district %s fail_cost = %g"
            " (was %g, cascade_pf=%g at %s)",
            fr_name,
            new_value,
            legacy,
            cascade_pf,
            injection,
        )
        return new_value
