# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Emite el borrador (``ModelDraft``) desde el flatten instanciado.

Un nodo por componente mapeado; las aristas se traducen de los
``connect`` del flatten (puertos ``y`` -> ``out``, ``u`` -> ``in``,
``u[k]`` -> ``ink``).  Los conectores de nivel modelo (RealInput /
RealOutput) se convierten en entradas / salidas del draft: el RealInput
que alimenta un bloque es un ``input`` con su arista; el bloque que
conduce el RealOutput del modelo lleva el campo ``state`` con el nombre
del conector (placeholder).  A qué endpoint del dispositivo («machine.vt»,
«machine.efd», …) se ata cada uno lo decide la revisión asistida — el
importador no inventa semántica y lo reporta como decisión.

Prohibido inventar semántica: componente sin kernel, parámetro sin
correspondencia, ``when``/ecuaciones y parámetros de nivel modelo sin
referencia producen :class:`~model_import._model.DecisionItem`; las
aristas que apuntan a un nodo inexistente se descartan y se reportan.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Any

from model_import._mapping import RESOLVERS, is_real_connector, lookup
from model_import._model import DecisionItem, FlatModel, ModelDraft, ParameterValue


@dataclass
class EmissionResult:
    """Salida del emisor: borrador + decisiones pendientes."""

    draft: ModelDraft
    decisions: list[DecisionItem]


def default_reference(class_name: str) -> str:
    """Referencia por omisión del draft (la prueba de validación la afina)."""
    return (
        f"{class_name} (borrador importado del flatten; validación contra "
        "la fuente pendiente)"
    )


def _port_index(port: str) -> str:
    """Normaliza el puerto destino del flatten al schema (``in`` / ``in2``)."""
    if port.startswith("u[") and port.endswith("]"):
        return f"in{port[2:-1]}"
    if port == "u":
        return "in"
    if port == "y":
        return "out"
    return port


def _split_endpoint(endpoint: str) -> tuple[str, str] | None:
    """``"lag.y"`` -> ``("lag", "y")``; conector de nivel modelo -> ``("lag", "")``.

    Devuelve ``None`` si el endpoint no tiene la forma ``comp.port`` ni
    es un nombre de componente (endpoint de conector).
    """
    if "." in endpoint:
        comp, _, port = endpoint.partition(".")
        return comp, port
    return endpoint, ""


def _is_literal(value: ParameterValue) -> bool:
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _block_params(
    comp_name: str,
    kernel: str,
    params: dict[str, ParameterValue],
    correspondence: dict[str, str],
    decisions: list[DecisionItem],
) -> dict[str, ParameterValue]:
    """Resuelve la correspondencia kernel_param -> parámetro Modelica.

    El valor final numérico se emite literal; una cadena se emite como
    nombre (referencia al campo del record / parámetro de nivel modelo).
    Los parámetros del componente que la correspondencia no usa se
    reportan como decisión (no se pierden).
    """
    out: dict[str, ParameterValue] = {}
    used: set[str] = set()
    for kernel_param, source_param in correspondence.items():
        if source_param not in params:
            decisions.append(
                DecisionItem(
                    "missing_parameter",
                    f"{comp_name}.{source_param}",
                    f"{kernel} espera el parámetro {source_param} y el "
                    f"flatten del componente {comp_name} no lo trae",
                )
            )
            continue
        value = params[source_param]
        used.add(source_param)
        out[kernel_param] = value if _is_literal(value) else str(value)
    for name, value in params.items():
        if name not in used:
            decisions.append(
                DecisionItem(
                    "unmapped_parameter",
                    f"{comp_name}.{name}",
                    f"parámetro sin correspondencia de kernel; decidir a "
                    f"mano (valor en el flatten: {value!r})",
                )
            )
    return out


def _sum_signs(
    comp_name: str,
    params: dict[str, ParameterValue],
    block: dict[str, Any],
    decisions: list[DecisionItem],
) -> dict[str, ParameterValue]:
    """``Sum``: el vector ``k`` pasa al campo ``signs`` si es ±1; ``nin`` es
    estructural (lo fijan las aristas) y no se mapea."""
    rest = dict(params)
    gains = rest.pop("k", None)
    rest.pop("nin", None)  # estructural: número de entradas = aristas
    if gains is not None:
        if (
            isinstance(gains, list)
            and gains
            and all(isinstance(g, (int, float)) and g in (1, -1) for g in gains)
        ):
            block["signs"] = "".join("+" if g > 0 else "-" for g in gains)
        else:
            decisions.append(
                DecisionItem(
                    "unmapped_parameter",
                    f"{comp_name}.k",
                    f"Sum con ganancias no ternarias {gains!r}: el campo "
                    "signs solo expresa ±1; usar gains por entrada "
                    "(revisión asistida)",
                )
            )
    return rest


