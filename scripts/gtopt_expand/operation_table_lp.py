# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the PLP operation tables into an expanded irrigation agreement.

:mod:`gtopt_expand.operation_table` holds the tables themselves (what
``FijaMaule`` / ``FijaLajaM`` compute between stages).  This module emits
them as ``operation_table_array`` and points the rights of the agreement at
their outputs, in place of the stage-start bound rules, the calendar
resets and the per-hydrology inflow rules (irrigation option
``operation_tables = tables``).
"""

from __future__ import annotations

import calendar
import logging
from collections.abc import Iterable, Mapping
from typing import Any

from gtopt_shared.agreement_files import MONTH_END_LIST

from .operation_table import laja_plp_tables, maule_plp_tables

_logger = logging.getLogger(__name__)

#: FlowRight fields a table bound replaces.
_BOUND_FIELDS = ("fmin", "fmax", "bound_rule", "fmin_rule", "fmax_rule")
#: VolumeRight fields a table start balance replaces.
_START_FIELDS = (
    "reset_month",
    "reset_monthly",
    "reset_value",
    "reset_at_start",
    "reset_credit_right",
    "reset_debit_right",
    "reset_debit_mode",
    "bound_rule",
)


def table_entity(table: Mapping[str, Any]) -> dict[str, Any]:
    """One ``operation_table_array`` entry of a reference table."""
    entity: dict[str, Any] = {"name": table["name"]}
    for key in ("params", "per_stage"):
        if table.get(key):
            entity[key] = {k: _numbers(v) for k, v in table[key].items()}
    inputs = []
    for name, spec in table.get("inputs", {}).items():
        inputs.append({"name": name, **spec})
    if inputs:
        entity["inputs"] = inputs
    entity["outputs"] = [dict(output) for output in table["outputs"]]
    return entity


def _numbers(value: Any) -> Any:
    if isinstance(value, (list, tuple)):
        return [float(v) for v in value]
    return float(value)


def _bind(entity: dict[str, Any], low: str | None, high: str | None) -> None:
    """Take the bounds of a FlowRight from table outputs."""
    if entity.get("uvalue") is not None or entity.get("fcost") is not None:
        _logger.debug("%s keeps its bound rule (priced right)", entity["name"])
        return
    for field in _BOUND_FIELDS:
        entity.pop(field, None)
    if low is not None:
        entity["fmin_table"] = low
    if high is not None:
        entity["fmax_table"] = high


def _start(entity: dict[str, Any], **fields: str) -> None:
    """Take the stage-start balance of a VolumeRight from table outputs."""
    for field in _START_FIELDS:
        entity.pop(field, None)
    entity.update(fields)


def _grant_slope(
    cfg: Mapping[str, Any], ledger: dict[str, Any], volume: str, output: str
) -> None:
    """Give a right granted from a lake volume its slope in the SDDP cuts.

    PLP writes the grant as a constant of the stage LP (genpdmaule.f:802-810,
    977-987; genpdlajam.f:624-649), so its cuts leave out
    d(right)/d(volume) x (dual of the right) (``grant_volume_slope = none``).
    """
    if cfg.get("grant_volume_slope"):
        ledger["start_set_volume"] = volume
        ledger["start_set_slope"] = output


def _month_number(name: str) -> float:
    """Calendar month (1-12) of a ``reset_month`` name."""
    return float(1 + [m.lower() for m in calendar.month_name[1:]].index(name.lower()))


def _uncap(ledger: dict[str, Any]) -> None:
    """Drop the cap of a balance that a table sets at the stage start.

    PLP limits what it assigns (the table does the same) and leaves the
    balance itself unbounded (genpdlajam.f:362, genpdmaule.f:542).  With a
    cap on an equality ledger, one more hm3 of a full right would force its
    use, and the SDDP cuts would give the right a negative value.
    """
    ledger.pop("emax", None)


def keep_unused_rights(
    ledgers: Iterable[dict[str, Any]], *, priced: bool = False
) -> None:
    """Drop the free disposal of the ledgers next to operation tables.

    The tables read the balances (what was used in advance, what is left
    for the compensation), as PLP does from its equality ledgers
    (genpdlajam.f:229-252).  A right the LP may throw away for free makes
    those readings arbitrary.  A ledger with a holding cost keeps it, unless
    *priced* (``unused_rights = keep``: PLP cannot drop a stored economy,
    genpdmaule.f:317-321).
    """
    for ledger in ledgers:
        if priced or not ledger.get("ecost"):
            ledger.pop("forfeit", None)


def _by_name(entities: Iterable[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    return {str(entity["name"]): entity for entity in entities}


def _missing(cfg: Mapping[str, Any], keys: Iterable[str]) -> list[str]:
    return [key for key in keys if not cfg.get(key)]


def maule_tables_ready(cfg: Mapping[str, Any]) -> bool:
    """Whether the case resolves every state the Maule tables read."""
    missing = _missing(
        cfg,
        (
            "hoya_flow_refs",
            "inflow_ref_maule",
            "inflow_ref_invernada",
            "filtration_segments_invernada",
        ),
    )
    if missing:
        _logger.warning(
            "maule: operation tables need %s; the bound rules are used", missing
        )
    return not missing


def apply_maule_tables(
    cfg: Mapping[str, Any],
    per_stage: Mapping[str, list[float]],
    flow_rights: list[dict[str, Any]],
    volume_rights: list[dict[str, Any]],
    *,
    flow_cap: float,
) -> list[dict[str, Any]]:
    """Point the Maule rights at the tables; returns the table entities."""
    if int(cfg.get("ano_mod_auto", 0) or 0) > 0:
        _logger.warning(
            "maule: AnoModQRiegoRes > 0: the reduced irrigation factor enters"
            " QDefRiego, not the delivery targets"
        )
    flows, ledgers = _by_name(flow_rights), _by_name(volume_rights)
    qmax_425 = float(cfg.get("qmax_425", 0.0) or 0.0)
    tables = maule_plp_tables(
        {
            "maule": cfg["central_maule"],
            "invernada": cfg["central_invernada"],
            "colbun": cfg["central_colbun"],
            "inflow_maule": cfg["inflow_ref_maule"],
            "inflow_invernada": cfg["inflow_ref_invernada"],
            "inflow_hoya": list(cfg["hoya_flow_refs"]),
            "invernada_segments": cfg["filtration_segments_invernada"],
            "has_initial_rights": float(cfg.get("v_der_rext_elec_ini") or 0.0) > 0.0
            or float(cfg.get("v_der_rext_riego_ini") or 0.0) > 0.0,
            "reserve_electric_once": bool(cfg.get("reserve_electric_once", False)),
            "v_util_min": cfg.get("v_util_min", 0.0),
            "v_reserva_extraord": cfg["v_reserva_extraord"],
            "v_reserva_ordinaria": cfg["v_reserva_ordinaria"],
            "p_elec": float(cfg["pct_elec_reserva"]) / 100.0,
            "p_riego": float(cfg["pct_riego_reserva"]) / 100.0,
            "v_comp_max": cfg["v_comp_elec_max"],
            "gasto_riego_max": cfg["gasto_riego_max"],
            "gasto_maule_min": cfg.get("caudal_min_embalsa", 0.0),
            "ano_mod": cfg.get("ano_mod_auto", 0),
            "factor_caudales_futuros": cfg.get("factor_caudales_futuros", 1.0),
            "mod_res105": bool(cfg.get("mod_auto_res105", False)),
            "econ_acum_anual": bool(cfg.get("econ_inver_acumulables", False)),
            "vol_425": cfg.get("v_cota_425", 0.0) or 0.0,
            "extr_max_425": qmax_425,
            "maule_spill": cfg.get("anchor_spill_ref_maule")
            or cfg.get("drain_ref_maule"),
            "economies": "invernada_vol_econ" in ledgers
            and bool(cfg.get("seepage_ref_invernada")),
            "invernada_inflow_sol": f"flow('{cfg['inflow_ref_invernada']}').flow",
            "invernada_seepage_sol": f"seepage('{cfg.get('seepage_ref_invernada')}')"
            ".flow",
            **{k: v for k, v in per_stage.items() if k != MONTH_END_LIST},
        }
    )
    by_table = {table["name"]: table for table in tables}

    # Caps of the rights in each regime (FijaMaule leaves them at DINFTY).
    regimen = by_table["maule_regimen"]
    regimen["params"]["tope"] = flow_cap
    regimen["per_stage"] = {
        "en_temporada": [float(f > 0) for f in per_stage["friego"]],
        MONTH_END_LIST: list(per_stage[MONTH_END_LIST]),
    }
    regimen["outputs"] += [
        # Lake floor in the stage that closes a month (month_end rows).
        {"name": "piso", "expr": f"v_util_min + if({MONTH_END_LIST}, v_extraord, 0)"},
        {"name": "max_normal", "expr": "if(normal, tope, 0)"},
        {"name": "max_ordinario", "expr": "if(normal, 0, tope)"},
        {"name": "max_normal_riego", "expr": "max_normal * en_temporada"},
        {"name": "max_ordinario_riego", "expr": "max_ordinario * en_temporada"},
    ]
    # The seasonal counter restarts in every stage out of the season
    # (genpdmaule.f:788, ``IF (.NOT. EnRiego)``) and when the season opens.
    season = ledgers["maule_vol_gasto_riego_temp"]
    regimen["params"]["v_riego_temp"] = float(season["emax"])
    regimen["params"]["mes_riego"] = _month_number(season["reset_month"])
    regimen["outputs"] += [
        {
            "name": "temporada_set",
            "expr": "not en_temporada or (month == mes_riego and month_start)",
        },
        {"name": "temporada_saldo", "expr": "v_riego_temp"},
    ]
    _uncap(season)
    _start(
        season,
        start_set_if="maule_regimen.temporada_set",
        start_set="maule_regimen.temporada_saldo",
    )
    invernada = by_table["maule_invernada"]
    invernada["params"]["q_max"] = float(cfg.get("qmax_invernada", 200.0))
    invernada["outputs"] += [
        {"name": "max_deficit", "expr": "if(deficit, q_max, 0)"},
        {"name": "max_sin_deficit", "expr": "if(deficit, 0, q_max)"},
    ]

    bounds = {
        "maule_gasto_normal_elec": (None, "maule_regimen.max_normal"),
        "maule_gasto_normal_riego": (None, "maule_regimen.max_normal_riego"),
        "maule_gasto_ordinario_elec": (None, "maule_regimen.max_ordinario"),
        "maule_gasto_ordinario_riego": (None, "maule_regimen.max_ordinario_riego"),
        "maule_compensacion_elec": (None, "maule_regimen.max_normal"),
        "maule_regimen_normal": ("maule_regimen.normal", "maule_regimen.normal"),
        "maule_qdef_riego": ("maule_riego.q_def", "maule_riego.q_def"),
        "maule_aporte_reserva": ("maule_riego.q_reserva", "maule_riego.q_reserva"),
        "maule_econ_invernada": (None, "maule_regimen.max_normal"),
        "maule_cota_425": (None, "maule_colbun_425.extraccion_max"),
        "invernada_deficit": (None, "maule_invernada.max_deficit"),
        "invernada_sin_deficit": (None, "maule_invernada.max_sin_deficit"),
    }
    for name, (low, high) in bounds.items():
        # The economies are usable in every regime without their own rule.
        if name in flows and (
            name != "maule_econ_invernada" or "bound_rule" in flows[name]
        ):
            _bind(flows[name], low, high)
    if "maule_cota_425" not in flows:
        tables.remove(by_table["maule_colbun_425"])

    for name, output in (
        ("maule_vol_reserva_ord_elec", "reserva_elec"),
        ("maule_vol_reserva_ord_riego", "reserva_riego"),
    ):
        ledger = ledgers[name]
        # PLP caps neither the balance nor its accrual per stage.
        _uncap(ledger)
        ledger["saving_rate"] = flow_cap
        _start(
            ledger,
            start_set_if="maule_regimen.reserva_set",
            start_set=f"maule_regimen.{output}",
        )
        _grant_slope(
            cfg, ledger, str(cfg["central_maule"]), f"maule_regimen.{output}_dv"
        )
    _uncap(ledgers["maule_vol_compensacion_elec"])
    _start(
        ledgers["maule_vol_compensacion_elec"],
        start_set_if="maule_compensacion.tope",
        start_set="maule_compensacion.saldo",
        start_add="maule_compensacion.deposito",
    )
    if "invernada_vol_econ" in ledgers and cfg.get("seepage_ref_invernada"):
        _start(
            ledgers["invernada_vol_econ"],
            start_set_if="maule_invernada.econ_set",
            start_set="maule_invernada.econ_inicial",
            start_add="maule_invernada.econ_deposito",
        )
    return [table_entity(table) for table in tables]


def laja_tables_ready(cfg: Mapping[str, Any]) -> bool:
    """Whether the case resolves every state the Laja table reads."""
    missing = _missing(cfg, ("hoya_flow_refs", "filtration_segments"))
    if missing:
        _logger.warning(
            "laja: operation tables need %s; the bound rules are used", missing
        )
    return not missing


def apply_laja_tables(
    cfg: Mapping[str, Any],
    per_stage: Mapping[str, list[float]],
    flow_rights: list[dict[str, Any]],
    volume_rights: list[dict[str, Any]],
    *,
    months: Mapping[str, int],
    remaining_allowance: bool,
) -> list[dict[str, Any]]:
    """Point the Laja rights at the table; returns the table entities.

    ``remaining_allowance``: the anticipado ledger holds what is left of the
    allowance (``balance_cost``) instead of what was used.
    """
    flows, ledgers = _by_name(flow_rights), _by_name(volume_rights)
    (table,) = laja_plp_tables(
        {
            "laja": cfg["central_laja"],
            "inflow_hoya": list(cfg["hoya_flow_refs"]),
            "laja_segments": cfg["filtration_segments"],
            "zone_widths": [float(w) for w in cfg["zone_widths"]],
            "riego_base": float(cfg["irr_base"]),
            "f_riego": [float(f) for f in cfg["irr_factors"]],
            "elec_base": float(cfg["elec_base"]),
            "f_elec": [float(f) for f in cfg["elec_factors"]],
            "mixto_base": float(cfg["mixed_base"]),
            "f_mixto": [float(f) for f in cfg["mixed_factors"]],
            "riego_max": cfg["max_irr"],
            "elec_max": cfg["max_elec"],
            "mixto_max": cfg["max_mixed"],
            "v_muerto": cfg["vol_muerto"],
            "q_filt_hist": cfg.get("filtracion_laja", 0.0),
            **months,
            **per_stage,
        }
    )

    _bind(flows["laja_qdefm"], "laja_eltoro.q_defm", "laja_eltoro.q_defm")
    for name, output in (
        ("laja_vol_der_riego", "der_riego"),
        ("laja_vol_der_electrico", "der_electrico"),
        ("laja_vol_der_mixto", "der_mixto"),
    ):
        _uncap(ledgers[name])
        _start(
            ledgers[name],
            start_set_if="laja_eltoro.derechos_set",
            start_set=f"laja_eltoro.{output}",
        )
        # The mixed right is a step of the volume: no slope.
        if output != "der_mixto":
            _grant_slope(
                cfg,
                ledgers[name],
                str(cfg["central_laja"]),
                f"laja_eltoro.{output}_dv",
            )
    # The irrigation right starts net of the water taken in advance; the
    # cuts keep the slope of that counter, as in PLP (genpdlajam.f:234-239).
    ledgers["laja_vol_der_riego"].update(
        reset_debit_right="laja_vol_gasto_anticipado",
        reset_debit_mode="remaining" if remaining_allowance else "spent",
    )
    return [table_entity(table)]
