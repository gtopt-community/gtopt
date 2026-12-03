# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: ``model_options.seepage_mode``.

``plp_hydro_4b`` with a Colbún-like convex seepage curve on LakeA
(emin 100 hm³): segment 1 crosses zero at 200 hm³, segment 2 at
382.6 hm³.  plp2gtopt leaves ``seepage_mode`` unset by default (gtopt's
``max_of_lines``) and writes ``segment_at_start`` for
``--seepage-mode segment_at_start`` / ``--legacy-profile cen``; the
solved case passes the seepage post-checks.
"""

from __future__ import annotations

import json
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_check_output._checks import check_seepage_floor
from plp2gtopt.plp2gtopt import convert_plp_case

_CASES = Path(__file__).resolve().parents[2] / "cases"
_SEGS = [(0.0, 0.0, 0.0), (300.0, 0.004, -0.8), (500.0, 0.0115, -4.4)]


def _filemb() -> str:
    out = f"# n\n1\n'LakeA'\n5.0\n{len(_SEGS)}\n"
    for i, (vol, slope, const) in enumerate(_SEGS, 1):
        out += f"  {i}  {vol}  {slope}  {const}\n"
    return out + "'TurbineA'\n"


@pytest.fixture(scope="module", name="gtopt")
def _gtopt_fixture() -> str:
    from plp2gtopt.tests.conftest import (  # pylint: disable=import-outside-toplevel
        _find_gtopt_binary,
    )

    binary = _find_gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN or build gtopt)")
    return str(binary)


def _convert(tmp_path: Path, **extra: Any) -> Path:
    src = tmp_path / "plp"
    shutil.copytree(_CASES / "plp_hydro_4b", src)
    (src / "plpfilemb.dat").write_text(_filemb(), encoding="latin-1")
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
    return out / "case.json"


def _solve(gtopt: str, case: Path) -> dict[str, Any]:
    res = subprocess.run(
        [gtopt, case.name],
        cwd=case.parent,
        capture_output=True,
        text=True,
        timeout=300,
        check=False,
    )
    assert res.returncode == 0, f"gtopt failed:\n{res.stdout}\n{res.stderr}"
    planning: dict[str, Any] = json.loads(case.read_text(encoding="utf-8"))
    return planning


def _results(case: Path, planning: dict[str, Any]) -> Path:
    out = planning.get("options", {}).get("output_directory") or "results"
    return case.parent / out


@pytest.mark.parametrize("mode", [None, "segment_at_start"])
def test_seepage_mode_written(tmp_path: Path, mode: str | None) -> None:
    extra = {} if mode is None else {"seepage_mode": mode}
    planning = json.loads(_convert(tmp_path, **extra).read_text(encoding="utf-8"))
    model = planning["options"].get("model_options", {})
    assert model.get("seepage_mode") == mode
    [seep] = planning["system"]["reservoir_seepage_array"]
    assert len(seep["segments"]) == 3


@pytest.mark.parametrize("mode", [None, "segment_at_start"])
def test_seepage_mode_solves(tmp_path: Path, gtopt: str, mode: str | None) -> None:
    extra = {} if mode is None else {"seepage_mode": mode}
    case = _convert(tmp_path, **extra)
    planning = _solve(gtopt, case)
    results = _results(case, planning)
    findings = check_seepage_floor(results, planning)
    assert findings
    assert all(f.check == "seepage_floor" for f in findings)
    if mode is None:
        # max_of_lines: no floor exists, so none can bind.
        assert not any(
            f.severity == "WARNING" and "implied seepage floor" in f.message
            for f in findings
        )


@pytest.mark.parametrize(
    ("argv", "expected"),
    [
        ([], None),
        (["--seepage-mode", "max_of_lines"], "max_of_lines"),
        (["--legacy-profile=cen"], "segment_at_start"),
        (["--legacy-profile=cen", "--seepage-mode", "max_of_lines"], "max_of_lines"),
    ],
)
def test_cli_seepage_mode(
    argv: list[str], expected: str | None, monkeypatch: pytest.MonkeyPatch
) -> None:
    # pylint: disable=import-outside-toplevel
    import sys

    from plp2gtopt.main import build_options, make_parser

    full = [str(_CASES / "plp_hydro_4b"), *argv]
    monkeypatch.setattr(sys, "argv", ["plp2gtopt", *full])
    opts = build_options(make_parser().parse_args(full))
    assert opts["model_options"].get("seepage_mode") == expected
