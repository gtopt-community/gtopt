# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tabla de mapeo Modelica.Blocks -> kernels gtopt (DATO declarativo).

Cada entrada dice: clase Modelica (completamente calificada) -> kernel
gtopt + correspondencia de parámetros (``kernel_param: modelo_param``,
p. ej. ``"t": "T"`` renombra la constante de tiempo).  Los parámetros
del componente que no aparecen en la correspondencia **no se pierden**:
el emisor los reporta como ítems de decisión ``unmapped_parameter``.

Fuente del vocabulario: la nota de diseño de importadores §2
(pipeline OpenIPSL/Dynawo -> models.json) y ``docs/model-blocks.md``
(kernels).  Solo ``TransferFunction`` necesita un resolvedor (el kernel
depende del orden y del numerador, según el diseño); el resto es dato
puro.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any, Callable

from model_import._model import DecisionItem, FlatComponent

#: Prefijo de las clases de conectores de señal real de Modelica.
_REAL_INPUT = "Modelica.Blocks.Interfaces.RealInput"
_REAL_OUTPUT = "Modelica.Blocks.Interfaces.RealOutput"

#: Prefijo de los bloques de Modelica soportados por la tabla.
_MODELICA_BLOCKS = "Modelica.Blocks."


@dataclass(frozen=True)
class MappingEntry:
    """Mapeo declarativo de una clase Modelica a un kernel gtopt.

    Parameters
    ----------
    kernel:
        Nombre del kernel gtopt (lag, lead_lag, clamp, …), o ``None``
        cuando la elección depende de los parámetros (ver *resolver*).
    params:
        Correspondencia de parámetros: clave = nombre del parámetro del
        kernel gtopt, valor = nombre del parámetro Modelica fuente.
    resolver:
        Para clases estructurales (``TransferFunction``): nombre del
        resolvedor registrado en :data:`RESOLVERS`.  Devuelve el kernel
        y la correspondencia efectiva, o ``None`` si la estructura no
        cabe en el vocabulario (ítem de decisión).
    notes:
        Texto informativo que se copia a los ítems de decisión cuando
        el mapeo es parcial (p. ej. límites como señales).
    """

    kernel: str | None
    params: dict[str, str] = field(default_factory=dict)
    resolver: str | None = None
    notes: str = ""


#: Tabla de mapeo (dato).  Clave: clase Modelica completamente calificada.
KERNEL_MAP: dict[str, MappingEntry] = {
    "Modelica.Blocks.Continuous.FirstOrder": MappingEntry(
        kernel="lag",
        params={"k": "k", "t": "T"},
    ),
    "Modelica.Blocks.Continuous.TransferFunction": MappingEntry(
        kernel=None,
        resolver="transfer_function",
        notes="kernel según orden y numerador (lead_lag / lag / lag2); "
        "coeficientes en potencias ascendentes de s",
    ),
    "Modelica.Blocks.Continuous.Derivative": MappingEntry(
        kernel="washout",
        params={"k": "k", "t": "T"},
        notes="la guarda T=0 del washout la decide la máquina de modos",
    ),
    "Modelica.Blocks.Math.Gain": MappingEntry(
        kernel="gain",
        params={"k": "k"},
    ),
    "Modelica.Blocks.Math.Sum": MappingEntry(
        kernel="sum",
        notes="k={1,-1,…} se expresa en el campo signs del bloque; nin "
        "es estructural (lo fijan las aristas)",
    ),
    "Modelica.Blocks.Math.Product": MappingEntry(kernel="product"),
    "Modelica.Blocks.Math.Sqrt": MappingEntry(kernel="sqrt"),
    "Modelica.Blocks.Math.Division": MappingEntry(kernel="divide"),
    "Modelica.Blocks.Math.Min": MappingEntry(kernel="min_gate"),
    "Modelica.Blocks.Math.Max": MappingEntry(kernel="max_gate"),
    "Modelica.Blocks.Nonlinear.Limiter": MappingEntry(
        kernel="clamp",
        params={"min": "uMin", "max": "uMax"},
        notes="limitsAtInit/homotopía se re-expresa en revisión asistida "
        "(máquina de modos)",
    ),
    "Modelica.Blocks.Nonlinear.VariableLimiter": MappingEntry(
        kernel="clamp",
        notes="los límites llegan como señales: clamp no los expresa "
        "(kernel var_clamp futuro) — decisión obligatoria",
    ),
    "Modelica.Blocks.Sources.Constant": MappingEntry(
        kernel="const",
        params={"k": "k"},
    ),
}


def lookup(class_name: str) -> MappingEntry | None:
    """La entrada de mapeo de *class_name*, o ``None`` si no hay kernel."""
    return KERNEL_MAP.get(class_name)


