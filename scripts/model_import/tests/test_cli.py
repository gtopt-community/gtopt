# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI de model_import con --from-fixture: escribe <model>.models.json +
<model>.decisions.json y ambos parsean."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from model_import.__main__ import main

FIXTURE = Path(__file__).parent / "fixtures" / "sexs_flat.json"


def test_from_fixture_writes_draft_and_decisions(tmp_path: Path) -> None:
    rc = main(["--from-fixture", str(FIXTURE), "--out", str(tmp_path)])
    assert rc == 0

    models_path = tmp_path / "simplesexs.models.json"
    decisions_path = tmp_path / "simplesexs.decisions.json"
    assert models_path.is_file()
    assert decisions_path.is_file()

    models = json.loads(models_path.read_text(encoding="utf-8"))
    assert models["format"] == "gtopt-stab-models/1"
    assert len(models["model_array"]) == 1
    entry = models["model_array"][0]
    assert entry["model"] == "simplesexs"
    assert entry["target"] == "machine"
    assert entry["inputs"] == ["vref", "vt"]
    assert entry["outputs"] == ["efd"]
    kernels = {b["id"]: b["kernel"] for b in entry["blocks"]}
    assert kernels == {"sum1": "sum", "lag1": "lag", "lim": "clamp"}
    assert len(entry["edges"]) == 4

    decisions = json.loads(decisions_path.read_text(encoding="utf-8"))
    kinds = {(d["kind"], d["subject"]) for d in decisions}
    assert ("unmapped_component", "slew") in kinds
    assert ("unmapped_parameter", "lim.limitsAtInit") in kinds
    assert ("unresolved_endpoint", "efd") in kinds


def test_default_output_dir_is_cwd(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.chdir(tmp_path)
    rc = main(["--from-fixture", str(FIXTURE)])
    assert rc == 0
    assert (tmp_path / "simplesexs.models.json").is_file()
    assert (tmp_path / "simplesexs.decisions.json").is_file()


def test_missing_inputs_is_a_usage_error() -> None:
    with pytest.raises(SystemExit) as excinfo:
        main([])
    assert excinfo.value.code == 2


def test_fixture_and_positionals_conflict_is_usage_error(tmp_path: Path) -> None:
    """--from-fixture con posicionales: error de uso (una sola fuente)."""
    with pytest.raises(SystemExit) as excinfo:
        main(
            [
                "--from-fixture",
                str(FIXTURE),
                str(tmp_path),
                "Some.Class",
            ]
        )
    assert excinfo.value.code == 2


def test_missing_fixture_file_is_a_usage_error(tmp_path: Path) -> None:
    with pytest.raises(SystemExit) as excinfo:
        main(["--from-fixture", str(tmp_path / "nope.json")])
    assert excinfo.value.code == 2


def test_model_name_and_reference_overrides(tmp_path: Path) -> None:
    rc = main(
        [
            "--from-fixture",
            str(FIXTURE),
            "--out",
            str(tmp_path),
            "--model-name",
            "sexs",
            "--reference",
            "PSS/E SEXS (OpenIPSL 3.1.0)",
        ]
    )
    assert rc == 0
    models = json.loads((tmp_path / "sexs.models.json").read_text(encoding="utf-8"))
    entry = models["model_array"][0]
    assert entry["model"] == "sexs"
    assert entry["reference"] == "PSS/E SEXS (OpenIPSL 3.1.0)"


@pytest.mark.parametrize(
    "name",
    [
        "../../evil",
        "a/b",
        "a\\b",
        "a.b",
        "..",
        "mi modelo",
        "",
    ],
)
def test_model_name_with_path_separators_is_a_usage_error(
    tmp_path: Path, name: str
) -> None:
    """--model-name con traversal no escribe fuera del --out pedido."""
    with pytest.raises(SystemExit) as excinfo:
        main(
            [
                "--from-fixture",
                str(FIXTURE),
                "--out",
                str(tmp_path),
                "--model-name",
                name,
            ]
        )
    assert excinfo.value.code == 2
    assert list(tmp_path.iterdir()) == []
    assert not (tmp_path.parent / "evil.models.json").exists()


def test_fixture_class_name_cannot_escape_output_dir(tmp_path: Path) -> None:
    """Aun viniendo del fixture (class_name hostil), la salida queda confinada."""
    evil = json.loads(FIXTURE.read_text(encoding="utf-8"))
    evil["class_name"] = "evil/../../escaped"
    fixture = tmp_path / "evil_flat.json"
    fixture.write_text(json.dumps(evil), encoding="utf-8")
    out = tmp_path / "out"
    with pytest.raises(SystemExit) as excinfo:
        main(["--from-fixture", str(fixture), "--out", str(out)])
    assert excinfo.value.code == 2
    assert not (tmp_path / "escaped.models.json").exists()
    assert not (out / "escaped.models.json").exists()
