# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plpcenpmax three-way check and pmax capping (plp2gtopt.cenpmax_check)."""

import importlib
import json
import logging
import math
import shutil
import sys
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from plp2gtopt.main import build_options, make_parser
from plp2gtopt.plp2gtopt import convert_plp_case
from plp2gtopt.cenpmax_check import (
    binding_messages,
    eval_pf_envelope,
    plp_fpmaxvol,
    stage_pmax,
    summarize_binding,
    three_way_rows,
)

# plp_2y COLBUN head, first two segments (intercept form).
_CURVE = [
    {"volume": 381.6, "slope": 0.265602893, "constant": 239.7617143},
    {"volume": 500.0, "slope": 0.218937651, "constant": 263.0165813},
]


def test_fpmaxvol_range_segments_and_no_cap_below_first_breakpoint():
    """PLP FPmaxvol: range segments, last holds to +inf, None below."""
    assert plp_fpmaxvol(_CURVE, 100.0) is None
    assert plp_fpmaxvol(_CURVE, 400.0) == pytest.approx(239.7617143 + 0.265602893 * 400)
    assert plp_fpmaxvol(_CURVE, 500.0) == pytest.approx(263.0165813 + 0.218937651 * 500)
    assert plp_fpmaxvol(_CURVE, 5000.0) == pytest.approx(
        263.0165813 + 0.218937651 * 5000
    )
    assert plp_fpmaxvol([], 1.0) is None


def test_eval_pf_envelope_min_and_clamp():
    """MIN envelope of point-slope segments, clamped at 0."""
    segs = [
        {"volume": 0.0, "slope": 0.001, "constant": 1.0},
        {"volume": 600.0, "slope": 0.0005, "constant": 1.3},
    ]
    assert eval_pf_envelope(segs, 100.0) == pytest.approx(1.05)
    assert eval_pf_envelope(segs, 1000.0) == pytest.approx(1.5)
    assert eval_pf_envelope([], 3.0) == 0.0
    assert eval_pf_envelope([{"volume": 0.0, "slope": -1.0, "constant": 1.0}], 5) == 0


def test_stage_pmax_mance_and_base():
    """Per-stage max of plpmance block pmax, base pmax on missing blocks."""
    blocks = [
        {"number": 1, "stage": 1},
        {"number": 2, "stage": 1},
        {"number": 3, "stage": 2},
        {"number": 4, "stage": 3},
    ]
    mance = {"block": np.array([1, 2, 3]), "pmax": np.array([80.0, 90.0, 70.0])}
    assert stage_pmax(100.0, mance, blocks) == {1: 90.0, 2: 70.0, 3: 100.0}
    assert stage_pmax(100.0, None, blocks) == {1: 100.0, 2: 100.0, 3: 100.0}
    assert stage_pmax(100.0, mance, []) == {0: 90.0}
    assert stage_pmax(100.0, None, []) == {0: 100.0}
    nan = {"block": np.array([1]), "pmax": np.array([math.nan])}
    assert stage_pmax(100.0, nan, blocks)[1] == 100.0


def test_three_way_rows_binding_and_not():
    """(a) below min(b, c) beyond tolerance is binding; (a) above is not."""
    rows = three_way_rows(
        "COLBUN",
        _CURVE,
        pf_segments=None,
        rendi=1.0,
        flow_ref=474.0,
        stage_cap={1: 474.0, 2: 300.0},
        volumes=[100.0, 400.0, 400.0],
    )
    # 100 hm3 is below the first breakpoint: PLP applies no cap, no row.
    assert {r["volume_hm3"] for r in rows} == {400.0}
    by_stage = {r["stage"]: r for r in rows}
    a = 239.7617143 + 0.265602893 * 400
    assert by_stage[1]["binding"] is True
    assert by_stage[1]["gap_mw"] == pytest.approx(474.0 - a)
    assert by_stage[1]["gap_pct"] == pytest.approx(100 * (474.0 - a) / 474.0)
    assert by_stage[2]["binding"] is False
    assert by_stage[2]["pf_qmax_mw"] == pytest.approx(474.0)


def test_three_way_rows_uses_pf_curve():
    """With a plpcenre curve, (b) = pf(V) * qmax."""
    pf = [{"volume": 0.0, "slope": 0.0, "constant": 0.5}]
    rows = three_way_rows(
        "X",
        _CURVE,
        pf_segments=pf,
        rendi=1.0,
        flow_ref=400.0,
        stage_cap={0: 1000.0},
        volumes=[400.0],
    )
    assert rows[0]["pf_qmax_mw"] == pytest.approx(200.0)
    assert rows[0]["binding"] is False
    # zero minimum: percentage defined as 0
    zero = three_way_rows(
        "Z",
        _CURVE,
        pf_segments=None,
        rendi=1.0,
        flow_ref=0.0,
        stage_cap={0: 0.0},
        volumes=[400.0],
    )
    assert zero[0]["gap_pct"] == 0.0


def test_summary_and_messages():
    """One summary line per (central, stage), worst gap; message per central."""
    rows = three_way_rows(
        "COLBUN",
        _CURVE,
        pf_segments=None,
        rendi=1.0,
        flow_ref=474.0,
        stage_cap={1: 474.0, 2: 474.0, 3: 474.0, 5: 474.0, 6: 100.0},
        volumes=[400.0, 600.0],
    )
    summary = summarize_binding(rows)
    assert [r["stage"] for r in summary] == [1, 2, 3, 5]
    assert all(r["volume_hm3"] == 400.0 for r in summary)
    msgs = binding_messages(summary, "off")
    assert len(msgs) == 1
    assert "COLBUN in 4 stage(s) [1-3,5]" in msgs[0]
    assert "differs from PLP" in msgs[0]
    assert "MW" in msgs[0] and "%" in msgs[0]
    assert "flow cap" in binding_messages(summary, "discharge_limit")[0]
    assert "production factor" in binding_messages(summary, "production_factor")[0]
    assert not binding_messages([], "off")


