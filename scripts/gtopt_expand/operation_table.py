# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operation tables of the irrigation agreements, with a reference evaluator.

An ``operation_table`` turns the stage-start state (reservoir volumes,
VolumeRight balances, the previous stage's solved flows) and the stage's own
inflows into plain numbers, as PLP does in ``FijaMaule`` / ``FijaLajaM``
before every solve.  The LP only receives bounds, right-hand sides and
stage-start balances from it.

* :func:`maule_plp_tables` and :func:`laja_plp_tables` build the
  ``operation_table_array`` entries that reproduce PLP (genpdmaule.f,
  genpdlajam.f), one table per agreement rule group.
* :func:`evaluate_tables` is the reference evaluator.  The expression
  grammar is small on purpose: numbers, names, ``table.output``,
  ``+ - * /``, comparisons, ``and`` / ``or`` / ``not`` and the functions
  ``min max clamp abs if``.

Built-in names: ``month`` (calendar, 1-12), ``first_stage``,
``month_start`` (1 when the stage opens a calendar month; 0 in the first
stage, where PLP never resets), ``hours`` and ``prev_hours``.
"""

from __future__ import annotations

import ast
import math
import re
from collections.abc import Callable, Mapping, Sequence
from typing import Any

#: hm3 per (m3/s x h).
HM3_PER_M3S_H = 0.0036

_IF = re.compile(r"\bif\s*\(")
_BINARY: dict[type[ast.operator], Callable[[float, float], float]] = {
    ast.Add: lambda a, b: a + b,
    ast.Sub: lambda a, b: a - b,
    ast.Mult: lambda a, b: a * b,
    ast.Div: lambda a, b: a / b,
}
_COMPARE: dict[type[ast.cmpop], Callable[[float, float], bool]] = {
    ast.Lt: lambda a, b: a < b,
    ast.LtE: lambda a, b: a <= b,
    ast.Gt: lambda a, b: a > b,
    ast.GtE: lambda a, b: a >= b,
    ast.Eq: lambda a, b: a == b,
    ast.NotEq: lambda a, b: a != b,
}


class OperationTableError(ValueError):
    """An operation table that cannot be evaluated."""


def _call(name: str, args: list[float]) -> float:
    if name == "min" and args:
        return min(args)
    if name == "max" and args:
        return max(args)
    if name == "abs" and len(args) == 1:
        return abs(args[0])
    if name == "clamp" and len(args) == 3:
        return min(max(args[0], args[1]), args[2])
    raise OperationTableError(f"unknown function or wrong arity: {name}/{len(args)}")


def _eval(node: ast.expr, names: Mapping[str, float]) -> float:
    """Evaluate one node; conditions are 0 / 1."""
    # pylint: disable=too-many-return-statements
    if isinstance(node, ast.Constant) and isinstance(node.value, (int, float)):
        return float(node.value)
    if isinstance(node, (ast.Name, ast.Attribute)):
        key = ast.unparse(node)
        if key not in names:
            raise OperationTableError(f"unknown name '{key}'")
        return float(names[key])
    if isinstance(node, ast.BinOp) and type(node.op) in _BINARY:
        left, right = _eval(node.left, names), _eval(node.right, names)
        if isinstance(node.op, ast.Div) and right == 0.0:
            raise OperationTableError("division by zero")
        return _BINARY[type(node.op)](left, right)
    if isinstance(node, ast.UnaryOp):
        value = _eval(node.operand, names)
        if isinstance(node.op, ast.Not):
            return float(value == 0.0)
        if isinstance(node.op, ast.USub):
            return -value
    if isinstance(node, ast.BoolOp):
        flags = (_eval(v, names) != 0.0 for v in node.values)
        return float(all(flags) if isinstance(node.op, ast.And) else any(flags))
    if isinstance(node, ast.Compare) and len(node.ops) == 1:
        compare = _COMPARE.get(type(node.ops[0]))
        if compare is not None:
            return float(
                compare(_eval(node.left, names), _eval(node.comparators[0], names))
            )
    if isinstance(node, ast.Call) and isinstance(node.func, ast.Name):
        if node.func.id == "if_" and len(node.args) == 3:
            chosen = node.args[1] if _eval(node.args[0], names) else node.args[2]
            return _eval(chosen, names)
        return _call(node.func.id, [_eval(a, names) for a in node.args])
    raise OperationTableError(f"unsupported expression '{ast.unparse(node)}'")


def evaluate_expression(text: str, names: Mapping[str, float]) -> float:
    """Value of @p text; raises :class:`OperationTableError` when undefined."""
    try:
        tree = ast.parse(_IF.sub("if_(", text), mode="eval")
    except SyntaxError as exc:
        raise OperationTableError(f"bad expression '{text}'") from exc
    value = _eval(tree.body, names)
    if not math.isfinite(value):
        raise OperationTableError(f"non-finite value of '{text}'")
    return value


def seepage_value(segments: Sequence[Mapping[str, float]], volume: float) -> float:
    """PLP ``FFiltracionesi``: the line of the last segment with v0 <= volume."""
    active = segments[0]
    for seg in segments:
        if seg["volume"] <= volume:
            active = seg
    return active["constant"] + active["slope"] * volume


def evaluate_tables(
    tables: Sequence[Mapping[str, Any]],
    stage: int,
    builtins: Mapping[str, float],
    read_state: Callable[[Mapping[str, Any]], float],
    previous: Mapping[str, float] | None,
) -> dict[str, float]:
    """Outputs of every table in one (scenario, stage), keyed ``table.output``.

    Tables are evaluated in array order, so a table reads only the outputs of
    earlier ones.  @p read_state resolves the ``volume`` / ``inflow`` /
    ``right_in`` / ``prev_sol`` inputs (and the volume of a ``seepage``).
    @p previous holds the previous stage's FORWARD outputs, ``None`` in the
    first stage, where a ``prev`` input takes its ``initial``.
    """
    results: dict[str, float] = {}
    for table in tables:
        name = table["name"]
        names: dict[str, float] = {**builtins, **results, **table.get("params", {})}
        for key, values in table.get("per_stage", {}).items():
            names[key] = values[stage]
        for key, spec in table.get("inputs", {}).items():
            if "prev" in spec:
                names[key] = (
                    spec["initial"]
                    if previous is None
                    else previous[f"{name}.{spec['prev']}"]
                )
            elif "seepage" in spec:
                volume = read_state({"volume": spec["seepage"]})
                names[key] = seepage_value(spec["segments"], volume)
            else:
                names[key] = read_state(spec)
        for output in table["outputs"]:
            try:
                value = evaluate_expression(output["expr"], names)
            except OperationTableError as exc:
                raise OperationTableError(
                    f"operation_table '{name}', output '{output['name']}', "
                    f"stage {stage}: {exc}"
                ) from exc
            names[output["name"]] = value
            results[f"{name}.{output['name']}"] = value
    return results


def _outputs(**exprs: str) -> list[dict[str, str]]:
    return [{"name": name, "expr": expr} for name, expr in exprs.items()]


def maule_plp_tables(cfg: Mapping[str, Any]) -> list[dict[str, Any]]:
    """The Maule agreement as PLP sets it between stages (``FijaMaule``).

    Volumes in hm3, flows in m3/s.  ``cfg`` carries the plpmaulen.dat values,
    the reservoir and inflow names, and the per-stage irrigation demand.
    ``previous_solution = False`` leaves out what reads the solved flows of the
    previous stage (the spill deduction and the Invernada economies).
    """
    solved = cfg.get("previous_solution", True)
    regimen: dict[str, Any] = {
        "name": "maule_regimen",
        "_note": "genpdmaule.f:757-811, 977-987",
        "params": {
            "v_util_min": cfg["v_util_min"],
            "v_extraord": cfg["v_reserva_extraord"],
            "v_ordinaria": cfg["v_reserva_ordinaria"],
            "una_vez_al_ano": float(cfg.get("reserve_electric_once", False)),
            "p_elec": cfg["p_elec"],
            "p_riego": cfg["p_riego"],
        },
        "inputs": {
            "v": {"volume": cfg["maule"]},
            # PLP provisions on "no rights assigned" (IVMDOEF and IVMDORF
            # <= 0), which a normal stage leaves behind.  The remaining
            # balance cannot tell this: exhausted rights also read 0.
            "normal_prev": {
                "prev": "normal",
                "initial": float(not cfg["has_initial_rights"]),
            },
            "elec_dada_prev": {
                "prev": "elec_dada",
                "initial": float(cfg["has_initial_rights"]),
            },
        },
        "outputs": _outputs(
            v_util="v - v_util_min",
            normal="v_util >= v_ordinaria + v_extraord",
            entering="not normal and normal_prev",
            january="month == 1 and month_start",
            reserva_set="normal or entering or january",
            # 1947 art. 5 b: the electric share of the reserve counts at most
            # once per calendar year.  PLP grants it again on every entry.
            elec_repetida="una_vez_al_ano and entering and not january"
            " and elec_dada_prev",
            elec_dada="if(january, not normal, entering or elec_dada_prev)",
            reserva_elec="if(normal or elec_repetida, 0,"
            " p_elec * (v_util - v_extraord))",
            reserva_riego="if(normal, 0, p_riego * (v_util - v_extraord))",
            # d(right) / d(lake volume), for the SDDP cuts.
            reserva_elec_dv="if(normal or elec_repetida, 0, p_elec)",
            reserva_riego_dv="if(normal, 0, p_riego)",
            # Below the extraordinary reserve PLP opens both accounts with a
            # negative balance, p x (v_util - v_extraord).  A set balance is
            # never negative here: the inflow that refills the lake up to the
            # reserve accrues no rights (q_reserva), which is the same sum.
            bajo_reserva="if(reserva_set, max(v_extraord - v_util, 0), 0)",
        ),
    }
    riego: dict[str, Any] = {
        "name": "maule_riego",
        "_note": "genpdmaule.f:597-639, 829-839",
        "params": {
            "gasto_riego_max": cfg["gasto_riego_max"],
            "p_riego": cfg["p_riego"],
            "ano_mod": cfg["ano_mod"],
            "factor_futuro": cfg["factor_caudales_futuros"],
            "mod_res105": float(cfg["mod_res105"]),
        },
        "per_stage": {
            "friego": cfg["friego"],
            "q_res105_base": cfg["q_res105"],
            "vol_acum": cfg["vol_acum"],
            "dias_acum": cfg["dias_acum"],
            # the reduction applies from the year ano_mod on
            "ano_vigente": cfg["ano_vigente"],
        },
        "inputs": {
            "q_hoya": {"inflow": cfg["inflow_hoya"]},
            "q_maule": {"inflow": [cfg["inflow_maule"]]},
            "q_filt": {
                "seepage": cfg["invernada"],
                "segments": cfg["invernada_segments"],
            },
            "riego_in": {"right_in": "maule_vol_reserva_ord_riego"},
        },
        "outputs": _outputs(
            mod_on="not maule_regimen.normal and friego > 0 and ano_mod > 0 "
            "and ano_vigente and dias_acum > 31",
            # PLP reads the balance after the ordinary-reserve entry but
            # BEFORE the January provision (:829 against :977).
            riego_ini="if(maule_regimen.entering, maule_regimen.reserva_riego, "
            "riego_in)",
            q_futuro="p_riego * q_maule + q_hoya + q_filt",
            friego_corr="if(mod_on, min(1, (riego_ini + 24 * 0.0036 * dias_acum "
            "* q_futuro * factor_futuro) / vol_acum), 1)",
            q_def="max(friego_corr * friego * gasto_riego_max - q_hoya, 0)",
            # IQMNIH: the inflow accrues reserve rights only while the
            # ordinary reserve is active (:862-866).
            q_reserva="if(maule_regimen.normal, 0, "
            "max(q_maule - maule_regimen.bajo_reserva / (0.0036 * hours), 0))",
            q_res105="if(mod_res105, friego_corr, 1) * q_res105_base",
        ),
    }
    compensacion: dict[str, Any] = {
        "name": "maule_compensacion",
        "_note": "genpdmaule.f:941-967",
        "params": {"comp_max": cfg["v_comp_max"]},
        "inputs": {
            "comp_in": {"right_in": "maule_vol_compensacion_elec"},
            "anual_in": {"right_in": "maule_vol_gasto_elec_anual"},
            "vertido_prev": {
                "prev_sol": cfg.get("maule_spill"),
                "aggregate": "volume",
            },
        },
        "outputs": _outputs(
            anual="if(maule_regimen.january, "
            "min(comp_max, comp_in + max(anual_in, 0)) - comp_in, 0)",
            saldo="max(comp_in + anual - vertido_prev, 0)",
            # At the cap the balance no longer depends on what came in, so
            # the cuts have no slope on it (PLP CompElecMaxed,
            # genpdmaule.f:955).
            tope="maule_regimen.january and comp_in + max(anual_in, 0) >= comp_max",
            deposito="if(tope, 0, saldo - comp_in)",
        ),
    }
    invernada: dict[str, Any] = {
        "name": "maule_invernada",
        "_note": "genpdmaule.f:641-647, 915-925, 989-992",
        "params": {
            "gasto_maule_min": cfg["gasto_maule_min"],
            "acumula_anual": float(cfg["econ_acum_anual"]),
        },
        "per_stage": {"friego": cfg["friego"]},
        "inputs": {
            "q_hoya": {"inflow": cfg["inflow_hoya"]},
            "q_invernada": {"inflow": [cfg["inflow_invernada"]]},
            "q_filt": {
                "seepage": cfg["invernada"],
                "segments": cfg["invernada_segments"],
            },
            "q_def_prev": {"prev": "q_def", "initial": 0.0},
            "qidn_prev": {"prev_sol": "flow_right('invernada_deficit').flow"},
            # Net inflow of the solved stage.  PLP reads IQNINV, which the
            # relaxed rule bounds from above by this value and leaves lower
            # only where no economy arises.
            "afl_prev": {"prev_sol": cfg.get("invernada_inflow_sol")},
            "filt_prev": {"prev_sol": cfg.get("invernada_seepage_sol")},
        },
        "outputs": _outputs(
            q_def="maule_riego.q_def",
            deficit="q_def > q_filt or q_hoya + q_invernada < friego * gasto_maule_min",
            econ_deposito="if(q_def_prev > 0, max(qidn_prev - max(afl_prev - filt_prev, 0), 0) "
            "* 0.0036 * prev_hours, 0)",
            econ_set="maule_regimen.january and not acumula_anual",
            econ_inicial="0",
        ),
    }
    colbun: dict[str, Any] = {
        "name": "maule_colbun_425",
        "_note": "genpdmaule.f:1052-1063",
        "params": {"vol_425": cfg["vol_425"], "extr_max": cfg["extr_max_425"]},
        "inputs": {"v": {"volume": cfg["colbun"]}},
        "outputs": _outputs(extraccion_max="if(v >= vol_425, extr_max, 0)"),
    }
    if not solved or not cfg.get("maule_spill"):
        del compensacion["inputs"]["vertido_prev"]
        for out in compensacion["outputs"]:
            out["expr"] = out["expr"].replace(" - vertido_prev", "")
    if not solved or not cfg.get("economies", True):
        for name in ("q_def_prev", "qidn_prev", "afl_prev", "filt_prev"):
            del invernada["inputs"][name]
        dropped = {"econ_deposito", "econ_set", "econ_inicial"}
        invernada["outputs"] = [
            out for out in invernada["outputs"] if out["name"] not in dropped
        ]
        del invernada["params"]["acumula_anual"]
    return [regimen, riego, compensacion, invernada, colbun]


def _cushion_terms(widths: Sequence[float]) -> tuple[list[str], list[float]]:
    """Volume held in each cushion, as expressions, and the cushion tops."""
    terms: list[str] = []
    tops: list[float] = []
    base = 0.0
    for i, width in enumerate(widths):
        first, last = i == 0, i == len(widths) - 1
        depth = "v_util" if first else f"(v_util - {base!r})"
        capped = depth if last else f"min({depth}, {width!r})"
        terms.append(capped if first else f"max({capped}, 0)")
        base += width
        tops.append(base)
    return terms, tops


def laja_plp_tables(cfg: Mapping[str, Any]) -> list[dict[str, Any]]:
    """The Laja 2017 agreement as PLP sets it (``FijaLajaM``)."""
    terms, tops = _cushion_terms(cfg["zone_widths"])

    def rights(base: float, factors: Sequence[float]) -> str:
        used = [f"{f!r} * {t}" for f, t in zip(factors, terms, strict=True) if f]
        return " + ".join([repr(base), *used])

    def slope(output: str, factors: Sequence[float], cap: str) -> str:
        text = repr(factors[-1])
        for factor, top in reversed(list(zip(factors[:-1], tops[:-1], strict=True))):
            text = f"if(v_util < {top!r}, {factor!r}, {text})"
        return f"if({output} < {cap}, {text}, 0)"

    mixto = repr(cfg["f_mixto"][-1])
    for factor, top in reversed(list(zip(cfg["f_mixto"][:-1], tops[:-1], strict=True))):
        mixto = f"if(v_util < {top!r}, {factor!r}, {mixto})"
    return [
        {
            "name": "laja_eltoro",
            "_note": "genpdlajam.f:439-470, 574-660",
            "params": {
                "v_muerto": cfg["v_muerto"],
                "mixto_base": cfg["mixto_base"],
                "riego_max": cfg["riego_max"],
                "elec_max": cfg["elec_max"],
                "mixto_max": cfg["mixto_max"],
                "q_filt_hist": cfg["q_filt_hist"],
                "mes_riego": cfg["mes_riego"],
                "mes_anticipo": cfg["mes_anticipo"],
            },
            "per_stage": {"q_prim": cfg["q_prim"], "q_resto": cfg["q_resto"]},
            "inputs": {
                "v": {"volume": cfg["laja"]},
                "q_filt": {"seepage": cfg["laja"], "segments": cfg["laja_segments"]},
                "q_hoya": {"inflow": cfg["inflow_hoya"]},
            },
            "outputs": _outputs(
                v_util="v - v_muerto",
                f_mixto=mixto,
                derechos_set="month == mes_riego and month_start",
                der_riego=f"min({rights(cfg['riego_base'], cfg['f_riego'])}"
                " + mixto_base * (1 - f_mixto), riego_max)",
                der_electrico=f"min({rights(cfg['elec_base'], cfg['f_elec'])},"
                " elec_max)",
                der_mixto="min(mixto_base * f_mixto, mixto_max)",
                # d(right) / d(lake volume), for the SDDP cuts.
                der_riego_dv=slope("der_riego", cfg["f_riego"], "riego_max"),
                der_electrico_dv=slope("der_electrico", cfg["f_elec"], "elec_max"),
                anticipo_set="month == mes_anticipo and month_start",
                q_laja_min="min(q_prim - q_hoya - q_filt, q_filt_hist - q_filt)",
                # q_laja_min + q_hoya + q_filt, with the sum done by hand: the
                # floating-point sum leaves 1e-15 m3/s where the right is 0.
                q_primeros="min(q_prim, q_filt_hist + q_hoya)",
                q_defm="max(q_laja_min + q_resto, 0)",
            ),
        }
    ]
