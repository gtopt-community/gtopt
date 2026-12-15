"""Hydro variable O&M cost (``Cos.O&M`` of ``chidro``/``mhidro``) → ``gcost``.

SDDP User Manual §5.1.3 f: "costo de O&M ($/MWh) — el costo variable de
operación y mantenimiento asociado a la producción de energía de la
planta".  The converter used to write ``gcost = 0`` for every hydro.
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pandas as pd
import pytest

from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"
OM = " Cos.O&M"


def _with_om(tmp_path: Path, om: dict[int, float], mod: float | None) -> Path:
    """Fixture with a ``Cos.O&M`` column (and an optional 2030-04 mod)."""
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    path = dst / "chidrott.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    width = max(len(ln) for ln in lines)
    out = [lines[0].ljust(width) + OM]
    for ln in lines[1:]:
        code = int(ln.split()[0])
        v = om.get(code)
        out.append(ln.ljust(width) + (f"{v:8.2f}" if v is not None else " " * 8))
    path.write_text("\n".join(out) + "\n", encoding="latin-1")
    if mod is not None:
        rec = "9101 Embalse".ljust(width) + f"{mod:8.2f}"
        (dst / "mhidrott.dat").write_text(
            "\n".join(["$version=1", "MOD: 01/04/2030", out[0], rec]) + "\n",
            encoding="latin-1",
        )
    return dst


def _gens(planning: dict) -> dict[str, dict]:
    return {g["name"]: g for g in planning["system"]["generator_array"]}


def test_constant_om_cost(tmp_path: Path) -> None:
    case = load_sddp_block_case(_with_om(tmp_path, {9101: 37.35}, None))
    hy = {h.code: h for h in case.hydros}
    assert hy[9101].om_cost == pytest.approx([37.35, 37.35])
    assert hy[9102].om_cost == []  # blank → no cost
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    gens = _gens(planning)
    assert gens["Embalse"]["gcost"] == pytest.approx(37.35)
    assert gens["Pasada"]["gcost"] == 0.0


def test_modified_om_cost_per_stage(tmp_path: Path) -> None:
    case = load_sddp_block_case(_with_om(tmp_path, {9101: 37.35}, 40.0))
    hy = {h.code: h for h in case.hydros}
    assert hy[9101].om_cost == pytest.approx([37.35, 40.0])
    out = tmp_path / "out"
    planning, sink = build_sddp_planning(case, name="tiny", method="sddp")
    sink.write(out)
    gen = _gens(planning)["Embalse"]
    assert gen["gcost"] == "gcost"
    df = pd.read_parquet(out / "Generator" / "gcost.parquet")
    rows = df[df["uid"] == gen["uid"]].set_index("block")["value"].to_dict()
    assert rows == pytest.approx({1: 37.35, 2: 37.35, 3: 40.0, 4: 40.0})
