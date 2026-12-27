# -*- coding: utf-8 -*-

"""Maule irrigation agreement → gtopt entities.

Reads a canonical ``maule.json`` agreement description (the Stage-1 product
of ``plp2gtopt`` or hand-authored) and produces:

* ``FlowRight`` entries (electric, irrigation, mixed, La Invernada
  branches, Resolution 105 ecological flow, district withdrawals).
* ``VolumeRight`` entries (rights buckets + economy trackers + La
  Invernada economy).
* ``UserConstraint`` entries (zone partition balances, district shares).
* A companion ``maule.pampl`` file containing the named sets and
  parameters.

Machicura-model variants
------------------------

The agreement supports two topology variants for Central Machicura.
Selection follows a three-level priority order so every downstream
consumer — tests, hand-authored JSON, and the full pipeline — gets a
deterministic answer without a CLI flag:

1. **Explicit override** — if ``cfg["machicura_model"]`` is set (either
   to ``"pasada"``/``"run-of-river"`` or ``"embalse"``/``"reservoir"``),
   that value wins.  Used by hand-authored fixtures and tests that want
   to pin the variant regardless of the surrounding gtopt case.

2. **Reservoir auto-detection** — otherwise, when
   ``options["reservoir_names"]`` contains the resolved
   ``junction_retiro`` (by default ``"MACHICURA"``, or the
   ``downstream`` field of the PLP COLBUN extraction entry when
   present in ``cfg["extrac_entries"]``), the ``embalse`` variant is
   selected.  This lets ``gtopt_expand`` detect a MACHICURA
   reservoir in the actual gtopt case — e.g. the planning JSON that
   plp2gtopt emits next to ``maule.json`` when ``--ror-as-reservoirs``
   promoted MACHICURA to a daily-cycle reservoir.  The CLI populates
   ``reservoir_names`` automatically from a sibling planning file.

3. **Default** — otherwise ``pasada`` (PLP-compatible, no downstream
   reservoir).  Safe fallback for cases that carry no planning JSON
   (synthetic fixtures, constraint-only tests, documentation snippets).

The two variants are:

* ``"pasada"`` (English synonym ``"run-of-river"``): historical
  PLP-compatible variant.  Machicura is a pass-through junction
  (pasada semantics, no volumetric balance of its own) and the
  retiros of riego and Res 105 are implicitly anchored at the Colbun
  reservoir.  Uses ``templates/maule.tson`` and ``templates/maule.tampl``.

* ``"embalse"`` (English synonym ``"reservoir"``): full physical variant.
  Machicura is modelled as a daily-cycle reservoir aguas abajo of Colbun
  and the three riego/Res 105 FlowRights carry an explicit ``junction``
  reference to it.  Uses ``templates/maule_machicura.tson`` and
  ``templates/maule_machicura.tampl``.

The ``embalse`` variant additionally requires:

* ``junction_retiro``: name of the downstream junction (auto-resolved from
  ``extrac_entries`` if present — matches the ``downstream`` field of the
  PLP COLBUN extraction entry — or defaults to ``"MACHICURA"``).
* ``machicura_vmax``: useful regulation volume [hm³] (default 12.0).
* ``machicura_capacity``: installed capacity [MW] (default 95.0).
* ``machicura_qmax``: turbine max flow [m³/s] (default 280.0).
* ``machicura_prod_factor``: production factor [MW/(m³/s)] (default 0.327).

This is the canonical Stage-2 transform in the irrigation pipeline (see
``project_irrigation_pipeline.md``).  Stage 1 (``plp2gtopt``) converts
``plpmaulen.dat`` to ``maule.json``; Stage 3 (``gtopt``) consumes the
entities the same way it consumes any other JSON/PAMPL input.

``maule.json`` schema
---------------------

A flat dict mirroring the field set produced by ``MauleParser`` (see
``scripts/plp2gtopt/maule_parser.py``).  Required keys include
``central_colbun``, ``central_invernada``, the three-zone volume
thresholds (``v_reserva_extraord``, ``v_reserva_ordinaria``), monthly
modulation arrays (``mod_elec_reserva``, ``pct_riego_mensual``,
``caudal_res105``), penalty/cost fields (``costo_embalsar``,
``costo_no_embalsar``, ``costo_canelon``, ``penalizador_1``,
``costo_riego_ns_*``), the initial bucket levels (``v_*_ini``) and the
``districts`` list.  See ``MauleParser`` for the authoritative definition.
"""

from __future__ import annotations

import logging
from typing import Any

from gtopt_expand import irrigation_model
from gtopt_expand._base import (
    HYDRO_TO_CALENDAR,
    MONTH_NAMES,
    PLP_UNBOUNDED_FLOW,
    _RightsAgreementBase,
)
from gtopt_expand._base import hydro_month_name as _hydro_month_name
from gtopt_expand._template_engine import render_tson
from gtopt_expand.available_requirement import (
    EXCESS_CARRIER,
    MAULE_CARRIER,
    MAULE_TABLE,
    NO_LIMIT,
    RELEASE_CARRIER,
    RESERVE_COVERAGE,
    carrier,
    irrigation_reserve,
    maule_table,
)
from gtopt_expand.maule_savings import (
    DEFAULT_COSTO_RIEGO_NS_MAULE,
    DEFAULT_COSTO_RIEGO_NS_RES105,
    MauleAgreements2025,
)
from gtopt_expand.operation_table_lp import (
    apply_maule_tables,
    maule_tables_ready,
    table_entity,
)
from gtopt_shared.agreement_files import MONTH_END_LIST, month_ends

_logger = logging.getLogger(__name__)

# PLP HorasMesHid (plpmod.f:24) by calendar month, and FactTiempoH.
_HOURS_PER_MONTH = {
    1: 744.0,
    2: 672.0,
    3: 744.0,
    4: 720.0,
    5: 744.0,
    6: 720.0,
    7: 744.0,
    8: 744.0,
    9: 720.0,
    10: 744.0,
    11: 720.0,
    12: 744.0,
}
_HM3_PER_M3S_H = 0.0036

#: ``maule_undelivered = price`` [USD/hm3].  In the 1x1 dry case 69 000 moves
#: almost no water and 139 000 most of what the data price (278 000) moves.
UNDELIVERED_PRICE_USD_HM3 = 140000.0
#: ``none`` / ``reserve`` [USD/hm3]: only breaks ties, so that water worth
#: the same elsewhere goes to the irrigation.  Ten times the spill O&M cost
#: of the converters (0.1 USD/hm3): deliver before spilling.
UNDELIVERED_TIEBREAK_USD_HM3 = 1.0

#: dam³ per hm³.  PLP prices Maule volume ledgers per dam³ (``FVol =
#: ScaleVol/FPhi`` on dam³/ScaleVol columns, genpdmaule.f:520,529 with
#: ``etadursc = edur/ScaleVol``, edur = hours × FactTiempoH, :267 and
#: pdmatinv.f:215); gtopt VolumeRight costs are $/hm³.
_DAM3_PER_HM3 = 1000.0
#: Hours in which the reserve_start ledger refills to its full-reserve
#: provision in the normal regime (fill rate = emax / (0.0036 * h)).
RESERVE_FILL_HOURS = 24.0


def _offtake_name(district: str) -> str:
    """FlowRight of a district: ``Rie`` prefix -> ``retiro_`` prefix."""
    return "retiro_" + district[3:] if district.startswith("Rie") else district


