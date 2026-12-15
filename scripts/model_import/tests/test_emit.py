# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``model_import._emit``: FlatModel -> ModelDraft (blocks/edges/inputs/outputs)
y DecisionItem por todo lo que el flatten no decide."""

from __future__ import annotations

from pathlib import Path

import pytest

from model_import._emit import EmissionResult, _drop_dangling_edges, emit_model
from model_import._model import (
    FlatComponent,
    FlatConnection,
    FlatModel,
    load_flat_fixture,
)

FIXTURE = Path(__file__).parent / "fixtures" / "sexs_flat.json"


@pytest.fixture()
def flat() -> FlatModel:
    return load_flat_fixture(FIXTURE)


@pytest.fixture()
def emission(flat: FlatModel) -> EmissionResult:
    return emit_model(flat)


def test_model_name_and_reference(flat: FlatModel) -> None:
    result = emit_model(flat)
    assert result.draft.model == "simplesexs"
    assert "ExampleModels.SimpleSEXS" in result.draft.reference
    assert result.draft.target == "machine"


def test_blocks_one_per_mapped_component(emission) -> None:
    blocks = {b["id"]: b for b in emission.draft.blocks}
    # el componente sin kernel (slew) no produce bloque
    assert sorted(blocks) == ["lag1", "lim", "sum1"]
    assert blocks["lag1"]["kernel"] == "lag"
    assert blocks["lim"]["kernel"] == "clamp"
    assert blocks["sum1"]["kernel"] == "sum"
    assert blocks["sum1"]["signs"] == "+-"


def test_params_literals_vs_names(emission) -> None:
    blocks = {b["id"]: b for b in emission.draft.blocks}
    # nombres: referencias a parámetros de nivel modelo (los CONs del record)
    assert blocks["lag1"]["params"] == {"t": "te", "k": "k"}
    assert blocks["lim"]["params"] == {"min": "emin", "max": "emax"}
    assert blocks["sum1"]["params"] == {}


def test_literal_param_values() -> None:
    flat = FlatModel(
        class_name="ExampleModels.Literals",
        components=[
            FlatComponent(
                name="c0",
                class_name="Modelica.Blocks.Sources.Constant",
                parameters={"k": 1.5},
            ),
            FlatComponent(
                name="g0",
                class_name="Modelica.Blocks.Math.Gain",
                parameters={"k": 10},
            ),
        ],
        connections=[FlatConnection("c0.y", "g0.u")],
    )
    result = emit_model(flat)
    blocks = {b["id"]: b for b in result.draft.blocks}
    assert blocks["c0"]["params"] == {"k": 1.5}
    assert blocks["g0"]["params"] == {"k": 10}


def test_edges_from_connections(emission) -> None:
    assert emission.draft.edges == [
        {"from": "vref", "to": "sum1.in1"},
        {"from": "vt", "to": "sum1.in2"},
        {"from": "sum1.out", "to": "lag1.in"},
        {"from": "lag1.out", "to": "lim.in"},
    ]


def test_model_connectors_become_inputs_outputs(emission) -> None:
    assert emission.draft.inputs == ["vref", "vt"]
    assert emission.draft.outputs == ["efd"]
    # el bloque que conduce el conector de salida lleva el campo state
    lim = next(b for b in emission.draft.blocks if b["id"] == "lim")
    assert lim["state"] == "efd"


def test_decisions_cover_everything_unresolved(emission) -> None:
    decisions = {(d.kind, d.subject) for d in emission.decisions}
    assert decisions == {
        ("unmapped_component", "slew"),
        ("unmapped_parameter", "lim.limitsAtInit"),
        ("unresolved_endpoint", "vref"),
        ("unresolved_endpoint", "vt"),
        ("unresolved_endpoint", "efd"),
    }


def test_unmapped_component_parameters_not_lost(emission) -> None:
    """El parámetro sin mapeo va a Decisiones con su valor, no se pierde."""
    decision = next(d for d in emission.decisions if d.subject == "lim.limitsAtInit")
    assert decision.kind == "unmapped_parameter"
    assert "False" in decision.message


def test_when_clauses_and_equations_are_decisions() -> None:
    flat = FlatModel(
        class_name="ExampleModels.WithWhen",
        components=[
            FlatComponent(
                name="g0",
                class_name="Modelica.Blocks.Math.Gain",
                parameters={"k": 1.0},
            )
        ],
        connections=[],
        parameters={"unused_param": 3.0},
        when_clauses=["when time > 1 then g0.k = 2.0"],
        equations=["g0.u = time"],
    )
    result = emit_model(flat)
    kinds = {(d.kind, d.subject) for d in result.decisions}
    assert ("when_clause", "ExampleModels.WithWhen") in kinds
    assert ("equation", "ExampleModels.WithWhen") in kinds
    # parámetro de nivel modelo sin referencia en ningún bloque
    assert ("unmapped_parameter", "unused_param") in kinds


def test_unmapped_connectors_are_decisions() -> None:
    flat = FlatModel(
        class_name="ExampleModels.Boolean",
        components=[
            FlatComponent(
                name="b0",
                class_name="Modelica.Blocks.Interfaces.BooleanInput",
                parameters={},
            ),
            FlatComponent(
                name="g0",
                class_name="Modelica.Blocks.Math.Gain",
                parameters={"k": 1.0},
            ),
        ],
        connections=[FlatConnection("b0", "g0.u")],
    )
    result = emit_model(flat)
    kinds = {(d.kind, d.subject) for d in result.decisions}
    assert ("unmapped_component", "b0") in kinds


def test_reversed_connect_order_orients_the_edge() -> None:
    """Modelica permite ``connect(dest, src)``: la arista se orienta igual."""
    flat = FlatModel(
        class_name="ExampleModels.Reversed",
        components=[
            FlatComponent(
                name="g1",
                class_name="Modelica.Blocks.Math.Gain",
                parameters={"k": 1.0},
            ),
            FlatComponent(
                name="g2",
                class_name="Modelica.Blocks.Math.Gain",
                parameters={"k": 2.0},
            ),
        ],
        connections=[FlatConnection("g2.u", "g1.y")],
    )
    result = emit_model(flat)
    assert result.draft.edges == [{"from": "g1.out", "to": "g2.in"}]


def test_variable_limiter_keeps_clamp_kernel_with_decision(emission) -> None:
    flat = FlatModel(
        class_name="ExampleModels.VarLim",
        components=[
            FlatComponent(
                name="vl",
                class_name="Modelica.Blocks.Nonlinear.VariableLimiter",
                parameters={},
            )
        ],
        connections=[],
    )
    result = emit_model(flat)
    assert result.draft.blocks[0]["kernel"] == "clamp"
    decision = next(d for d in result.decisions if d.subject == "vl")
    assert decision.kind == "incomplete_block"
    assert "señales" in decision.message


def test_dangling_edge_is_dropped_with_decision() -> None:
    """Arista hacia un nodo inexistente: se descarta + decisión (no se inventa)."""
    flat = FlatModel(
        class_name="ExampleModels.Dangling",
        components=[
            FlatComponent(
                name="g1",
                class_name="Modelica.Blocks.Math.Gain",
                parameters={"k": 1.0},
            ),
        ],
        connections=[FlatConnection("g1.y", "ghost.u")],
    )
    result = emit_model(flat)
    # el endpoint fantasma no produce arista colgante hoy (el emisor solo
    # conecta bloques mapeados): forzar el caso sobre el borrador, como un
    # flatten hostil o un fixture manipulado dejaría el grafo.
    result.draft.edges.append({"from": "g1.out", "to": "ghost.in"})
    decisions = list(result.decisions)
    _drop_dangling_edges(result.draft, {"g1": result.draft.blocks[0]}, decisions)
    assert result.draft.edges == []
    dropped = [d for d in decisions if d.kind == "dangling_edge"]
    assert len(dropped) == 1
    assert dropped[0].subject == "g1.out -> ghost.in"
    assert "ghost" in dropped[0].message


def test_valid_edges_and_connector_nodes_survive() -> None:
    """Nodos bloque y conector de entrada no se confunden con colgantes."""
    draft = emit_model(
        FlatModel(
            class_name="ExampleModels.Ok",
            components=[
                FlatComponent(
                    name="u",
                    class_name="Modelica.Blocks.Interfaces.RealInput",
                    parameters={},
                ),
                FlatComponent(
                    name="g1",
                    class_name="Modelica.Blocks.Math.Gain",
                    parameters={"k": 1.0},
                ),
            ],
            connections=[FlatConnection("u", "g1.u")],
        )
    ).draft
    edges = list(draft.edges)
    _drop_dangling_edges(draft, {"g1": draft.blocks[0]}, [])
    assert draft.edges == edges
