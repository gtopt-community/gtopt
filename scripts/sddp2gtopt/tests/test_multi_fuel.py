"""Multi-fuel thermal plants (``NAdF`` siblings, User Manual §7.1.3, §7.2).

PSR represents a bi/tri-fuel plant as two/three plants on the same units:
the siblings share the principal's GerMin, ICP/IH, must-run and
maintenance schedule, and in every block the fuels share the units,
``Σ_k g_k / pmax_k <= 1``.  The converter used to emit each fuel as an
independent plant (TEBSAB + TEBSABFO2: 2 × 791 MW).
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import _multi_fuel_siblings, load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"
EXTRA = " ...G2.. .CEsp.2 ...G3.. .CEsp.3 NAdF ...1 ...2 ...3"


def _sibling_case(tmp_path: Path, schedule: bool = False) -> Path:
    """TERMO_A (9001, Teif 10 %, Ih 20 %) + its fuel-oil sibling 9004."""
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    path = dst / "ctermitt.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    width = max(len(ln) for ln in lines)
    out = [lines[0], lines[1].ljust(width) + EXTRA]
    blank = " " * len(EXTRA)
    for ln in lines[2:]:
        if ln.startswith("9001"):
            ln = ln.replace("      0.      0.", "     10.     20.", 1)
            out.append(ln.ljust(width) + " " * 32 + f"{1:5d}{9004:5d}" + " " * 10)
        else:
            out.append(ln.ljust(width) + blank)
    sib = lines[2].replace("9001 TERMO_A   ", "9004 TERMO_AFO ", 1)
    sib = sib.replace("    100.     20.    100.", "     60.     20.     60.", 1)
    out.append(sib.ljust(width) + blank)
    path.write_text("\n".join(out) + "\n", encoding="latin-1")
    dbus = dst / "dbus.dat"
    dbus.write_text(
        dbus.read_text(encoding="latin-1")
        + "    1  0 NORTE220         3  2 9004 TERMO_AFO       1\n",
        encoding="latin-1",
    )
    if schedule:
        hdr = "A~NO" + "".join(f" {str(p).rjust(7, '.')}" for p in range(1, 13))
        row = "2030" + " " * 16 + f"{50.0:8.1f}" + " " * 72
        (dst / "pmtrmett.dat").write_text(
            "\n".join(
                [
                    "Tipo Info. :    2  (1=Reduc;2=Absoluto)",
                    "Unidades   :    3  (1=No.Unid;2=%;3=MW)",
                    "**** Planta: 9001 TERMO_A",
                    hdr,
                    row,
                ]
            )
            + "\n",
            encoding="latin-1",
        )
    return dst


def test_sibling_map() -> None:
    recs = [
        {"Num": "1", "NAdF": "2", "1": "2", "2": "3"},
        {"Num": "2", "NAdF": "0"},
        {"Num": "3", "NAdF": ""},
        {"Num": "4", "NAdF": "1", "1": "4"},  # self-reference ignored
    ]
    assert _multi_fuel_siblings(recs) == {2: 1, 3: 1}


def test_sibling_inherits_rates(tmp_path: Path) -> None:
    case = load_sddp_block_case(_sibling_case(tmp_path))
    th = {t.code: t for t in case.thermals}
    assert th[9004].principal == 9001
    assert th[9001].principal is None
    # Sibling record has Teif = Ih = 0, the principal's Ih 20 % applies.
    assert th[9004].pmax == [pytest.approx([48.0] * 2)] * 2
    assert th[9001].pmax == [pytest.approx([80.0] * 2)] * 2
    assert any("multi-fuel" in n and "TERMO_A+TERMO_AFO" in n for n in case.skipped)


def test_sibling_inherits_schedule(tmp_path: Path) -> None:
    case = load_sddp_block_case(_sibling_case(tmp_path, schedule=True))
    th = {t.code: t for t in case.thermals}
    # March: principal 50 of 100 MW in service × (1 − ICP 10 %).
    assert th[9001].pmax[0] == pytest.approx([45.0] * 2)
    assert th[9004].pmax[0] == pytest.approx([27.0] * 2)  # 60 × 0.5 × 0.9
    # April: outside the schedule → (1 − IH).
    assert th[9004].pmax[1] == pytest.approx([48.0] * 2)


def test_joint_constraint(tmp_path: Path) -> None:
    case = load_sddp_block_case(_sibling_case(tmp_path, schedule=True))
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    ucs = [
        uc
        for uc in planning["system"]["user_constraint_array"]
        if uc["name"].startswith("fuel_")
    ]
    assert [uc["name"] for uc in ucs] == ["fuel_TERMO_A_1", "fuel_TERMO_A_2"]
    assert ucs[0]["expression"] == (
        "generator('TERMO_A').generation + 1.666666667 * "
        "generator('TERMO_AFO').generation <= 45, for(stage in 1..1)"
    )
    assert ucs[1]["expression"] == (
        "generator('TERMO_A').generation + 1.666666667 * "
        "generator('TERMO_AFO').generation <= 80, for(stage in 2..2)"
    )


def test_no_siblings_no_constraint() -> None:
    planning, _ = build_sddp_planning(
        load_sddp_block_case(CASE), name="tiny", method="sddp"
    )
    names = [uc["name"] for uc in planning["system"].get("user_constraint_array", [])]
    assert not any(n.startswith("fuel_") for n in names)
