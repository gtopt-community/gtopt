# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`plp2gtopt.seepage_fix`.

Two Colbún fixtures: the 2019 curve (older CEN bases), whose last
segment starts at 660 hm³ but crosses zero at 660.7 hm³ (negative at its
own v0: the v0 is corrected), and the 2026-10 curve, whose segments
cross zero below their v0 (460 / 660.3 / 666.2 hm³; nothing to correct
by moving v0, the per-stage drawdown floors stay).
"""

from __future__ import annotations

import json
import logging
import shutil
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt import seepage_fix as sf
from plp2gtopt.plp2gtopt import convert_plp_case
from plp2gtopt.seepage_audit import Segment, check_band, check_structure

_CASES = Path(__file__).resolve().parents[2] / "cases"

COLBUN_EMIN = 381.6243
COLBUN_EMAX = 1553.2459
COLBUN_2026 = [
    {"volume": 0.0, "slope": 0.0, "constant": 0.0},
    {"volume": 660.6, "slope": 0.004061368, "constant": -1.868229129},
    {"volume": 750.0, "slope": 0.011517246, "constant": -7.605085852},
    {"volume": 979.5, "slope": 0.011894884, "constant": -7.924137075},
]
COLBUN_2019 = [
    {"volume": 0.0, "slope": 0.0, "constant": 0.0},
    {"volume": 381.6, "slope": 0.0, "constant": 0.0},
    {"volume": 660.0, "slope": 0.0118, "constant": -7.7963},
]
COLBUN_2019_ZERO = 7.7963 / 0.0118  # 660.7034 hm³
# Zero at emin, concave: no correction (ELTORO-like clean curve).
CLEAN = [
    {"volume": 0.0, "slope": 0.01, "constant": -1.0},
    {"volume": 500.0, "slope": 0.005, "constant": 1.5},
]


def _q(segments: list[dict[str, Any]], v: float) -> float:
    k = max(i for i, s in enumerate(segments) if s["volume"] <= v)
    return float(segments[k]["constant"] + segments[k]["slope"] * v)


def _findings(
    segments: list[dict[str, Any]], issue: str, emin: float = COLBUN_EMIN
) -> list[float]:
    segs = [Segment(s["volume"], s["slope"], s["constant"]) for s in segments]
    found = check_band("R", segs, emin=emin, emax=COLBUN_EMAX)
    found += check_structure("R", segs)
    return [f.value for f in found if f.issue == issue]


# ── pure math ────────────────────────────────────────────────────────────


def test_implied_floor() -> None:
    assert sf.implied_floor(0.004061368, -1.868229129) == pytest.approx(460.0, 1e-4)
    assert sf.implied_floor(0.0, 1.0) < -1e300
    assert sf.implied_floor(0.0, -1.0) > 1e300
    assert sf.implied_floor(-0.1, 5.0) < -1e300
    assert sf.implied_floor(1.0, 0.0, qmin=2.0) == pytest.approx(2.0)


def test_selectable() -> None:
    # pylint: disable=protected-access
    assert sf._selectable(COLBUN_2026, COLBUN_EMIN, COLBUN_EMAX) == [0, 1, 2, 3]
    assert sf._selectable(COLBUN_2026, 0.0, 700.0) == [0, 1]
    assert sf._selectable(COLBUN_2026, 800.0, 900.0) == [2]


def test_bad_segments() -> None:
    assert sf.bad_segments(COLBUN_2019, COLBUN_EMIN, COLBUN_EMAX) == [2]
    assert not sf.bad_segments(COLBUN_2026, COLBUN_EMIN, COLBUN_EMAX)
    assert not sf.bad_segments(CLEAN, 100.0, 1000.0)
    # The first segment and non-positive slopes are never "bad".
    first = [{"volume": 0.0, "slope": 0.02, "constant": -4.0}]
    assert not sf.bad_segments(first, 0.0, 1000.0)
    down = [first[0], {"volume": 300.0, "slope": -0.01, "constant": -1.0}]
    assert not sf.bad_segments(down, 0.0, 1000.0)
    # v0 below emin: the effective start is emin.
    low = [first[0], {"volume": 50.0, "slope": 0.01, "constant": -1.5}]
    assert sf.bad_segments(low, 100.0, 1000.0) == [1]
    assert not sf.bad_segments(low, 160.0, 1000.0)


def test_colbun_2019_only_v0_moves() -> None:
    new = sf.adjust_seepage_segments("COLBUN", COLBUN_2019, COLBUN_EMIN, COLBUN_EMAX)
    assert new is not COLBUN_2019
    assert COLBUN_2019[2]["volume"] == 660.0  # input not mutated
    assert new[2]["volume"] == pytest.approx(COLBUN_2019_ZERO)
    for k in range(3):  # slopes and constants untouched, other v0 too
        assert new[k]["slope"] == COLBUN_2019[k]["slope"]
        assert new[k]["constant"] == COLBUN_2019[k]["constant"]
    assert new[:2] == COLBUN_2019[:2]
    # No longer negative at its own start; continuous at the new v0.
    assert _q(new, new[2]["volume"]) == pytest.approx(0.0, abs=1e-9)
    assert not _findings(new, "discontinuous")
    assert _findings(COLBUN_2019, "discontinuous")
    # PLP values unchanged wherever the segment was valid (q >= 0).
    for v in (700.0, 1059.0, 1500.0):
        assert _q(new, v) == pytest.approx(_q(COLBUN_2019, v))
    # The per-stage drawdown floor of the frozen line stays.
    assert _findings(new, "hidden_vmin") == pytest.approx([COLBUN_2019_ZERO])


def test_colbun_2026_unchanged() -> None:
    new = sf.adjust_seepage_segments("COLBUN", COLBUN_2026, COLBUN_EMIN, COLBUN_EMAX)
    assert new is COLBUN_2026
    assert _findings(new, "hidden_vmin") == pytest.approx(
        [460.0, 660.322, 666.180], abs=1e-2
    )


def test_zero_crossing_beyond_next_breakpoint_is_kept() -> None:
    segs = [
        {"volume": 0.0, "slope": 0.0, "constant": 0.0},
        {"volume": 100.0, "slope": 0.01, "constant": -5.0},  # zero at 500
        {"volume": 300.0, "slope": 0.02, "constant": -2.0},
    ]
    assert sf.bad_segments(segs, 0.0, 1000.0) == [1]
    new = sf.adjust_seepage_segments("R", segs, 0.0, 1000.0)
    assert new == segs


def test_clean_raw_and_empty_unchanged() -> None:
    assert sf.adjust_seepage_segments("R", CLEAN, 100.0, 1000.0) is CLEAN
    assert (
        sf.adjust_seepage_segments(
            "COLBUN", COLBUN_2019, COLBUN_EMIN, COLBUN_EMAX, mode="raw"
        )
        is COLBUN_2019
    )
    assert not sf.adjust_seepage_segments("R", [], 0.0, 1.0)


def test_bad_mode() -> None:
    with pytest.raises(ValueError, match="seepage_fix"):
        sf.adjust_seepage_segments("R", CLEAN, 0.0, 1.0, mode="bogus")


# ── WARNING per corrected segment ────────────────────────────────────────


def _warnings(caplog: pytest.LogCaptureFixture) -> list[str]:
    return [r.getMessage() for r in caplog.records if r.levelno >= logging.WARNING]


def test_warning_for_colbun(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_fix"):
        sf.adjust_seepage_segments("COLBUN", COLBUN_2019, COLBUN_EMIN, COLBUN_EMAX)
    msgs = _warnings(caplog)
    assert len(msgs) == 1
    assert "Reservoir 'COLBUN' seepage segment 2" in msgs[0]
    assert "v0 corrected 660 → 660.703 hm³" in msgs[0]
    assert "implied floor 660.703 hm³ was 0.70339 hm³ above" in msgs[0]


def test_warning_when_not_correctable(caplog: pytest.LogCaptureFixture) -> None:
    segs = [
        {"volume": 0.0, "slope": 0.0, "constant": 0.0},
        {"volume": 100.0, "slope": 0.01, "constant": -5.0},
        {"volume": 300.0, "slope": 0.02, "constant": -2.0},
    ]
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_fix"):
        sf.adjust_seepage_segments("R", segs, 0.0, 1000.0)
    msgs = _warnings(caplog)
    assert len(msgs) == 1 and "v0 not corrected" in msgs[0]


def test_no_warning_for_clean_line(caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_fix"):
        sf.adjust_seepage_segments("R", CLEAN, 100.0, 1000.0)
        sf.adjust_seepage_segments("COLBUN", COLBUN_2026, COLBUN_EMIN, COLBUN_EMAX)
        sf.adjust_seepage_segments(
            "COLBUN", COLBUN_2019, COLBUN_EMIN, COLBUN_EMAX, mode="raw"
        )
    assert not _warnings(caplog)


# ── end to end: plp2gtopt conversion of plp_hydro_4b ─────────────────────

# LakeA: emin 100, emax 1200 hm³.  Segment 2 starts at 300 hm³ but its
# line is zero only at 340 hm³ (negative at its own v0).
_LAKE_SEGS = [(0.0, 0.0, 0.0), (200.0, 0.004, -0.8), (300.0, 0.0115, -3.91)]
_LAKE_ZERO = 3.91 / 0.0115  # 340 hm³


def _filemb(segs: list[tuple[float, float, float]]) -> str:
    out = f"# n\n1\n'LakeA'\n5.0\n{len(segs)}\n"
    for i, (vol, slope, const) in enumerate(segs, 1):
        out += f"  {i}  {vol}  {slope}  {const}\n"
    return out + "'TurbineA'\n"


def _convert(tmp_path: Path, **extra: Any) -> Path:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    (src / "plpfilemb.dat").write_text(_filemb(_LAKE_SEGS), encoding="latin-1")
    out = tmp_path / "out"
    out.mkdir()
    opts: dict[str, Any] = {
        "input_dir": src,
        "output_dir": out,
        "output_file": out / "case.json",
        "hydrologies": "1",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
    }
    opts.update(extra)
    convert_plp_case(opts)
    return out / "case.json"


def _seepage(case: Path) -> list[dict[str, Any]]:
    system = json.loads(case.read_text(encoding="utf-8"))["system"]
    seeps = system.get("reservoir_seepage_array", [])
    assert len(seeps) == 1
    segs: list[dict[str, Any]] = seeps[0]["segments"]
    return segs


def test_e2e_adjust_moves_v0(tmp_path: Path, caplog: pytest.LogCaptureFixture) -> None:
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_fix"):
        case = _convert(tmp_path)
    msgs = _warnings(caplog)
    assert any(
        "Reservoir 'LakeA' seepage segment 2: v0 corrected 300 → 340" in m for m in msgs
    )
    segs = _seepage(case)
    assert segs[2]["volume"] == pytest.approx(_LAKE_ZERO)
    assert segs[2]["slope"] == pytest.approx(0.0115)
    assert segs[2]["constant"] == pytest.approx(-3.91)
    assert segs[1]["volume"] == pytest.approx(200.0)
    assert _q(segs, _LAKE_ZERO) == pytest.approx(0.0, abs=1e-9)
    # No segment is negative at its own start any more.
    for seg in segs[1:]:
        assert seg["constant"] + seg["slope"] * seg["volume"] >= -1e-9


def test_e2e_raw_keeps_plp_segments(tmp_path: Path) -> None:
    case = _convert(tmp_path, seepage_fix="raw")
    segs = _seepage(case)
    assert [s["volume"] for s in segs] == pytest.approx([0.0, 200.0, 300.0])
    assert segs[2]["constant"] + segs[2]["slope"] * 300.0 < 0.0


def test_legacy_profile_cen_selects_raw() -> None:
    # pylint: disable=import-outside-toplevel
    from plp2gtopt._parsers import PLP_LEGACY_PROFILES

    toggles = {t.dest: t.value for t in PLP_LEGACY_PROFILES["cen"]}
    assert toggles["seepage_fix"] == "raw"


# ── --seepage-anchor: first segment anchored at the LP's volume floor ────

# CIPRESES-like first segment: zero at 50 hm3, below LakeA's emin 100
# (the LP floor under plp2gtopt's strict_storage_emin = true; 0 under the
# lax mode); q(300) = 2.5.
_CIP_SEGS = [(0.0, 0.01, -0.5), (300.0, 0.02, -3.5)]
_CIP_Q300 = 0.01 * 300.0 - 0.5


def test_anchor_volume_modes() -> None:
    assert sf.seepage_anchor_volume(5.0, mode="floor", strict_storage_emin=False) == 0
    assert sf.seepage_anchor_volume(5.0, mode="floor", strict_storage_emin=True) == 5
    assert sf.seepage_anchor_volume(5.0, mode="emin", strict_storage_emin=False) == 5
    with pytest.raises(ValueError, match="seepage_anchor"):
        sf.seepage_anchor_volume(5.0, mode="zero", strict_storage_emin=False)


def _convert_cip(tmp_path: Path, **extra: Any) -> list[dict[str, Any]]:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    (src / "plpfilemb.dat").write_text(_filemb(_CIP_SEGS), encoding="latin-1")
    out = tmp_path / "out"
    out.mkdir()
    opts: dict[str, Any] = {
        "input_dir": src,
        "output_dir": out,
        "output_file": out / "case.json",
        "hydrologies": "1",
        "last_stage": -1,
        "last_time": -1,
        "compression": "snappy",
        "probability_factors": None,
        "discount_rate": 0.0,
        "management_factor": 0.0,
    }
    opts.update(extra)
    convert_plp_case(opts)
    return _seepage(out / "case.json")


def test_e2e_anchor_floor_default(tmp_path: Path) -> None:
    segs = _convert_cip(tmp_path)
    # plp2gtopt writes strict_storage_emin = true: the
    # LP floor is emin = 100, so q(100) = 0 and q(300) is kept; the
    # volume never goes below emin, where the line would be negative.
    assert segs[0]["slope"] == pytest.approx(_CIP_Q300 / 200.0)
    assert segs[0]["constant"] == pytest.approx(-100.0 * _CIP_Q300 / 200.0)
    assert _q(segs, 100.0) == pytest.approx(0.0, abs=1e-12)
    assert _q(segs, 300.0) == pytest.approx(0.02 * 300.0 - 3.5)


def test_e2e_anchor_floor_lax_mode(tmp_path: Path) -> None:
    segs = _convert_cip(tmp_path, model_options={"strict_storage_emin": False})
    # Lax mode: the LP floor is 0, so q(0) = 0, q(300) kept.
    assert segs[0]["constant"] == 0.0
    assert str(segs[0]["constant"]) == "0.0"  # not -0.0
    assert segs[0]["slope"] == pytest.approx(_CIP_Q300 / 300.0)
    assert _q(segs, 300.0) == pytest.approx(0.02 * 300.0 - 3.5)


def test_e2e_anchor_emin(tmp_path: Path) -> None:
    segs = _convert_cip(tmp_path, seepage_anchor="emin")
    # q(emin = 100) = 0, q(300) kept: negative below emin (hidden floor
    # when efin can go below emin).
    assert segs[0]["slope"] == pytest.approx(_CIP_Q300 / 200.0)
    assert segs[0]["constant"] == pytest.approx(-100.0 * _CIP_Q300 / 200.0)


def test_legacy_profile_cen_selects_emin_anchor() -> None:
    # pylint: disable=import-outside-toplevel
    from plp2gtopt._parsers import PLP_LEGACY_PROFILES

    toggles = {t.dest: t.value for t in PLP_LEGACY_PROFILES["cen"]}
    assert toggles["seepage_anchor"] == "emin"
