# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt never writes ``loss_flow_abs_cost``.

The option is an opt-in of gtopt (unset = no |f| proxy on any line); a
converter must leave it unset, in ``model_options`` and on every line,
under the default profile and under the ``cen`` legacy profile.
"""

from __future__ import annotations

import json
import shutil
from pathlib import Path
from typing import Any

from plp2gtopt._parsers import PLP_LEGACY_PROFILES
from plp2gtopt.main import build_options, make_parser
from plp2gtopt.plp2gtopt import convert_plp_case

_CASES = Path(__file__).resolve().parents[2] / "cases"
_FIELD = "loss_flow_abs_cost"


def _keys(node: Any) -> set[str]:
    """Every key of a JSON document, at any depth."""
    if isinstance(node, dict):
        out = set(node)
        for value in node.values():
            out |= _keys(value)
        return out
    if isinstance(node, list):
        out = set()
        for value in node:
            out |= _keys(value)
        return out
    return set()


def test_converted_case_has_no_loss_flow_abs_cost(tmp_path: Path) -> None:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    out = tmp_path / "out"
    out.mkdir()
    convert_plp_case(
        {
            "input_dir": src,
            "output_dir": out,
            "output_file": out / "case.json",
            "hydrologies": "1",
            "last_stage": -1,
            "last_time": -1,
            "compression": "snappy",
            "probability_factors": None,
            "discount_rate": 0.0,
            "management_factor": 0.0,
        }
    )
    doc = json.loads((out / "case.json").read_text(encoding="utf-8"))
    assert _FIELD not in doc.get("options", {}).get("model_options", {})
    assert doc["system"]["line_array"]
    for line in doc["system"]["line_array"]:
        assert _FIELD not in line, line.get("name")
    assert _FIELD not in _keys(doc)


def test_no_option_or_legacy_toggle_sets_it() -> None:
    opts = build_options(make_parser().parse_args(["-i", "x"]))
    assert _FIELD not in opts
    for profile, toggles in PLP_LEGACY_PROFILES.items():
        for toggle in toggles:
            assert toggle.dest != _FIELD, profile
