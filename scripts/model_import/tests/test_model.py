# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``model_import._model``: serialización del flatten (fixture JSON) y del
borrador/decisiones."""

from __future__ import annotations

from pathlib import Path

import pytest

from model_import._model import (
    FLAT_FORMAT,
    MODELS_FORMAT,
    DecisionItem,
    FlatModel,
    ModelDraft,
    load_flat_fixture,
)

FIXTURE = Path(__file__).parent / "fixtures" / "sexs_flat.json"


@pytest.fixture()
def flat() -> FlatModel:
    return load_flat_fixture(FIXTURE)


def test_fixture_loads(flat: FlatModel) -> None:
    assert flat.class_name == "ExampleModels.SimpleSEXS"
    assert len(flat.components) == 7
    assert len(flat.connections) == 6
    assert flat.parameters["k"] == 200.0


def test_flat_json_round_trip(flat: FlatModel) -> None:
    restored = FlatModel.from_json(flat.to_json())
    assert restored == flat


def test_from_json_rejects_other_formats() -> None:
    with pytest.raises(ValueError, match="unsupported flat format"):
        FlatModel.from_json('{"format": "otro/9", "class_name": "X.Y"}')


def test_models_format_values() -> None:
    # los dos contratos viajan en el paquete y deben coincidir con el diseño
    assert FLAT_FORMAT == "gtopt-stab-flat/1"
    assert MODELS_FORMAT == "gtopt-stab-models/1"


def test_model_draft_to_dict_schema() -> None:
    draft = ModelDraft(
        model="sexs",
        reference="PSS/E SEXS",
        inputs=["machine.vt"],
        outputs=["machine.efd"],
        blocks=[{"id": "lag", "kernel": "lag", "params": {"ta_tb": "ta_tb"}}],
        edges=[{"from": "machine.vt", "to": "lag.in"}],
    )
    entry = draft.to_dict()
    assert list(entry) == [
        "model",
        "reference",
        "target",
        "inputs",
        "outputs",
        "blocks",
        "edges",
    ]
    assert entry["target"] == "machine"


def test_decision_item_to_dict() -> None:
    item = DecisionItem(kind="unmapped_component", subject="slew", message="sin kernel")
    assert item.to_dict() == {
        "kind": "unmapped_component",
        "subject": "slew",
        "message": "sin kernel",
    }
