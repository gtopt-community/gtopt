# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--seepage-hull-reservoirs``: reservoirs kept on gtopt's convex_hull."""

from __future__ import annotations

from typing import Any

from plp2gtopt.seepage_scope import exclude_hull_reservoirs


def _planning(mode: str | None, scoped: list[str] | None = None) -> dict[str, Any]:
    model: dict[str, Any] = {}
    if mode is not None:
        model["seepage_mode"] = mode
    if scoped is not None:
        model["seepage_mode_reservoirs"] = scoped
    return {
        "options": {"model_options": model},
        "system": {
            "reservoir_array": [
                {"uid": 1, "name": "CIPRESES"},
                {"uid": 2, "name": "COLBUN"},
                {"uid": 3, "name": "ELTORO"},
            ],
            "reservoir_seepage_array": [
                {"name": "s1", "reservoir": "CIPRESES"},
                {"name": "s2", "reservoir": "COLBUN"},
                {"name": "s3", "reservoir": "ELTORO"},
            ],
        },
    }


def _model(p: dict[str, Any]) -> dict[str, Any]:
    return p["options"]["model_options"]


def test_legacy_mode_everywhere_but_cipreses() -> None:
    """--legacy-profile cen (segment_at_start, every reservoir): CIPRESES
    falls back to convex_hull, the others keep the PLP form."""
    p = _planning("segment_at_start")
    assert exclude_hull_reservoirs(p, ["CIPRESES"]) == ["CIPRESES"]
    assert _model(p)["seepage_mode"] == "segment_at_start"
    assert _model(p)["seepage_mode_reservoirs"] == ["COLBUN", "ELTORO"]


def test_all_entry_is_expanded() -> None:
    p = _planning("segment_at_start", ["all"])
    exclude_hull_reservoirs(p, ["cipreses"])
    assert _model(p)["seepage_mode_reservoirs"] == ["COLBUN", "ELTORO"]


def test_scoped_list_is_narrowed() -> None:
    p = _planning("max_of_lines", ["CIPRESES", "COLBUN"])
    exclude_hull_reservoirs(p, ["CIPRESES"])
    assert _model(p)["seepage_mode_reservoirs"] == ["COLBUN"]


def test_scope_of_only_cipreses_drops_the_mode() -> None:
    """An empty list would mean 'all': the mode itself is dropped."""
    p = _planning("segment_at_start", ["CIPRESES"])
    assert exclude_hull_reservoirs(p, ["CIPRESES"]) == ["CIPRESES"]
    assert "seepage_mode" not in _model(p)
    assert "seepage_mode_reservoirs" not in _model(p)


def test_no_mode_or_convex_hull_or_unlisted_is_untouched() -> None:
    for p in (_planning(None), _planning("convex_hull")):
        before = dict(_model(p))
        assert not exclude_hull_reservoirs(p, ["CIPRESES"])
        assert _model(p) == before
    p = _planning("segment_at_start", ["COLBUN"])
    assert not exclude_hull_reservoirs(p, ["CIPRESES"])
    assert _model(p)["seepage_mode_reservoirs"] == ["COLBUN"]
    assert not exclude_hull_reservoirs(_planning("segment_at_start"), [" "])
