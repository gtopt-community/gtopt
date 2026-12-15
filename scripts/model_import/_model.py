# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Estructuras de datos del pipeline: flatten de Modelica y borrador emitido.

Dos familias de dataclasses:

- :class:`FlatComponent` / :class:`FlatConnection` / :class:`FlatModel`:
  el flatten instanciado por OMC (entrada del importador).  Un endpoint
  de conexión es ``"comp.port"`` en la sintaxis del flatten de Modelica
  (``connect(lag.y, gain.u)`` -> ``"lag.y"`` / ``"gain.u"``); los
  conectores de nivel modelo aparecen como componentes
  ``Modelica.Blocks.Interfaces.RealInput`` / ``RealOutput`` y sus
  endpoints son el nombre solo (``"vref"``).

- :class:`ModelDraft` / :class:`DecisionItem`: el borrador emitido en el
  schema ``gtopt-stab-models/1`` (la nota de diseño de modelos-como-datos
  §3) y los ítems que la revisión asistida (humana obligatoria) debe
  resolver.
"""

from __future__ import annotations

import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Union

FLAT_FORMAT = "gtopt-stab-flat/1"

#: Formato del archivo emitido (schema ``modelos-como-datos.md`` §3).
MODELS_FORMAT = "gtopt-stab-models/1"

ParameterValue = Union[int, float, str, bool, list[Any], None]


@dataclass
class FlatComponent:
    """Componente del flatten instanciado (un nodo candidato a bloque).

    Parameters
    ----------
    name:
        Nombre de la instancia en el flatten (se usa como ``id`` del
        bloque).
    class_name:
        Clase Modelica completamente calificada (la clave del mapeo a
        kernels).
    parameters:
        Valores finales de los parámetros del componente tras la
        instanciación: números literales, listas de coeficientes
        (``TransferFunction.b/a``) o nombres de parámetros de nivel
        modelo (cadenas), tal como los entrega el flatten.
    """

    name: str
    class_name: str
    parameters: dict[str, ParameterValue] = field(default_factory=dict)

    def to_dict(self) -> dict[str, Any]:
        """Serialización JSON del componente."""
        return {
            "name": self.name,
            "class_name": self.class_name,
            "parameters": self.parameters,
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> FlatComponent:
        """Reconstruye un componente desde su serialización JSON."""
        return cls(
            name=str(data["name"]),
            class_name=str(data["class_name"]),
            parameters=dict(data.get("parameters", {})),
        )


@dataclass
class FlatConnection:
    """Un ``connect`` del flatten; endpoints ``"comp.port"``."""

    from_port: str
    to_port: str

    def to_dict(self) -> dict[str, Any]:
        """Serialización JSON de la conexión."""
        return {"from_port": self.from_port, "to_port": self.to_port}

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> FlatConnection:
        """Reconstruye una conexión desde su serialización JSON."""
        return cls(from_port=str(data["from_port"]), to_port=str(data["to_port"]))


@dataclass
class FlatModel:
    """Flatten completo de una clase Modelica (entrada del importador).

    ``when_clauses`` y ``equations`` recogen la lógica que el flatten no
    decide (eventos internos, ecuaciones sueltas): el importador no les
    inventa semántica — cada una produce un :class:`DecisionItem`.
    ``parameters`` son los parámetros de nivel modelo (los futuros campos
    CON del record); los que ningún bloque referencia quedan como ítems
    de decisión (parámetros sueltos).
    """

    class_name: str
    components: list[FlatComponent] = field(default_factory=list)
    connections: list[FlatConnection] = field(default_factory=list)
    parameters: dict[str, ParameterValue] = field(default_factory=dict)
    when_clauses: list[str] = field(default_factory=list)
    equations: list[str] = field(default_factory=list)

    def component(self, name: str) -> FlatComponent | None:
        """El componente llamado *name*, o ``None``."""
        for comp in self.components:
            if comp.name == name:
                return comp
        return None

    def to_dict(self) -> dict[str, Any]:
        """Serialización JSON del flatten (formato ``gtopt-stab-flat/1``)."""
        return {
            "format": FLAT_FORMAT,
            "class_name": self.class_name,
            "parameters": self.parameters,
            "components": [c.to_dict() for c in self.components],
            "connections": [c.to_dict() for c in self.connections],
            "when_clauses": list(self.when_clauses),
            "equations": list(self.equations),
        }

    @classmethod
    def from_dict(cls, data: dict[str, Any]) -> FlatModel:
        """Reconstruye un flatten desde su serialización JSON."""
        return cls(
            class_name=str(data["class_name"]),
            components=[FlatComponent.from_dict(c) for c in data.get("components", [])],
            connections=[
                FlatConnection.from_dict(c) for c in data.get("connections", [])
            ],
            parameters=dict(data.get("parameters", {})),
            when_clauses=[str(w) for w in data.get("when_clauses", [])],
            equations=[str(e) for e in data.get("equations", [])],
        )

    def to_json(self) -> str:
        """Serializa a JSON con indentación estable."""
        return json.dumps(self.to_dict(), indent=2, sort_keys=False) + "\n"

    @classmethod
    def from_json(cls, text: str) -> FlatModel:
        """Reconstruye desde JSON (valida el formato)."""
        data = json.loads(text)
        fmt = data.get("format")
        if fmt != FLAT_FORMAT:
            raise ValueError(f"unsupported flat format {fmt!r} (want {FLAT_FORMAT!r})")
        return cls.from_dict(data)


# ---------------------------------------------------------------------------
# Borrador emitido (schema gtopt-stab-models/1)
# ---------------------------------------------------------------------------


@dataclass
class ModelDraft:
    """Una entrada de ``model_array``: el borrador de un modelo.

    Espejo directo del schema de ``modelos-como-datos.md`` §3.  Los
    endpoints de ``inputs`` / ``outputs`` y el campo ``state`` salen con
    el nombre del conector del modelo (placeholder): a qué endpoint del
    dispositivo («machine.vt», «machine.efd», …) se ata es una decisión
    humana (ítem ``unresolved_endpoint``).
    """

    model: str
    reference: str
    target: str = "machine"
    inputs: list[str] = field(default_factory=list)
    outputs: list[str] = field(default_factory=list)
    blocks: list[dict[str, Any]] = field(default_factory=list)
    edges: list[dict[str, str]] = field(default_factory=list)

    def to_dict(self) -> dict[str, Any]:
        """La entrada de ``model_array`` en el schema del diseño."""
        return {
            "model": self.model,
            "reference": self.reference,
            "target": self.target,
            "inputs": list(self.inputs),
            "outputs": list(self.outputs),
            "blocks": self.blocks,
            "edges": self.edges,
        }


#: Categorías de :class:`DecisionItem` que emite el importador.
DECISION_KINDS = (
    "unmapped_component",  # clase sin kernel en la tabla de mapeo
    "unmappable_structure",  # con kernel pero su estructura no cabe (TF 3er orden…)
    "incomplete_block",  # kernel mapeado pero faltan piezas (clamp sin límites)
    "unmapped_parameter",  # parámetro (componente o modelo) sin correspondencia
    "missing_parameter",  # parámetro fuente que la correspondencia exige y falta
    "unmapped_connector",  # conector de interfaz que no es RealInput/RealOutput
    "unresolved_endpoint",  # conector de nivel modelo -> endpoint de dispositivo
    "unresolved_connection",  # conexión que no pudo traducirse a una arista
    "when_clause",  # sección when del flatten (eventos internos)
    "equation",  # ecuación suelta del flatten
)


@dataclass
class DecisionItem:
    """Una decisión pendiente de la revisión asistida (humana obligatoria).

    Todo lo que el flatten no decide —componente sin kernel, parámetro
    sin mapeo, ``when``/ecuaciones, endpoints del dispositivo— se reporta
    acá; nada se pierde en silencio y nada se inventa.
    """

    kind: str
    subject: str
    message: str

    def to_dict(self) -> dict[str, str]:
        """Serialización JSON del ítem."""
        return {"kind": self.kind, "subject": self.subject, "message": self.message}


def load_flat_fixture(path: Path) -> FlatModel:
    """Carga un FlatModel serializado (``--from-fixture``)."""
    return FlatModel.from_json(Path(path).read_text(encoding="utf-8"))
