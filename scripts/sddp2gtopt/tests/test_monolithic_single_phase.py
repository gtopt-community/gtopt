"""``--method monolithic`` writes one phase over the whole horizon.

gtopt's monolithic method solves a multi-phase case phase by phase,
carrying the state forward with no future value (myopic).  With one phase
per stage, ``sddp2gtopt --method monolithic`` produced that myopic chain
instead of the single full-horizon LP the docs promise: on the PSR Brazil
GEP case (IEEE DataPort cwrk-6412) phases 1-4 emptied the reservoirs and
phase 5 was infeasible under the hard minimum outflows.
"""

from __future__ import annotations

from pathlib import Path

from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def test_monolithic_has_a_single_phase() -> None:
    case = load_sddp_block_case(CASE)
    assert len(case.stages) > 1
    planning, _ = build_sddp_planning(case, name="tiny", method="monolithic")
    sim = planning["simulation"]
    assert planning["options"]["method"] == "monolithic"
    assert "phase_array" not in sim  # gtopt default: one phase, every stage
    assert "aperture_array" not in sim
    assert len(sim["scene_array"]) == len(case.scenarios)


def test_sddp_keeps_one_phase_per_stage() -> None:
    case = load_sddp_block_case(CASE)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    sim = planning["simulation"]
    assert len(sim["phase_array"]) == len(case.stages)
    assert len(sim["aperture_array"]) == len(case.scenarios)
