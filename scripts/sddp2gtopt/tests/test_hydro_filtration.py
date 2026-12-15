"""PSR reservoir filtration (``Filt1..5`` × ``Vol1..5``, ``.faa``).

User Manual §5.1.5 c / §5.1.6: water that "infiltra por debajo de las
paredes del embalse para re aparecer en una localidad aguas abajo" — a
function of the stored volume, delivered to the ``.faa`` plant.  The
converter emits a ``filt_<plant>`` waterway from the reservoir junction to
the receiving plant's junction and a ``ReservoirSeepage`` on it (constant
curve: ``slope 0``; otherwise one segment per pair of points).
"""

from __future__ import annotations

import shutil
from pathlib import Path

import pytest

from sddp2gtopt.sddp_case import load_sddp_block_case
from sddp2gtopt.sddp_case_writer import _seepage_fields, build_sddp_planning

CASE = Path(__file__).parent / "data" / "sddp_block_case"


def _tok(label: str) -> str:
    return " " + label.center(7, ".")


def _with_filtration(
    tmp_path: Path, points: list[tuple[float, float]], faa: int | None
) -> Path:
    """Fixture whose Embalse (9101) has a filtration table and ``.faa``."""
    dst = tmp_path / "case"
    shutil.copytree(CASE, dst)
    path = dst / "chidrott.dat"
    lines = path.read_text(encoding="latin-1").splitlines()
    width = max(len(ln) for ln in lines)
    head = "".join(
        _tok(f"{grp}{i}") + _tok(f"Vol{i}")
        for grp in ("FP", "Area", "Filt")
        for i in range(1, 6)
    )
    out = [lines[0].ljust(width) + head + " .faa"]
    blank = " " * (len(head) + 5)
    for ln in lines[1:]:
        if not ln.startswith("9101"):
            out.append(ln.ljust(width) + blank)
            continue
        zeros = "".join(f"{0.0:8.2f}" * 2 for _ in range(10))
        filt = "".join(f"{f:8.2f}{v:8.2f}" for v, f in points)
        tail = f"{faa:5d}" if faa is not None else " " * 5
        out.append(ln.ljust(width) + zeros + filt + tail)
    path.write_text("\n".join(out) + "\n", encoding="latin-1")
    return dst


def _system(case_dir: Path) -> dict:
    case = load_sddp_block_case(case_dir)
    planning, _ = build_sddp_planning(case, name="tiny", method="sddp")
    return planning["system"]


def test_constant_filtration_to_downstream_plant(tmp_path: Path) -> None:
    pts = [(10.0, 4.95), (35.0, 4.95), (60.0, 4.95), (85.0, 4.95), (110.0, 4.95)]
    case = load_sddp_block_case(_with_filtration(tmp_path, pts, 9102))
    emb = next(h for h in case.hydros if h.code == 9101)
    assert emb.seepage == pts
    assert emb.seepage_to == 9102
    system = _system(_with_filtration(tmp_path / "b", pts, 9102))
    ww = {w["name"]: w for w in system["waterway_array"]}
    assert ww["filt_Embalse"]["junction_a"] == "j_Embalse"
    assert ww["filt_Embalse"]["junction_b"] == "j_Pasada"
    (seep,) = system["reservoir_seepage_array"]
    assert seep["waterway"] == "filt_Embalse"
    assert seep["reservoir"] == "r_Embalse"
    assert seep["slope"] == 0.0
    assert seep["constant"] == pytest.approx(4.95)
    assert "segments" not in seep


def test_filtration_leaves_when_receiver_missing(tmp_path: Path) -> None:
    pts = [(10.0, 2.0), (110.0, 2.0)]
    # 9103 Futura never enters and drains back into 9101 itself → sink.
    system = _system(_with_filtration(tmp_path, pts, 9103))
    ww = {w["name"]: w for w in system["waterway_array"]}
    assert "junction_b" not in ww["filt_Embalse"]
    system = _system(_with_filtration(tmp_path / "b", pts, None))
    ww = {w["name"]: w for w in system["waterway_array"]}
    assert "junction_b" not in ww["filt_Embalse"]


def test_zero_filtration_not_modelled(tmp_path: Path) -> None:
    system = _system(_with_filtration(tmp_path, [(10.0, 0.0), (110.0, 0.0)], 9102))
    assert "reservoir_seepage_array" not in system
    assert not any(w["name"].startswith("filt_") for w in system["waterway_array"])


def test_piecewise_segments() -> None:
    fields = _seepage_fields([(10.0, 1.0), (60.0, 2.0), (110.0, 2.5)])
    segs = fields["segments"]
    assert [s["volume"] for s in segs] == [10.0, 60.0]
    assert segs[0]["slope"] == pytest.approx(0.02)
    assert segs[0]["constant"] == pytest.approx(0.8)  # 1.0 − 0.02 × 10
    assert segs[1]["slope"] == pytest.approx(0.01)
    assert segs[1]["constant"] == pytest.approx(1.4)  # 2.0 − 0.01 × 60
    # Each segment reproduces the curve at its end points.
    for s, (v0, f0), (v1, f1) in zip(
        segs, [(10.0, 1.0), (60.0, 2.0)], [(60.0, 2.0), (110.0, 2.5)], strict=True
    ):
        assert s["constant"] + s["slope"] * v0 == pytest.approx(f0)
        assert s["constant"] + s["slope"] * v1 == pytest.approx(f1)
    assert fields["slope"] == segs[0]["slope"]