def emit_model(
    flat: FlatModel,
    *,
    model_name: str | None = None,
    target: str = "machine",
    reference: str | None = None,
) -> EmissionResult:
    """Traduce el flatten a un :class:`EmissionResult` (borrador + decisiones).

    Parameters
    ----------
    flat:
        Flatten instanciado (OMC o fixture).
    model_name:
        Nombre del modelo en el draft (por omisión el último segmento de
        la clase en minúsculas).
    target:
        Ámbito del dispositivo (``"machine"`` por omisión, ``"converter"``
        para controles de ERNC).
    reference:
        Campo ``reference`` obligatorio del schema; por omisión una
        referencia al flatten con la validación pendiente.
    """
    name = model_name or flat.class_name.split(".")[-1].lower()
    draft = ModelDraft(
        model=name,
        reference=reference or default_reference(flat.class_name),
        target=target,
    )
    decisions: list[DecisionItem] = []
    blocks: dict[str, dict[str, Any]] = {}
    mapped: dict[str, str] = {}  # componente -> kernel
    connectors: dict[str, str] = {}  # componente -> "input" | "output"

    # 1) componentes: un bloque por componente mapeado
    for comp in flat.components:
        direction = is_real_connector(comp.class_name)
        if direction is not None:
            connectors[comp.name] = direction
            continue
        entry = lookup(comp.class_name)
        if entry is None:
            decisions.append(
                DecisionItem(
                    "unmapped_component",
                    comp.name,
                    f"{comp.class_name} no tiene kernel en la tabla de "
                    "mapeo; añadirlo a KERNEL_MAP o decidir implementación",
                )
            )
            continue
        block: dict[str, Any] = {"id": comp.name}
        if entry.resolver is not None:
            resolved = RESOLVERS[entry.resolver](comp)
            if resolved is None:
                decisions.append(
                    DecisionItem(
                        "unmappable_structure",
                        comp.name,
                        f"{comp.class_name} con parámetros "
                        f"{comp.parameters!r} no cabe en el vocabulario de "
                        f"kernels ({entry.notes})",
                    )
                )
                continue
            if isinstance(resolved, DecisionItem):
                decisions.append(resolved)
                continue
            kernel, values = resolved
            block["kernel"] = kernel
            block["params"] = dict(values)
            mapped[comp.name] = kernel
        else:
            assert entry.kernel is not None  # noqa: S101 - type narrowing
            block["kernel"] = entry.kernel
            params = dict(comp.parameters)
            if entry.kernel == "sum":
                params = _sum_signs(comp.name, params, block, decisions)
            block["params"] = _block_params(
                comp.name, entry.kernel, params, entry.params, decisions
            )
            if entry.kernel == "clamp" and (
                "min" not in block["params"] or "max" not in block["params"]
            ):
                decisions.append(
                    DecisionItem(
                        "incomplete_block",
                        comp.name,
                        f"clamp sin límites estáticos ({entry.notes})",
                    )
                )
            mapped[comp.name] = entry.kernel
        blocks[comp.name] = block

    # 2) conexiones -> aristas + entradas/salidas del modelo
    for conn in flat.connections:
        _emit_connection(
            conn.from_port,
            conn.to_port,
            blocks,
            mapped,
            connectors,
            draft,
            decisions,
        )

    # 3) when / ecuaciones sueltas: sin semántica inventada
    for clause in flat.when_clauses:
        decisions.append(
            DecisionItem(
                "when_clause",
                flat.class_name,
                f"sección when del flatten: {clause!r}; eventos internos "
                "requieren kernel nuevo o hook nativo (revisión asistida)",
            )
        )
    for equation in flat.equations:
        decisions.append(
            DecisionItem(
                "equation",
                flat.class_name,
                f"ecuación suelta del flatten: {equation!r}; no se transpila",
            )
        )

    # 4) parámetros de nivel modelo sin referencia (sueltos)
    referenced = {
        str(value)
        for block in blocks.values()
        for value in block["params"].values()
        if isinstance(value, str)
    }
    for param, value in flat.parameters.items():
        if param not in referenced:
            decisions.append(
                DecisionItem(
                    "unmapped_parameter",
                    param,
                    f"parámetro de nivel modelo sin referencia en ningún "
                    f"bloque (valor en el flatten: {value!r})",
                )
            )

    draft.blocks = [blocks[c.name] for c in flat.components if c.name in blocks]
    _drop_dangling_edges(draft, blocks, decisions)
    return EmissionResult(draft, decisions)


