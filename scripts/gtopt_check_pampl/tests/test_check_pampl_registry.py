# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The PAMPL validator vocabulary covers the documented contract.

``docs/user-constraints.md`` §3 lists every LP-variable attribute, alias
and parameter a user constraint may reference (kept equal to the C++
registries by ``test_user_constraint_attr_catalogue.cpp``).  The Python
validator must accept all of them, and the editor vocabulary
``docs/schemas/ampl_registry.data.json`` must be the generated one.
"""

from __future__ import annotations

import importlib.util
import json
from pathlib import Path
from types import ModuleType

import pytest

from gtopt_check_pampl._checks import ELEMENT_TYPES, LP_VARIABLES, PARAM_ATTRIBUTES

REPO_ROOT = Path(__file__).resolve().parents[3]
GENERATOR = REPO_ROOT / "tools" / "gen_ampl_registry_data.py"
DOCS = REPO_ROOT / "docs" / "user-constraints.md"


def _generator() -> ModuleType:
    if not (GENERATOR.is_file() and DOCS.is_file()):
        pytest.skip("checkout files not available (installed package)")
    spec = importlib.util.spec_from_file_location("gen_ampl_registry_data", GENERATOR)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


@pytest.fixture(name="contract", scope="module")
def fixture_contract() -> dict[str, dict[str, list[str]]]:
    return _generator().parse_contract(DOCS.read_text(encoding="utf-8"))


def test_contract_is_not_empty(contract: dict[str, dict[str, list[str]]]) -> None:
    assert "generation" in contract["variables"]["generator"]
    assert "pmax" in contract["params"]["generator"]
    assert "angle" in contract["aliases"]["bus"]


def test_every_documented_class_is_an_element_type(
    contract: dict[str, dict[str, list[str]]],
) -> None:
    classes = set(contract["variables"]) | set(contract["params"])
    assert not classes - ELEMENT_TYPES


def test_every_documented_variable_and_alias_is_known(
    contract: dict[str, dict[str, list[str]]],
) -> None:
    names = {
        n
        for part in ("variables", "aliases")
        for v in contract[part].values()
        for n in v
    }
    assert not names - LP_VARIABLES - PARAM_ATTRIBUTES


def test_every_documented_parameter_is_known(
    contract: dict[str, dict[str, list[str]]],
) -> None:
    names = {n for v in contract["params"].values() for n in v}
    assert not names - PARAM_ATTRIBUTES


def test_registry_data_json_is_generated() -> None:
    gen = _generator()
    previous = json.loads(gen.DATA.read_text(encoding="utf-8"))
    expected = gen.render(gen.build_data(DOCS.read_text(encoding="utf-8"), previous))
    assert gen.DATA.read_text(encoding="utf-8") == expected, (
        "docs/schemas/ampl_registry.data.json is stale: run "
        "tools/gen_ampl_registry_data.py"
    )
    assert gen.main(["--check"]) == 0
