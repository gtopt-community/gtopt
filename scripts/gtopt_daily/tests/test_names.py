# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS <-> PLP name mapping."""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_daily.names import DEFAULT_ALIASES, load_aliases, match_names, norm_key


def test_norm_key() -> None:
    assert norm_key("Los_Condores-1 .x") == "LOSCONDORES1X"


def test_rules_in_order() -> None:
    nm = match_names(
        "reservoir",
        ["COLBUN", "L_Maule", "el toro", "GHOST"],
        ["COLBUN", "LMAULE", "ELTORO", "PILMAIQUEN"],
        DEFAULT_ALIASES["reservoir"],
    )
    assert nm.mapping == {"COLBUN": "COLBUN", "L_Maule": "LMAULE", "el toro": "ELTORO"}
    assert nm.how == {"COLBUN": "exact", "L_Maule": "alias", "el toro": "normalised"}
    assert nm.unmatched_source == ["GHOST"]
    assert nm.unmatched_target == ["PILMAIQUEN"]
    s = nm.summary()
    assert s["matched"] == 3 and s["source"] == 4
    assert s["coverage"] == pytest.approx(0.75)
    assert s["by_rule"] == {"exact": 1, "alias": 1, "normalised": 1}


def test_ambiguous_normalised_key_is_not_guessed() -> None:
    nm = match_names("generator", ["A_B"], ["AB", "A-B"])
    assert nm.get("A_B") is None
    assert nm.ambiguous == {"A_B": ["AB", "A-B"]}
    assert nm.summary()["ambiguous"] == {"A_B": ["A-B", "AB"]}


def test_alias_to_missing_target_falls_through() -> None:
    nm = match_names("bus", ["x"], ["X"], {"x": "nowhere"})
    assert nm.mapping == {"x": "X"}


def test_empty_summary() -> None:
    assert match_names("bus", [], []).summary()["coverage"] == 1.0


def test_load_aliases(tmp_path: Path) -> None:
    assert load_aliases(None)["reservoir"]["L_Maule"] == "LMAULE"
    p = tmp_path / "a.json"
    p.write_text(json.dumps({"generator": {"A": "B"}, "reservoir": {"Q": "R"}}))
    al = load_aliases(p)
    assert al["generator"] == {"A": "B"}
    assert al["reservoir"] == {"L_Maule": "LMAULE", "Q": "R"}
    p.write_text("[1]")
    with pytest.raises(ValueError):
        load_aliases(p)
    p.write_text(json.dumps({"bus": [1]}))
    with pytest.raises(ValueError):
        load_aliases(p)


def test_one_source_per_target_exact_wins() -> None:
    nm = match_names("generator", ["KEL_A", "KEL-A", "kel a2"], ["KEL-A", "KELA2"])
    assert nm.get("KEL-A") == "KEL-A"
    assert nm.get("KEL_A") is None
    assert nm.duplicate_target == {"KEL_A": "KEL-A"}
    assert nm.get("kel a2") == "KELA2"
    assert nm.summary()["duplicate_target"] == {"KEL_A": "KEL-A"}
