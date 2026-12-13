# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Every gtopt_expand template / expander emits keys gtopt accepts.

The ``.tson`` templates and the Python expanders hard-code element
arrays and field names (FlowRight, VolumeRight, UserConstraint,
LngTerminal, Pump, ...).  gtopt parses its input strictly, so a field
renamed or removed in ``include/gtopt/json`` makes an expanded case
fail at load time.  These tests render every template variant and run
every expander, then walk the result with the contract walker
(:func:`gtopt_shared.json_contracts.find_schema_problems`).

``test_every_template_is_covered`` fails when a new ``.tson`` template
is added without a case here.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

import pytest

from gtopt_expand import LajaAgreement, MauleAgreement
from gtopt_expand.lng_expand import expand_lng
from gtopt_expand.pmin_flowright_expand import expand_pmin_flowright
from gtopt_expand.pumped_storage_expand import expand_pumped_storage
from gtopt_expand.tests import test_maule_savings as savings
from gtopt_expand.tests.test_pmin_flowright_expand import _build_planning
from gtopt_expand.tests.test_pumped_storage_expand import _hb_maule_cfg
from gtopt_expand.tests.test_round_trip import (
    _minimal_laja_config,
    _minimal_maule_config,
)
from gtopt_shared.json_contracts import find_schema_problems

TEMPLATE_DIR = Path(__file__).resolve().parents[1] / "templates"

#: ``.tson`` template -> the expansion case that renders it.
TEMPLATE_CASES = {
    "laja.tson": "laja",
    "maule.tson": "maule",
    "maule_machicura.tson": "maule_embalse",
    "maule_savings.tson": "maule_savings",
}


def _maule_embalse() -> dict[str, Any]:
    cfg = _minimal_maule_config()
    cfg["machicura_model"] = "embalse"
    return MauleAgreement(cfg).to_json_dict()


def _maule_savings() -> dict[str, Any]:
    cfg = savings._maule_cfg(savings._agreements())  # pylint: disable=protected-access
    agr = MauleAgreement(cfg, stage_parser=savings._stages())  # pylint: disable=protected-access
    return agr.to_json_dict()


def _lng() -> dict[str, Any]:
    terminal = {
        "name": "T1",
        "gnlren": 1.0,
        "vmax": 10.0,
        "vini": 5.0,
        "cver": 1.0,
        "calm": 2.0,
        "deliveries": [{"stage": 1, "volume": 3.0}],
        "generators": [{"name": "g1", "efficiency": 0.5}],
    }
    return expand_lng({"terminals": [terminal]}, num_stages=3)


def _pmin_flowright(tmp_path: Path) -> dict[str, Any]:
    csv_path = tmp_path / "pmin.csv"
    csv_path.write_text("name,enabled\nPANGUE,true\n", encoding="utf-8")
    planning = _build_planning()
    assert expand_pmin_flowright(planning, csv_path=csv_path) == 1
    return dict(planning["system"])


CASES = {
    "laja": lambda _tmp: LajaAgreement(_minimal_laja_config()).to_json_dict(),
    "maule": lambda _tmp: MauleAgreement(_minimal_maule_config()).to_json_dict(),
    "maule_embalse": lambda _tmp: _maule_embalse(),
    "maule_savings": lambda _tmp: _maule_savings(),
    "lng": lambda _tmp: _lng(),
    "pumped_storage": lambda _tmp: expand_pumped_storage(
        _hb_maule_cfg(), reservoir_names={"MACHICURA"}
    ),
    "pmin_flowright": _pmin_flowright,
}


def test_every_template_is_covered() -> None:
    templates = {p.name for p in TEMPLATE_DIR.glob("*.tson")}
    assert templates == set(TEMPLATE_CASES), (
        "add an expansion case for each .tson template to TEMPLATE_CASES / CASES"
    )
    assert set(TEMPLATE_CASES.values()) <= set(CASES)


@pytest.mark.parametrize("case", sorted(CASES))
def test_expanded_entities_match_contract(case: str, tmp_path: Path) -> None:
    system = CASES[case](tmp_path)
    arrays = {k: v for k, v in system.items() if k.endswith("_array")}
    assert arrays, f"{case}: expansion produced no element arrays"
    problems = find_schema_problems({"system": arrays})
    assert not problems, [p.message for p in problems]