def _drop_dangling_edges(
    draft: ModelDraft,
    blocks: dict[str, dict[str, Any]],
    decisions: list[DecisionItem],
) -> None:
    """Descarta aristas cuyo extremo no existe como bloque / entrada.

    El emisor solo crea aristas entre bloques mapeados y conectores de
    entrada, pero un flatten hostil (p. ej. un fixture manipulado) puede
    producir un grafo con nodos referenciados que no existen: la arista
    se descarta (no se inventa el nodo) y se reporta como decisión, como
    el resto de lo que el flatten no decide.
    """
    node_ids = set(blocks) | set(draft.inputs)
    kept: list[dict[str, str]] = []
    for edge in draft.edges:
        dangling = [
            node
            for node in (edge["from"].split(".")[0], edge["to"].split(".")[0])
            if node not in node_ids
        ]
        if dangling:
            decisions.append(
                DecisionItem(
                    "dangling_edge",
                    f"{edge['from']} -> {edge['to']}",
                    "arista hacia un nodo que no existe en el flatten "
                    f"({', '.join(dangling)}); se descarta (revisión asistida)",
                )
            )
            continue
        kept.append(edge)
    draft.edges = kept


def _emit_connection(
    from_port: str,
    to_port: str,
    blocks: dict[str, dict[str, Any]],
    mapped: dict[str, str],
    connectors: dict[str, str],
    draft: ModelDraft,
    decisions: list[DecisionItem],
) -> None:
    """Traduce un ``connect`` a su arista / entrada / salida.

    ``connect`` en Modelica es simétrico: se examinan ambos extremos y
    se orienta por la dirección del puerto (conector de nivel modelo,
    puerto de salida ``y``, puerto de entrada ``u``).
    """
    for endpoint in (from_port, to_port):
        other = to_port if endpoint == from_port else from_port
        split = _split_endpoint(endpoint)
        other_split = _split_endpoint(other)
        if split is None or other_split is None:
            continue
        comp, _ = split
        if comp in connectors:
            _emit_connector_edge(
                endpoint,
                other,
                other_split,
                blocks,
                mapped,
                connectors,
                draft,
                decisions,
            )
            return
    src = _split_endpoint(from_port)
    dst = _split_endpoint(to_port)
    if src is None or dst is None:
        _unresolved(from_port, to_port, decisions)
        return
    src_comp, src_port = src
    dst_comp, dst_port = dst
    if src_comp in mapped and dst_comp in mapped:
        # el connect es simétrico: orientar por la dirección de los puertos
        if _is_input_port(src_port) and not _is_input_port(dst_port):
            src_comp, src_port, dst_comp, dst_port = (
                dst_comp,
                dst_port,
                src_comp,
                src_port,
            )
        draft.edges.append(
            {
                "from": f"{src_comp}.{_port_index(src_port)}",
                "to": f"{dst_comp}.{_port_index(dst_port)}",
            }
        )
        return
    # arista que toca un componente no mapeado: la decisión del
    # componente ya lo reporta; solo se registra si ambos extremos
    # existían y el otro sí es un bloque (puerto huérfano).


def _is_input_port(port: str) -> bool:
    """Los puertos de entrada estándar de Modelica.Blocks (u / u[k])."""
    return port == "u" or (port.startswith("u[") and port.endswith("]"))


def _emit_connector_edge(
    endpoint: str,
    other: str,
    other_split: tuple[str, str],
    blocks: dict[str, dict[str, Any]],
    mapped: dict[str, str],
    connectors: dict[str, str],
    draft: ModelDraft,
    decisions: list[DecisionItem],
) -> None:
    """Conector de nivel modelo: el otro extremo define la arista."""
    comp, _ = other_split
    if comp not in mapped:
        if comp in connectors:
            decisions.append(
                DecisionItem(
                    "unresolved_connection",
                    f"{endpoint} -> {other}",
                    "conexión entre dos conectores de nivel modelo: "
                    "definir su semántica en revisión asistida",
                )
            )
        return  # el componente ya generó su decisión
    direction = connectors[endpoint]
    if direction == "input":
        if endpoint not in draft.inputs:
            draft.inputs.append(endpoint)
            decisions.append(
                DecisionItem(
                    "unresolved_endpoint",
                    endpoint,
                    "conector de entrada del modelo: enlazar a un endpoint "
                    "del dispositivo (p. ej. machine.vt) en revisión asistida",
                )
            )
        draft.edges.append(
            {"from": endpoint, "to": f"{comp}.{_port_index(other_split[1])}"}
        )
    else:
        if endpoint not in draft.outputs:
            draft.outputs.append(endpoint)
            decisions.append(
                DecisionItem(
                    "unresolved_endpoint",
                    endpoint,
                    "conector de salida del modelo: enlazar a un endpoint "
                    "del dispositivo (p. ej. machine.efd) en revisión "
                    "asistida; el bloque conductor lleva el campo state",
                )
            )
        block = blocks[comp]
        block.setdefault("state", endpoint)


def _unresolved(from_port: str, to_port: str, decisions: list[DecisionItem]) -> None:
    """Arista que no se pudo traducir (endpoints inexistentes en el flatten)."""
    decisions.append(
        DecisionItem(
            "unresolved_connection",
            f"{from_port} -> {to_port}",
            "conexión cuyos endpoints no existen como componentes del flatten",
        )
    )
