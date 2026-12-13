# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``model_import._omc``: parser del flatten de OMC (texto grabado, sin OMC)
y el error claro cuando OMC/OMPython no están disponibles."""

from __future__ import annotations

from pathlib import Path

import pytest

from model_import._model import FlatModel
from model_import._omc import OMCError, flatten_model, parse_flat_model

FLAT_SOURCE = """
class ExampleModels.SimpleSEXS
  parameter Real te = 0.01;
  parameter Real k = 200.0;
  parameter Real emax = 5.0;
  parameter Real emin = -5.0;
  Modelica.Blocks.Interfaces.RealInput vref;
  Modelica.Blocks.Interfaces.RealOutput efd;
  Modelica.Blocks.Math.Gain gain(k = k) "ganancia";
  Modelica.Blocks.Continuous.FirstOrder lag(T = te, k = 1.0);
  Modelica.Blocks.Nonlinear.Limiter lim(uMax = emax, uMin = emin,
    limitsAtInit = false);
  Modelica.Blocks.Sources.Constant one(k = 1.0) annotation(Placement(
    visible = true));
equation
  connect(vref, gain.u);
  connect(gain.y, lag.u);
  connect(lag.y, lim.u);
  connect(lim.y, efd);
  connect(one.y, gain.u);
  when time > 1.0 then
    lim.uMax = 4.0;
  end when;
  some.flag = true;
end ExampleModels.SimpleSEXS;
"""


def test_parse_flat_model_components() -> None:
    flat = parse_flat_model(FLAT_SOURCE)
    assert isinstance(flat, FlatModel)
    assert flat.class_name == "ExampleModels.SimpleSEXS"
    by_name = {c.name: c for c in flat.components}
    assert set(by_name) == {"vref", "efd", "gain", "lag", "lim", "one"}
    assert by_name["gain"].class_name == "Modelica.Blocks.Math.Gain"
    # referencia a parámetro de nivel modelo: se conserva como nombre
    assert by_name["gain"].parameters == {"k": "k"}
    assert by_name["lag"].parameters == {"T": "te", "k": 1.0}
    assert by_name["lim"].parameters == {
        "uMax": "emax",
        "uMin": "emin",
        "limitsAtInit": False,
    }
    assert by_name["one"].parameters == {"k": 1.0}


def test_parse_flat_model_parameters_and_connections() -> None:
    flat = parse_flat_model(FLAT_SOURCE)
    assert flat.parameters == {"te": 0.01, "k": 200.0, "emax": 5.0, "emin": -5.0}
    pairs = {(c.from_port, c.to_port) for c in flat.connections}
    assert pairs == {
        ("vref", "gain.u"),
        ("gain.y", "lag.u"),
        ("lag.y", "lim.u"),
        ("lim.y", "efd"),
        ("one.y", "gain.u"),
    }


def test_parse_flat_model_when_and_equations() -> None:
    flat = parse_flat_model(FLAT_SOURCE)
    assert len(flat.when_clauses) == 1
    assert flat.when_clauses[0].startswith("when time > 1.0 then")
    assert "lim.uMax = 4.0" in flat.when_clauses[0]
    assert flat.equations == ["some.flag = true"]


def test_parse_transfer_function_arrays() -> None:
    source = """
class ExampleModels.TF
  Modelica.Blocks.Continuous.TransferFunction tf(b = {0.2, 0.05}, a = {1.0, 0.5});
equation
end ExampleModels.TF;
"""
    flat = parse_flat_model(source)
    assert flat.components[0].parameters == {"b": [0.2, 0.05], "a": [1.0, 0.5]}


def test_flatten_model_fails_clearly_without_library() -> None:
    """Sin librería (y sin OMC/OMPython) el error es claro."""
    try:
        flatten_model(Path("/nonexistent-library.mo"), "X.Y")
    except OMCError as exc:
        assert "no encontrada" in str(exc) or "OMC" in str(exc)
    else:  # pragma: no cover - requiere OMC/OMPython instalados en el host
        pytest.skip("OMC disponible en este host")


@pytest.mark.parametrize(
    "class_name",
    [
        'X.Y"); quit()',
        "X Y",
        "1X",
        "X; quit()",
        "",
        "X.$Y",
    ],
)
def test_flatten_model_rejects_invalid_class_name(
    tmp_path: Path, class_name: str
) -> None:
    """class_name se valida antes de interpolarlo en comandos OMC."""
    lib = tmp_path / "lib.mo"
    lib.write_text("model M end M;\n", encoding="utf-8")
    with pytest.raises(OMCError, match="nombre de clase inválido"):
        flatten_model(lib, class_name)


def test_flatten_model_accepts_qualified_class_name(tmp_path: Path) -> None:
    """Un nombre de clase sano no se confunde con inyección."""
    lib = tmp_path / "lib.mo"
    lib.write_text("model M end M;\n", encoding="utf-8")
    try:
        flatten_model(lib, "OpenIPSL.Electrical.Controls.SEXS")
    except OMCError as exc:
        assert "nombre de clase inválido" not in str(exc)
    else:  # pragma: no cover - requiere OMC/OMPython instalados en el host
        pytest.skip("OMC disponible en este host")
