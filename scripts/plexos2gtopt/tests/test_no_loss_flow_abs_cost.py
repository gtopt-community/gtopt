# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plexos2gtopt never writes ``loss_flow_abs_cost``.

The option is an opt-in of gtopt (unset = no |f| proxy on any line); the
converter must leave it unset, in ``model_options`` and on every line,
with the default options and under every legacy profile.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

from plexos2gtopt.entities import BundleSpec, LineSpec, NodeSpec, PlexosCase
from plexos2gtopt.gtopt_writer import build_planning, write_planning
from plexos2gtopt.main import PLEXOS_LEGACY_PROFILES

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
    case = PlexosCase(
        bundle=BundleSpec(bundle_name="no_flow_abs"),
        nodes=(
            NodeSpec(object_id=1, name="A"),
            NodeSpec(object_id=2, name="B"),
        ),
        lines=(
            LineSpec(
                object_id=40,
                name="L_AB",
                bus_from="A",
                bus_to="B",
                tmax_ab=350.0,
                resistance=0.012,
            ),
        ),
    )
    planning = build_planning(case, name="no_flow_abs")
    out_path = tmp_path / "no_flow_abs.json"
    write_planning(planning, out_path)
    doc = json.loads(out_path.read_text(encoding="utf-8"))
    assert _FIELD not in doc.get("options", {}).get("model_options", {})
    assert doc["system"]["line_array"]
    for line in doc["system"]["line_array"]:
        assert _FIELD not in line, line.get("name")
    assert _FIELD not in _keys(doc)


def test_no_legacy_toggle_sets_it() -> None:
    for profile, toggles in PLEXOS_LEGACY_PROFILES.items():
        for toggle in toggles:
            assert toggle.dest != _FIELD, profile
