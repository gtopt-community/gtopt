# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``seepage_scope``: segment_at_start scoped to non-convex seepage curves.

The curves are the CEN 2026-10 plpfilemb.dat ones (hm³, m³/s):
COLBUN is convex with jumps (stays ``max_of_lines``); ELTORO and
CIPRESES are concave, where ``max_of_lines`` would force 15.09 m³/s
and 12.10 m³/s of seepage at an empty reservoir.
"""

from __future__ import annotations

import json
import logging
import shutil
from pathlib import Path
from typing import Any

import pytest

from plp2gtopt.plp2gtopt import convert_plp_case
from plp2gtopt.seepage_scope import (
    curve,
    envelope,
    nonconvex_reason,
    scope_seepage_mode,
)

_CASES = Path(__file__).resolve().parents[2] / "cases"


def _segs(rows: list[tuple[float, float, float]]) -> list[dict[str, float]]:
    return [{"volume": v, "slope": s, "constant": c} for v, s, c in rows]


COLBUN = _segs(
    [
        (0.0, 0.0, 0.0),
        (660.6, 0.004061368, -1.868229129),
        (750.0, 0.011517246, -7.605085852),
        (979.5, 0.011894884, -7.924137075),
    ]
)
ELTORO = _segs(
    [
        (0.0, 0.043150359, 0.0),
        (400.0, 0.005429197, 15.08846449),
        (2700.0, 0.007149312, 10.44415451),
    ]
)
CIPRESES = _segs(
    [
        (0.0, 0.16131527, 2.189179627),
        (70.0, 0.019689188, 12.10300518),
        (98.0, 0.077987072, 6.389812555),
    ]
)


def test_curve_follows_plp_segment_selection() -> None:
    # plp-ffiltrac.f FFiltracionesi: segment k on [V_k, V_{k+1}).
    assert curve(ELTORO, 0.0) == pytest.approx(0.0)
    assert curve(ELTORO, 200.0) == pytest.approx(8.6300718)
    assert curve(ELTORO, 2700.0) == pytest.approx(29.7473)
    assert curve(COLBUN, 600.0) == pytest.approx(0.0)
    assert curve(COLBUN, 750.0) == pytest.approx(1.0328486, rel=1e-6)
    assert curve([], 10.0) == 0.0


def test_envelope_overstates_concave_curve() -> None:
    assert envelope(ELTORO, 0.0) == pytest.approx(15.08846449)
    assert envelope(ELTORO, 2700.0) == pytest.approx(116.506, rel=1e-5)
    # Convex curve: the envelope is the curve at its minimum volume.
    assert envelope(COLBUN, 381.6) == pytest.approx(0.0)


def test_convex_curve_not_flagged() -> None:
    assert nonconvex_reason(COLBUN, 381.6243) is None
    assert nonconvex_reason(COLBUN, None) is None
    assert nonconvex_reason(COLBUN[:1], 0.0) is None


@pytest.mark.parametrize("segs", [ELTORO, CIPRESES])
def test_concave_curve_flagged(segs: list[dict[str, float]]) -> None:
    reason = nonconvex_reason(segs, 0.0)
    assert reason is not None
    assert "concave" in reason
    assert "m³/s" in reason


def test_forced_flow_at_vmin_flagged_without_slope_drop() -> None:
    # Non-decreasing slopes, but segment 0 is 0 m³/s while the line of
    # segment 1 is already positive at vmin = 100 hm³.
    segs = _segs([(0.0, 0.0, 0.0), (300.0, 0.01, -0.5)])
    reason = nonconvex_reason(segs, 100.0)
    assert reason is not None
    assert "at 100 hm³" in reason
    # Within the tolerance: silent.
    assert nonconvex_reason(segs, 100.0, tol=5.0) is None


def _planning(model_options: dict[str, Any] | None = None) -> dict[str, Any]:
    return {
        "options": {"model_options": dict(model_options or {})},
        "system": {
            "reservoir_array": [
                {"uid": 6, "name": "CIPRESES", "emin": 4.71636},
                {"uid": 28, "name": "COLBUN", "emin": 381.6243},
                {"uid": 37, "name": "ELTORO", "emin": 0.0},
            ],
            "reservoir_seepage_array": [
                {"uid": 6, "name": "s1", "reservoir": "CIPRESES", "segments": CIPRESES},
                {"uid": 28, "name": "s3", "reservoir": 28, "segments": COLBUN},
                {"uid": 37, "name": "s2", "reservoir": "ELTORO", "segments": ELTORO},
            ],
        },
    }


def test_scope_selects_exactly_non_convex(caplog: pytest.LogCaptureFixture) -> None:
    planning = _planning()
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_scope"):
        selected = scope_seepage_mode(planning)
    assert selected == ["CIPRESES", "ELTORO"]
    model = planning["options"]["model_options"]
    assert model["seepage_mode"] == "segment_at_start"
    assert model["seepage_mode_reservoirs"] == ["CIPRESES", "ELTORO"]
    text = caplog.text
    assert "'CIPRESES'" in text and "'ELTORO'" in text
    assert "COLBUN" not in text


@pytest.mark.parametrize("mode", ["max_of_lines", "segment_at_start"])
def test_explicit_mode_wins(mode: str) -> None:
    planning = _planning({"seepage_mode": mode})
    assert not scope_seepage_mode(planning)
    model = planning["options"]["model_options"]
    assert model["seepage_mode"] == mode
    assert "seepage_mode_reservoirs" not in model


def test_convex_only_leaves_options_untouched() -> None:
    planning = _planning()
    planning["system"]["reservoir_seepage_array"] = [
        planning["system"]["reservoir_seepage_array"][1]
    ]
    del planning["options"]
    assert not scope_seepage_mode(planning)
    assert "options" not in planning


def test_schedule_emin_and_missing_refs_skipped() -> None:
    planning = _planning()
    system = planning["system"]
    system["reservoir_array"][2]["emin"] = "emin"  # schedule: only 0 hm³
    system["reservoir_seepage_array"].append(
        {"uid": 99, "name": "orphan", "reservoir": "NOPE", "segments": ELTORO}
    )
    system["reservoir_seepage_array"].append(
        {"uid": 98, "name": "dup", "reservoir": "ELTORO", "segments": ELTORO}
    )
    assert scope_seepage_mode(planning) == ["CIPRESES", "ELTORO"]


# ── end to end through convert_plp_case ────────────────────────────────


def _filemb(rows: list[tuple[float, float, float]]) -> str:
    out = f"# n\n1\n'LakeA'\n5.0\n{len(rows)}\n"
    for i, (vol, slope, const) in enumerate(rows, 1):
        out += f"  {i}  {vol}  {slope}  {const}\n"
    return out + "'TurbineA'\n"


def _convert(
    tmp_path: Path, rows: list[tuple[float, float, float]], **extra: Any
) -> dict[str, Any]:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    (src / "plpfilemb.dat").write_text(_filemb(rows), encoding="latin-1")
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
        "method": "monolithic",
    }
    if "seepage_mode" in extra:
        opts["model_options"] = {"seepage_mode": extra.pop("seepage_mode")}
    opts.update(extra)
    convert_plp_case(opts)
    result: dict[str, Any] = json.loads((out / "case.json").read_text(encoding="utf-8"))
    return result


_CONCAVE = [(0.0, 0.04, 0.0), (300.0, 0.005, 10.5), (600.0, 0.007, 9.3)]
_CONVEX = [(0.0, 0.0, 0.0), (300.0, 0.004, -0.8), (500.0, 0.0115, -4.4)]


def test_e2e_concave_curve_scoped(tmp_path: Path) -> None:
    """Default (--seepage-auto-scope on): the concave curve is scoped."""
    planning = _convert(tmp_path, _CONCAVE)
    model = planning["options"]["model_options"]
    assert model["seepage_mode"] == "segment_at_start"
    assert model["seepage_mode_reservoirs"] == ["LakeA"]


def test_e2e_convex_curve_stays_max_of_lines(tmp_path: Path) -> None:
    planning = _convert(tmp_path, _CONVEX)
    model = planning["options"].get("model_options", {})
    assert "seepage_mode" not in model
    assert "seepage_mode_reservoirs" not in model


def test_e2e_explicit_mode_wins(tmp_path: Path) -> None:
    planning = _convert(tmp_path, _CONCAVE, seepage_mode="max_of_lines")
    model = planning["options"]["model_options"]
    assert model["seepage_mode"] == "max_of_lines"
    assert "seepage_mode_reservoirs" not in model


# ── --seepage-auto-scope {on,off} ──────────────────────────────────────


def test_disabled_only_warns(caplog: pytest.LogCaptureFixture) -> None:
    planning = _planning()
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_scope"):
        flagged = scope_seepage_mode(planning, enabled=False)
    assert flagged == ["CIPRESES", "ELTORO"]
    assert not planning["options"]["model_options"]
    assert caplog.text.count("--seepage-auto-scope on") == 2
    assert "COLBUN" not in caplog.text


def test_e2e_auto_scope_off_keeps_max_of_lines(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    with caplog.at_level(logging.WARNING, logger="plp2gtopt.seepage_scope"):
        planning = _convert(tmp_path, _CONCAVE, seepage_auto_scope="off")
    model = planning["options"].get("model_options", {})
    assert "seepage_mode" not in model
    assert "seepage_mode_reservoirs" not in model
    assert "'LakeA'" in caplog.text
    assert "--seepage-auto-scope on" in caplog.text


def test_e2e_auto_scope_on_explicit(tmp_path: Path) -> None:
    planning = _convert(tmp_path, _CONCAVE, seepage_auto_scope="on")
    model = planning["options"]["model_options"]
    assert model["seepage_mode"] == "segment_at_start"
    assert model["seepage_mode_reservoirs"] == ["LakeA"]


@pytest.mark.parametrize(
    ("argv", "expected"),
    [
        ([], "on"),
        (["--seepage-auto-scope", "off"], "off"),
        (["--seepage-auto-scope", "on"], "on"),
    ],
)
def test_cli_seepage_auto_scope(
    argv: list[str], expected: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    # pylint: disable=import-outside-toplevel
    import sys

    from plp2gtopt.main import build_options, make_parser

    full = [str(_CASES / "plp_hydro_4b"), *argv]
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *full])
    opts = build_options(make_parser().parse_args(full))
    assert opts["seepage_auto_scope"] == expected


def test_cli_seepage_auto_scope_from_config() -> None:
    # pylint: disable=import-outside-toplevel
    import argparse

    from plp2gtopt._parsers import add_reservoir_battery_arguments

    parser = argparse.ArgumentParser()
    add_reservoir_battery_arguments(parser, {"seepage_auto_scope": "off"})
    assert parser.parse_args([]).seepage_auto_scope == "off"
    assert parser.parse_args(["--seepage-auto-scope", "on"]).seepage_auto_scope == "on"


def test_scope_convex_hull_mode() -> None:
    """--seepage-auto-scope convex_hull scopes gtopt's convex_hull form."""
    planning = _planning()
    selected = scope_seepage_mode(planning, mode="convex_hull")
    assert selected == ["CIPRESES", "ELTORO"]
    model = planning["options"]["model_options"]
    assert model["seepage_mode"] == "convex_hull"
    assert model["seepage_mode_reservoirs"] == ["CIPRESES", "ELTORO"]


def test_scope_disabled_ignores_mode() -> None:
    planning = _planning()
    assert scope_seepage_mode(planning, enabled=False, mode="convex_hull") == [
        "CIPRESES",
        "ELTORO",
    ]
    assert "seepage_mode" not in planning["options"]["model_options"]
