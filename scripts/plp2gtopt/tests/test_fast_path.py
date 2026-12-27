# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for plp2gtopt._fast_path — the shared iterative SDDP fast-path defaults.

Locks the single source of truth used by both ``main.build_options`` (CLI)
and ``GTOptWriter.process_options`` (writer-direct), including the
setdefault / source-seed semantics and the deliberate omission of
``cut_sharing_mode`` (see ``settle_cut_sharing``).
"""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_shared.scene_exchange import compute_exchange_groups

from plp2gtopt._fast_path import (
    FAST_PATH_METHODS,
    apply_iterative_fast_path,
    settle_cut_sharing,
)


def test_fast_path_methods_membership() -> None:
    assert FAST_PATH_METHODS == {"sddp", "cascade", "cascade-reduced"}
    assert "monolithic" not in FAST_PATH_METHODS


def test_defaults_on_empty_dicts() -> None:
    model_opts: dict = {}
    sddp_opts: dict = {}
    apply_iterative_fast_path(model_opts, sddp_opts)
    assert model_opts["lp_reduction"] is True
    assert sddp_opts["aperture_solve_mode"] == "warm"
    assert sddp_opts["aperture_chunk_mode"] == "per_scene"
    assert "aperture_chunk_size" not in sddp_opts
    # no per-pass algorithm / advanced_basis is emitted, so
    # gtopt's pass defaults (barrier, crossover resolved from
    # basis_cross_mode) apply now that per-pass fields take effect.
    assert "forward_solver_options" not in sddp_opts
    assert "backward_solver_options" not in sddp_opts
    # The helper deliberately does NOT own cut_sharing_mode.
    assert "cut_sharing_mode" not in sddp_opts


def test_explicit_values_win() -> None:
    model_opts = {"lp_reduction": False}
    sddp_opts: dict = {
        "aperture_solve_mode": "cold",
        "aperture_chunk_size": 8,
        "backward_solver_options": {"threads": 4},
    }
    apply_iterative_fast_path(model_opts, sddp_opts)
    assert model_opts["lp_reduction"] is False
    assert sddp_opts["aperture_solve_mode"] == "cold"
    assert sddp_opts["aperture_chunk_size"] == 8
    # backward keeps its explicit field and gains no algorithm.
    assert sddp_opts["backward_solver_options"] == {"threads": 4}


def test_source_seeds_writer_direct_path() -> None:
    """Writer-direct path seeds defaults from the source planning dicts."""
    model_opts: dict = {}
    sddp_opts: dict = {}
    apply_iterative_fast_path(
        model_opts,
        sddp_opts,
        src_model={"lp_reduction": False},
        src_sddp={"aperture_chunk_size": 4, "aperture_solve_mode": "cold"},
    )
    assert model_opts["lp_reduction"] is False
    assert sddp_opts["aperture_chunk_size"] == 4
    assert sddp_opts["aperture_solve_mode"] == "cold"


def test_src_chunk_mode_passes_through() -> None:
    """A source conf's named mode + K are copied, no per_scene injected."""
    model_opts: dict = {}
    sddp_opts: dict = {}
    apply_iterative_fast_path(
        model_opts,
        sddp_opts,
        src_sddp={"aperture_chunk_mode": "chunked", "aperture_chunk_size": 4},
    )
    assert sddp_opts["aperture_chunk_mode"] == "chunked"
    assert sddp_opts["aperture_chunk_size"] == 4


def test_src_legacy_chunk_size_alone_keeps_mode_unset() -> None:
    """A legacy integer alone stays the mode selector (gtopt maps + warns)."""
    model_opts: dict = {}
    sddp_opts: dict = {}
    apply_iterative_fast_path(
        model_opts, sddp_opts, src_sddp={"aperture_chunk_size": 1}
    )
    assert sddp_opts["aperture_chunk_size"] == 1
    assert "aperture_chunk_mode" not in sddp_opts