def is_real_connector(class_name: str) -> str | None:
    """``"input"`` / ``"output"`` si la clase es un conector Real del modelo."""
    if class_name == _REAL_INPUT or class_name.endswith(".Interfaces.RealInput"):
        return "input"
    if class_name == _REAL_OUTPUT or class_name.endswith(".Interfaces.RealOutput"):
        return "output"
    return None


def _as_coefficients(value: Any) -> list[float] | None:
    """Coeficientes ascendentes de s de un parámetro b/a del flatten."""
    if not isinstance(value, list):
        return None
    coeffs: list[float] = []
    for item in value:
        if isinstance(item, bool) or not isinstance(item, (int, float)):
            return None
        coeffs.append(float(item))
    if not coeffs:
        return None
    return coeffs


def _zero(value: float) -> bool:
    return abs(value) <= 1e-12


def resolve_transfer_function(
    comp: FlatComponent,
) -> tuple[str, dict[str, Any]] | DecisionItem | None:
    """Kernel y parámetros de ``TransferFunction`` según el numerador.

    Modelica.Blocks.Continuous.TransferFunction: G(s) = b(s)/a(s) con
    coeficientes en potencias ascendentes de s.  según
    ``importadores-de-modelos.md``: 1er/2do orden -> lead_lag / lag2
    según el numerador.  Normalización: los kernels gtopt fijan ganancia
    1 (lead_lag = (1+sTc)/(1+sTb), lag2 = 1/(1+a1 s+a2 s²)), así que
    a0 (y b0) deben ser no nulos y los parámetros salen como cocientes:

    - orden 1, numerador constante (b1 = 0) -> ``lag`` (k = b0/a0, t = a1/a0)
    - orden 1, numerador con término en s     -> ``lead_lag`` (tc = b1/b0, tb = a1/a0)
    - orden 2, numerador constante             -> ``lag2`` (a1, a2 normalizados)
    - resto (orden > 2, numerador con s, a0/b0 = 0) -> ``None`` (sin kernel)

    Criterio determinista: el orden del numerador no supera al de la
    función (una impropia no tiene kernel en el vocabulario y se
    rechaza entera, sin truncar coeficientes) y el numerador no es
    idénticamente nulo (ganancia 0: los kernels fijan ganancia 1).

    A diferencia de la correspondencia declarativa de :data:`KERNEL_MAP`
    (kernel_param -> nombre de parámetro Modelica), el resolvedor
    devuelve los **valores finales**: ``(kernel, {kernel_param: valor})``
    con literales ya normalizados.  Un ítem de decisión señala b/a
    ausentes; ``None`` marca estructuras sin kernel.
    """
    num = _as_coefficients(comp.parameters.get("b"))
    if num is None:
        return DecisionItem(
            "missing_parameter",
            f"{comp.name}.b",
            f"{comp.class_name}: se necesita el vector b del flatten",
        )
    den = _as_coefficients(comp.parameters.get("a"))
    if den is None:
        return DecisionItem(
            "missing_parameter",
            f"{comp.name}.a",
            f"{comp.class_name}: se necesita el vector a del flatten",
        )
    order = len(den) - 1
    if order not in (1, 2):
        return None
    den_coeffs: list[float] = den
    num_coeffs: list[float] = num
    a0 = den_coeffs[0]
    if _zero(a0):
        return None
    if all(_zero(c) for c in num_coeffs):
        return None  # numerador nulo: ganancia 0, los kernels fijan ganancia 1
    if order == 1:
        if len(num_coeffs) > 2:
            return None  # impropia: numerador de orden >= 2, no se trunca
        a1 = den_coeffs[1]
        b1 = num_coeffs[1] if len(num_coeffs) > 1 else 0.0
        if not _zero(b1):
            if _zero(num_coeffs[0]):
                return None
            return "lead_lag", {
                "tc": num_coeffs[1] / num_coeffs[0],
                "tb": a1 / a0,
            }
        return "lag", {"k": num_coeffs[0] / a0, "t": a1 / a0}
    # orden 2: solo numerador constante cabe en lag2 (gain 1)
    if len(num_coeffs) > 1 and any(not _zero(c) for c in num_coeffs[1:]):
        return None
    a1 = den_coeffs[1]
    a2 = den_coeffs[2]
    return "lag2", {"a1": a1 / a0, "a2": a2 / a0}


#: Resolvedores estructurales referenciados por MappingEntry.resolver.
RESOLVERS: dict[
    str, Callable[[FlatComponent], tuple[str, dict[str, Any]] | DecisionItem | None]
] = {
    "transfer_function": resolve_transfer_function,
}


def structural_notes(class_name: str) -> str:
    """Notas informativas de una entrada de mapeo (para decisiones)."""
    entry = KERNEL_MAP.get(class_name)
    return entry.notes if entry is not None else ""
