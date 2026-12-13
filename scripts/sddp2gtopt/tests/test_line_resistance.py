"""Line resistance is physical data: sddp2gtopt keeps it in both writers.

The PSR loss flag (``PERDAS TRANSMISION``) only decides whether the losses
are on by default; the R of every circuit is always written, so a later
run or cascade level can turn the losses on (XM hist20 case:
the converter used to drop R when the study ran without losses).
"""

from __future__ import annotations

import dataclasses
from pathlib import Path

import pytest

from sddp2gtopt.entities import BusSpec, CircuitSpec, DemandSpec, StudySpec, ThermalSpec
from sddp2gtopt.gtopt_writer import build_planning
from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"


@pytest.fixture(name="case")
def fixture_case():
    return load_sddp_block_case(CASE)


def _lines(planning: dict) -> dict[str, dict]:
    return {ln["name"]: ln for ln in planning["system"]["line_array"]}


def test_block_case_losses_on_keeps_r_and_piecewise(case) -> None:
    assert case.control.use_losses
    planning, _ = build_sddp_planning(case, name="tiny")
    mo = planning["options"]["model_options"]
    assert mo["line_losses_mode"] == "piecewise"
    assert "use_line_losses" not in mo
    lossy = [ln for ln in case.lines if ln.resistance > 0]
    assert lossy
    lines = _lines(planning)
    for ln in lossy:
        assert lines[f"{ln.name}_{ln.code}"]["resistance"] == pytest.approx(
            ln.resistance
        )


def test_block_case_losses_off_keeps_r_and_disables_losses(case) -> None:
    """PERDAS TRANSMISION = 0: R written, losses off by option."""
    case.control.use_losses = False
    planning, _ = build_sddp_planning(case, name="tiny")
    mo = planning["options"]["model_options"]
    assert mo["use_line_losses"] is False
    assert "line_losses_mode" not in mo
    assert "loss_segments" not in mo
    lines = _lines(planning)
    n_r = 0
    for ln in case.lines:
        item = lines[f"{ln.name}_{ln.code}"]
        if ln.resistance > 0:
            # Ω at the line voltage: R/V² = R% / 100 / 100 MVA base.
            assert item["resistance"] == pytest.approx(ln.resistance)
            assert item["resistance"] / item["voltage"] ** 2 == pytest.approx(
                ln.resistance / ln.voltage**2
            )
            n_r += 1
        else:
            assert "resistance" not in item
    assert n_r > 0


def test_block_case_lossless_network_sets_no_option(case) -> None:
    """No R anywhere: output unchanged (no resistance, no loss option)."""
    case.control.use_losses = False
    case.lines = [dataclasses.replace(ln, resistance=0.0) for ln in case.lines]
    planning, _ = build_sddp_planning(case, name="tiny")
    mo = planning["options"]["model_options"]
    assert "use_line_losses" not in mo
    assert "line_losses_mode" not in mo
    assert all("resistance" not in ln for ln in planning["system"]["line_array"])


def _multibus(circuits: list[CircuitSpec]) -> dict:
    study = StudySpec(stage_type=1, num_stages=1, num_blocks=1, deficit_cost=500.0)
    buses = [
        BusSpec(number=1, name="A-230", base_kv=230.0),
        BusSpec(number=2, name="B-230", base_kv=230.0),
    ]
    thermals = [
        ThermalSpec(
            code=1,
            name="G1",
            reference_id=1,
            pmin=0.0,
            pmax=200.0,
            g_segments=[(200.0, 30.0)],
            bus_number=1,
        )
    ]
    demands = [
        DemandSpec(code=1, name="d2", reference_id=1, bus_number=2, block_values=[90.0])
    ]
    return build_planning(
        study=study,
        systems=[],
        thermals=thermals,
        hydros=[],
        demands=demands,
        name="mb",
        buses=buses,
        circuits=circuits,
    )


def test_dat_multibus_writes_per_unit_resistance() -> None:
    planning = _multibus(
        [
            CircuitSpec(
                from_bus=1,
                to_bus=2,
                name="L12",
                resistance=0.0088,
                reactance_pu=0.0749,
                rating=263.0,
            ),
            CircuitSpec(
                from_bus=1, to_bus=2, name="T12", reactance_pu=0.05, rating=300.0
            ),
        ]
    )
    lines = planning["system"]["line_array"]
    # Per-unit impedances: no Line.voltage, R next to X on the 100 MVA base.
    assert "voltage" not in lines[0]
    assert lines[0]["resistance"] == pytest.approx(0.0088)
    assert lines[0]["reactance"] == pytest.approx(0.0749)
    assert "resistance" not in lines[1]
    assert planning["options"]["model_options"]["use_line_losses"] is False


def test_dat_multibus_lossless_sets_no_option() -> None:
    planning = _multibus(
        [CircuitSpec(from_bus=1, to_bus=2, name="L12", reactance_pu=0.05, rating=300.0)]
    )
    assert "use_line_losses" not in planning["options"]["model_options"]
    assert "resistance" not in planning["system"]["line_array"][0]
