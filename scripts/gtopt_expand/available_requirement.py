# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Irrigation offtakes as hard requirements limited by the available water.

``offtake_requirement = available``: every offtake of the agreements must get
the smaller of its right and the water available for it, as a hard row and
with no price.  An operation table computes that flow before every solve from
the stage's own inflow, the seepage, the rights ledger and the lake volume at
the start of the stage; a carrier FlowRight holds it and a stage row asks for
the delivery.  ``priced`` keeps the shortfall costs (PLP form).

Water available, per stage:

* what passes in any case: the natural inflow below the lakes, the seepage
  and, in a deficit stage, La Invernada's own inflow (1947 art. 8) up to its
  tunnel;
* plus what the agreement lets the irrigators take from the lake: at most
  the remaining right, the volume above the reserve floor and the outlet.

The water that the plants release and that passes Armerillo is the irrigators'
too: ``_excess_outputs`` gives the part of that rule that is linear.

The Maule reserve water is spread over the rest of the season with PLP's own
factor (GetQsMaule, genpdmaule.f:612-640).  The Laja has no such factor in
PLP: the right is used until it ends, first irrigators first.

The part that reads a volume or a balance is a constant of the stage problem:
the SDDP cuts do not see its slope (docs/irrigation-agreements.md §7.8).
"""

from __future__ import annotations

import math
from collections.abc import Mapping, Sequence
from typing import Any

from gtopt_shared.agreement_files import MONTH_END_LIST

from .operation_table import HM3_PER_M3S_H

#: Stands for "no capacity known" [m3/s].
NO_LIMIT = 10000.0
#: Water the lake keeps above its reserve floor, as the floor row asks [hm3].
FLOOR_MARGIN = 0.02
#: Order in which the Laja demands take the water (2017 Acuerdo; the first
#: irrigators, their emergency volume, the second irrigators, Saltos).
LAJA_ORDER = ("1o_reg", "emergencia", "2o_reg", "saltos")

#: Armerillo water that the curve and the Melado offtake may leave free.
EXCESS_CARRIER = "maule_armerillo_exceso"
MAULE_TABLE = "maule_exigible"
LAJA_TABLE = "laja_exigible"
MAULE_CARRIER = "maule_res105_exigible"
#: Release of La Invernada that leaves the irrigation reserve in place.
RELEASE_CARRIER = "invernada_descarga_libre"
#: Share of the hydrologies whose missing irrigation the reserve covers
#: (1: the driest; 0.8 keeps nothing in the winter of a dry year).
RESERVE_COVERAGE = 1.0


def _outputs(exprs: Sequence[tuple[str, str]]) -> list[dict[str, str]]:
    return [{"name": name, "expr": expr} for name, expr in exprs]


def carrier(name: str, output: str) -> dict[str, Any]:
    """FlowRight pinned at an operation-table output."""
    return {
        "name": name,
        "purpose": "carrier",
        "direction": -1,
        "fmin_table": output,
        "fmax_table": output,
    }


def _curve_expr(segments: Sequence[Mapping[str, Any]], volume: str) -> str:
    """Seepage curve [m3/s] at ``volume``, as an expression."""
    lines = [
        f"{float(s['slope'])!r} * {volume} + {float(s['constant'])!r}" for s in segments
    ]
    expr = lines[-1]
    for line, following in zip(lines[-2::-1], segments[:0:-1], strict=True):
        expr = f"if({volume} < {float(following['volume'])!r}, {line}, {expr})"
    return expr


def irrigation_reserve(
    curve: Sequence[float],
    hours: Sequence[float],
    hydrologies: Sequence[tuple[Sequence[float], Sequence[float]]],
    coverage: float = RESERVE_COVERAGE,
) -> list[float]:
    """Water to have stored at the end of each stage for the irrigation [hm3].

    ``curve`` is the flow the lakes complete (0 out of the season),
    ``hydrologies`` one pair (inflow of the basin, inflow of both lakes that
    the irrigators may use) per hydrology, all [m3/s] per stage.  Looks ahead
    to the end of the first season that is not over: the stock with which no
    later stage runs short.  Of the hydrologies it takes the one that covers
    the share ``coverage`` of them (1: the driest).
    """
    n = len(curve)
    # End of the season that a stock at the end of stage i serves.
    ends = []
    for i in range(n):
        end = i + 1
        while end < n and curve[end] <= 0.0:
            end += 1
        while end < n and curve[end] > 0.0:
            end += 1
        ends.append(end)
    needs: list[list[float]] = []
    for basin, lakes in hydrologies:
        balance = [
            (max(c - q, 0.0) - own) * h * HM3_PER_M3S_H
            for c, q, own, h in zip(curve, basin, lakes, hours, strict=True)
        ]
        stock = []
        for i in range(n):
            need = 0.0
            for j in reversed(range(i + 1, ends[i])):
                need = max(need + balance[j], 0.0)
            stock.append(need)
        needs.append(stock)
    rank = max(math.ceil(coverage * len(needs) - 1e-9) - 1, 0)
    return [sorted(column)[rank] for column in zip(*needs, strict=True)]


def _reserve_outputs() -> list[tuple[str, str]]:
    """Stock of La Invernada for the irrigation and what it may release.

    A stage never has to keep more water than it has: the release left free
    is what tops the reserve, and at least what the 1947 art. 8 rule and the
    irrigation of the stage ask for.
    """
    k = repr(HM3_PER_M3S_H)
    return [
        ("q_del_lago", "min(q_lago, q_deficit)"),
        (
            "q_paso_invernada",
            "if(maule_invernada.deficit, min(q_invernada, q_tunel), 0)",
        ),
        (
            "q_guardada",
            f"max(min((v_invernada - v_inv_min) / ({k} * hours) + q_invernada,"
            " q_tunel) - q_paso_invernada, 0)",
        ),
        (
            "q_de_guardada",
            "if(friego > 0, min(q_guardada, q_deficit - q_del_lago), 0)",
        ),
        (
            "v_lago_riego",
            f"max(min(v_derecho, v + q_maule * {k} * hours - piso)"
            f" - q_del_lago * {k} * hours, 0)",
        ),
        ("v_reserva", "min(max(riego_futuro - v_lago_riego, 0), v_inv_max)"),
        (
            "q_libre",
            f"max((v_invernada - v_reserva) / ({k} * hours) + q_invernada,"
            " q_paso_invernada + q_de_guardada)",
        ),
        ("q_disponible", "q_paso + q_del_lago + q_de_guardada"),
    ]


def _excess_outputs(cfg: Mapping[str, Any], *, rivers: bool) -> list[tuple[str, str]]:
    """``q_exceso``: what the row at Armerillo may leave out [m3/s].

    Res. 105 gives the irrigators ``min(curve, q)`` of the flow ``q`` that
    passes Armerillo, also of the water the plants release for themselves.
    ``q`` is a decision, so that minimum is not a linear row; but for any
    ``q`` up to the largest possible one, ``q_max``,

        resto * delivery >= q - q_exceso
        q_exceso = m + max(q_max - m - resto * curve,
                           (1 - resto) * q_max - m, 0)

    is never above it (``m``: Melado offtake, ``resto``: share of the other
    districts), and it is exact when even ``q_max`` is below the curve.
    """
    k = repr(HM3_PER_M3S_H)
    melado = "min(q_rio, d_rio)" if rivers else "0"
    return [
        (
            "q_maule_max",
            f"min(q_salida, max(v + q_maule * {k} * hours - piso_fin, 0)"
            f" / ({k} * hours))",
        ),
        ("v_invernada_max", f"v_invernada + q_invernada * {k} * hours"),
        (
            "q_invernada_max",
            f"min(v_invernada_max / ({k} * hours), q_tunel_max"
            f" + max({_curve_expr(cfg['filtration_segments_invernada'], 'v_invernada_max')},"
            " 0))",
        ),
        ("q_max", "q_hoya + q_maule_max + q_invernada_max"),
        (
            "q_exceso",
            f"{melado} + max(max(q_max - {melado} - resto * curva,"
            f" (1 - resto) * q_max - {melado}), 0)",
        ),
    ]


def maule_table(cfg: Mapping[str, Any], per_stage: Mapping[str, Any]) -> dict[str, Any]:
    """Res. 105 flow the irrigators must get in a stage [m3/s].

    Reads ``maule_regimen``, ``maule_riego`` and ``maule_invernada``, so it
    goes after them.  ``river_offtake_flows`` are the rivers of the offtakes
    with an inflow floor of their own (Melado), ``d_rio`` what they may take
    and ``river_offtake_rest`` the share of the other districts.  ``per_stage``
    holds ``q_res105`` (the curve, less an agreed saving), ``friego``,
    ``vol_acum`` and ``dias_acum``.
    ``lake_covers_res105``: the lake completes the Res. 105 curve too, not
    only the 1947 table (``maule_lake_supply``).
    """
    k = repr(HM3_PER_M3S_H)
    rivers = [str(f) for f in cfg.get("river_offtake_flows") or []]
    resto = float(cfg.get("river_offtake_rest", 1.0))
    reserve = per_stage.get("riego_futuro")
    return {
        "name": MAULE_TABLE,
        "params": {
            "riego_max": float(cfg["gasto_riego_max"]),
            "p_riego": float(cfg["pct_riego_reserva"]) / 100.0,
            "resto": resto,
            "factor_futuro": float(cfg.get("factor_caudales_futuros", 1.0)),
            "repartir": float(bool(cfg.get("shortage_spread", True))),
            # 1: the lake completes the Res. 105 curve too (maule_lake_supply).
            "cubre_105": float(bool(cfg.get("lake_covers_res105", True))),
            "q_tunel": float(cfg.get("invernada_tunnel_cap") or 0.0),
            "q_tunel_max": float(cfg.get("invernada_tunnel_cap") or NO_LIMIT),
            "q_salida": float(cfg.get("maule_outlet_cap") or NO_LIMIT),
            # The extraordinary reserve in every stage, also in a week that
            # does not close the month: the closing week keeps its floor.
            "piso": float(cfg.get("v_util_min", 0.0))
            + float(cfg["v_reserva_extraord"])
            + FLOOR_MARGIN,
            **(
                {
                    "v_inv_min": float(cfg["v_min_invernada"]) + FLOOR_MARGIN,
                    "v_inv_max": float(cfg["v_max_invernada"]),
                }
                if reserve is not None
                else {}
            ),
        },
        "per_stage": {
            "curva": list(per_stage["q_res105"]),
            "ahorro": list(per_stage["q_ahorro"]),
            "friego": list(per_stage["friego"]),
            "vol_acum": list(per_stage["vol_acum"]),
            "dias_acum": list(per_stage["dias_acum"]),
            "d_rio": list(per_stage["d_rio"]),
            # Floor of the lake at the end of the stage.
            "piso_fin": [
                float(cfg.get("v_util_min", 0.0))
                + (float(cfg["v_reserva_extraord"]) if closes else 0.0)
                for closes in per_stage[MONTH_END_LIST]
            ],
            **({"riego_futuro": list(reserve)} if reserve is not None else {}),
        },
        "inputs": {
            "v": {"volume": cfg["central_maule"]},
            "v_invernada": {"volume": cfg["central_invernada"]},
            "q_hoya": {"inflow": list(cfg["hoya_flow_refs"])},
            "q_maule": {"inflow": [cfg["inflow_ref_maule"]]},
            "q_invernada": {"inflow": [cfg["inflow_ref_invernada"]]},
            "temporada_in": {"right_in": "maule_vol_gasto_riego_temp"},
            "riego_in": {"right_in": "maule_vol_reserva_ord_riego"},
            **({"q_rio": {"inflow": rivers}} if rivers else {}),
        },
        "outputs": _outputs(
            [
                # Passes Armerillo whatever the lake does.
                (
                    "q_paso",
                    "q_hoya + if(maule_invernada.deficit, min(q_invernada, q_tunel), 0)",
                ),
                # Remaining right of the irrigators at the start of the stage.
                (
                    "v_temporada",
                    "if(maule_regimen.temporada_set, maule_regimen.temporada_saldo,"
                    " temporada_in)",
                ),
                (
                    "v_derecho",
                    "if(maule_regimen.normal, v_temporada,"
                    " min(v_temporada, if(maule_regimen.reserva_set,"
                    f" maule_regimen.reserva_riego, riego_in)"
                    f" + p_riego * maule_riego.q_reserva * {k} * hours))",
                ),
                # PLP friego_corr: the reserve lasts the season (only below
                # the normal portion: 1947 art. 3 a gives the deficit in full).
                (
                    "reparto",
                    "if(repartir and not maule_regimen.normal and friego > 0 and dias_acum > 31,"
                    f" min(1, (maule_riego.riego_ini + 24 * {k} * dias_acum"
                    " * maule_riego.q_futuro * factor_futuro) / vol_acum), 1)",
                ),
                # What the lake completes: the 1947 table (art. 2) and, in the
                # irrigation season, the Res. 105 curve when it is larger.
                (
                    "q_regulado",
                    "if(cubre_105 and friego > 0,"
                    " max(friego * riego_max, curva), friego * riego_max)",
                ),
                # 1947 art. 2 and 3: the lake completes what does not pass.
                ("q_deficit", "max(reparto * q_regulado - q_paso, 0)"),
                (
                    "q_lago",
                    f"max(min(min(v_derecho, v + q_maule * {k} * hours"
                    f" - piso) / ({k} * hours), q_salida), 0)",
                ),
                *(
                    [("q_disponible", "q_paso + min(q_lago, q_deficit)")]
                    if reserve is None
                    else _reserve_outputs()
                ),
                *_excess_outputs(cfg, rivers=bool(rivers)),
                # The Melado offtake takes its own river first (its hard floor):
                # only what it leaves can be shared by the other districts.
                (
                    "q_comun",
                    "(q_disponible - min(q_rio, d_rio)) / resto"
                    if rivers
                    else "q_disponible",
                ),
                (
                    "q_res105",
                    "max(min(curva, min(q_disponible, q_comun) - ahorro), 0)",
                ),
            ]
        ),
    }


def _steepest(segments: Sequence[Mapping[str, Any]], floor: float) -> float:
    """Largest seepage slope [m3/s per hm3] at a volume above ``floor``."""
    ends = [float(seg["volume"]) for seg in segments[1:]] + [NO_LIMIT]
    return max(
        float(seg["slope"])
        for seg, end in zip(segments, ends, strict=True)
        if end > floor
    )


def laja_table(
    cfg: Mapping[str, Any],
    demand: Mapping[str, list[float]],
    offtakes: Sequence[Mapping[str, Any]],
    *,
    season_open: list[float],
    remaining_allowance: bool,
    outlet: list[float] | None = None,
    floor: list[float] | None = None,
) -> dict[str, Any]:
    """Flow every Laja offtake must get in a stage [m3/s].

    ``demand`` holds the gross flow of each category of :data:`LAJA_ORDER`,
    ``offtakes`` one entry per district and category (``name``, ``category``,
    ``pct`` and, when known, ``inflows`` = the flows above the node and
    ``capacity``).  A shortage falls on the last category first; inside a
    category every district keeps its share.
    """
    k = repr(HM3_PER_M3S_H)
    piso = [
        max(float(cfg["vol_muerto"]), v) + FLOOR_MARGIN
        for v in floor or [0.0] * len(season_open)
    ]
    refs = [str(f) for f in cfg["hoya_flow_refs"]]
    inputs: dict[str, Any] = {
        "v": {"volume": cfg["central_laja"]},
        "q_hoya": {"inflow": refs},
        "q_filt": {
            "seepage": cfg["central_laja"],
            "segments": cfg["filtration_segments"],
        },
        "riego_in": {"right_in": "laja_vol_der_riego"},
        "mixto_in": {"right_in": "laja_vol_der_mixto"},
        "anticipo_in": {"right_in": "laja_vol_gasto_anticipado"},
    }
    lake_flow = cfg.get("inflow_ref_laja")
    own = "q_laja" if lake_flow else "0"
    if lake_flow:
        inputs["q_laja"] = {"inflow": [lake_flow]}
    anticipo = "a_max - anticipo_in" if remaining_allowance else "anticipo_in"
    outputs: list[tuple[str, str]] = [
        (
            "v_derecho",
            "if(laja_eltoro.derechos_set, laja_eltoro.der_riego"
            f" - max({anticipo}, 0) + laja_eltoro.der_mixto, riego_in + mixto_in)",
        ),
        (
            "q_lago",
            f"if(abierto, max(min(min(v_derecho, v + ({own} - q_filt) * {k}"
            f" * hours - piso) / ({k} * hours),"
            " min(q_salida, laja_eltoro.q_defm)), 0), 0)",
        ),
        (
            # The LP seeps by the volume at the END of the stage, below ``v``
            # when the lake falls: count the least it can give.
            "q_filt_fin",
            f"max(q_filt - p_filt * max(q_filt + q_lago - {own}, 0) * {k} * hours, 0)",
        ),
        (
            "q_1o_reg",
            "max(min(laja_eltoro.q_primeros, q_hoya + q_filt_fin + q_lago), 0)",
        ),
    ]
    # Subtract one category after the other: a category that takes all the
    # rest leaves exactly 0, which `available - (a + b)` does not.
    taken = "q_1o_reg"
    for category in LAJA_ORDER[1:]:
        outputs.append(
            (
                f"q_{category}",
                f"max(min(d_{category}, q_hoya + q_filt_fin + q_lago - {taken}), 0)",
            )
        )
        taken += f" - q_{category}"
    by_flows: dict[tuple[str, ...], str] = {}
    for i, offtake in enumerate(offtakes):
        flow = f"{float(offtake['pct'])!r} * q_{offtake['category']}"
        inflows = tuple(str(f) for f in offtake.get("inflows") or refs)
        if not set(refs) <= set(inflows):
            # Upstream of part of the inflow: only what reaches the node.
            if inflows not in by_flows:
                by_flows[inflows] = f"q_nodo_{len(by_flows) + 1}"
                inputs[by_flows[inflows]] = {"inflow": list(inflows)}
            flow = f"min({flow}, {by_flows[inflows]} + q_filt_fin + q_lago)"
        if offtake.get("capacity") is not None:
            flow = f"min({flow}, {float(offtake['capacity'])!r})"
        outputs.append((f"entrega_{i + 1}", flow))
    return {
        "name": LAJA_TABLE,
        "params": {
            "a_max": float(cfg["max_anticipated"]),
            "p_filt": _steepest(cfg["filtration_segments"], min(piso)),
        },
        "per_stage": {
            "abierto": season_open,
            "q_salida": outlet or [NO_LIMIT] * len(season_open),
            # Dead volume, or what the later minimum volumes need.
            "piso": piso,
            **{f"d_{c}": list(demand[c]) for c in LAJA_ORDER[1:]},
        },
        "inputs": inputs,
        "outputs": _outputs(outputs),
    }
