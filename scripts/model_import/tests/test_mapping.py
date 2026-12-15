# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``model_import._mapping``: la tabla de mapeo como dato y el resolvedor
de TransferFunction (1er/2do orden -> lead_lag / lag / lag2 según numerador)."""

from __future__ import annotations

import pytest

from model_import._mapping import (
    KERNEL_MAP,
    is_real_connector,
    lookup,
    resolve_transfer_function,
)
from model_import._model import DecisionItem, FlatComponent


@pytest.mark.parametrize(
    ("class_name", "kernel", "params"),
    [
        ("Modelica.Blocks.Continuous.FirstOrder", "lag", {"k": "k", "t": "T"}),
        ("Modelica.Blocks.Math.Gain", "gain", {"k": "k"}),
        ("Modelica.Blocks.Continuous.Derivative", "washout", {"k": "k", "t": "T"}),
        ("Modelica.Blocks.Math.Product", "product", {}),
        ("Modelica.Blocks.Math.Sqrt", "sqrt", {}),
        ("Modelica.Blocks.Math.Division", "divide", {}),
        ("Modelica.Blocks.Math.Min", "min_gate", {}),
        ("Modelica.Blocks.Math.Max", "max_gate", {}),
        ("Modelica.Blocks.Nonlinear.Limiter", "clamp", {"min": "uMin", "max": "uMax"}),
        ("Modelica.Blocks.Nonlinear.VariableLimiter", "clamp", {}),
        ("Modelica.Blocks.Sources.Constant", "const", {"k": "k"}),
    ],
)
def test_default_mapping_entries(
    class_name: str, kernel: str, params: dict[str, str]
) -> None:
    entry = lookup(class_name)
    assert entry is not None
    assert entry.kernel == kernel
    assert entry.params == params


def test_sum_maps_to_sum_kernel() -> None:
    entry = lookup("Modelica.Blocks.Math.Sum")
    assert entry is not None
    assert entry.kernel == "sum"
    assert entry.params == {}


def test_transfer_function_uses_resolver() -> None:
    entry = lookup("Modelica.Blocks.Continuous.TransferFunction")
    assert entry is not None
    assert entry.kernel is None
    assert entry.resolver == "transfer_function"


def test_unknown_class_has_no_mapping() -> None:
    assert lookup("Modelica.Blocks.Nonlinear.SlewRateLimiter") is None
    assert lookup("Modelica.Blocks.Continuous.Integrator") is None


def test_every_entry_is_declarative_data() -> None:
    for class_name, entry in KERNEL_MAP.items():
        assert class_name.startswith("Modelica.Blocks."), class_name
        assert entry.kernel is not None or entry.resolver is not None
        if entry.resolver is not None:
            assert entry.kernel is None


@pytest.mark.parametrize(
    ("class_name", "direction"),
    [
        ("Modelica.Blocks.Interfaces.RealInput", "input"),
        ("Modelica.Blocks.Interfaces.RealOutput", "output"),
        ("Modelica.Blocks.Interfaces.BooleanInput", None),
        ("Modelica.Blocks.Math.Gain", None),
    ],
)
def test_real_connector_detection(class_name: str, direction: str | None) -> None:
    assert is_real_connector(class_name) == direction


def _tf(b: list[float], a: list[float]) -> FlatComponent:
    return FlatComponent(
        name="tf",
        class_name="Modelica.Blocks.Continuous.TransferFunction",
        parameters={"b": b, "a": a},
    )


def test_transfer_function_first_order_lead_lag() -> None:
    # G(s) = k (1 + s T2) / (1 + s T1): numerador con término en s
    resolved = resolve_transfer_function(_tf(b=[0.2, 0.05], a=[1.0, 0.5]))
    assert resolved == ("lead_lag", {"tc": 0.25, "tb": 0.5})


def test_transfer_function_first_order_lag() -> None:
    # G(s) = k / (1 + s T): numerador constante
    resolved = resolve_transfer_function(_tf(b=[200.0], a=[1.0, 0.01]))
    assert resolved == ("lag", {"k": 200.0, "t": 0.01})


def test_transfer_function_second_order_lag2() -> None:
    # G(s) = 1 / (1 + a1 s + a2 s^2): gain 1, numerador constante
    resolved = resolve_transfer_function(_tf(b=[2.0], a=[2.0, 0.2, 0.04]))
    assert resolved == ("lag2", {"a1": 0.1, "a2": 0.02})


def test_transfer_function_unmappable_cases() -> None:
    # orden 3
    assert resolve_transfer_function(_tf(b=[1.0], a=[1.0, 1.0, 1.0, 1.0])) is None
    # a0 = 0: la normalización a gain 1 no existe
    assert resolve_transfer_function(_tf(b=[1.0], a=[0.0, 1.0])) is None
    # orden 2 con numerador en s (necesitaría lead_lag2)
    assert resolve_transfer_function(_tf(b=[1.0, 0.1], a=[1.0, 1.0, 1.0])) is None
    # orden 1 con b0 = 0 (derivador puro)
    assert resolve_transfer_function(_tf(b=[0.0, 1.0], a=[1.0, 1.0])) is None


def test_transfer_function_improper_numerator_is_not_truncated() -> None:
    """Numerador de orden >= 2 sobre denominador de orden 1: impropia.

    Antes se truncaba silenciosamente a lead_lag ignorando coeficientes;
    el criterio determinista la rechaza entera (sin kernel).
    """
    assert resolve_transfer_function(_tf(b=[1.0, 0.1, 0.5], a=[1.0, 1.0])) is None
    assert resolve_transfer_function(_tf(b=[1.0, 0.1, 0.5, 2.0], a=[1.0, 1.0])) is None


@pytest.mark.parametrize(
    "b",
    [
        [0.0],
        [0.0, 0.0],
        [0.0, 0.0, 0.0],
    ],
)
def test_transfer_function_zero_numerator_has_no_kernel(b: list[float]) -> None:
    """Numerador idénticamente nulo (ganancia 0): los kernels fijan gain 1."""
    assert resolve_transfer_function(_tf(b=b, a=[1.0, 1.0])) is None
    assert resolve_transfer_function(_tf(b=b, a=[1.0, 1.0, 1.0])) is None


def test_transfer_function_missing_coefficients_is_decision() -> None:
    resolved = resolve_transfer_function(
        FlatComponent(
            name="tf",
            class_name="Modelica.Blocks.Continuous.TransferFunction",
            parameters={"b": "k"},
        )
    )
    assert isinstance(resolved, DecisionItem)
    assert resolved.kind == "missing_parameter"
    assert resolved.subject == "tf.b"
