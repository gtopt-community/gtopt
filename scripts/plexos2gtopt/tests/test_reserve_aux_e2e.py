# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reserve classification and AUX batteries, end to end on the synthetic
``fixtures/native_reserve`` bundle.

The fixture has a battery with reserve rows that are reserve by structure
but not by name (state-of-charge bounds) and an auxiliary twin battery
(sentinel capacity at the battery node, no category: auxiliary by
signature) with its deployment rows.  The row and battery names are read
from the fixture by structure, then checked through the real conversion:

* ``--plexos-aux-batteries drop`` (default) removes the twin and its rows;
  ``keep`` keeps the rows (twin term on the main battery);
* ``--plexos-reserve-classification structural`` (default) writes the
  structural rows to ``uc_reserve.pampl``, so ``--pampl-uc-off reserve``
  removes them; ``legacy`` keeps them in ``uc_operational.pampl``;
* the decision variables only the dropped rows used are pruned
  (``--no-plexos-prune-orphan-dv`` keeps them).
"""

from __future__ import annotations

import json
import re
from pathlib import Path
from typing import Any

from plexos2gtopt import parsers as P
from plexos2gtopt._reserve_structure import (
    aux_only_constraints,
    constraint_terms,
    detect_aux_batteries,
    reserve_structure_names,
)
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle
from plexos2gtopt.plexos_xml import load_xml
from plexos2gtopt.uc_families import uc_family

_BUNDLE = Path(__file__).resolve().parent / "fixtures" / "native_reserve"
_DV_REF = re.compile(r'decision_variable\("([^"]+)"\)')


def _structure() -> tuple[frozenset[str], frozenset[str], frozenset[str]]:
    """(aux batteries, their rows, rows reserve only by structure)."""
    db = load_xml(_BUNDLE / "DBSEN_PRGDIARIO.xml")
    terms = constraint_terms(db)
    aux = frozenset(detect_aux_batteries(db, terms, P._battery_bus_map(db)))
    aux_rows = aux_only_constraints(terms, aux)
    moved = frozenset(
        n
        for n in reserve_structure_names(terms, aux)
        if uc_family(n) != "reserve" and n not in aux_rows
    )
    return aux, aux_rows, moved


_AUX, _AUX_ROWS, _STRUCT_ROWS = _structure()


def _convert(out_dir: Path, **opts: Any) -> tuple[dict[str, Any], Path, str]:
    out_file = out_dir / "case.json"
    options: dict[str, Any] = {
        "input_bundle": _BUNDLE,
        "output_dir": out_dir,
        "output_file": out_file,
        "horizon_mode": "hourly",
        "horizon_days": 1,
        "lp_relax": True,
        "run_check": False,
    }
    options.update(opts)
    convert_plexos_bundle(options)
    planning = json.loads(out_file.read_text())
    inline = "\n".join(
        str(uc.get("name", "")) + ": " + str(uc.get("expression", ""))
        for uc in planning["system"].get("user_constraint_array", [])
    )
    text = "\n".join(p.read_text() for p in sorted(out_dir.glob("uc_*.pampl")))
    return planning, out_dir, text + "\n" + inline


def _dv_names(planning: dict[str, Any]) -> set[str]:
    return {d["name"] for d in planning["system"].get("decision_variable_array", [])}


def test_fixture_structure() -> None:
    assert len(_AUX) == 1
    assert len(_AUX_ROWS) == 2
    assert len(_STRUCT_ROWS) == 2


def test_default_drops_aux_and_files_structural_rows_as_reserve(
    tmp_path: Path,
) -> None:
    planning, _, text = _convert(tmp_path)
    names = {b["name"] for b in planning["system"]["battery_array"]}
    assert names and not names & _AUX
    for aux in _AUX:
        assert f'"{aux}"' not in text
    for name in _AUX_ROWS:
        assert name not in text, name
    # Native reserves were built: the reserve family (structural rows
    # included) is dropped by --plexos-reserve-ucs auto.
    for name in _STRUCT_ROWS:
        assert name not in text, name
    _, keep_dir, _ = _convert(tmp_path / "keep", plexos_reserve_ucs="keep")
    reserve = (keep_dir / "uc_reserve.pampl").read_text()
    for name in _STRUCT_ROWS:
        assert name in reserve, name


def test_keep_preserves_the_aux_rows(tmp_path: Path) -> None:
    planning, _, text = _convert(
        tmp_path, plexos_aux_batteries="keep", plexos_reserve_ucs="keep"
    )
    names = {b["name"] for b in planning["system"]["battery_array"]}
    assert not names & _AUX
    for name in _AUX_ROWS:
        assert name in text, name
    for aux in _AUX:
        assert f'"{aux}"' not in text


def test_uc_off_reserve_removes_structural_rows_and_orphans(tmp_path: Path) -> None:
    full, _, full_text = _convert(tmp_path / "full", plexos_reserve_ucs="keep")
    off, _, off_text = _convert(tmp_path / "off", pampl_uc_off="reserve")
    for name in _STRUCT_ROWS:
        assert name not in off_text, name
    orphans = set(_DV_REF.findall(full_text)) - set(_DV_REF.findall(off_text))
    assert orphans
    assert orphans <= _dv_names(full)
    assert not orphans & _dv_names(off)
    # Every variable left is still used, or was never used by a row.
    left_unused = _dv_names(off) - set(_DV_REF.findall(off_text))
    assert not left_unused & set(_DV_REF.findall(full_text))

    kept, _, _ = _convert(
        tmp_path / "kept", pampl_uc_off="reserve", plexos_prune_orphan_dv=False
    )
    assert orphans <= _dv_names(kept)


def test_legacy_classification_keeps_structural_rows_operational(
    tmp_path: Path,
) -> None:
    _, out_dir, text = _convert(
        tmp_path,
        pampl_uc_off="reserve",
        plexos_reserve_classification="legacy",
    )
    operational = (out_dir / "uc_operational.pampl").read_text()
    for name in _STRUCT_ROWS:
        assert name in operational, name
        assert name in text, name
