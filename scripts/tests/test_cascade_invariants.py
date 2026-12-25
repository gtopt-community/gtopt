# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cascade invariant of every builder: each level relaxes the later ones.

Levels inherit optimality cuts (``inherit_optimality_cuts = -1``), so a
level that is TIGHTER than a later one passes on cuts that over-tighten
it (#1107).  For every pair of levels ``i < j`` of each cascade
builder, over the user's network flags, the effective options of level
``i`` (gtopt merges each level's ``model_options`` onto the previous
level's, ``model_options_inherit = cumulative``) must never:

* be multi-bus while level ``j`` is single-bus;
* enforce Kirchhoff while level ``j`` does not;
* model line losses while level ``j`` does not.
"""

from __future__ import annotations

import itertools
from collections.abc import Callable
from typing import Any

import pytest

from gtopt_daily.builder import BuildOptions, _lp_levels
from opendss2gtopt.vad_cascade import CASCADE_PRESETS
from opendss2gtopt.vad_cascade import cascade_options as vad_cascade_options
from ose2gtopt.cascade import LEVELS as OSE_LEVELS
from ose2gtopt.cascade import CascadeSpec
from ose2gtopt.cascade import cascade_options as ose_cascade_options
from plp2gtopt.gtopt_writer import GTOptWriter, default_cascade_options
from plp2gtopt.tests._falla_case import falla_case_parser
from pp2gtopt.convert import _default_cascade_options as pp_cascade_options

#: The case's network flags the builders are run over.
USER_FLAGS: list[dict[str, Any]] = [
    {},
    *(
        {"use_kirchhoff": k, "use_line_losses": loss}
        for k, loss in itertools.product((True, False), repeat=2)
    ),
    {"use_kirchhoff": False, "line_losses_mode": "none"},
    {"line_losses_mode": "none"},
    {"use_kirchhoff": True, "kirchhoff_mode": "node_angle"},
]


def _effective(base: dict[str, Any], levels: list[dict[str, Any]]) -> list[dict]:
    """Cumulative effective model options of each level."""
    out = []
    current = dict(base)
    for lvl in levels:
        current = {**current, **lvl.get("model_options", {})}
        out.append(current)
    return out


def _single(mo: dict[str, Any]) -> bool:
    return bool(mo.get("use_single_bus", False))


def _kirchhoff(mo: dict[str, Any]) -> bool:
    return not _single(mo) and bool(mo.get("use_kirchhoff", True))


def _lossy(mo: dict[str, Any]) -> bool:
    return (
        not _single(mo)
        and mo.get("use_line_losses", True) is not False
        and mo.get("line_losses_mode") != "none"
    )


def assert_relaxation_chain(base: dict[str, Any], levels: list[dict]) -> None:
    eff = _effective(base, levels)
    names = [lvl.get("name", str(i)) for i, lvl in enumerate(levels)]
    for i, j in itertools.combinations(range(len(eff)), 2):
        a, b = eff[i], eff[j]
        pair = f"{names[i]} -> {names[j]} (case {base})"
        assert not (not _single(a) and _single(b)), f"multi-bus before single: {pair}"
        assert not (_kirchhoff(a) and not _kirchhoff(b)), f"Kirchhoff tighter: {pair}"
        assert not (_lossy(a) and not _lossy(b)), f"losses tighter: {pair}"


def _plp_default(mo: dict[str, Any]) -> list[dict]:
    return default_cascade_options(dict(mo), {"max_iterations": 10})["level_array"]


def _plp_reduced(mo: dict[str, Any]) -> list[dict]:
    writer = GTOptWriter(falla_case_parser())
    writer.process_options(
        {"output_dir": "out", "method": "cascade-reduced", "model_options": dict(mo)}
    )
    return writer.planning["options"]["cascade_options"]["level_array"]


def _daily(mo: dict[str, Any]) -> list[dict]:
    return _lp_levels(BuildOptions(), dict(mo), {})


def _ose(mo: dict[str, Any]) -> list[dict]:
    spec = CascadeSpec(
        levels=OSE_LEVELS, iterations=dict.fromkeys(OSE_LEVELS, 5), scenarios=4
    )
    return ose_cascade_options(
        spec, {"model_options": dict(mo)}, {"L1": "l1.json", "L2": "l2.json"}
    )["level_array"]


def _pp(mo: dict[str, Any]) -> list[dict]:
    return pp_cascade_options(bool(mo.get("use_kirchhoff", True)))["level_array"]


BUILDERS: dict[str, Callable[[dict[str, Any]], list[dict]]] = {
    "plp2gtopt": _plp_default,
    "plp2gtopt_reduced": _plp_reduced,
    "gtopt_daily": _daily,
    "ose2gtopt": _ose,
    "pp2gtopt": _pp,
}


@pytest.mark.parametrize("flags", USER_FLAGS, ids=str)
@pytest.mark.parametrize("builder", sorted(BUILDERS))
def test_cascade_levels_relax_later_levels(builder: str, flags: dict) -> None:
    try:
        levels = BUILDERS[builder](flags)
    except TypeError as exc:  # pragma: no cover - signature drift
        pytest.fail(f"{builder}: {exc}")
    assert_relaxation_chain(flags, levels)


@pytest.mark.parametrize("flags", USER_FLAGS, ids=str)
@pytest.mark.parametrize("builder", sorted(BUILDERS))
def test_cascade_levels_state_lossless(builder: str, flags: dict) -> None:
    """Every level states lossless; the final one is false by default.

    Levels inherit model_options cumulatively, so an unstated
    ``lossless = true`` of a relaxation would reach the final level.
    """
    levels = BUILDERS[builder](flags)
    missing = [
        lvl.get("name") for lvl in levels if "lossless" not in lvl["model_options"]
    ]
    assert not missing, f"{builder}: levels without lossless: {missing}"
    assert levels[-1]["model_options"]["lossless"] is False


@pytest.mark.parametrize("preset", sorted(CASCADE_PRESETS))
def test_vad_cascade_levels_state_lossless(preset: str) -> None:
    levels = vad_cascade_options(preset, reduced_file="reduced.json")["level_array"]
    assert all("lossless" in lvl["model_options"] for lvl in levels)
    assert levels[-1]["model_options"]["lossless"] is False


@pytest.mark.parametrize("preset", sorted(CASCADE_PRESETS))
def test_vad_cascade_presets_relax_later_levels(preset: str) -> None:
    levels = vad_cascade_options(preset, reduced_file="reduced.json")["level_array"]
    assert_relaxation_chain({}, levels)


def test_checker_catches_kirchhoff_on_before_off() -> None:
    """The check itself flags the #1107 pattern."""
    levels = [
        {"name": "a", "model_options": {"use_kirchhoff": True}},
        {"name": "b", "model_options": {"use_kirchhoff": False}},
    ]
    with pytest.raises(AssertionError, match="Kirchhoff tighter"):
        assert_relaxation_chain({}, levels)
