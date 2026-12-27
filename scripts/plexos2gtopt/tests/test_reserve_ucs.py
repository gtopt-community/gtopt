# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--plexos-reserve-ucs``: PLEXOS reserve rows vs native reserves."""

from __future__ import annotations

import logging
from typing import Any

import pytest

from plexos2gtopt._reserve_ucs import (
    RESERVE_UC_MODES,
    NativeFootprint,
    apply_reserve_uc_policy,
    native_footprint,
    resolve_reserve_uc_drop,
    split_reserve_ucs,
)
from plexos2gtopt.entities import (
    BundleSpec,
    InertiaZoneSpec,
    PlexosCase,
    ReserveSpec,
    UserConstraintSpec,
)
from plexos2gtopt.main import make_parser

_FAMS = {"SOC_UP_B1": "reserve"}  # reserve only by structure

_UCS: list[dict[str, Any]] = [
    {"name": "CPF_UpMinProvision", "expression": "x >= 0"},  # reserve by name
    {"name": "SOC_UP_B1", "expression": "x <= 0"},
    {"name": "LINE_LIMIT_1", "expression": "x <= 5"},
    {"name": "CPF10s_RequirementCost", "expression": "x = 0"},  # native-owned
]
_OWNED = frozenset({"CPF10s_RequirementCost"})
_BUILT = NativeFootprint(owned=_OWNED, n_zones=3, n_replaced=4)


def _names(ucs: list[dict[str, Any]]) -> list[str]:
    return [u["name"] for u in ucs]


def _apply(**kw: Any) -> list[dict[str, Any]]:
    args: dict[str, Any] = {
        "mode": "auto",
        "reserve_model": "native",
        "footprint": _BUILT,
        "scope": "row",  # whole-row drop: these synthetic rows have no terms
    }
    args.update(kw)
    return apply_reserve_uc_policy(list(_UCS), _FAMS, **args)


def test_split_reserve_ucs_honours_structure_and_ownership() -> None:
    kept, reserve = split_reserve_ucs(_UCS, _FAMS, _OWNED)
    assert _names(reserve) == ["CPF_UpMinProvision", "SOC_UP_B1"]
    assert _names(kept) == ["LINE_LIMIT_1", "CPF10s_RequirementCost"]


def test_auto_with_native_zones_drops_the_reserve_family(
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level(logging.INFO):
        out = _apply()
    assert _names(out) == ["LINE_LIMIT_1", "CPF10s_RequirementCost"]
    assert "2 PLEXOS reserve user constraint(s) dropped" in caplog.text
    assert "3 zone(s)" in caplog.text


def test_auto_without_native_keeps_and_warns(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING):
        out = _apply(footprint=NativeFootprint())
    assert _names(out) == _names(_UCS)
    assert "built nothing" in caplog.text
    # Nothing is native-owned: the requirement-cost row counts too.
    assert "3 PLEXOS reserve user constraint(s) kept" in caplog.text


def test_drop_without_native_still_drops() -> None:
    out = _apply(mode="drop", footprint=NativeFootprint())
    assert _names(out) == ["LINE_LIMIT_1"]


def test_keep_mode_keeps() -> None:
    assert _names(_apply(mode="keep")) == _names(_UCS)


@pytest.mark.parametrize("mode", RESERVE_UC_MODES)
def test_uc_reserve_model_keeps(mode: str, caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING):
        out = _apply(mode=mode, reserve_model="uc")
    assert _names(out) == _names(_UCS)
    assert ("ignored" in caplog.text) == (mode == "drop")


def test_uc_only_naming_reserve_keeps_under_auto(
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level(logging.INFO):
        out = _apply(only=frozenset({"reserve", "security"}))
    assert _names(out) == _names(_UCS)
    assert "--pampl-uc-only names 'reserve'" in caplog.text


def test_uc_only_naming_reserve_conflicts_with_drop() -> None:
    with pytest.raises(ValueError, match="--pampl-uc-only names the 'reserve'"):
        _apply(mode="drop", only=frozenset({"reserve"}))


def test_uc_only_without_reserve_composes() -> None:
    out = _apply(only=frozenset({"security"}))
    assert _names(out) == ["LINE_LIMIT_1", "CPF10s_RequirementCost"]


def test_no_not_applied_message(caplog: pytest.LogCaptureFixture) -> None:
    """--pampl-uc-off no longer disables the policy (it composes)."""
    with caplog.at_level(logging.INFO):
        _apply(mode="drop")
    assert "not applied" not in caplog.text


def test_no_reserve_rows_is_a_no_op() -> None:
    assert not resolve_reserve_uc_drop(
        "drop",
        reserve_model="native",
        footprint=_BUILT,
        n_reserve_ucs=0,
    )


def test_invalid_mode() -> None:
    with pytest.raises(ValueError, match="plexos-reserve-ucs"):
        _apply(mode="bogus")


# ── native_footprint ──────────────────────────────────────────────────────


def _case(
    ucs: tuple[UserConstraintSpec, ...],
    zones: tuple[str, ...] = (),
    inertia: tuple[str, ...] = (),
) -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(bundle_name="t"),
        user_constraints=ucs,
        reserves=tuple(ReserveSpec(object_id=i, name=z) for i, z in enumerate(zones)),
        inertia_zones=tuple(InertiaZoneSpec(name=z) for z in inertia),
    )


def test_native_footprint_identity_is_empty() -> None:
    case = _case((UserConstraintSpec("A", "x >= 0"),))
    fp = native_footprint(case, case)
    assert fp == NativeFootprint()
    assert not fp.built


def test_native_footprint_counts_zones_replaced_and_owned() -> None:
    before = _case(
        (
            UserConstraintSpec("CALC", "x >= 0"),
            UserConstraintSpec("DEF", "x + y >= 0"),
            UserConstraintSpec("SAME", "z <= 1"),
            UserConstraintSpec("OLD_STUB", "w <= 1", active=False),
        ),
        zones=("EXISTING",),
    )
    after = _case(
        (
            UserConstraintSpec("CALC", "x >= 0", active=False),
            UserConstraintSpec("DEF", "x >= 0"),
            UserConstraintSpec("SAME", "z <= 1"),
            UserConstraintSpec("OLD_STUB", "w <= 1", active=False),
            UserConstraintSpec("Z1_RequirementCost", "d = 0"),
        ),
        zones=("EXISTING", "Z1", "Z2"),
        inertia=("I1",),
    )
    fp = native_footprint(before, after)
    assert fp.owned == frozenset({"DEF", "Z1_RequirementCost"})
    assert fp.n_zones == 3
    assert fp.n_replaced == 1
    assert fp.built


def test_cli_option() -> None:
    assert make_parser().parse_args(["b"]).plexos_reserve_ucs == "auto"
    for mode in RESERVE_UC_MODES:
        args = make_parser().parse_args(["b", "--plexos-reserve-ucs", mode])
        assert args.plexos_reserve_ucs == mode


def test_rows_without_a_native_replacement_stay_under_auto() -> None:
    keep = frozenset({"SOC_UP_B1"})
    out = _apply(not_replaced=keep)
    assert _names(out) == ["SOC_UP_B1", "LINE_LIMIT_1", "CPF10s_RequirementCost"]
    # The explicit option still drops them.
    out = _apply(not_replaced=keep, mode="drop")
    assert _names(out) == ["LINE_LIMIT_1", "CPF10s_RequirementCost"]
