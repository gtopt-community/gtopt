"""A unit with no capacity on the first block starts offline.

Regression for CEN PCP 2026-05-17: SANTA_FE_BL2 / BL3 have ``Gen_Rating``
0 MW the first 24 h but PLEXOS starts them ON at 18.8 / 16.1 MW
(``Gen_IniUnits`` 1, ``Gen_IniGeneration``).  With
``uc_formulation = power_based`` the first energy trapezoid
``g_1 = (P_0 + P_1) / 2 <= pmax_1 = 0`` cannot hold with
``P_0 = initial_power > 0``: the model is infeasible.  The writer now
starts such a unit offline.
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


def _gen(**kw: object) -> GeneratorSpec:
    base: dict[str, object] = {"object_id": 1, "name": "G", "bus_name": "b"}
    base.update(kw)
    return GeneratorSpec(**base)  # type: ignore[arg-type]


def _on(name: str, power: float) -> CommitmentSpec:
    return CommitmentSpec(
        generator_name=name,
        pmin=0.1,
        startup_cost=100.0,
        min_up_time=8.0,
        initial_status=1.0,
        initial_hours=168.0,
        ini_hours_up=168.0,
        ini_hours_down=168.0,
        initial_power=power,
    )


def _case(first_pmax: float) -> PlexosCase:
    return PlexosCase(
        bundle=BundleSpec(),
        generators=(
            # G: out of service the first two hours, then 18.8 MW.
            _gen(
                pmax=18.8,
                pmax_profile=(first_pmax, first_pmax, 18.8, 18.8),
                vom_charge=5.0,
                initial_generation=18.8,
                initial_units=1.0,
            ),
            # K: available all horizon, ON at t = 0 -- untouched.
            _gen(
                object_id=2,
                name="K",
                pmax=20.0,
                vom_charge=7.0,
                initial_generation=12.0,
                initial_units=1.0,
            ),
        ),
        commitments=(_on("G", 18.8), _on("K", 12.0)),
    )


def _by_gen(planning: dict, array: str, key: str, name: str) -> dict:
    return next(e for e in planning["system"][array] if e[key] == name)


def test_unit_out_on_first_block_starts_offline(
    caplog: pytest.LogCaptureFixture,
) -> None:
    with caplog.at_level(logging.WARNING):
        planning = gw.build_planning(_case(0.0), name="t")
    uc = _by_gen(planning, "commitment_array", "generator", "G")
    assert uc["initial_status"] == 0.0
    assert "initial_power" not in uc
    assert "initial_hours" not in uc
    # Informational PLEXOS round-trip and the unit's own data are kept.
    assert uc["ini_hours_up"] == 168.0
    assert uc["min_up_time"] == 8.0
    gen = _by_gen(planning, "generator_array", "name", "G")
    assert "initial_generation" not in gen
    assert gen["uini"] == 0.0
    assert "generator G: pmax = 0 MW on the first block" in caplog.text
    # The available unit keeps its PLEXOS initial state.
    uc_k = _by_gen(planning, "commitment_array", "generator", "K")
    assert uc_k["initial_status"] == 1.0
    assert uc_k["initial_power"] == 12.0
    assert uc_k["initial_hours"] == 168.0
    gen_k = _by_gen(planning, "generator_array", "name", "K")
    assert gen_k["initial_generation"] == 12.0
    assert gen_k["uini"] == 1.0
    assert "generator K" not in caplog.text


def test_unit_available_on_first_block_unchanged() -> None:
    planning = gw.build_planning(_case(5.0), name="t")
    uc = _by_gen(planning, "commitment_array", "generator", "G")
    assert uc["initial_status"] == 1.0
    assert uc["initial_power"] == 18.8
    gen = _by_gen(planning, "generator_array", "name", "G")
    assert gen["initial_generation"] == 18.8


def test_direct_on_emitted_system() -> None:
    system = {
        "generator_array": [
            # Never available, no commitment (phantom UC dropped): only
            # the generator's initial generation is cleared.
            {"name": "A", "pmax": 0.0, "initial_generation": 3.0},
            # First block out, already offline with a down carry-over:
            # nothing to change.
            {"name": "B", "pmax": [[0.0, 4.0]]},
            # Out on a later block only: untouched.
            {"name": "C", "pmax": [[4.0, 0.0]], "initial_generation": 4.0},
            # First block out, no initial state anywhere: untouched.
            {"name": "D", "pmax": [[0.0, 4.0]], "uini": 0.0},
            # First block out, ON with no initial power (status only).
            {"name": "E", "pmax": [[0.0, 4.0]]},
        ],
        "commitment_array": [
            {"generator": "B", "initial_status": 0.0, "initial_hours": 24.0},
            {"generator": "C", "initial_status": 1.0, "initial_power": 4.0},
            {"generator": "E", "initial_status": 1.0},
        ],
    }
    assert gw.start_unavailable_units_offline(system) == ["A", "E"]
    gens = {g["name"]: g for g in system["generator_array"]}
    ucs = {c["generator"]: c for c in system["commitment_array"]}
    assert "initial_generation" not in gens["A"]
    assert "uini" not in gens["A"]
    assert ucs["B"] == {
        "generator": "B",
        "initial_status": 0.0,
        "initial_hours": 24.0,
    }
    assert ucs["C"]["initial_status"] == 1.0
    assert gens["C"]["initial_generation"] == 4.0
    assert gens["D"]["uini"] == 0.0
    assert ucs["E"]["initial_status"] == 0.0


def test_nothing_unavailable_is_a_no_op() -> None:
    system = {
        "generator_array": [{"name": "A", "pmax": 5.0, "initial_generation": 5.0}],
        "commitment_array": [{"generator": "A", "initial_status": 1.0}],
    }
    assert not gw.start_unavailable_units_offline(system)
    assert system["commitment_array"][0]["initial_status"] == 1.0


def test_empty_mask_is_not_unavailable() -> None:
    # pylint: disable=protected-access
    assert not gw._unavailable_at_start(None)
    assert not gw._unavailable_at_start([])
    assert gw._unavailable_at_start(True)
    assert gw._unavailable_at_start([True, False])
    assert not gw._unavailable_at_start([False, True])