def _sddp_planning(
    *, probabilities: tuple[float, ...] = (1.0, 1.0), **phase: Any
) -> dict[str, Any]:
    n = len(probabilities)
    return {
        "options": {"method": "sddp", "sddp_options": {}},
        "simulation": {
            "scenario_array": [
                {"uid": i + 1, "hydrology": i + 1, "probability_factor": p}
                for i, p in enumerate(probabilities)
            ],
            "scene_array": [
                {"uid": i + 1, "first_scenario": i, "count_scenario": 1}
                for i in range(n)
            ],
            "stage_array": [{"uid": 1}, {"uid": 2}],
            "phase_array": [
                {"uid": 1, "first_stage": 0, "count_stage": 1, "apertures": [1, 2]},
                {
                    "uid": 2,
                    "first_stage": 1,
                    "count_stage": 1,
                    "apertures": [1, 2],
                    **phase,
                },
            ],
            "aperture_array": [
                {"uid": 1, "source_scenario": 1},
                {"uid": 2, "source_scenario": 2},
            ],
        },
        "system": {"flow_array": [{"uid": 1, "name": "q", "discharge": "q"}]},
    }


def _settle(planning: dict[str, Any], **kw: Any) -> str:
    settle_cut_sharing(planning, compute_exchange_groups(planning), **kw)
    return planning["options"]["sddp_options"]["cut_sharing_mode"]


def test_every_scene_keeps_its_cuts(caplog: pytest.LogCaptureFixture) -> None:
    assert _settle(_sddp_planning()) == "none"
    assert _settle(_sddp_planning(probabilities=(0.2, 0.8))) == "none"
    assert not caplog.text


def test_multicut_to_compare_with_plp() -> None:
    assert _settle(_sddp_planning(), plp_legacy=True) == "multicut"


def _no_apertures() -> dict[str, Any]:
    planning = _sddp_planning()
    planning["options"]["sddp_options"]["num_apertures"] = 0
    return planning


def _limit_by_hydrology() -> dict[str, Any]:
    planning = _sddp_planning()
    planning["system"]["flow_right_array"] = [
        {"uid": 1, "name": "irr", "fmax": [[[5.0], [5.0]], [[5.0], [3.0]]]}
    ]
    return planning


def _boundary_cuts_per_scene() -> dict[str, Any]:
    planning = _sddp_planning()
    planning["system"]["future_cost_array"] = [
        {"uid": 1, "name": "fc", "cuts_file": "cuts.csv", "mode": "separated"}
    ]
    return planning


def test_no_apertures_is_a_lower_bound(caplog: pytest.LogCaptureFixture) -> None:
    assert _settle(_no_apertures()) == "none"
    assert "without backward apertures" in caplog.text
    assert "lower bound" in caplog.text


@pytest.mark.parametrize(
    ("planning", "reason"),
    [
        (_no_apertures(), "no backward aperture"),
        (_sddp_planning(hydro_dependent=True), "snowmelt"),
        (_limit_by_hydrology(), "data that differ by hydrology: irr.fmax"),
        (_boundary_cuts_per_scene(), "per-scene boundary cuts"),
    ],
)
def test_scenes_with_different_futures(planning: dict[str, Any], reason: str) -> None:
    """These cases must not share cuts (one_phi)."""
    groups = compute_exchange_groups(planning)
    assert groups.num_groups == 2
    assert reason in "; ".join(groups.reasons)


def test_same_limit_for_every_hydrology_is_one_future() -> None:
    planning = _limit_by_hydrology()
    planning["system"]["flow_right_array"][0]["fmax"] = [[[5.0], [3.0]]] * 2
    assert compute_exchange_groups(planning).num_groups == 1


def test_an_explicit_cut_sharing_is_kept() -> None:
    planning = _no_apertures()
    planning["options"]["sddp_options"]["cut_sharing_mode"] = "one_phi"
    assert _settle(planning) == "one_phi"
