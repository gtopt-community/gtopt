# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Driver OMC: ``flatten_model(library_path, class_name) -> FlatModel``.

OMC (OpenModelica Compiler) se controla vía OMPython **importado de
forma lazy** dentro de :func:`flatten_model` — no es dependencia del
paquete y su ausencia da un error claro.  OMC corre con ``cd`` a un
directorio temporal (los artefactos que genere no tocan el repo), se
carga la librería (``loadFile`` por cada ``.mo``: OpenIPSL trae
``package.mo``), se instancia la clase (``instantiateModel``) y el
flatten en texto se parsea a componentes / conexiones / parámetros.

El parser (:func:`parse_flat_model`) es deliberadamente tolerante y
está aislado para poder probarlo con texto grabado, sin OMC.
"""

from __future__ import annotations

import logging
import re
import tempfile
from pathlib import Path
from typing import Any

from model_import._model import (
    FlatComponent,
    FlatConnection,
    FlatModel,
    ParameterValue,
)

logger = logging.getLogger(__name__)

#: Declaraciones que no son componentes instanciados y se saltan.
_NON_STATEMENT_PREFIXES = (
    "end",
    "import ",
    "encapsulated ",
    "partial ",
    "protected",
    "public",
    "algorithm",
    "initial algorithm",
    "initial equation",
)


class OMCError(RuntimeError):
    """Fallo de OMC/OMPython (OMC no instalado, clase o carga inválida)."""


#: Clase Modelica válida, completamente calificada: el nombre viaja
#: interpolado en comandos OMC, así que se valida antes de usarlo.
_CLASS_NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_.]*$")


def _require_class_name(class_name: str) -> str:
    """Devuelve *class_name* si tiene forma de clase Modelica; si no, OMCError."""
    if not _CLASS_NAME_RE.fullmatch(class_name):
        raise OMCError(f"nombre de clase inválido: {class_name!r}")
    return class_name


def flatten_model(library_path: Path, class_name: str) -> FlatModel:
    """Instancia *class_name* con OMC y devuelve el flatten estructurado.

    Parameters
    ----------
    library_path:
        Archivo ``.mo`` o directorio de la librería (p. ej. el repo de
        OpenIPSL: se cargan sus ``package.mo`` / ``*.mo``).
    class_name:
        Clase completamente calificada (``OpenIPSL.Electrical...``).

    Raises
    ------
    OMCError
        OMPython/OMC no disponibles, la librería no carga, la clase no
        instancia o el nombre de clase no es válido; el mensaje lleva la
        salida de OMC.
    """
    class_name = _require_class_name(class_name)
    library = Path(library_path)
    if not library.exists():
        raise OMCError(f"librería Modelica no encontrada: {library}")
    try:
        from OMPython import OMCSessionZMQ  # pylint: disable=import-outside-toplevel
    except ImportError as exc:
        raise OMCError(
            "OMPython no está instalado: pip install OMPython (y OMC, el "
            "compilador de OpenModelica, en el PATH)"
        ) from exc

    with tempfile.TemporaryDirectory(prefix="model_import_") as tmp:
        try:
            omc = OMCSessionZMQ()
        except Exception as exc:  # pylint: disable=broad-exception-caught
            # OMC ausente: el zócalo ZMQ no levanta; OMPython no fija
            # una jerarquía de excepciones estable entre versiones
            raise OMCError(
                "no se pudo iniciar OMC (OpenModelica): instale OMC y "
                "verifique que omc esté en el PATH"
            ) from exc
        try:
            _check(omc, f'cd("{tmp}")', "cd al directorio temporal")
            _check(omc, "loadModel(Modelica)", "cargar MSL")
            for mo_file in _library_files(library):
                _check(omc, f'loadFile("{mo_file}")', f"cargar {mo_file.name}")
            flat_source = _check(
                omc,
                f"instantiateModel({class_name})",
                f"instanciar {class_name}",
            )
        finally:
            try:
                omc.sendExpression("quit()", parsed=False)
            except Exception as exc:  # pylint: disable=broad-exception-caught
                logger.debug(
                    "OMC quit falló: %s", exc
                )  # el cierre nunca enmascara el error
    if not isinstance(flat_source, str):
        raise OMCError(f"instantiateModel({class_name}) no devolvió texto")
    return parse_flat_model(flat_source, class_name=class_name)


def _library_files(library: Path) -> list[Path]:
    """Los ``.mo`` a cargar: el archivo dado o los del árbol (package primero)."""
    if library.is_file():
        return [library]
    files = sorted(library.rglob("*.mo"))
    return sorted(files, key=lambda p: (p.name != "package.mo", str(p)))


def _check(omc: Any, expression: str, what: str) -> Any:
    """Evalúa una expresión en OMC y exige éxito (los errores van al mensaje)."""
    result = omc.sendExpression(expression)
    if isinstance(result, str) and result.startswith("Error!"):
        raise OMCError(f"OMC falló al {what}: {result}")
    if result is False:
        raise OMCError(f"OMC falló al {what}: {expression!r} devolvió false")
    return result


# ---------------------------------------------------------------------------
# Parser del flatten en texto (salida de instantiateModel)
# ---------------------------------------------------------------------------

_CLASS_RE = re.compile(r"^\s*class\s+(\S+)")
_PARAMETER_RE = re.compile(
    r"^parameter\s+\S+\s+(\w+)(?:\[[^\]]*\])?\s*=\s*(.+)$", re.DOTALL
)
_COMPONENT_RE = re.compile(r"^([A-Za-z_][\w.]*)\s+(\w+)(?:\((.*)\))?$", re.DOTALL)
_CONNECT_RE = re.compile(r"^connect\(([^,]+),\s*([^)]+)\)$", re.DOTALL)


def parse_flat_model(flat_source: str, class_name: str | None = None) -> FlatModel:
    """Parsea la salida de ``instantiateModel`` a un :class:`FlatModel`.

    Tolerante con lo que OMC emite en el flatten: ``parameter`` de nivel
    modelo, declaraciones de componente con modificaciones, ``connect``,
    ``when`` (capturado entero como decisión) y ecuaciones sueltas.  Lo
    que no reconoce se descarta, no se adivina.
    """
    text = _strip_comments(flat_source)
    text = _strip_annotations(text)
    model_class = class_name or _class_name(text) or "(flatten)"
    # el header de la clase y la sección equation no llevan ";" en el
    # flatten: separarlos para que no se fusionen con el primer statement
    text = _CLASS_RE.sub(lambda m: f"{m.group(0)};", text, count=1)
    text = re.sub(r"(?m)^\s*(initial )?equation\s*$", r"\g<0>;", text)
    flat = FlatModel(class_name=model_class)
    for statement in text.split(";"):
        stmt = " ".join(statement.split())
        if not stmt:
            continue
        lower = stmt.lower()
        if lower.startswith("when "):
            flat.when_clauses.append(stmt)
            continue
        if lower == "equation" or lower.startswith(
            ("class ", *_NON_STATEMENT_PREFIXES)
        ):
            continue
        conn = _CONNECT_RE.match(stmt)
        if conn is not None:
            flat.connections.append(
                FlatConnection(
                    from_port=conn.group(1).strip(),
                    to_port=conn.group(2).strip(),
                )
            )
            continue
        param = _PARAMETER_RE.match(stmt)
        if param is not None:
            flat.parameters[param.group(1)] = _parse_value(param.group(2).strip())
            continue
        comp = _COMPONENT_RE.match(stmt)
        if comp is not None:
            flat.components.append(
                FlatComponent(
                    name=comp.group(2),
                    class_name=comp.group(1),
                    parameters=_parse_modifications(comp.group(3) or ""),
                )
            )
            continue
        flat.equations.append(stmt)
    return flat


def _class_name(text: str) -> str | None:
    """La clase declarada por el flatten (``class OpenIPSL....``)."""
    match = _CLASS_RE.match(text)
    return match.group(1) if match else None


def _strip_comments(text: str) -> str:
    """Quita comentarios ``/* */``, líneas ``//`` y strings de descripción."""
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.DOTALL)
    text = re.sub(r"//[^\n]*", " ", text)
    return re.sub(r'"(?:[^"\\]|\\.)*"', " ", text)


