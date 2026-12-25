# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Find the planning JSON a converter wrote into an output directory.

Converters write side files next to the planning JSON (the case
credential ``gtopt_case.cred.json``, ``boundary_cuts.csv.manifest.json``,
``*_state.json``, agreement fragments such as ``laja_water_rights.json``),
so tests must not take "the only ``*.json``".  The planning JSON is the
one whose top-level object holds both ``system`` and ``simulation``.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.json_input import json_files_in, load_json, logical_json_path

#: name endings of converter side files that are never the planning JSON
SIDE_SUFFIXES = (
    ".cred.json",
    ".manifest.json",
    "_state.json",
    "_report.json",
    ".provenance.json",
)


def _is_planning(path: Path) -> bool:
    if logical_json_path(path).name.endswith(SIDE_SUFFIXES):
        return False
    try:
        data = load_json(path)
    except (OSError, ValueError):
        return False
    return isinstance(data, dict) and "system" in data and "simulation" in data


def find_planning_json(directory: str | Path) -> Path:
    """The single planning JSON in *directory*; ``AssertionError`` when
    there is none or more than one (listing every ``*.json`` seen)."""
    found = json_files_in(directory)
    planning = [p for p in found if _is_planning(p)]
    assert len(planning) == 1, (
        f"expected 1 planning JSON in {directory}, got {planning} "
        f"(all JSON: {[p.name for p in found]})"
    )
    return planning[0]


def load_case_system(planning_json: str | Path) -> dict[str, Any]:
    """The ``system`` of a case with its ``system_files`` fragments merged.

    gtopt's view of the case (see :mod:`gtopt_shared.case_files`):
    converters write optional models as fragments (the irrigation
    agreements of ``plp2gtopt``: ``laja_water_rights.json``).
    """
    data = load_case_planning(planning_json)
    system: dict[str, Any] = dict(data.get("system") or {})
    return system
