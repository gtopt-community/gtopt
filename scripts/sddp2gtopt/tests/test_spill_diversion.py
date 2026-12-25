"""Spill-to-sink keeps the PSR spill of a diversion reservoir.

With ``--spill-destination sink`` (default) a reservoir's spill leaves the
system.  When the reservoir's turbined water (``TAA``) goes to another river
and the ``VAA`` plant is fed only by that spill (PSR Brazil: JORDAO turbines
into SEGREDO and spills into the fictitious "Jordao Fic01", which carries a
hard minimum outflow of 10 m3/s), dropping the spill cut that plant off and
made the first stage infeasible.  Such a diversion keeps its spill on the
PSR river; a reservoir whose VAA is also below its turbine still spills to
the sink.
"""

from __future__ import annotations

import shutil
from pathlib import Path

from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _with_taa(tmp_path: Path, taa: str) -> Path:
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    path = dst / "chidrott.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    for i, ln in enumerate(lines):
        if ln.startswith("9101"):  # Embalse: VAA 9102, TAA 9102, 100 hm3
            lines[i] = ln[:28] + f"{taa:>4}" + ln[32:]
    path.write_text("\n".join(lines) + "\n", encoding="latin-1")
    return dst


def _spills(case_dir: Path) -> dict[str, dict]:
    case = load_sddp_block_case(case_dir)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    return {w["name"]: w for w in planning["system"]["waterway_array"]}


def test_diversion_reservoir_keeps_its_spill(tmp_path: Path) -> None:
    ww = _spills(_with_taa(tmp_path, ""))  # turbined water leaves the basin
    assert ww["s_Embalse"]["junction_b"] == "j_Pasada"


def test_reservoir_spill_below_its_turbine_goes_to_sink(tmp_path: Path) -> None:
    ww = _spills(_with_taa(tmp_path, "9102"))
    assert "s_Embalse" not in ww
    assert "junction_b" not in ww["vt_Embalse"]  # spillway to the sink