def _strip_annotations(text: str) -> str:
    """Quita ``annotation(...)`` equilibrando paréntesis."""
    out: list[str] = []
    i = 0
    while i < len(text):
        if text.startswith("annotation(", i):
            depth = 0
            j = i + len("annotation") - 1  # apunta al '('
            while j < len(text):
                if text[j] == "(":
                    depth += 1
                elif text[j] == ")":
                    depth -= 1
                    if depth == 0:
                        break
                j += 1
            i = j + 1
            continue
        out.append(text[i])
        i += 1
    return "".join(out)


def _parse_modifications(body: str) -> dict[str, ParameterValue]:
    """``T = te, uMax = emax`` / ``b = {1, 2}`` -> dict de parámetros."""
    params: dict[str, ParameterValue] = {}
    for name, raw in _split_top_level(body):
        params[name.strip()] = _parse_value(raw.strip())
    return params


def _split_commas(body: str) -> list[str]:
    """Partes separadas por comas de nivel 0 (llaves/paréntesis anidados)."""
    if not body.strip():
        return []
    parts: list[str] = []
    depth = 0
    start = 0
    for i, ch in enumerate(body):
        if ch in "{(":
            depth += 1
        elif ch in "})":
            depth -= 1
        elif ch == "," and depth == 0:
            parts.append(body[start:i])
            start = i + 1
    parts.append(body[start:])
    return parts


def _split_top_level(body: str) -> list[tuple[str, str]]:
    """Pares nombre=valor separados por comas de nivel 0 (llaves anidadas)."""
    pairs = []
    for part in _split_commas(body):
        name, eq, value = part.partition("=")
        if eq:
            pairs.append((name, value))
    return pairs


def _parse_value(raw: str) -> ParameterValue:
    """Literal Modelica -> Python (bool / int / float / lista / nombre)."""
    text = raw.strip()
    if text.lower() in ("true", "false"):
        return text.lower() == "true"
    if text.startswith("{") and text.endswith("}"):
        return [_parse_value(part) for part in _split_commas(text[1:-1])]
    try:
        return int(text)
    except ValueError:
        pass
    try:
        return float(text)
    except ValueError:
        pass
    return text
