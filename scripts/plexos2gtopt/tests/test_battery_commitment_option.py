# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Battery unit commitment is opt-in in gtopt.
gtopt no longer synthesises ``uc_<bat>_gen`` for every battery, so
plexos2gtopt must ask for the legacy relaxed commitment
(``model_options.battery_commitment_synthetic``) whenever it emits a
``commitment("uc_<bat>_gen")`` reference (PLEXOS Battery *Units*
coefficients), and only then.
"""

from __future__ import annotations

import dataclasses
from pathlib import Path

import pytest

from plexos2gtopt import gtopt_writer as W
from plexos2gtopt import parsers as P
from plexos2gtopt.entities import UserConstraintSpec
from plexos2gtopt.tests.test_bess_simultaneous_mode import _model
from plexos2gtopt.tests.test_lng_inflexible_hydro_bess import _tank_bundle


def _system(expr: str, *, commitment: bool = False) -> dict[str, object]:
    bat: dict[str, object] = {"uid": 1, "name": "BESS"}
    if commitment:
        bat["commitment"] = True
    return {
        "battery_array": [bat, {"uid": 2, "name": "BESS2"}],
        "user_constraint_array": [{"uid": 1, "name": "c1", "expression": expr}],
    }


def test_refs_found_for_plain_battery() -> None:
    sys_ = _system('commitment("uc_BESS_gen").status >= 1')
    assert W.synthetic_battery_commitment_refs(sys_) == ["BESS"]


def test_refs_ignore_committed_battery() -> None:
    sys_ = _system('commitment("uc_BESS_gen").status >= 1', commitment=True)
    assert not W.synthetic_battery_commitment_refs(sys_)


def test_refs_need_exact_name() -> None:
    # ``uc_BESS_gen2`` is not ``uc_BESS_gen``; ``uc_BESS2_gen`` is BESS2's.
    sys_ = _system('commitment("uc_BESS_gen2").status >= 1')
    assert not W.synthetic_battery_commitment_refs(sys_)
    sys_ = _system('commitment("uc_BESS2_gen").status >= 1')
    assert W.synthetic_battery_commitment_refs(sys_) == ["BESS2"]


def test_refs_none_without_constraints() -> None:
    assert not W.synthetic_battery_commitment_refs({"battery_array": [{"name": "B"}]})
    assert not W.synthetic_battery_commitment_refs({})


@pytest.mark.parametrize("referenced", [False, True])
def test_build_planning_requests_option(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, referenced: bool
) -> None:
    kit = _model()
    monkeypatch.setattr(P, "load_xml", lambda _p: kit.db)
    monkeypatch.delenv("GTOPT_DROP_BATTERIES", raising=False)
    case = P.extract_case(_tank_bundle(tmp_path))
    if referenced:
        uc = UserConstraintSpec(
            name="CSF_MinUnits",
            expression='commitment("uc_BAT_NO_gen").status >= 0',
        )
        case = dataclasses.replace(case, user_constraints=(*case.user_constraints, uc))
    planning = W.build_planning(case, name="bat_uc")
    mopts = planning["options"]["model_options"]
    assert mopts.get("battery_commitment_synthetic", False) is referenced