_CASES = Path(__file__).resolve().parents[2] / "cases"
_MIN = _CASES / "plp_min_1bus"
_cov = importlib.import_module("plp2gtopt.tests.test_cov_case_conversions")


def _cli_opts(monkeypatch: pytest.MonkeyPatch, *flags: str) -> dict[str, Any]:
    argv = [str(_MIN), *flags]
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *argv])
    return build_options(make_parser().parse_args(argv))


def test_cli_default_off_and_check_off(monkeypatch: pytest.MonkeyPatch) -> None:
    """Clean default: plpcenpmax ignored, the diagnostic off."""
    opts = _cli_opts(monkeypatch)
    assert opts["cenpmax_mode"] == "off"
    assert opts["cenpmax_check"] is False


def test_cli_legacy_profile_cen_keeps_pmax_curve_off(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """--legacy-profile cen: fixed pmax, efficiency at the start volume."""
    opts = _cli_opts(monkeypatch, "--legacy-profile", "cen")
    assert opts["cenpmax_mode"] == "off"
    assert "production_factor_mode=stage_start" in opts["legacy_toggles"]
    assert opts["model_options"]["production_factor_mode"] == "stage_start"


def test_cli_explicit_mode_wins_over_legacy(monkeypatch: pytest.MonkeyPatch) -> None:
    """An explicit --cenpmax-mode is kept under the legacy profile."""
    opts = _cli_opts(
        monkeypatch, "--legacy-profile", "cen", "--cenpmax-mode", "production_factor"
    )
    assert opts["cenpmax_mode"] == "production_factor"
    opts = _cli_opts(monkeypatch, "--cenpmax-mode", "off", "--cenpmax-check")
    assert opts["cenpmax_mode"] == "off"
    assert opts["cenpmax_check"] is True


# A plp_hydro_4b curve that binds: TurbineA (PotMax 50 MW in the case) is
# capped at 20 MW by plpcenpmax over the whole volume range.
_BINDING_CENPMAX = "# n\n1\n'TurbineA'\n'LakeA'\n1\n 0.0 0.0 20.0\n"


def _convert(tmp_path: Path, **extra: Any) -> tuple[dict[str, Any], Path]:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    (src / "plpcenpmax.dat").write_text(_BINDING_CENPMAX, encoding="latin-1")
    opts = _cov._opts("plp_hydro_4b", tmp_path, **extra)  # pylint: disable=protected-access
    opts["input_dir"] = src
    convert_plp_case(opts)
    data = json.loads(opts["output_file"].read_text(encoding="utf-8"))
    return data["system"], opts["output_dir"]


def _pmax_rdls(system: dict[str, Any]) -> list[dict[str, Any]]:
    return [
        r
        for r in system.get("reservoir_discharge_limit_array", [])
        if "_pmax_dlim_" in r["name"]
    ]


def _pmax_pfacs(system: dict[str, Any]) -> list[dict[str, Any]]:
    return [
        r
        for r in system.get("reservoir_production_factor_array", [])
        if "_pmax_pfac_" in r["name"]
    ]


def test_convert_default_off_writes_nothing(tmp_path: Path) -> None:
    """Default: no flow cap, no discharge limit, no PF entry, no report."""
    system, out = _convert(tmp_path)
    assert not _pmax_rdls(system)
    assert not _pmax_pfacs(system)
    turbine = next(t for t in system["turbine_array"] if t["name"] == "TurbineA")
    assert "capacity" not in turbine
    assert not (out / "cenpmax_check.csv").exists()


def test_convert_discharge_limit(tmp_path: Path) -> None:
    """discharge_limit: one turbine RDL per curve, flow cap PotMax / Rendi."""
    system, _ = _convert(tmp_path, cenpmax_mode="discharge_limit")
    rdls = _pmax_rdls(system)
    assert len(rdls) == 1
    assert rdls[0]["reservoir"] == "LakeA"


def test_production_factor_mode_reaches_the_case(tmp_path: Path) -> None:
    """model_options.production_factor_mode is written; unset: absent."""
    for mode in ("stage_start", None):
        work = tmp_path / str(mode)
        work.mkdir()
        extra = {"model_options": {"production_factor_mode": mode}} if mode else {}
        _convert(work, **extra)
        cases = [
            json.loads(f.read_text(encoding="utf-8"))
            for f in work.rglob("*.json")
            if "plp" not in f.relative_to(work).parts
        ]
        found = {
            c["options"]["model_options"].get("production_factor_mode")
            for c in cases
            if isinstance(c, dict) and "model_options" in c.get("options", {})
        }
        assert found == {mode}


def test_convert_production_factor(tmp_path: Path) -> None:
    """production_factor: the curve becomes a PF entry."""
    system, _ = _convert(tmp_path, cenpmax_mode="production_factor")
    assert not _pmax_rdls(system)
    assert len(_pmax_pfacs(system)) == 1


def test_convert_check_reports_binding(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """--cenpmax-check: CSV + end-of-conversion warnings, nothing written."""
    with caplog.at_level(logging.WARNING):
        system, out = _convert(tmp_path, cenpmax_check=True)
    assert not _pmax_rdls(system)
    csv_path = out / "cenpmax_check.csv"
    assert csv_path.exists()
    header = csv_path.read_text(encoding="utf-8").splitlines()[0]
    assert "pmax_curve_mw" in header and "gap_pct" in header
    assert "plpcenpmax binds TurbineA" in caplog.text
    assert "binding minimum" in caplog.text
    assert "_cenpmax_binding" not in system
