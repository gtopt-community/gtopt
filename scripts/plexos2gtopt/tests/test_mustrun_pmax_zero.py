"""PLEXOS must-run units are never forced ON while unavailable (pmax = 0 MW).

Regression for the CEN PCP cases where ``Gen_Commit`` forced a unit ON
over the whole horizon (``must_run: true``) while its ``Gen_Rating`` was
0 MW in part of it (ERSA_BIOBIO 2026-04-22: 56 of 111 blocks;
ARAUCO_MAPA_BL2 2026-05-25: 108 of 109): gtopt refused the case at the
bound check.  The writer now drops the forced-ON pin on every block whose
emitted ``Generator.pmax`` is 0 MW.
"""

from __future__ import annotations

import logging

import pytest

from plexos2gtopt import gtopt_writer as gw
from plexos2gtopt.entities import (
    BundleSpec,
    CommitmentSpec,
    GeneratorSpec,
    PlexosCase,
)

LAYOUT2 = ((1, 2), (3, 4))


def _gen(**kw: object) -> GeneratorSpec:
    base: dict[str, object] = {"object_id": 1, "name": "G", "bus_name": "b"}
    base.update(kw)
    return GeneratorSpec(**base)  # type: ignore[arg-type]


def _commitment_of(planning: dict, gen: str) -> dict:
    return next(
        c for c in planning["system"]["commitment_array"] if c["generator"] == gen
    )


# ---------------------------------------------------------------------------
# generator_unavailable_blocks
# ---------------------------------------------------------------------------


def test_unavailable_blocks_mask_from_emitted_pmax() -> None:
    gens = [
        {"name": "A", "pmax": [[0.0, 5.0, 0.0]]},
        {"name": "B", "pmax": [[1.0, 5.0]]},
        {"name": "C", "pmax": 0.0},
        {"name": "D", "pmax": 10.0},
        {"name": "E", "pmax": [[0.0]], "pmax_segments": [5.0]},
        {"name": "F", "pmax": "pmax_file"},
        {"name": "H"},
    ]
    assert gw.generator_unavailable_blocks(gens) == {
        "A": [True, False, True],
        "C": True,
    }


def test_unavailable_blocks_reads_final_emitted_pmax() -> None:
    # The degenerate near-zero clamp of build_generator_array is applied
    # first, so a 1e-12 MW block counts as unavailable.
    out = gw.build_generator_array(
        (_gen(pmax=10.0, pmax_profile=(10.0, 1e-12, 10.0, 10.0)),)
    )
    assert gw.generator_unavailable_blocks(out) == {"G": [False, True, False, False]}


# ---------------------------------------------------------------------------
# build_commitment_array
# ---------------------------------------------------------------------------


def test_must_run_with_zero_pmax_blocks_not_forced_on(
    caplog: pytest.LogCaptureFixture,
) -> None:
    c = CommitmentSpec(generator_name="G", commit_status_profile=(1, 1, 1, 1))
    with caplog.at_level(logging.INFO):
        e = gw.build_commitment_array(
            (c,), unavailable={"G": [False, True, True, False]}
        )[0]
    assert "must_run" not in e
    assert e["fixed_status"] == [[1.0, -1.0, -1.0, 1.0]]
    assert "pin dropped on 2 of 4 block(s)" in caplog.text


def test_must_run_with_zero_pmax_blocks_block_layout() -> None:
    c = CommitmentSpec(generator_name="G", commit_status_profile=(1, 1, 1, 1))
    e = gw.build_commitment_array(
        (c,), block_layout=LAYOUT2, unavailable={"G": [True, False]}
    )[0]
    assert "must_run" not in e
    assert e["fixed_status"] == [[-1.0, 1.0]]


def test_must_run_never_available_drops_every_pin() -> None:
    c = CommitmentSpec(generator_name="G", commit_status_profile=(1, 1))
    e = gw.build_commitment_array((c,), unavailable={"G": True})[0]
    assert "must_run" not in e
    assert "fixed_status" not in e


def test_partial_forcing_keeps_off_pins_and_free_blocks() -> None:
    # Forced-OFF (0) and free (-1) blocks are kept even where pmax = 0;
    # only the forced-ON pin on the unavailable block is dropped.
    c = CommitmentSpec(generator_name="G", commit_status_profile=(1, 1, 0, -1))
    e = gw.build_commitment_array((c,), unavailable={"G": [False, True, True, True]})[0]
    assert e["fixed_status"] == [[1.0, -1.0, 0.0, -1.0]]


def test_short_mask_leaves_trailing_blocks() -> None:
    c = CommitmentSpec(generator_name="G", commit_status_profile=(1, 1, 1))
    e = gw.build_commitment_array((c,), unavailable={"G": [True]})[0]
    assert e["fixed_status"] == [[-1.0, 1.0, 1.0]]


def test_must_run_available_everywhere_unchanged() -> None:
    c = CommitmentSpec(generator_name="G", commit_status_profile=(1, 1, 1, 1))
    # No entry for G (pmax > 0 everywhere) and another unit's mask present.
    e = gw.build_commitment_array((c,), unavailable={"X": [True] * 4})[0]
    assert e["must_run"] is True
    assert "fixed_status" not in e
    # Default (no mask at all): unchanged as well.
    e = gw.build_commitment_array((c,))[0]
    assert e["must_run"] is True


# ---------------------------------------------------------------------------
# build_planning end to end
# ---------------------------------------------------------------------------


def _case(pmax_profile: tuple[float, ...]) -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(),
        generators=(
            _gen(pmax=50.0, pmax_profile=pmax_profile, vom_charge=5.0),
            _gen(object_id=2, name="K", pmax=20.0, vom_charge=7.0),
        ),
        commitments=(
            CommitmentSpec(
                generator_name="G", pmin=10.0, commit_status_profile=(1, 1, 1, 1)
            ),
            CommitmentSpec(
                generator_name="K", pmin=5.0, commit_status_profile=(1, 1, 1, 1)
            ),
        ),
    )


def test_build_planning_must_run_pmax_zero_blocks() -> None:
    planning = gw.build_planning(_case((50.0, 0.0, 0.0, 50.0)), name="t")
    uc = _commitment_of(planning, "G")
    assert "must_run" not in uc
    assert uc["fixed_status"] == [[1.0, -1.0, -1.0, 1.0]]
    # Constant-pmax unit: still a plain must-run.
    assert _commitment_of(planning, "K")["must_run"] is True


def test_build_planning_must_run_pmax_positive_unchanged() -> None:
    planning = gw.build_planning(_case((50.0, 40.0, 30.0, 50.0)), name="t")
    uc = _commitment_of(planning, "G")
    assert uc["must_run"] is True
    assert "fixed_status" not in uc
