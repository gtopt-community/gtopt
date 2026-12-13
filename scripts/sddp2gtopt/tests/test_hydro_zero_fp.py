"""A hydro plant with production factor 0 gets no generator.

PSR's hydro output is ``min(Pot, fp × turbined flow)``: with ``FPMed`` 0
(UPME SolCal3) the plant generates nothing.  The converter emitted a
``Generator`` with ``pmax = Pot`` and no turbine behind it — free
capacity at zero cost.  The water path (``q_`` waterway) stays.
"""

from __future__ import annotations

import shutil
from pathlib import Path

from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _zero_fp(tmp_path: Path) -> Path:
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    path = dst / "chidrott.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    for i, ln in enumerate(lines):
        if ln.startswith("9102"):  # Pasada: Pot 30, FPMed 0.8
            assert "     0.8" in ln
            lines[i] = ln.replace("     0.8", "      0.", 1)
    path.write_text("\n".join(lines) + "\n", encoding="latin-1")
    return dst


def test_zero_production_factor_no_generator(tmp_path: Path) -> None:
    case = load_sddp_block_case(_zero_fp(tmp_path))
    pasada = next(h for h in case.hydros if h.code == 9102)
    assert max(pasada.pot) > 0
    assert max(pasada.fp) == 0
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    system = planning["system"]
    gens = {g["name"] for g in system["generator_array"]}
    assert "Pasada" not in gens
    assert "Embalse" in gens
    assert not any(t["name"] == "tb_Pasada" for t in system["turbine_array"])
    assert any(
        "production factor 0" in note and "Pasada" in note for note in case.skipped
    )


def test_positive_production_factor_keeps_generator() -> None:
    case = load_sddp_block_case(CASE)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    gens = {g["name"] for g in planning["system"]["generator_array"]}
    assert {"Embalse", "Pasada"} <= gens
