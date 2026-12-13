# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for plp2gtopt._fast_path — the shared iterative SDDP fast-path defaults.

Locks the single source of truth used by both ``main.build_options`` (CLI)
and ``GTOptWriter.process_options`` (writer-direct), including the
setdefault / source-seed semantics and the deliberate omission of
``cut_sharing_mode`` (each caller owns that on its own target dict).
"""

from __future__ import annotations

from plp2gtopt._fast_path import FAST_PATH_METHODS, apply_iterative_fast_path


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
    #: no per-pass algorithm / advanced_basis is emitted, so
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
