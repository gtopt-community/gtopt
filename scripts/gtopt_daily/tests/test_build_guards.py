# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""What ``gtopt-daily build`` refuses before it writes anything."""

from __future__ import annotations

from datetime import date
from pathlib import Path

import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.pcp_week import pcp_case_date
from gtopt_daily.tests.pcp_build import (
    DAY,
    build_pcp_base,
    edit_json,
    write_inputs,
)


def test_pcp_case_date_sources(tmp_path: Path) -> None:
    _, pcp = write_inputs(tmp_path)
    assert pcp_case_date(pcp) == DAY
    side = pcp / "pcp.provenance.json"
    side.write_text('{"source_bundle": "DATOS20260525.zip.xz"}', encoding="utf-8")
    assert pcp_case_date(pcp) == date(2026, 5, 25)
    side.write_text('{"window": {"start": "2025-08-03"}}', encoding="utf-8")
    assert pcp_case_date(pcp) == date(2025, 8, 3)
    # not a date: fall back to the planning
    side.write_text('{"source_bundle": "DATOS20269999.zip"}', encoding="utf-8")
    assert pcp_case_date(pcp) == DAY


@pytest.mark.parametrize("base", ["plp", "pcp"])
def test_pcp_of_another_date_is_an_error(tmp_path: Path, base: str) -> None:
    """[regresión] A PCP week of another date built without a warning; the
    existing output must survive the refusal under ``--force``."""
    base_dir, pcp = write_inputs(tmp_path)
    out = tmp_path / "out"
    out.mkdir()
    (out / "keep.txt").write_text("x", encoding="utf-8")
    opts = BuildOptions(base=base, force=True)
    with pytest.raises(ValueError, match="starts on 2026-02-10, not on"):
        build_case(base_dir, out, date(2026, 2, 11), pcp, opts)
    assert (out / "keep.txt").exists()


def test_pcp_without_date_is_noted(tmp_path: Path) -> None:
    _, pcp = write_inputs(tmp_path)
    edit_json(pcp / "pcp.json", lambda d: d["simulation"].pop("start"))
    rep, _, _ = build_pcp_base(tmp_path)
    assert any("does not state its date" in n for n in rep["notes"])


@pytest.mark.parametrize("target", ["base", "pcp", "."])
def test_force_never_deletes_an_input(tmp_path: Path, target: str) -> None:
    """[regresión] ``--force`` with the output on an input directory (or a
    parent of it) deleted the input before reading it."""
    root = tmp_path / "in"
    root.mkdir()
    base_dir, pcp = write_inputs(root)
    before = sorted(p for p in root.rglob("*") if p.is_file())
    with pytest.raises(ValueError, match="is or contains the input"):
        build_case(base_dir, root / target, DAY, pcp, BuildOptions(force=True))
    assert sorted(p for p in root.rglob("*") if p.is_file()) == before
