# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the converters' scene exchangeability groups (#1006)."""

from __future__ import annotations

import copy
import logging
from typing import Any

import pytest

from gtopt_shared.scene_exchange import (
    apply_exchange_groups,
    compute_exchange_groups,
    phase_ranges,
)


def _planning(
    *,
    n_scenes: int = 3,
    n_phases: int = 4,
    apertures: bool = True,
    method: str = "sddp",
) -> dict[str, Any]:
    """1 stage per phase, one scene per hydrology, one inflow."""
    sim: dict[str, Any] = {
        "stage_array": [
            {"uid": t + 1, "first_block": t, "count_block": 1} for t in range(n_phases)
        ],
        "phase_array": [
            {"uid": t + 1, "first_stage": t, "count_stage": 1} for t in range(n_phases)
        ],
        "scenario_array": [
            {"uid": s + 1, "probability_factor": 1.0 / n_scenes, "hydrology": s}
            for s in range(n_scenes)
        ],
        "scene_array": [
            {"uid": s + 1, "first_scenario": s, "count_scenario": 1}
            for s in range(n_scenes)
        ],
    }
    if apertures:
        sim["aperture_array"] = [
            {"uid": s + 1, "source_scenario": s + 1} for s in range(n_scenes)
        ]
    return {
        "options": {"method": method, "sddp_options": {}},
        "simulation": sim,
        "system": {"flow_array": [{"uid": 1, "name": "rio", "discharge": "discharge"}]},
    }


def test_phase_ranges() -> None:
    assert phase_ranges([3]) == "phase 3"
    assert phase_ranges([20, 21, 22, 25, 3]) == "phases 3, 20-22, 25"
    assert phase_ranges([]) == "phases "


def test_common_apertures_one_group() -> None:
    groups = compute_exchange_groups(_planning())
    assert groups.groups == [0, 0, 0]
    assert groups.num_groups == 1
    assert not groups.reasons
    assert not groups.deshielo_phases


def test_no_scenes() -> None:
    plan = _planning()
    plan["simulation"]["scene_array"] = []
    assert not compute_exchange_groups(plan).groups


def test_legacy_snowmelt_splits_with_reason() -> None:
    plan = _planning()
    for k in (1, 2):
        plan["simulation"]["phase_array"][k]["hydro_dependent"] = True
    groups = compute_exchange_groups(plan)
    assert groups.groups == [0, 1, 2]
    assert groups.deshielo_phases == [2, 3]
    assert len(groups.reasons) == 2
    assert "phases 2-3: snowmelt (legacy FDesh" in groups.reasons[0]
    assert "WARNING" in groups.reasons[0]


def test_stage_flag_and_independent_flow() -> None:
    plan = _planning()
    plan["simulation"]["stage_array"][2]["dependent_hydrology"] = True
    assert compute_exchange_groups(plan).num_groups == 3
    plan["system"]["flow_array"][0]["independent_hydrology"] = True
    assert compute_exchange_groups(plan).num_groups == 1


def test_dependent_mode_off_ignores_flags() -> None:
    plan = _planning()
    plan["simulation"]["phase_array"][1]["hydro_dependent"] = True
    plan["options"]["sddp_options"]["dependent_hydrology_mode"] = "off"
    groups = compute_exchange_groups(plan)
    assert groups.num_groups == 1
    assert not groups.deshielo_phases


def test_deshielo_in_phase_zero_only_warns() -> None:
    plan = _planning()
    plan["simulation"]["phase_array"][0]["hydro_dependent"] = True
    groups = compute_exchange_groups(plan)
    assert groups.deshielo_phases == [1]
    assert groups.num_groups == 1


@pytest.mark.parametrize(
    ("edit", "where"),
    [
        (lambda p: p["options"]["sddp_options"].update(apertures=[]), "phases 2-4"),
        (lambda p: p["options"]["sddp_options"].update(num_apertures=0), "phases 2-4"),
        (lambda p: p["simulation"]["phase_array"][3].update(apertures=[99]), "phase 4"),
        (
            lambda p: p["simulation"]["phase_array"][3].update(
                apertures=[1, 2], aperture_probabilities=[0.0, 0.0]
            ),
            "phase 4",
        ),
    ],
)
def test_phase_without_apertures_splits(edit: Any, where: str) -> None:
    plan = _planning()
    edit(plan)
    groups = compute_exchange_groups(plan)
    assert groups.num_groups == 3
    assert f"{where}: no backward aperture" in groups.reasons[0]