class MauleAgreement(_RightsAgreementBase):
    """Stage-2 transform: maule.json → FlowRight/VolumeRight/UserConstraint.

    The JSON entity structure is defined in ``templates/maule.tson``.
    This class pre-computes all dynamic values (schedules, costs, zone
    thresholds) and passes them as template context parameters.

    Args:
        maule_config: Canonical Maule configuration dict (see module
            docstring for the schema).
        stage_parser: Optional stage-parser-shaped object whose ``get_all()``
            yields per-stage dicts with ``number`` and ``month``.  When
            omitted, monthly schedules stay in raw calendar form.
        options: Conversion options dict (e.g. ``last_stage``,
            ``blocks_per_stage``).
    """

    _ARTIFACT = "maule"
    _UID_START = 1000  # avoid collisions with Laja (2000..)

    #: supported ``machicura_model`` values → template stem
    _VARIANT_TEMPLATES: dict[str, str] = {
        "pasada": "maule",
        "embalse": "maule_machicura",
    }

    #: English synonyms accepted for ``machicura_model`` — normalized to the
    #: canonical Spanish keys of ``_VARIANT_TEMPLATES``.
    _VARIANT_SYNONYMS: dict[str, str] = {
        "pasada": "pasada",
        "run-of-river": "pasada",
        "run_of_river": "pasada",
        "embalse": "embalse",
        "reservoir": "embalse",
    }

    def __init__(
        self,
        maule_config: dict[str, Any],
        stage_parser: Any = None,
        options: dict[str, Any] | None = None,
        water_value_resolver: Any = None,
    ):
        super().__init__(
            maule_config,
            stage_parser=stage_parser,
            options=options,
            water_value_resolver=water_value_resolver,
        )

    # ----------------------------------------------------------- variant
    def _machicura_model(self) -> str:
        """Return the active Machicura topology variant.

        Resolution order (first match wins):

        1. ``cfg["machicura_model"]`` — explicit per-case override,
           accepted as either the canonical Spanish keys
           (``pasada``/``embalse``) or the English synonyms
           (``run-of-river``/``reservoir``) via ``_VARIANT_SYNONYMS``.
           Used mainly by hand-authored fixtures and tests.

        2. ``options["reservoir_names"]`` — set/iterable of reservoir
           names coming from the companion gtopt/planning case.  When
           the resolved ``junction_retiro`` (``_resolve_junction_retiro``)
           appears in that set, MACHICURA is physically a daily-cycle
           reservoir in the case, so the ``embalse`` variant is
           selected automatically.  This is how the CLI detects the
           MACHICURA promotion performed by
           ``plp2gtopt --ror-as-reservoirs`` without any explicit flag.

        3. Default ``pasada`` — safe fallback when no information is
           available (synthetic fixtures, constraint-only tests).
        """
        raw = self._cfg.get("machicura_model")
        if raw is not None:
            key = str(raw).strip().lower()
            if key not in self._VARIANT_SYNONYMS:
                raise ValueError(
                    f"unknown machicura_model {raw!r}: "
                    f"expected one of {sorted(self._VARIANT_SYNONYMS)}"
                )
            return self._VARIANT_SYNONYMS[key]

        reservoir_names = self._options.get("reservoir_names")
        if reservoir_names:
            junction_retiro = self._resolve_junction_retiro()
            # Case-insensitive membership check so callers can supply
            # names straight from the planning JSON without worrying
            # about the Spanish/English mixed casing used by PLP.
            lowered = {str(n).strip().lower() for n in reservoir_names}
            if junction_retiro.strip().lower() in lowered:
                return "embalse"

        return "pasada"

    def _template_name(self) -> str:  # noqa: D401
        return self._VARIANT_TEMPLATES[self._machicura_model()]

    def _district_has_slack(self, district: dict[str, Any]) -> bool:
        """PLP HolgRiego flag, plus the offtakes of ``maule_offtake_slack``.

        ``maule_offtake_slack = sur123scdz`` (opt-in, not PLP) gives the
        Sur123SCDZ offtake the same priced deficit as the flagged ones:
        without it, an offtake that cannot be served (COLBUN out in March)
        forces the whole Res. 105 delivery, and every share, to zero.
        That is not enough in the CEN network: RieMolinosOtros (3.26 %) is
        fed only through Sur123SCDZ - San Ignacio.  ``all`` gives the slack
        to every offtake.  ``none`` leaves no slack, except on a flagged
        offtake whose river and canal are unknown (it could not be served).
        """
        if self._variant["maule_offtake_slack"] == "none":
            if not district.get("has_slack") or self._river_offtake(district):
                return False
            self._requirement_unmet(
                "maule: %s keeps its priced deficit: its river inflow or canal"
                " capacity is unknown (maule_offtake_slack = none)",
                district.get("name"),
            )
            return True
        if district.get("has_slack") or self._variant["maule_offtake_slack"] == "all":
            return True
        name = str(district.get("name", "")).strip().lower()
        return (
            self._variant["maule_offtake_slack"] == "sur123scdz"
            and name.removeprefix("rie") == "sur123scdz"
        )

    def _requirement_unmet(self, message: str, *args: object) -> None:
        """Report case data the agreement cannot work with.

        ``agreement_requirements = error`` makes it critical: the conversion
        stops and no case is written.
        """
        if self._variant["agreement_requirements"] == "error":
            raise ValueError(
                message % args
                + "  (agreement_requirements = error: no case is written)"
            )
        _logger.warning(message, *args)

    def _check_colbun_in_service(self) -> None:
        """Requirement: not met when COLBUN is out in a stage with a Res. 105 flow.

        The offtakes stay hard: Sur 123 gets no water, so the exact shares
        cancel the delivery.  The maintenance data has to change, not the
        irrigation.
        """
        if self._variant["maule_offtake_slack"] == "all":
            return
        flows = self._res105_stage_values()
        out = [
            s
            for s in self._cfg.get("colbun_out_stages") or []
            if 0 < s <= len(flows) and flows[s - 1] > 0
        ]
        if out and self._cfg.get("offtakes_available"):
            fed = [d for d in self._cfg["districts"] if d.get("fed_by_colbun")]
            if fed:
                wet = [
                    int(st.get("number", i + 1))
                    for i, st in enumerate(self._get_stages())
                    if int(st.get("number", i + 1)) not in out
                ]
                for district in fed:
                    district.update(dry_stages=out, wet_stages=wet)
                _logger.warning(
                    "maule: COLBUN is out of service (Pmax 0 in plpmance.dat) in"
                    " %d stage(s) with Res. 105 irrigation: %s.  No water reaches"
                    " %s there; the other offtakes keep their shares",
                    len(out),
                    ", ".join(str(s) for s in out[:12]) + (", ..." if out[12:] else ""),
                    ", ".join(str(d["name"]) for d in fed),
                )
                return
        if out:
            self._requirement_unmet(
                "maule: COLBUN is out of service (Pmax 0 in plpmance.dat) in %d"
                " stage(s) with Res. 105 irrigation: %s.  Sur 123 gets no water"
                " there and the whole Res. 105 delivery falls to 0.  Fix the"
                " maintenance: move it from March to April, or split it by unit"
                " so that one unit stays in service",
                len(out),
                ", ".join(str(s) for s in out[:12]) + (", ..." if out[12:] else ""),
            )

    def _river_offtake(self, district: dict[str, Any]) -> bool:
        """The offtake takes min(share, canal, river inflow), with no slack."""
        return (
            self._variant["maule_offtake_slack"] == "none"
            and bool(district.get("river_flow_refs"))
            and district.get("canal_fmax") is not None
        )

    def _res105_stage_values(self) -> list[float]:
        """Res. 105 flow [m³/s] of every stage (``QRiego105``)."""
        cfg = self._cfg
        values = [float(v) for v in cfg["caudal_res105"]]
        if self._stage_parser is None:
            return [float(v) for v in self._hydro_to_stage_schedule(values)]
        return self._stage_monthly_values(
            values, "caudal_res105_manual", "n_agnos_res105_manual"
        )

    def _resolve_junction_retiro(self) -> str:
        """Resolve the downstream junction name for the machicura variant.

        Looks up ``cfg["extrac_entries"]`` (Stage-1 output of
        ``plpextrac.dat``) for a COLBUN entry and returns its ``downstream``
        field.  Falls back to ``cfg["junction_retiro"]`` or ``"MACHICURA"``
        so hand-authored fixtures can override the PLP default.
        """
        cfg = self._cfg
        override = cfg.get("junction_retiro")
        if override:
            return str(override)

        extrac_entries = cfg.get("extrac_entries") or []
        central_colbun = str(cfg.get("central_colbun", "")).upper()
        for entry in extrac_entries:
            name = str(entry.get("name", "")).upper()
            if name in (central_colbun, "COLBUN"):
                downstream = entry.get("downstream")
                if downstream:
                    return str(downstream)

        return "MACHICURA"

    def _monthly_fmax_schedule(
        self,
        monthly_pcts: list[float],
        base_flow: float,
    ) -> float | list[list[float]]:
        """Build per-stage-block fmax from monthly percentage × base flow.

        Returns a scalar if all stages have the same value, otherwise a
        2D ``[[v]*nblocks for v in values]`` list compatible with
        ``OptTBRealFieldSched`` (per-stage-block).  `FlowRight.fmax` is
        a 2D field (re-widened from 1D in the 2026-05 type-widening
        agent so per-stage-block parquet round-trips no longer warn).
        """
        monthly_flows = [pct / 100.0 * base_flow for pct in monthly_pcts]
        schedule = self._hydro_to_stage_schedule(monthly_flows)
        return self._to_tb_sched(schedule)

    def _stage_monthly_values(
        self,
        default_hydro: list[float],
        manual_key: str,
        n_manual_key: str,
    ) -> list[float]:
        """Per-stage values of a hydro-month array with PLP manual years.

        PLP keeps a ``(month, year)`` table initialised from the default
        12-value array and overwritten, for the first ``NYear`` years, by
        the manual rows of ``plpmaulen.dat`` (``PRiegoMauleAnual`` /
        ``QRiego105Anual``, genpdmaule.f:1670-1736); stages look the
        table up by their ``plpeta.dat`` year.  ``manual_key`` holds
        either one 12-value row (legacy canonical JSON) or a list of
        rows (one per manual year).  Without stage metadata the raw
        hydro-month array is returned.
        """
        cfg = self._cfg
        raw_manual = cfg.get(manual_key) or []
        if raw_manual and not isinstance(raw_manual[0], (list, tuple)):
            raw_manual = [raw_manual]
        n_manual = min(int(cfg.get(n_manual_key, 0) or 0), len(raw_manual))
        if self._stage_parser is None:
            return [float(v) for v in default_hydro]
        values: list[float] = []
        for stage in self._get_stages():
            hydro_idx = (int(stage.get("month", 1)) - 4) % 12
            year = int(stage.get("year", 0) or 0)
            row = raw_manual[year - 1] if 1 <= year <= n_manual else default_hydro
            values.append(float(row[hydro_idx]))
        return values

    def _pct_riego_stage(self) -> list[float]:
        """Per-stage irrigation percentage [%] (PRiegoMauleAnual)."""
        return self._stage_monthly_values(
            [float(v) for v in self._cfg["pct_riego_mensual"]],
            "pct_riego_manual",
            "n_agnos_pct_manual",
        )

    def _ledger_context(self) -> dict[str, Any]:
        """Depletion-ledger values of the Maule rights counters.

        PLP keeps the electric/irrigation spending as UP-counters
        (``IVMGEMF/IVMGEAF/IVMGRTF = prev + dur·q`` capped by
        ``IVMDEMT/IVMDEAT/IVMDRTT``, genpdmaule.f:269-351) and the
        ``plpmaulen.dat`` initial values are amounts already USED.
        gtopt models every counter as a REMAINING-rights depletion
        ledger (``remaining = cap − used``): the balance row then reads
        ``remaining_t = remaining_{t-1} − dur·q`` with ``remaining ≥ 0``,
        whose dual (the value of one more hm³ of right) is ≥ 0.  An
        up-counter ``used ≤ cap`` carries a ≤ 0 dual that the SDDP state
        propagates as a NEGATIVE water value — the reason this form is
        used.  Never pass the raw "used" value as ``eini``.

        * monthly electric cap ``VDerElecMenMax = GastoElecMenMax ×
          HorasMesHid × 0.0036`` [hm³] (genpdmaule.f:1643-1646) — a
          per-stage ``emax``; ``GastoElecMenMax`` is a RATE [m³/s].
        * ordinary-reserve rights (``IVMDOEF/IVMDORF`` minus
          ``IVMGOEF/IVMGORF``): FijaMaule provisions ``PorcQNIDE/R ·
          (V_util − VReservaExtraord)`` when entering the ordinary
          regime with no rights (genpdmaule.f:802-810) and at every
          January in that regime (:977-987); rights then accrue with
          ``PorcQNIDE/R · QAflMaule`` (rows :300-307).
        """
        cfg = self._cfg
        stages = self._get_stages() if self._stage_parser is not None else []
        rate = float(cfg["gasto_elec_men_max"])
        if stages:
            men_caps = [
                rate * _HOURS_PER_MONTH[int(st.get("month", 1))] * _HM3_PER_M3S_H
                for st in stages
            ]
        else:
            men_caps = [rate * 744.0 * _HM3_PER_M3S_H]
        men_ini = max(men_caps[0] - float(cfg["v_gasto_elec_men_ini"]), 0.0)
        anu_ini = max(
            float(cfg["v_der_elect_anu_max"]) - float(cfg["v_gasto_elec_anu_ini"]),
            0.0,
        )
        riego_ini = max(
            float(cfg["v_der_riego_temp_max"]) - float(cfg["v_gasto_riego_ini"]),
            0.0,
        )

        v_extraord = float(cfg["v_reserva_extraord"])
        v_normal = v_extraord + float(cfg["v_reserva_ordinaria"])
        v_util_min = float(cfg.get("v_util_min", 0.0))
        p_elec = float(cfg["pct_elec_reserva"]) / 100.0
        p_riego = float(cfg["pct_riego_reserva"]) / 100.0
        der_e = float(cfg.get("v_der_rext_elec_ini", 0.0) or 0.0)
        der_r = float(cfg.get("v_der_rext_riego_ini", 0.0) or 0.0)
        used_e = float(cfg.get("v_gasto_rext_elec_ini", 0.0) or 0.0)
        used_r = float(cfg.get("v_gasto_rext_riego_ini", 0.0) or 0.0)
        v_ordinaria = float(cfg["v_reserva_ordinaria"])
        # reserve_start (1947 art. 3b/5b): the ordinary rights are
        # p x (the reserve when the lake enters it) + p x the inflows
        # since; in the normal regime the ledger stands at the
        # full-reserve provision p x VReservaOrdinaria.  accrue (gtopt
        # 2026-11): accrual in every regime, January provision 0 above
        # the reserve.
        reserve_start = self._variant["maule_reserve_ledger"] == "reserve_start"
        v_ini = cfg.get("v_ini_maule")
        if v_ini is not None:
            v_util = float(v_ini) - v_util_min
            if v_util >= v_normal:
                # Normal regime: PLP zeroes the ordinary-reserve ledgers;
                # reserve_start holds the full-reserve provision.
                used_e = used_r = 0.0
                der_e = p_elec * v_ordinaria if reserve_start else 0.0
                der_r = p_riego * v_ordinaria if reserve_start else 0.0
            elif der_e <= 0.0 and der_r <= 0.0:
                reserva = max(v_util - v_extraord, 0.0)
                der_e, der_r = p_elec * reserva, p_riego * reserva
        res_ini_e = max(der_e - used_e, 0.0)
        res_ini_r = max(der_r - used_r, 0.0)
        # January provisioning rule on the absolute Maule volume V:
        # p · (V − v_util_min − VReservaExtraord), 0 below the reserve;
        # above the reserve 0 (accrue) or the full provision
        # p · VReservaOrdinaria (reserve_start, continuous at 581 hm3).
        v_base = v_util_min + v_extraord
        emax_e = p_elec * v_ordinaria
        emax_r = p_riego * v_ordinaria
        riego_max = float(cfg["gasto_riego_max"])
        fill_e = emax_e / (_HM3_PER_M3S_H * RESERVE_FILL_HOURS)
        fill_r = emax_r / (_HM3_PER_M3S_H * RESERVE_FILL_HOURS)
        cfg["ledger_res_ini_elec"] = res_ini_e
        cfg["ledger_res_ini_riego"] = res_ini_r
        cfg["ledger_reserve_start"] = reserve_start
        cfg["ledger_fill_elec"] = fill_e
        cfg["ledger_fill_riego"] = fill_r
        return {
            "men_emax": self._to_tb_sched(men_caps),
            "men_ini": men_ini,
            "anu_ini": anu_ini,
            "riego_ini": riego_ini,
            "res_ini_elec": res_ini_e,
            "res_ini_riego": res_ini_r,
            "res_emax_elec": emax_e,
            "res_emax_riego": emax_r,
            "res_top_elec": emax_e if reserve_start else 0.0,
            "res_top_riego": emax_r if reserve_start else 0.0,
            "res_saving_rate_elec": max(riego_max, fill_e)
            if reserve_start
            else riego_max,
            "res_saving_rate_riego": (
                max(riego_max, fill_r) if reserve_start else riego_max
            ),
            "reserve_start": reserve_start,
            "res_rule_v_base": v_base,
            "res_rule_v_normal": v_util_min + v_normal,
            "p_elec": p_elec,
            "p_riego": p_riego,
        }

    def _cota_425_context(self) -> dict[str, float] | None:
        """PLP Cota 425 rule values, or ``None`` when not applicable.

        Needs the resolved extraction waterway (``extraction_ref_425``,
        injected by plp2gtopt from ``IExtr425``) and ``Vol425 > 0``.
        """
        cfg = self._cfg
        volume = float(cfg.get("v_cota_425", 0.0) or 0.0)
        if volume <= 0.0:
            return None
        if not cfg.get("extraction_ref_425"):
            _logger.warning(
                "maule: Cota 425 rule (IExtr425=%s, Vol425=%g hm3) has no"
                " resolved COLBUN extraction waterway — the rule is NOT"
                " applied.",
                cfg.get("idx_extrac_colbun_425"),
                volume,
            )
            return None
        return {"volume": volume, "qmax": float(cfg.get("qmax_425", 0.0) or 0.0)}

    @property
    def _use_tables(self) -> bool:
        """PLP operation tables drive the values set between stages."""
        return (
            self._variant["operation_tables"] == "tables"
            and self._stage_parser is not None
            and bool(self._cfg.get("q_hoya_inter_maule"))
            and maule_tables_ready(self._cfg)
        )

    @property
    def _offtakes_available(self) -> bool:
        """The Res. 105 delivery is a hard requirement, with no price."""
        cfg = self._cfg
        if (
            self._variant["offtake_requirement"] != "available"
            or not self.balance_cost
            or self._machicura_model() != "pasada"
        ):
            return False
        if not (
            self._use_tables
            and cfg.get("anchor_gen_ref_maule")
            and cfg.get("anchor_gen_ref_invernada")
        ):
            _logger.warning(
                "maule: offtake_requirement = available needs the operation"
                " tables and the generation flows of both lakes; the Res. 105"
                " shortfall keeps its price"
            )
            return False
        return True

    def _convenio_stages(self, res105_values: list[float]) -> list[int]:
        """Stages whose 1947 curve (art. 2) tops the Res. 105 one.

        Only there can the 1947 deficit exist without a Res. 105 shortfall:
        with ``u = qdrah - qter`` and ``qdrah >= QDefRiego - qinv``, a
        positive ``u`` means ``hoya + qinv + qter < C`` (the 1947 curve), so
        the Armerillo flow, and with it qa105, is at least ``D - C + u``
        short of the Res. 105 curve ``D``: ``C <= D`` gives shortfall >= u.
        """
        if self._stage_parser is None:
            return []
        riego_max = float(self._cfg["gasto_riego_max"])
        return [
            int(stage.get("number", i + 1))
            for i, (stage, pct, curve) in enumerate(
                zip(self._get_stages(), self._pct_riego_stage(), res105_values)
            )
            if pct / 100.0 * riego_max > curve + 1e-9
        ]

    def _irrigation_reserve_stage(self) -> list[float] | None:
        """Stock for the coming irrigation, per stage [hm3].

        ``None`` when ``maule_undelivered`` is not ``reserve`` or the data
        are missing (a warning says so).
        """
        cfg = self._cfg
        if self._variant["maule_undelivered"] != "reserve":
            return None
        curve = self._lake_supply_stage()
        series = {
            key: cfg.get(f"{key}_by_hydrology")
            for key in ("q_hoya", "q_invernada", "q_maule")
        }
        needed = [*series.values(), cfg.get("invernada_tunnel_cap")]
        needed.append(cfg.get("v_max_invernada"))
        if not all(needed) or cfg.get("v_min_invernada") is None:
            _logger.warning(
                "maule: maule_undelivered = reserve needs the inflows of the"
                " basin and of both lakes and the volumes and tunnel of La"
                " Invernada; no water is kept for the irrigation"
            )
            return None
        share = float(cfg["pct_riego_reserva"]) / 100.0
        coverage = float(self._variant.get("maule_reserve_coverage", RESERVE_COVERAGE))
        if not 0.0 <= coverage <= 1.0:
            raise ValueError(f"maule_reserve_coverage {coverage:g} is not in [0, 1]")
        return irrigation_reserve(
            curve,
            self._stage_hours(len(curve)),
            [
                (basin, [a + share * b for a, b in zip(own, lake, strict=True)])
                for basin, own, lake in zip(
                    series["q_hoya"] or [],
                    series["q_invernada"] or [],
                    series["q_maule"] or [],
                    strict=True,
                )
            ],
            coverage,
        )

    def _requirement_table(
        self, tables: list[dict[str, Any]], per_stage: dict[str, Any]
    ) -> None:
        """Append ``maule_exigible`` and its carriers (offtakes available)."""
        savings = (self._cfg.get("maule_savings") or {}).get("savings") or {}
        stages = self._get_stages()[: len(per_stage["q_res105"])]
        uids = [int(st.get("number", i + 1)) for i, st in enumerate(stages)]
        room = savings.get("res105_room") or {}
        saved = savings.get("dep_mandatory") or {}
        curve = [
            min(float(q), room.get(uid, float(q)))
            for uid, q in zip(uids, per_stage["q_res105"])
        ]
        reserve = self._irrigation_reserve_stage()
        if reserve is not None:
            per_stage = {**per_stage, "riego_futuro": reserve}
            self._cfg["irrigation_reserve"] = True
            self.flow_rights.append(carrier(RELEASE_CARRIER, f"{MAULE_TABLE}.q_libre"))
        rivers = [d for d in self._cfg["districts"] if self._river_offtake(d)]
        names = {_offtake_name(str(d["name"])) for d in rivers}
        taken = [0.0] * len(uids)
        for fr in self.flow_rights:
            if fr["name"] in names:
                fmax = fr["fmax"]
                for i in range(len(uids)):
                    top = fmax[i] if isinstance(fmax, list) else fmax
                    taken[i] += max(top) if isinstance(top, list) else float(top)
        table = maule_table(
            {
                "river_offtake_flows": [
                    f for d in rivers for f in d["river_flow_refs"]
                ],
                "river_offtake_rest": self._cfg["river_offtake_rest"],
                **self._cfg,
                "shortage_spread": self._variant["maule_shortage_spread"] == "season",
                "lake_covers_res105": self._lake_covers_res105,
            },
            {
                **per_stage,
                "q_res105": curve,
                "q_ahorro": [saved.get(uid, 0.0) for uid in uids],
                "d_rio": taken,
            },
        )
        caps = (savings.get("deficit") or {}).get("by_stage") or {}
        if caps:
            # A25 par. 4.b: the agreed maximum of a deficit season.
            table["per_stage"]["tope"] = [caps.get(u, (NO_LIMIT,))[0] for u in uids]
            table["per_stage"]["tope_pend"] = [
                caps[u][1] if u in caps else 0.0 for u in uids
            ]
            table["inputs"]["lmaule_1sep"] = {"right_in": "maule_vol_lmaule_1sep"}
            table["outputs"][-1]["expr"] = (
                f"max(min({table['outputs'][-1]['expr']},"
                " tope + tope_pend * lmaule_1sep - ahorro), 0)"
            )
        self.flow_rights.append(carrier(MAULE_CARRIER, f"{MAULE_TABLE}.q_res105"))
        self.flow_rights.append(carrier(EXCESS_CARRIER, f"{MAULE_TABLE}.q_exceso"))
        if self._cfg.get("convenio_stages"):
            table["outputs"].append(
                {
                    "name": "q_convenio",
                    "expr": "min(friego * riego_max, q_paso + min(q_lago, q_deficit))",
                }
            )
            self.flow_rights.append(
                carrier("maule_convenio_exigible", f"{MAULE_TABLE}.q_convenio")
            )
        # La Invernada passes its inflow on in a deficit stage (1947 art. 8);
        # what the tunnel cannot carry stays free (invernada_exceso), so the
        # storing slack is closed there and needs no price.
        for fr in self.flow_rights:
            if fr["name"] == "invernada_embalsar" and self._cfg.get(
                "invernada_embalsar_table"
            ):
                for key in ("fmax", "target", "uvalue"):
                    fr.pop(key, None)
                fr["fmax_table"] = "maule_invernada.max_sin_deficit"
        entity = table_entity(table)
        tables.append(entity)

    def _operation_tables(self) -> list[dict[str, Any]]:
        if not self._cfg.get("use_operation_tables"):
            return []
        cfg = self._cfg
        first_year = int(cfg.get("ano_mod_auto", 0) or 0)
        monthly = {
            key: self._hydro_to_stage_schedule([float(v) for v in cfg[source]])
            for key, source in (
                ("vol_acum", "vol_acum_riego_temp"),
                ("dias_acum", "dias_acum_temp"),
            )
        }
        per_stage: dict[str, Any] = {
            "friego": [p / 100.0 for p in self._pct_riego_stage()],
            MONTH_END_LIST: month_ends(
                [int(st.get("month", 1)) for st in self._get_stages()]
            ),
            "q_res105": self._stage_monthly_values(
                [float(v) for v in cfg["caudal_res105"]],
                "caudal_res105_manual",
                "n_agnos_res105_manual",
            ),
            "ano_vigente": [
                float(int(stage.get("year", 0) or 0) >= first_year)
                for stage in self._get_stages()
            ],
            **monthly,
        }
        tables = apply_maule_tables(
            cfg,
            per_stage,
            self.flow_rights,
            self.volume_rights,
            flow_cap=PLP_UNBOUNDED_FLOW,
        )
        if cfg.get("offtakes_available"):
            self._requirement_table(tables, per_stage)
        return tables

    def _qdef_riego_layers(
        self, *, force: bool = False, prefix: str = "maule_qdef_riego"
    ) -> list[dict[str, Any]]:
        """Carriers of PLP ``QDefRiego`` driven by each hydrology's inflow.

        ``force`` builds them whatever ``maule_deficit_inflow`` says (the
        per-hydrology irrigation cap, ``maule_irrigation_cap_inflow =
        hydrology``); ``prefix`` names the carriers.

        ``maule_deficit_inflow = hydrology``: the floor of the carrier is
        ``max(friego * GastoRiegoMax - inflow, 0)`` as an inflow rule
        (stage mean of the hoya-intermedia Flows), so every scenario and
        aperture gets its own deficit (GetQsMaule, genpdmaule.f:597-634).
        The rule is keyed by calendar month; the stages of a manual year
        (``pct_riego_manual``) whose percentage differs go to another
        carrier.  Empty with the ``mean`` variant or without the data.
        """
        cfg = self._cfg
        refs = list(cfg.get("hoya_flow_refs") or [])
        if (
            (self._variant["maule_deficit_inflow"] != "hydrology" and not force)
            or self._stage_parser is None
            or not refs
        ):
            return []
        layers: list[tuple[dict[int, float], list[int]]] = []
        stages = self._get_stages()
        # The cap leaves room for what the lake may complete; the deficit of
        # the 1947 agreement itself keeps its own table.
        curve = self._lake_supply_stage() if force else self._riego_curve_stage()
        # Latest stages first: the first carrier holds the automatic
        # monthly curve, the manual years fall into the next ones.
        for i in reversed(range(len(curve))):
            month = int(stages[i]["month"])
            number = int(stages[i].get("number", i + 1))
            for months, numbers in layers:
                if months.setdefault(month, curve[i]) == curve[i]:
                    numbers.insert(0, number)
                    break
            else:
                layers.append(({month: curve[i]}, [number]))
        return [
            {
                "name": prefix + (f"_{k}" if k > 1 else ""),
                "row": "maule_deficit_cubierto" + (f"_{k}" if k > 1 else ""),
                "stages": numbers,
                "fmax": PLP_UNBOUNDED_FLOW,
                "rule": {
                    "axis": "inflow",
                    "flows": refs,
                    "aggregate": "stage_mean",
                    "floor": 0.0,
                    "segments": [
                        {
                            "volume": 0.0,
                            "slope": -1.0 if months[m] > 0.0 else 0.0,
                            "constant": months[m],
                            "months": [MONTH_NAMES[m - 1]],
                        }
                        for m in sorted(months)
                    ],
                },
            }
            for k, (months, numbers) in enumerate(layers, start=1)
        ]

    def _irrigation_cap_carriers(
        self, qdef: list[float] | None, qdef_layers: list[dict[str, Any]]
    ) -> dict[str, Any]:
        """Carriers of the ``maule_irrigation_cap = deficit`` row.

        ``maule_irrigation_cap_inflow``:

        * ``mean`` — ``QDefRiego`` of the mean hydrology, one pinned
          series per stage (``maule_qdef_tope``; the deficit carrier
          ``maule_qdef_riego`` itself when it is the pinned one);
        * ``hydrology`` — ``QDefRiego`` of each scenario and aperture
          (PLP GetQsMaule, genpdmaule.f:597-634): carriers pinned by an
          inflow ``fmin_rule`` and the same ``fmax_rule`` (FlowRight
          ``fmax_rule``, gtopt C++ 2026-12-22), one per month layer.

        Returns ``{"layers": [...], "mean": <carrier name> | None,
        "mean_schedule": ...}``; both empty when the cap is off or the
        data are missing.
        """
        out: dict[str, Any] = {"layers": [], "mean": None}
        self._cfg.pop("qdef_tope_mean", None)
        if self._variant["maule_irrigation_cap"] != "deficit":
            return out
        if self._variant["maule_irrigation_cap_inflow"] == "hydrology":
            layers = self._qdef_riego_layers(force=True, prefix="maule_qdef_tope")
            for layer in layers:
                layer["row"] = layer["name"].replace(
                    "maule_qdef_tope", "maule_deficit_tope"
                )
            if layers:
                out["layers"] = layers
                return out
            _logger.warning(
                "maule: maule_irrigation_cap_inflow = hydrology needs the"
                " hoya-intermedia Flow references; the mean QDefRiego is"
                " used for the cap."
            )
        if qdef is None:
            return out
        if self._lake_covers_res105:
            q_hoya = self._cfg.get("q_hoya_inter_maule") or []
            supply = self._lake_supply_stage()
            inflow = [*map(float, q_hoya), *([0.0] * len(supply))]
            tope = [max(s - q, 0.0) for s, q in zip(supply, inflow)]
        else:
            tope = qdef
        if not qdef_layers and tope == qdef:
            out["mean"] = "maule_qdef_riego"
        else:
            out["mean"] = "maule_qdef_tope"
            self._cfg["qdef_tope_mean"] = self._to_tb_sched(tope)
        return out

    @property
    def _lake_covers_res105(self) -> bool:
        """The lake completes the Res. 105 curve, not only the 1947 table."""
        return self._variant["maule_lake_supply"] == "res105"

    def _riego_curve_stage(self) -> list[float]:
        """1947 art. 2 table per stage [m3/s]: PRiegoMaule x GastoRiegoMax."""
        gmax = float(self._cfg["gasto_riego_max"])
        return [p / 100.0 * gmax for p in self._pct_riego_stage()]

    def _res105_curve_stage(self) -> list[float]:
        """Res. 105 curve per stage [m3/s], manual years included."""
        return self._stage_monthly_values(
            [float(v) for v in self._cfg["caudal_res105"]],
            "caudal_res105_manual",
            "n_agnos_res105_manual",
        )

    def _lake_supply_stage(self) -> list[float]:
        """Flow up to which the lake may complete the river [m3/s].

        ``maule_lake_supply = res105``: the larger of the 1947 table and the
        Res. 105 curve in the months of the irrigation season (a 1947 value
        above 0; PLP TipoEtaDR), 0 out of it.
        """
        table = self._riego_curve_stage()
        if not self._lake_covers_res105:
            return table
        return [
            max(c, r) if c > 0.0 else 0.0
            for c, r in zip(table, self._res105_curve_stage(), strict=True)
        ]

    def _qdef_riego_stage(self) -> list[float] | None:
        """Per-stage PLP ``QDefRiego = max(friego·GastoRiegoMax − QHoyaInter, 0)``.

        GetQsMaule (genpdmaule.f:640-656).  ``None`` without stage
        metadata or without the hoya-intermedia series.
        """
        cfg = self._cfg
        q_hoya = cfg.get("q_hoya_inter_maule")
        if self._stage_parser is None or q_hoya is None:
            return None
        pct = self._pct_riego_stage()
        gmax = float(cfg["gasto_riego_max"])
        return [
            max(
                pct[i] / 100.0 * gmax - (float(q_hoya[i]) if i < len(q_hoya) else 0.0),
                0.0,
            )
            for i in range(len(pct))
        ]

    def _invernada_context(self) -> dict[str, Any]:
        """Template values of the La Invernada level rule.

        PLP (FijaMaule, genpdmaule.f:861-911; GetQsMaule :640-656)
        classifies each stage: ``FInvernDesemb`` (deficit — no storing
        allowed) when ``QDefRiego = max(QRiego − QHoyaInter, 0)`` exceeds
        the Invernada filtration, or when ``QHoyaInter + QAflInvern`` is
        below ``friego · GastoMauleMin``.  Deficit stages enable
        ``qidn`` and close ``qisd``; the others do the opposite.  The
        hard IQNINV / IQRNIN rows are emitted only for the deficit
        stages and only when ``RelaxInvern`` is false (with it the PLP
        row is deactivated, see the template).

        The flow terms of the classification are the per-stage means of
        the hydrologies (``q_hoya_inter_maule`` / ``q_afl_invernada``,
        injected by plp2gtopt) and ``filtracion_invernada`` [m³/s] — the
        same scenario-invariant approximation the Laja ``qdefm`` carrier
        uses (gtopt FlowRight bounds have no scenario axis).
        """
        cfg = self._cfg
        qmax = float(cfg.get("qmax_invernada", 200.0))
        # invernada_rule: ``always`` — 1947 art. 8 obliges the release of
        # the natural inflow in deficit seasons, whatever RelaxInvern
        # says; ``plp_flags`` — RelaxInvern = T deactivates the rule and
        # NoDesembInv closes the release above the inflow (qhein) while
        # the ordinary reserve is active (FijaMaule).
        plp_flags = self._variant["invernada_rule"] == "plp_flags"
        relax_flag = bool(cfg.get("relax_invernada", cfg.get("flag_embalsa_1", True)))
        # invernada_relaxation = elastic keeps art. 8 whatever RelaxInvern
        # says: feasibility comes from the spill and the priced slack.
        elastic = self._variant["invernada_relaxation"] == "elastic"
        relax = relax_flag and plp_flags and not elastic
        level_rule = (not relax) and bool(cfg.get("inflow_ref_invernada"))
        if not relax and not level_rule and not relax_flag:
            _logger.warning(
                "maule: RelaxInvern = F but no natural-inflow Flow element"
                " was resolved for central %r — the La Invernada level rule"
                " (PLP IQNINV/IQRNIN) is NOT emitted.",
                cfg.get("central_invernada"),
            )
        elif not level_rule and not plp_flags:
            _logger.info(
                "maule: no natural-inflow Flow element for central %r —"
                " the La Invernada level rule (1947 art. 8) is not emitted.",
                cfg.get("central_invernada"),
            )
        # NoDesembInv (PLP zeroes the qhein coefficient of IQRNIN while
        # the ordinary reserve is active): a gate row on qhein, read from
        # the stage-start Laguna del Maule regime.
        self._cfg["invernada_no_desemb"] = (
            plp_flags and level_rule and bool(cfg.get("flag_embalsa_2", False))
        )
        # The FInvernDesemb gate (FijaMaule :896-911) classifies every
        # stage whatever RelaxInvern says: RelaxInvern only turns the
        # IQNINV row into `<=`.  It is therefore computed even when the
        # level rule is not emitted, so the deficit / no-deficit split
        # of the Invernada release is never left to the LP.
        flags = self._invernada_deficit_flags(require_inflows=not level_rule)
        if flags is None:
            self._cfg["invernada_level_rule"] = level_rule
            self._cfg.pop("invernada_deficit_stages", None)
            return {
                "qmax": qmax,
                "level_rule": level_rule,
                "fmax_deficit": qmax,
                "fmax_sin_deficit": qmax,
            }
        deficit_stages = [
            int(stage.get("number", i + 1))
            for i, stage in enumerate(self._get_stages())
            if flags[i]
        ]
        if level_rule:
            self._cfg["invernada_level_rule"] = bool(deficit_stages)
            self._cfg["invernada_deficit_stages"] = deficit_stages
        else:
            # Gate only: no IQRNIN rows, no deficit-stage economy.
            self._cfg["invernada_level_rule"] = False
            self._cfg.pop("invernada_deficit_stages", None)
        return {
            "qmax": qmax,
            "level_rule": level_rule and bool(deficit_stages),
            "fmax_deficit": self._to_tb_sched([qmax if f else 0.0 for f in flags]),
            "fmax_sin_deficit": self._to_tb_sched([0.0 if f else qmax for f in flags]),
        }

    def _invernada_deficit_flags(self, *, require_inflows: bool) -> list[bool] | None:
        """PLP ``FInvernDesemb`` of every stage (FijaMaule :896-911).

        A stage is a deficit stage when ``QDefRiego = max(friego ·
        GastoRiegoMax − QHoyaInter, 0)`` exceeds the Invernada
        filtration, or when ``QHoyaInter + QAflInvern < friego ·
        GastoMauleMin`` (GetQsMaule :640-656).  PLP evaluates it per
        simulation; gtopt FlowRight ``fmax`` has no scenario axis (the
        inflow rules only drive ``fmin_rule``), so the flow terms are
        the per-stage means of the hydrologies injected by plp2gtopt —
        the same approximation the level rule uses.

        ``None`` without stage metadata, or when ``require_inflows`` and
        the hoya-intermedia series is missing (no data to classify; the
        split then stays open, with a warning).
        """
        cfg = self._cfg
        if self._stage_parser is None:
            return None
        if require_inflows and not cfg.get("q_hoya_inter_maule"):
            _logger.warning(
                "maule: no hoya-intermedia inflow series — the La Invernada"
                " deficit / no-deficit gate (PLP FInvernDesemb) cannot be"
                " classified; both releases stay open."
            )
            return None
        pct = self._pct_riego_stage()
        q_hoya = cfg.get("q_hoya_inter_maule") or []
        q_afl = cfg.get("q_afl_invernada") or []
        qfilt = float(cfg.get("filtracion_invernada", 0.0))
        gmax = float(cfg["gasto_riego_max"])
        gmin = float(cfg.get("caudal_min_embalsa", 0.0))
        flags: list[bool] = []
        for i in range(len(self._get_stages())):
            friego = pct[i] / 100.0
            qh = float(q_hoya[i]) if i < len(q_hoya) else 0.0
            qa = float(q_afl[i]) if i < len(q_afl) else 0.0
            desemb = max(friego * gmax - qh, 0.0) > qfilt
            if not desemb:
                desemb = (qh + qa) < friego * gmin
            flags.append(desemb)
        return flags

    def _invernada_hard_first(
        self, invernada: dict[str, Any], embalsar: float, no_embalsar: float
    ) -> tuple[float, float, float]:
        """Hard-first La Invernada rule: ``(costo_embalsar, costo_no_embalsar,
        invernada_embalsar fmax)``.

        CostoEmbalsar / CostoNoEmbalsar (PLP defaults 1500 / 1000, read
        from ``plpmaulen.dat``) are PLP steering costs, not terms of the
        1947 Convenio: both are dropped.  The agreement term they priced,
        art. 8 (in a deficit season La Invernada passes its natural
        inflow on), becomes a HARD row instead under ``invernada_rule =
        always``: storing natural inflow (``invernada_embalsar``, PLP
        qhinv) is closed.  What the release capacity cannot pass is
        provably undeliverable, so storing stays open for it: ``fmax =
        max(0, max over the deficit stages of (inflow - filtration) -
        qmax_invernada)`` (per-stage mean inflows, the same
        scenario-invariant series the deficit classification uses).
        Under ``plp_flags`` the row keeps PLP's free slack (the costs
        are dropped all the same).

        ``invernada_embalsar = priced`` (plp2gtopt ``--invernada-embalsar``,
        the default) keeps PLP's storing slack instead, open to the
        release capacity and priced energy-equivalent
        (:meth:`_invernada_embalsar_price`): the hard row has no feasible
        point when turbine + seepage pass less than the inflow (January,
        CEN plp_2y).  ``hard`` is the closed row above; without a price
        (no resolver, zero energy factor) ``priced`` falls back to it.
        """
        cfg = self._cfg
        qmax = float(invernada["qmax"])
        for key, value in (
            ("costo_embalsar", embalsar),
            ("costo_no_embalsar", no_embalsar),
        ):
            if value:
                self.rules_report.append(
                    {
                        "kind": "invernada_steering_cost",
                        "element": key,
                        "action": "dropped",
                        "legacy_value": value,
                        "note": "PLP plpmaulen.dat steering cost, not a 1947 term",
                    }
                )
            cfg[key] = 0.0
        if not invernada["level_rule"] or self._variant["invernada_rule"] != "always":
            return 0.0, 0.0, qmax
        q_afl = [float(v) for v in cfg.get("q_afl_invernada") or []]
        qfilt = float(cfg.get("filtracion_invernada", 0.0))
        deficit = set(cfg.get("invernada_deficit_stages") or [])
        stages = self._get_stages()
        excess = 0.0
        for i, stage in enumerate(stages):
            if int(stage.get("number", i + 1)) in deficit and i < len(q_afl):
                excess = max(excess, q_afl[i] - qfilt - qmax)
        mode = str(cfg.get("invernada_embalsar") or "priced")
        if mode == "priced":
            price, source = self._invernada_embalsar_price()
            if price > 0.0:
                self.rules_report.append(
                    {
                        "kind": "invernada_art8",
                        "element": "invernada_embalsar",
                        "action": "priced",
                        "embalsar_fmax": qmax,
                        "embalsar_cost": price,
                        "unit": "USD/(m3/s*h)",
                        "price_source": source,
                        "note": (
                            "1947 art. 8 as PLP: storing natural inflow "
                            "in a deficit season stays open, priced "
                            "(qhinv); the hard row has no feasible "
                            "point when the release capacity is short"
                        ),
                    }
                )
                return price, 0.0, qmax
            _logger.warning(
                "maule: --invernada-embalsar priced has no price for %r "
                "(no water value, zero energy factor): art. 8 kept hard",
                cfg.get("central_invernada"),
            )
        action = "hard" if excess <= 0.0 else "adjusted"
        self.rules_report.append(
            {
                "kind": "invernada_art8",
                "element": "invernada_embalsar",
                "action": action,
                "embalsar_fmax": round(max(excess, 0.0), 6),
                "note": "1947 art. 8: deficit-season release >= natural inflow",
            }
        )
        return 0.0, 0.0, max(excess, 0.0)

    def _invernada_elastic(
        self, invernada: dict[str, Any], embalsar: float, no_embalsar: float
    ) -> tuple[float, float, float]:
        """gtopt's own La Invernada relaxation (``invernada_relaxation =
        elastic``): ``(costo_embalsar, costo_no_embalsar, embalsar fmax)``.

        1947 art. 8: in a deficit season La Invernada releases at least
        its natural inflow; it may store only by releasing the same
        volume from Laguna del Maule.  The hard row can be infeasible
        when the turbine cannot pass the inflow (PLP answers with
        RelaxInvern = T, which switches the rule off).  gtopt keeps it:

        * the water La Invernada spills reaches the river as turbined
          water does, so it counts on the release side of the row
          (``invernada_spill_passes``) — this alone removes the
          capacity infeasibility;
        * whatever remains may be stored through ``invernada_embalsar``,
          priced at VOLL x the energy factor of the Invernada chain (the
          SDDP elastic-penalty convention: above any water value, so it
          is used only when no feasible release exists).  The water
          value itself would make storing break-even and void the rule;
        * releasing more than the inflow (``invernada_no_embalsar``) is
          allowed by art. 8: no cost.

        Without a price (no resolver / zero energy factor) the PLP
        CostoEmbalsar is kept, with a warning.  Under ``rules_mode =
        hard_first`` the hard-first form (:meth:`_invernada_hard_first`,
        ``--invernada-embalsar priced|hard``) prices the slack; only the
        spill term is added there.
        """
        cfg = self._cfg
        qmax = float(invernada["qmax"])
        price = 0.0
        source = ""
        wvr = self._water_value_resolver
        central = str(cfg.get("central_invernada") or "")
        if wvr is not None and central:
            price = float(wvr.voll_flow_cost(central))
            source = (
                f"VOLL {wvr.voll:g} USD/MWh x energy factor "
                f"{wvr.energy_factor(central):g} MWh/(m3/s*h) of {central}"
            )
        if price <= 0.0:
            _logger.warning(
                "maule: invernada_relaxation = elastic has no VOLL x energy"
                " factor for %r; the storing slack keeps PLP CostoEmbalsar"
                " %g USD/(m3/s*h)",
                central,
                embalsar,
            )
            price = float(embalsar)
            source = "PLP CostoEmbalsar (fallback)"
        self.rules_report.append(
            {
                "kind": "invernada_art8",
                "element": "invernada_embalsar",
                "action": "elastic",
                "embalsar_fmax": qmax,
                "embalsar_cost": price,
                "unit": "USD/(m3/s*h)",
                "price_source": source,
                "dropped": {"costo_no_embalsar": no_embalsar},
                "note": (
                    "1947 art. 8 kept: spill passes the inflow on; "
                    "storing priced energy-equivalent"
                ),
            }
        )
        cfg["costo_embalsar"] = price
        cfg["costo_no_embalsar"] = 0.0
        return price, 0.0, qmax

    def _invernada_excess_rule(
        self, invernada: dict[str, Any], costo_embalsar: Any
    ) -> dict[str, Any] | None:
        """``fmax_rule`` of ``invernada_exceso`` (``invernada_excess =
        physical``), or ``None``.

        1947 art. 8 asks La Invernada to pass its natural inflow on in a
        deficit stage; what the tunnel cannot carry (turbine + drain
        valve, ``invernada_tunnel_cap`` m3/s, written by plp2gtopt) and
        the lake does not seep cannot be released, so storing it is not
        a breach.  ``invernada_exceso`` stores that share for free, up to
        ``max(0, Q - tunnel_cap)`` with ``Q`` the same-stage natural inflow
        of the scenario / aperture (FlowRight inflow ``fmax_rule``, rebuilt
        per aperture); only the rest pays the ``invernada_embalsar`` price.
        No filtration constant is taken off: the lake only seeps what its
        volume gives (0 at emin) and the seepage column already sits on the
        release side of ``invernada_nivel``; a fixed mean would charge, or
        with a closed storing slack make infeasible, a release the lake
        cannot give at low volume (owner 2026-12-23).  The bound exceeds
        the strictly physical share by at most the actual seepage, and only
        when the inflow tops the tunnel.  Emitted only with the level rule,
        a storing price and the cap.
        """
        cfg = self._cfg
        if self._variant.get("invernada_excess", "off") != "physical":
            return None
        cap = cfg.get("invernada_tunnel_cap")
        inflow = cfg.get("inflow_ref_invernada")
        if (
            not invernada.get("level_rule")
            or float(costo_embalsar or 0.0) <= 0.0
            or not isinstance(cap, (int, float))
            or cap <= 0.0
            or not inflow
        ):
            return None
        rule = {
            "axis": "inflow",
            "flows": [str(inflow)],
            "aggregate": "stage_mean",
            "floor": 0.0,
            "segments": [{"volume": 0.0, "slope": 1.0, "constant": -float(cap)}],
        }
        self.rules_report.append(
            {
                "kind": "invernada_art8",
                "element": "invernada_exceso",
                "action": "physical",
                "tunnel_cap": float(cap),
                "unit": "m3/s",
                "note": (
                    "storing the inflow the tunnel cannot carry is free:"
                    " max(0, Q - tunnel_cap)"
                ),
            }
        )
        return {"fmax": float(invernada["qmax"]), "rule": rule}

    def _invernada_embalsar_price(self) -> tuple[float, str]:
        """Energy-equivalent price of storing natural inflow in La
        Invernada, ``(USD/(m3/s*h), source)``.

        The boundary-cut water value of the Invernada reservoir when the
        converter has one (USD/hm3 x 3600 / 1e6), else VOLL x the energy
        factor of the Invernada central (MWh per m3/s*h down to the next
        reservoir).  ``(0.0, "")`` without a water-value resolver.
        """
        wvr = self._water_value_resolver
        central = str(self._cfg.get("central_invernada") or "")
        if wvr is None or not central:
            return 0.0, ""
        cut_value = wvr.cut_water_value(central)
        if cut_value is not None and cut_value > 0.0:
            return (
                round(cut_value * _HM3_PER_M3S_H, 2),
                f"boundary-cut water value of {central} ({cut_value:g} USD/hm3)",
            )
        factor = wvr.energy_factor(central)
        price = wvr.voll_flow_cost(central)
        return price, (
            f"VOLL {wvr.voll:g} USD/MWh x energy factor {factor:g} "
            f"MWh/(m3/s*h) of {central}"
        )

    def _invernada_economy_context(
        self, invernada: dict[str, Any]
    ) -> dict[str, Any] | None:
        """Template values of the La Invernada economias (1947 art. 8).

        ENDESA's releases from La Invernada above its natural inflow in a
        deficit season save deficit water in Laguna del Maule; that
        volume is ENDESA's economia, extracted from Laguna del Maule
        outside the 250/350 hm3 counts (art. 8).  PLP models it as the
        IVMDEIF ledger fed by ``max(qidn − qninv, 0)`` of the previous
        deficit stage and spent through IQMEI in the Maule partition
        (genpdmaule.f:94, :317-321, FijaMaule :842-849, :913-925).

        * ``upper_portion`` — usable only in the normal regime (Supreme
          Court Rol 13.920-2019: economias only in the upper portion),
          carried over, no stock cost, extraction <= GastoElecDiaMax;
        * ``plp_flags`` — PLP's data flags: EconInvernUsoEnReserva opens
          the use in the ordinary regime, AcumAnual = F forfeits the
          balance every January, EconInvernCosto prices the stock,
          Activas = F (2026-10 format) drops the economias;
        * ``none`` — not modelled (gtopt 2026-11).

        The saving is the release above the net natural inflow
        (``invernada_holgura_superior``, PLP qhein), so it exists only
        in the deficit stages of the level rule.
        """
        cfg = self._cfg
        mode = self._variant["invernada_economy"]
        if mode == "none":
            return None
        plp_flags = mode == "plp_flags"
        if plp_flags and cfg.get("econ_inver_activas") is False:
            return None
        uso_reserva = plp_flags and bool(cfg.get("econ_inver_uso_reserva", False))
        acum_anual = (not plp_flags) or bool(cfg.get("econ_inver_acumulables", False))
        # EconInvernCosto is $/dam³ of stock (genpdmaule.f:529,
        # FO(IVMDEIF) = FVol·EconInvernCosto); VolumeRight.ecost is $/hm³.
        costo = (
            float(cfg.get("econ_inver_costo", 0.0) or 0.0) * _DAM3_PER_HM3
            if plp_flags
            else 0.0
        )
        qmax = float(invernada["qmax"])
        deficit = cfg.get("invernada_deficit_stages")
        if not invernada["level_rule"]:
            saving_rate: Any = 0.0
        elif deficit is None or self._stage_parser is None:
            saving_rate = qmax
        else:
            numbers = [
                int(st.get("number", i + 1)) for i, st in enumerate(self._get_stages())
            ]
            saving_rate = self._to_tb_sched(
                [qmax if n in set(deficit) else 0.0 for n in numbers]
            )
        cfg["invernada_economy"] = True
        return {
            "eini": float(cfg.get("v_econ_inver_ini", 0.0) or 0.0),
            "saving_rate": saving_rate,
            "fmax": (
                PLP_UNBOUNDED_FLOW if plp_flags else float(cfg["gasto_elec_dia_max"])
            ),
            "gated": not uso_reserva,
            "annual_forfeit": not acum_anual,
            "ecost": costo,
        }

    def _apply_zone_thresholds(self) -> None:
        """Resolve the Laguna del Maule zone thresholds in place.

        ``irrigation_options`` item ``maule_zone_thresholds``
        (``plp`` | ``design1947`` | ``curve2025``) and the numeric
        overrides ``maule_extraordinary_hm3`` / ``maule_ordinary_hm3`` /
        ``maule_upper_min_hm3`` (``irrigation_model.maule_zone_thresholds``)
        replace ``v_reserva_extraord`` / ``v_reserva_ordinaria``, which
        every zone row, ledger and bound rule reads.  The plpmaulen.dat
        values are kept as ``*_data`` so a rebuild from the same config
        starts from the data again.
        """
        cfg = self._cfg
        data_ext = float(
            cfg.setdefault("v_reserva_extraord_data", cfg["v_reserva_extraord"])
        )
        data_ord = float(
            cfg.setdefault("v_reserva_ordinaria_data", cfg["v_reserva_ordinaria"])
        )
        zones = irrigation_model.maule_zone_thresholds(
            self._variant, data_ext, data_ord
        )
        if zones.source != "plp":
            _logger.info(
                "maule: zone thresholds %s: extraordinary %g, ordinary %g,"
                " upper boundary %g hm3 (plpmaulen.dat: %g, %g, %g)",
                zones.source,
                zones.extraordinary,
                zones.ordinary,
                zones.upper_min,
                data_ext,
                data_ord,
                data_ext + data_ord,
            )
        cfg["v_reserva_extraord"] = zones.extraordinary
        cfg["v_reserva_ordinaria"] = zones.ordinary
        cfg["maule_zone_thresholds_source"] = zones.source

    def _prepare_context(self) -> dict[str, Any]:
        """Prepare the template context with all pre-computed values.

        Returns a dict of parameters that the maule.tson template uses
        via @param@ substitution.
        """
        self._apply_zone_thresholds()
        cfg = self._cfg

        res_colbun = cfg["central_colbun"]
        # Zone driver: the convenio's reserve zones are LAGUNA DEL
        # MAULE volumes, not Colbun — PLP's IVMUTIL row is
        # `vol(IEmbMaule) - vmutil = VolUtilMin` (genpdmaule.f:326-329)
        # and FijaMaule's RegimenNormal check reads that state.  (The
        # 1947 convenio predates Colbun by four decades; Colbun's
        # volume only drives the separate cota-425 extraction rule.)
        res_maule = cfg["central_maule"]

        # Riego season start (PLP MesRiegoIni, genpdmaule.f:1887-1895):
        # first hydro month where the irrigation percentage turns
        # non-zero after a zero month.  The seasonal riego bucket
        # (IVMGRTF) restarts there — TipoEtaDR == INICIOANO.
        pct_hydro = [float(v) for v in cfg["pct_riego_mensual"]]
        riego_ini_hydro = 1
        for i in range(1, 12):
            if pct_hydro[i - 1] == 0.0 and pct_hydro[i] != 0.0:
                riego_ini_hydro = i + 1
                break
        reset_month_riego = _hydro_month_name(riego_ini_hydro)
        v_extraord = cfg["v_reserva_extraord"]
        v_ordinaria = cfg["v_reserva_ordinaria"]
        # PLP's regime test reads the USEFUL volume
        # (VolMauleUtil = vol - VEmbalseUtilMin, genpdmaule.f:1172),
        # while the bound_rule axis is the raw LMAULE volume: shift
        # the zone thresholds by VEmbalseUtilMin.
        v_util_min = float(cfg.get("v_util_min", 0.0))
        v_zone_extraord = v_util_min + v_extraord
        v_zone_normal = v_util_min + v_extraord + v_ordinaria

        elec_day_max = cfg["gasto_elec_dia_max"]
        riego_max = cfg["gasto_riego_max"]

        # --- Schedules ---
        pct_riego = cfg["pct_riego_mensual"]
        if self._stage_parser is not None:
            # Manual years (PRiegoMauleAnual) keyed by the plpeta year.
            irr_fmax_schedule = self._to_tb_sched(self._lake_supply_stage())
        else:
            months = [float(p) for p in pct_riego]
            if self._lake_covers_res105:
                months = [
                    max(p, 100.0 * float(r) / float(riego_max)) if p > 0.0 else 0.0
                    for p, r in zip(months, cfg["caudal_res105"], strict=True)
                ]
            irr_fmax_schedule = self._monthly_fmax_schedule(months, riego_max)

        # maule_flow_caps = plp: FijaMaule leaves IQMNRH / IQMORH at
        # DINFTY in the irrigation season (0 outside it) and IQMCEH at
        # DINFTY in the normal regime; the agreement caps irrigation by
        # the art. 2 monthly curve and every ENDESA extraction by the
        # art. 4 daily maximum.
        plp_caps = self._variant["maule_flow_caps"] == "plp"
        riego_cap = PLP_UNBOUNDED_FLOW if plp_caps else float(riego_max)
        comp_cap = PLP_UNBOUNDED_FLOW if plp_caps else float(elec_day_max)
        if plp_caps:
            pcts = (
                self._pct_riego_stage()
                if self._stage_parser is not None
                else self._hydro_to_stage_schedule([float(v) for v in pct_riego])
            )
            irr_fmax_schedule = self._to_tb_sched(
                [PLP_UNBOUNDED_FLOW if v > 0 else 0.0 for v in pcts]
            )

        mod_elec = cfg["mod_elec_reserva"]
        elec_ord_cap = self._monthly_fmax_schedule(mod_elec, elec_day_max)
        # PLP caps the stage average, not the block flow: the blocks stay
        # open and the maule_tope_elec_*_prom rows carry the cap.
        elec_block_max = PLP_UNBOUNDED_FLOW if plp_caps else elec_day_max
        elec_ord_fmax = PLP_UNBOUNDED_FLOW if plp_caps else elec_ord_cap

        caudal_res105 = cfg["caudal_res105"]
        if self._stage_parser is not None:
            # Manual years (QRiego105Anual) keyed by the plpeta year.
            res105_values = self._res105_curve_stage()
        else:
            res105_values = self._hydro_to_stage_schedule(caudal_res105)
        # `discharge` aliases `target` (OptTBRealFieldSched / 2D) —
        # emit scalar or 2D so the C++ JSON parser variant matches.
        res105_discharge = self._to_tb_sched(res105_values)

        valor_riego, valor_riego_res105 = self._irrigation_rewards()
        sign_form = self._sign_form_context(
            valor_riego,
            valor_riego_res105,
            res105_values,
            float(riego_max),
        )

        costo_embalsar = cfg.get("costo_embalsar", 1500.0)
        costo_no_embalsar = cfg.get("costo_no_embalsar", 1000.0)
        costo_canelon = self._costo_canelon()

        # --- Rights ledgers (remaining = cap - used) ---
        ledgers = self._ledger_context()

        # --- La Invernada level rule (PLP IQNINV / IQRNIN) ---
        invernada = self._invernada_context()
        embalsar_fmax: Any = invernada["qmax"]
        elastic = (
            self._variant["invernada_relaxation"] == "elastic"
            and invernada["level_rule"]
        )
        # elastic: La Invernada's spill passes the inflow on like turbined
        # water (counts on the release side of invernada_nivel).
        self._cfg["invernada_spill_passes"] = elastic
        if elastic and not self._rules.hard_first:
            costo_embalsar, costo_no_embalsar, embalsar_fmax = self._invernada_elastic(
                invernada, float(costo_embalsar), float(costo_no_embalsar)
            )
        elif self._rules.hard_first:
            costo_embalsar, costo_no_embalsar, embalsar_fmax = (
                self._invernada_hard_first(
                    invernada, float(costo_embalsar), float(costo_no_embalsar)
                )
            )
        invernada_excess = self._invernada_excess_rule(invernada, costo_embalsar)
        # the PAMPL rows render from the cfg (invernada_nivel term)
        self._cfg["invernada_excess"] = invernada_excess
        # Storing slack closed in the deficit stages, without a price: only
        # when the tunnel capacity is known (invernada_exceso frees the rest).
        self._cfg["invernada_embalsar_table"] = (
            bool(sign_form.get("available")) and invernada_excess is not None
        )
        self._cfg.pop("invernada_economy", None)
        econ_invernada = self._invernada_economy_context(invernada)
        # Stage-start regime gate (1 in the normal regime, 0 below):
        # needed by the reserve_start ledger fill and NoDesembInv.
        self._cfg["use_operation_tables"] = self._use_tables
        self._cfg["reserve_electric_once"] = (
            self._variant["maule_reserve_electric"] == "once_a_year"
        )
        self._cfg["grant_volume_slope"] = self._variant["grant_volume_slope"] == "cut"
        # The tables set the reserve rights themselves.
        regime_gate = (
            bool(ledgers["reserve_start"]) and not self._cfg["use_operation_tables"]
        ) or bool(self._cfg.get("invernada_no_desemb"))
        self._cfg["maule_regime_gate"] = regime_gate

        # --- 2025 agreements (savings/return, DOH-Enel; opt-in) ---
        agreements_2025 = self._agreements_2025_context()
        sign_form["res105_target"] = self._res105_shortfall_target(
            sign_form, res105_values, agreements_2025
        )

        # --- District entities (pre-computed) ---
        district_flow_rights, district_constraints = self._compute_district_entities(
            float(riego_max)
        )
        qdef = self._qdef_riego_stage()
        # With tables: one carrier, set in every (hydrology, stage).
        qdef_layers = (
            [] if self._cfg["use_operation_tables"] else self._qdef_riego_layers()
        )
        self._cfg["maule_qdef_riego"] = qdef is not None or bool(qdef_layers)
        self._cfg["qdef_layers"] = qdef_layers
        # With tables the inflow that accrues the reserve rights is a value
        # of the regime (PLP IQMNIH, 0 in the normal regime).
        self._cfg["maule_aporte_reserva"] = bool(self._cfg["use_operation_tables"])
        cap_carrier = self._irrigation_cap_carriers(qdef, qdef_layers)
        self._cfg["cap_layers"] = cap_carrier["layers"]
        self._cfg["cap_mean"] = cap_carrier["mean"]
        canelon_anchored = bool(cfg.get("anchor_gen_ref_canelon"))
        if costo_canelon > 0 and not canelon_anchored:
            _logger.warning(
                "maule: bocatoma %r has no generation waterway — its"
                " CostoCanelon is dropped (an unanchored priced FlowRight"
                " would be a phantom).",
                cfg.get("bocatoma_canelon"),
            )

        # --- Machicura variant parameters ---
        # These are always computed (cheap) so tests and debug dumps can
        # inspect them; the machicura template uses `junction_retiro`
        # unconditionally, the plp template ignores them.
        junction_retiro = self._resolve_junction_retiro()
        machicura_vmax = cfg.get("machicura_vmax", 12.0)
        machicura_capacity = cfg.get("machicura_capacity", 95.0)
        machicura_qmax = cfg.get("machicura_qmax", 280.0)
        machicura_prod_factor = cfg.get("machicura_prod_factor", 0.327)

        return {
            # Reservoir / zone thresholds
            "res_colbun": res_colbun,
            "res_maule": res_maule,
            "reset_month_riego": reset_month_riego,
            "v_zone_extraord": v_zone_extraord,
            "v_zone_normal": v_zone_normal,
            "v_reserva_extraord": v_extraord,
            # Flow limits
            "elec_day_max": elec_day_max,
            "riego_max": riego_max,
            "riego_cap": riego_cap,
            "comp_cap": comp_cap,
            # Stage-start regime gate carrier and Invernada economias
            "regime_gate": regime_gate,
            "econ_invernada": econ_invernada,
            # Schedules
            "irr_fmax_schedule": irr_fmax_schedule,
            "elec_ord_fmax": elec_ord_fmax,
            "elec_ord_cap": elec_ord_cap,
            "elec_block_max": elec_block_max,
            "elec_avg_caps": plp_caps,
            "rights_forfeit": self._rights_forfeit(),
            # irrigation_sign_form (balance_cost: rewards -> costs)
            "sign_form": sign_form,
            "ordinary_open_below_extraord": plp_caps,
            "res105_uniform": self._variant["res105_shape"] == "stage_uniform",
            "res105_discharge": res105_discharge,
            "qdrah_fmax": 2.0 * float(riego_max),
            "qdef_riego": None if qdef is None else self._to_tb_sched(qdef),
            "qdef_layers": qdef_layers,
            "maule_aporte_reserva": self._cfg["maule_aporte_reserva"],
            # maule_irrigation_cap = deficit: carriers of the cap
            # qdrah <= QDefRiego (mean: one pinned series; hydrology:
            # per-hydrology fmin_rule = fmax_rule carriers).
            "cap_layers": cap_carrier["layers"],
            "cap_mean": cap_carrier["mean"],
            "qdef_tope_mean": self._cfg.get("qdef_tope_mean"),
            "canelon_anchored": canelon_anchored,
            # Physical cap of the priced Canelon intake: the generation
            # arc's fmax (PLP central max flow), injected by plp2gtopt.
            "canelon_qmax": (
                None if cfg.get("canelon_qmax") is None else float(cfg["canelon_qmax"])
            ),
            "cota_425": self._cota_425_context(),
            # Costs / penalties
            "penalizador_1": cfg.get("penalizador_1", 1500),
            "costo_riego_ns_maule": cfg.get(
                "costo_riego_ns_maule", DEFAULT_COSTO_RIEGO_NS_MAULE
            ),
            "valor_riego": valor_riego,
            "costo_riego_ns_res105": cfg.get(
                "costo_riego_ns_res105", DEFAULT_COSTO_RIEGO_NS_RES105
            ),
            "valor_riego_res105": valor_riego_res105,
            "costo_embalsar": costo_embalsar,
            "costo_no_embalsar": costo_no_embalsar,
            "embalsar_fmax": embalsar_fmax,
            "invernada_excess": invernada_excess,
            "costo_canelon": costo_canelon,
            # VolumeRight initial values and caps
            "ledger": ledgers,
            "v_der_elect_anu_max": cfg["v_der_elect_anu_max"],
            "v_der_riego_temp_max": cfg["v_der_riego_temp_max"],
            "v_comp_elec_ini": cfg["v_comp_elec_ini"],
            "v_comp_elec_max": cfg["v_comp_elec_max"],
            # La Invernada
            "central_invernada": cfg["central_invernada"],
            "v_econ_inver_ini": cfg["v_econ_inver_ini"],
            "qmax_invernada": invernada["qmax"],
            "invernada_level_rule": invernada["level_rule"],
            "fmax_invernada_deficit": invernada["fmax_deficit"],
            "fmax_invernada_sin_deficit": invernada["fmax_sin_deficit"],
            # District entities
            "district_flow_rights": district_flow_rights,
            "district_constraints": district_constraints,
            # Machicura variant parameters (see class docstring)
            "junction_retiro": junction_retiro,
            "machicura_vmax": machicura_vmax,
            "machicura_capacity": machicura_capacity,
            "machicura_qmax": machicura_qmax,
            "machicura_prod_factor": machicura_prod_factor,
        }

    #: 2025 savings balances: assets of the irrigators (the return draws
    #: them; under balance_cost the return is soft-priced, the 1 Oct row
    #: uses the stage's flows and there is no room row), forfeited at
    #: expiry: their reset to 0 is a forfeiture, not an up-counter.
    _SIGN_FORM_EXEMPT = ("maule_vol_ahorro", "maule_vol_ahorro_pehuenche")

    def _stage_hours(self, nstages: int) -> list[float]:
        """Per-stage duration [h]: the stage ``duration``, else the PLP
        hours of its month (no stage data: the 12 hydro months)."""
        stages = self._get_stages() if self._stage_parser is not None else []
        hours: list[float] = []
        for idx in range(nstages):
            stage = stages[idx] if idx < len(stages) else {}
            raw = stage.get("duration")
            month = int(stage.get("month") or HYDRO_TO_CALENDAR[idx % 12])
            hours.append(float(raw) if raw else _HOURS_PER_MONTH[month])
        return hours

    def _costo_canelon(self) -> float:
        """Price of the Canelon intake flow (``maule_canelon_cost``)."""
        if self._variant["maule_canelon_cost"] == "none":
            return 0.0
        return float(self._cfg.get("costo_canelon", 0.0) or 0.0)

    def _riego_target_values(self, riego_max: float) -> list[float]:
        """Per-stage bound D of qter = qmnr + qmor [m3/s].

        The 1947 art. 2 monthly curve: PRiegoMaule x GastoRiegoMax (also
        under maule_flow_caps = plp, where PLP leaves the flows at DINFTY:
        balance_cost then makes the bound explicit).

        maule_reward_mode = plp: PLP rewards every m3/s of qter, also above
        the curve (genpdmaule.f:211-214), so the bound is GastoRiegoMax in
        the season, above what the lake can release; 0 out of season.
        """
        if self._stage_parser is not None:
            pcts = self._pct_riego_stage()
        else:
            pcts = self._hydro_to_stage_schedule(
                [float(v) for v in self._cfg["pct_riego_mensual"]]
            )
        if self._variant["maule_reward_mode"] == "plp":
            return [riego_max if p > 0.0 else 0.0 for p in pcts]
        return [p / 100.0 * riego_max for p in pcts]

    def _add_constant(
        self, term: str, value: float, targets: list[float], what: str
    ) -> None:
        """Record the dropped constant ``value * sum_t dur_t * D_t``.

        ``options["stage_discount_factors"]`` (the case's stages, set by
        plp2gtopt) truncates the schedule to the planning horizon (the
        stage parser may list more stages than the case keeps) and adds
        the discounted total.
        """
        discount = self._options.get("stage_discount_factors")
        if discount is not None:
            targets = targets[: len(discount)]
        hours = self._stage_hours(len(targets))
        per_stage = [value * h * d for h, d in zip(hours, targets)]
        entry: dict[str, Any] = {
            "term": term,
            "description": what,
            "value_usd_per_m3s_h": value,
            "target_m3s": targets,
            "stage_hours": hours,
            "constant_usd_by_stage": per_stage,
            "constant_usd": sum(per_stage),
        }
        if discount is not None:
            entry["constant_usd_discounted"] = sum(
                float(f) * c for f, c in zip(discount, per_stage)
            )
        self.sign_form_constants.append(entry)

    def _sign_form_context(
        self,
        valor_riego: float,
        valor_105: float,
        res105_values: list[float],
        riego_max: float,
    ) -> dict[str, Any]:
        """Objective terms of the irrigation rewards under the sign form.

        ``legacy``: PLP's rewards, ``uvalue = +v`` on qmnr / qmor and
        ``+v105`` on qa105, the charged account qdrah priced c.

        ``balance_cost`` (every term a cost, no reward):

        * R1, ``c*qdrah - v*qter`` with qter = qmnr + qmor <= qdrah:
          the row becomes ``qter + u = qdrah`` and the objective
          ``c*u + (c - v)*qter`` (qdrah unpriced).  If v > c the
          remaining reward ``(v - c)*qter`` is rewritten as the
          shortfall cost ``(v - c)*(D - qter)`` on a carrier
          ``maule_riego_entregado`` (target = fmax = D, the art. 2
          curve, so qter <= D is explicit), constant ``(v - c)*D``.
          The MACHICURA variant has no qdrah row: the whole reward is a
          shortfall cost ``v*(D - qter)``, constant ``v*D``.
        * R2, ``-v105*qa105`` with qa105 <= D105 = QRiego105: target D105,
          ``fcost = v105`` on the shortfall, constant ``v105*D105``.  The
          Melado deficit stays at c105 + v105: the rewrite is an exact
          constant shift, so lowering it would reopen the profit on
          undelivered water.

        The constants are never put in the LP objective; they are
        listed in ``maule_sign_form.json``.
        """
        cost = float(
            self._cfg.get("costo_riego_ns_maule", DEFAULT_COSTO_RIEGO_NS_MAULE)
        )
        for key in ("maule_riego_entregado", "offtakes_available", "convenio_stages"):
            self._cfg.pop(key, None)
        if not self.balance_cost:
            return {
                "balance_cost": False,
                "riego_uvalue": valor_riego if valor_riego > 0 else None,
                "qdrah_uvalue": -cost,
                "res105_uvalue": valor_105 if valor_105 > 0 else None,
            }
        machicura = self._machicura_model() != "pasada"
        available = self._offtakes_available
        # One price for one shortage (without a priced Res. 105 shortfall the
        # 1947 account keeps its own).
        once = available or (
            self._variant["maule_shortage_price"] == "once" and valor_105 > 0
        )
        convenio = self._convenio_stages(res105_values) if once else []
        self._cfg["offtakes_available"] = available
        self._cfg["river_offtake_rest"] = (
            1.0
            - sum(
                float(d["percentage"])
                for d in self._cfg["districts"]
                if self._river_offtake(d)
            )
            / 100.0
        )
        self._cfg["convenio_stages"] = convenio
        targets = self._riego_target_values(riego_max)
        shortfall = 0.0
        riego_uvalue: float | None = None
        if machicura:
            shortfall = max(valor_riego, 0.0)
        elif once:
            pass  # one price for the shortage, none for the water delivered
        elif valor_riego > cost:
            shortfall = valor_riego - cost
        elif cost > valor_riego:
            riego_uvalue = -(cost - max(valor_riego, 0.0))
        price_105 = 0.0
        explicit = self._variant.get("maule_undelivered_price_usd_hm3")
        if explicit is not None:
            price_105 = float(explicit) * _HM3_PER_M3S_H
        elif not available or self._variant["maule_undelivered"] == "data":
            price_105 = valor_105
        elif self._variant["maule_undelivered"] == "price":
            price_105 = UNDELIVERED_PRICE_USD_HM3 * _HM3_PER_M3S_H
        else:
            price_105 = UNDELIVERED_TIEBREAK_USD_HM3 * _HM3_PER_M3S_H
        ctx: dict[str, Any] = {
            "balance_cost": True,
            "riego_uvalue": riego_uvalue,
            # machicura: qdrah is not tied to qter, keep its legacy price.
            "qdrah_uvalue": -cost if machicura else None,
            # The 1947 account qdrah stays; its unserved part is priced only
            # when it is not already in the Res. 105 shortfall.
            "riego_no_cargado": not machicura,
            "riego_no_cargado_cost": None if machicura or once else -cost,
            "convenio_stages": convenio if once and not available else [],
            "convenio_cost": -cost,
            "available": available,
            "qdrah_fmax": 2.0 * riego_max,
            "riego_shortfall_cost": shortfall if shortfall > 0 else None,
            "riego_target": self._to_tb_sched(targets),
            "res105_uvalue": None,
            "res105_shortfall_cost": price_105 if price_105 > 0.0 else None,
        }
        if shortfall > 0:
            self._cfg["maule_riego_entregado"] = True
            self._add_constant(
                "maule_riego_entregado",
                shortfall,
                targets,
                "Maule irrigation reward (ValorRiegoMaule - CostoRiegoNSMaule"
                " on qmnr + qmor) as a shortfall cost below the art. 2 curve",
            )
        return ctx

    def _res105_shortfall_target(
        self,
        sign_form: dict[str, Any],
        res105_values: list[float],
        agreements_2025: dict[str, Any] | None,
    ) -> Any:
        """Target of the Res. 105 delivery qa105 under ``balance_cost``.

        QRiego105, less the mandatory saving or return of the 2025
        agreement (:meth:`MauleAgreements2025._res105_room`): water the
        irrigators agreed to save is not a shortfall.  The dispatch does
        not change (the savings rows already bound qa105); the reported
        cost and the undelivered water do.
        """
        cost = sign_form.get("res105_shortfall_cost")
        if cost is None:
            return None
        targets = [float(v) for v in res105_values]
        savings = (agreements_2025 or {}).get("savings") or {}
        room: dict[int, float] = savings.get("res105_room") or {}
        if room:
            for i, stage in enumerate(self._get_stages()[: len(targets)]):
                uid = int(stage.get("number", i + 1))
                targets[i] = min(targets[i], room.get(uid, targets[i]))
        self._add_constant(
            "maule_resolucion_105",
            float(cost),
            targets,
            "Res. 105 reward (ValorRiego105 on qa105) as a shortfall cost"
            " below QRiego105 less the mandatory saving or return",
        )
        return self._to_tb_sched(targets)

    def _irrigation_rewards(self, *, report: bool = True) -> tuple[float, float]:
        """``(ValorRiegoMaule, ValorRiego105)`` as emitted.

        PLP rewards the served Maule irrigation (qter = qmnr + qmor) at
        ``ValorRiegoMaule`` and charges every unit of it to the account
        ``qdrah`` at ``CostoRiegoNSMaule`` (rows ``qter <= qdrah`` and
        ``QDefRiego - qinv <= qdrah``, genpdmaule.f:404-416; costs
        :523-525).  With the CEN 1100 against 1000, any release earns
        100 $/(m3/s*h) (~27.8 k$/hm3) whether irrigation needs it or not:
        on the CEN 3-year case the ordinary-reserve irrigation account
        (179 hm3) is drained in April with a deficit of ~0 and LMAULE
        water spills at Los Condores.

        ``maule_reward_mode = deficit_capped`` (default) caps each reward
        at the shortfall cost of its account: inside the deficit
        ``D = max(QDefRiego - qinv, 0)`` qdrah is held at D anyway, so a
        served unit still earns the reward; above D every unit adds the
        same amount to qdrah and nets <= 0, so a release beyond the need
        earns nothing and the water keeps its future value.  It is the
        LP form with no new row or column, valid with or without the
        QDefRiego data.  ``ValorRiego105`` is capped at
        ``CostoRiegoNS105`` the same way (qa105 is bounded by the Res. 105
        curve, so it changes only the reward level).  ``plp`` keeps the
        plpmaulen.dat values.
        """
        cfg = self._cfg
        valor = float(cfg.get("valor_riego_maule", 0) or 0.0)
        valor_105 = float(cfg.get("valor_riego_res105", 0) or 0.0)
        if self._variant["maule_reward_mode"] == "plp":
            return valor, valor_105
        caps = (
            ("valor_riego_maule", valor, "costo_riego_ns_maule"),
            ("valor_riego_res105", valor_105, "costo_riego_ns_res105"),
        )
        capped: list[float] = []
        for key, value, cost_key in caps:
            cost = float(cfg.get(cost_key, 1000.0))
            if value > cost:
                if report:
                    _logger.info(
                        "maule: maule_reward_mode = deficit_capped — %s %g"
                        " capped at %s %g USD/(m3/s*h): a release beyond the"
                        " irrigation deficit earns nothing",
                        key,
                        value,
                        cost_key,
                        cost,
                    )
                value = cost
            capped.append(value)
        return capped[0], capped[1]

    def _agreements_2025_context(self) -> dict[str, Any] | None:
        """Context of the 2025 agreements, also stored for the PAMPL.

        Sets ``maule_savings`` and the Armerillo-row hooks in the
        configuration that ``maule.tampl`` renders; nothing is set when
        no ``agreements`` block is enabled, so the output is unchanged.
        """
        cfg = self._cfg
        for key in ("maule_savings", "savings_armerillo_lhs", "savings_armerillo_rhs"):
            cfg.pop(key, None)
        for key in ("savings_entrega_lhs", "savings_entrega_rhs"):
            cfg.pop(key, None)
        if not cfg.get("agreements"):
            return None
        if self._variant["maule_savings"] == "none":
            # PLP has no savings ledger (its only trace is the Colbun
            # minimum trajectory of plpminembh.dat, a soft_emin).
            _logger.info(
                "maule: maule_savings = none — the 2025 agreements block"
                " (savings/return, DOH-Enel) is NOT emitted (PLP form)."
            )
            return None
        stages = self._get_stages() if self._stage_parser is not None else []
        ctx = MauleAgreements2025(
            cfg,
            stages,
            self._to_tb_sched,
            hard_first=self._rules.hard_first,
            report=self.rules_report,
            split_cost=self._rules.split_cost,
            balance_cost=self.balance_cost,
        ).context()
        if ctx is None:
            return None
        if ctx.get("savings") and not (
            cfg.get("anchor_gen_ref_maule") and cfg.get("anchor_gen_ref_invernada")
        ):
            _logger.warning(
                "maule: the savings account needs the anchored Res. 105"
                " Armerillo row (maule_armerillo_105); without it qa105 is"
                " bounded only by the Res. 105 curve."
            )
        lhs, rhs = MauleAgreements2025.armerillo_terms(ctx)
        cfg["maule_savings"] = ctx
        cfg["savings_armerillo_lhs"] = lhs
        cfg["savings_armerillo_rhs"] = rhs
        # Lower row at Armerillo: the return takes its place in the curve
        # (qa105 + r <= curve), what is taken off the flow stays off.
        cfg["savings_entrega_lhs"] = (
            f"{lhs} + sum{{b in stage}} dur[b]"
            " * flow_right('maule_ahorro_devolucion').flow"
            if lhs
            else ""
        )
        cfg["savings_entrega_rhs"] = rhs[rhs.index(" - ") :] if " - " in rhs else ""
        return ctx

    def _build(self) -> None:
        """Render ``maule.tson`` plus, when enabled, ``maule_savings.tson``."""
        context = self._prepare_context()
        entities = render_tson(f"{self._template_name()}.tson", context)
        self.flow_rights = entities.get("flow_right_array", [])
        self.volume_rights = entities.get("volume_right_array", [])
        self.user_constraints = entities.get("user_constraint_array", [])
        ctx = self._cfg.get("maule_savings")
        if ctx:
            extra = render_tson("maule_savings.tson", ctx)
            self.flow_rights += extra.get("flow_right_array", [])
            self.volume_rights += extra.get("volume_right_array", [])
        self._apply_operation_tables()
        self._assign_uids()

    def _compute_district_entities(
        self,
        district_fmax: float,
    ) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
        """Pre-compute district FlowRight and UserConstraint entities.

        Returns:
            Tuple of (district_flow_rights, district_constraints).
        """
        cfg = self._cfg
        district_flow_rights: list[dict[str, Any]] = []
        district_constraints: list[dict[str, Any]] = []

        cost_ns = float(cfg.get("costo_riego_ns_res105", DEFAULT_COSTO_RIEGO_NS_RES105))
        # PLP prices qa105 at -ValorRiego105 (genpdmaule.f:526) and each
        # district shortfall qrhh at +CostoRiegoNS105 (:536).  Every
        # unit of qa105 a district books as shortfall therefore earns
        # ValorRiego105 - CostoRiegoNS105 — a net PROFIT whenever the
        # reward exceeds the shortfall cost (plpmaulen: 1100 > 1000),
        # i.e. the LP is paid for undelivered irrigation.  Pricing the
        # shortfall at CostoRiegoNS105 + ValorRiego105 cancels the
        # reward on the undelivered share: the objective becomes
        # ValorRiego105 * (delivered) - CostoRiegoNS105 * (shortfall),
        # which is what the agreement values.
        valor_105 = max(self._irrigation_rewards(report=False)[1], 0.0)
        # res105_shortfall = plp keeps PLP's +CostoRiegoNS105 only.
        if self._variant["res105_shortfall"] == "plp":
            cost_shortfall = cost_ns
        else:
            cost_shortfall = cost_ns + valor_105
        # The .tampl writes the dist_* rows from the raw ``has_slack`` flag:
        # give it the resolved one, or the deficits stay out of the rows.
        cfg["districts"] = [
            {
                **d,
                "has_slack": self._district_has_slack(d),
                "river_offtake": self._river_offtake(d),
            }
            for d in cfg["districts"]
        ]
        self._check_colbun_in_service()
        for district in cfg["districts"]:
            pct = district["percentage"]

            fr_name = _offtake_name(str(district["name"]))

            fr_district: dict[str, Any] = {
                "name": fr_name,
                "purpose": "irrigation",
                "direction": -1,
                # PLP qri has no upper bound (GenPDMauleEtaFO); the
                # dist_* row ties it to qa105 <= QRiego105.
                "fmax": district_fmax,
            }
            anchor_junction = district.get("anchor_junction")
            if anchor_junction and cfg.get("enable_physical_anchoring", True):
                # Pure irrigation withdrawal — the retiro takes real
                # water at the district's own junction (no diversion
                # central; complements the dist_anclaje_* path).
                fr_district["junction_a"] = anchor_junction
            district_flow_rights.append(fr_district)
            if district.get("dry_stages"):
                numbers = [int(st.get("number", 0)) for st in self._get_stages()]
                fr_district["fmax"] = self._to_tb_sched(
                    [
                        0.0 if n in district["dry_stages"] else district_fmax
                        for n in numbers
                    ]
                )
            if district["river_offtake"]:
                # As the ecological flows: the floor is the river inflow of
                # each hydrology, capped by fmax.  No share row, no deficit.
                fr_district["fmax"] = self._to_tb_sched(
                    [
                        min(pct / 100.0 * q, float(district["canal_fmax"]))
                        for q in self._res105_stage_values()
                    ]
                )
                fr_district["fmin_rule"] = {
                    "axis": "inflow",
                    "flows": list(district["river_flow_refs"]),
                    "aggregate": "block",
                    "segments": [{"volume": 0.0, "slope": 1.0, "constant": 0.0}],
                }
                continue

            # PLP "entregas de riego" (genpdmaule.f:431-440):
            #   qri + qrhh = PRet · qa105     (qrhh only with slack,
            #   priced CostoRiegoNS105)
            lhs = f"flow_right('{fr_name}').flow"
            if district["has_slack"]:
                deficit_name = "deficit_" + fr_name.removeprefix("retiro_")
                district_flow_rights.append(
                    {
                        "name": deficit_name,
                        "purpose": "irrigation",
                        "direction": -1,
                        "target": 0,
                        "fmax": district_fmax,
                        "uvalue": -cost_shortfall,
                        **(
                            {"flow_mode": "stage_uniform"}
                            if self._variant["res105_shape"] == "stage_uniform"
                            else {}
                        ),
                    }
                )
                lhs += f" + flow_right('{deficit_name}').flow"
            district_constraints.append(
                {
                    "name": f"dist_{fr_name}",
                    "expression": (
                        f"{lhs} = {pct / 100.0} * "
                        "flow_right('maule_resolucion_105').flow"
                    ),
                    "description": f"{fr_name}: {pct}% of Res. 105 delivery",
                }
            )

        return district_flow_rights, district_constraints