def test_synthetic_apertures_and_weights() -> None:
    # No aperture_array: gtopt builds apertures only for an explicit list.
    plan = _planning(apertures=False)
    assert compute_exchange_groups(plan).num_groups == 3
    plan["options"]["sddp_options"]["apertures"] = [1, 2, 3]
    assert compute_exchange_groups(plan).num_groups == 1
    plan = _planning()
    plan["simulation"]["phase_array"][2].update(
        apertures=[3, 1], aperture_probabilities=[0.9, 0.1]
    )
    assert compute_exchange_groups(plan).num_groups == 1
    plan["simulation"]["phase_array"][2]["apertures"] = []
    assert compute_exchange_groups(plan).num_groups == 1


def test_same_hydrology_scenes_share_a_group() -> None:
    plan = _planning()
    plan["options"]["sddp_options"]["apertures"] = []
    plan["simulation"]["scenario_array"][1]["hydrology"] = 0
    assert compute_exchange_groups(plan).groups == [0, 0, 1]


def test_per_scene_boundary_cuts() -> None:
    plan = _planning()
    plan["system"]["future_cost_array"] = [
        {"uid": 1, "name": "fcf", "cuts_file": "cuts.csv"}
    ]
    groups = compute_exchange_groups(plan)
    assert groups.num_groups == 3
    assert "per-scene boundary cuts (fcf)" in groups.reasons[0]
    for mode in ("combined", "phi_expectation"):
        plan["system"]["future_cost_array"][0]["mode"] = mode
        assert compute_exchange_groups(plan).num_groups == 1


def test_scene_structure() -> None:
    plan = _planning(n_scenes=4)
    sim = plan["simulation"]
    sim["scene_array"] = [
        {"uid": 1, "first_scenario": 0, "count_scenario": 2},
        {"uid": 2, "first_scenario": 2, "count_scenario": 2},
    ]
    assert compute_exchange_groups(plan).num_groups == 1
    sim["scenario_array"][3]["probability_factor"] = 0.9
    groups = compute_exchange_groups(plan)
    assert groups.num_groups == 2
    assert "in-scene scenario probabilities" in groups.reasons[0]
    sim["scene_array"] = [
        {"uid": 1, "first_scenario": 0, "count_scenario": 1},
        {"uid": 2, "first_scenario": 1},  # all remaining
    ]
    groups = compute_exchange_groups(plan)
    assert "3 scenario(s) vs 1" in groups.reasons[0]


def test_apply_writes_groups_and_keeps_one_phi(
    caplog: pytest.LogCaptureFixture,
) -> None:
    plan = _planning()
    plan["options"]["sddp_options"]["cut_sharing_mode"] = "one_phi"
    plan["simulation"]["phase_array"][1]["hydro_dependent"] = True
    with caplog.at_level(logging.INFO):
        groups = apply_exchange_groups(plan)
    assert [s["exchange_group"] for s in plan["simulation"]["scene_array"]] == [
        0,
        1,
        2,
    ]
    assert groups.num_groups == 3
    assert plan["options"]["sddp_options"]["cut_sharing_mode"] == "one_phi"
    assert "hydro-dependent (FDesh) apertures" in caplog.text
    assert "keeping one_phi (user choice)" in caplog.text
    assert "approximation (PLP-like)" in caplog.text


def test_apply_one_phi_kept_over_two_groups(caplog: pytest.LogCaptureFixture) -> None:
    plan = _planning()
    plan["options"]["sddp_options"].update(cut_sharing_mode="one_phi", apertures=[])
    plan["simulation"]["scenario_array"][1]["hydrology"] = 0
    with caplog.at_level(logging.WARNING):
        groups = apply_exchange_groups(plan)
    assert groups.num_groups == 2
    assert plan["options"]["sddp_options"]["cut_sharing_mode"] == "one_phi"
    assert "not all exchangeable (2 groups" in caplog.text


def test_apply_keeps_one_phi_on_one_group(caplog: pytest.LogCaptureFixture) -> None:
    plan = _planning()
    plan["options"]["sddp_options"]["cut_sharing_mode"] = "one_phi"
    with caplog.at_level(logging.INFO):
        apply_exchange_groups(plan, logger=logging.getLogger("t"))
    assert plan["options"]["sddp_options"]["cut_sharing_mode"] == "one_phi"
    assert "one_phi on 1 group" in caplog.text


def test_apply_skips_monolithic_and_single_scene() -> None:
    plan = _planning(method="monolithic")
    before = copy.deepcopy(plan)
    assert not apply_exchange_groups(plan).groups
    assert plan == before
    plan = _planning(n_scenes=1)
    apply_exchange_groups(plan)
    assert "exchange_group" not in plan["simulation"]["scene_array"][0]
    plan = {"options": {"method": "cascade"}}
    assert not apply_exchange_groups(plan).groups
