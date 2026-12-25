# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--phase0-days``: the first hours of the PCP week."""

from __future__ import annotations

from pathlib import Path
from typing import Any

import numpy as np
import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.calendar import LayoutOptions
from gtopt_daily.pcp_week import clip_block_domain, clip_pampl
from gtopt_daily.tests.pcp_build import (
    DAY,
    build_pcp_base,
    edit_json,
    phase0_values,
    write_inputs,
)
from gtopt_daily.tests.synth import write_pcp


def test_clip_block_domain() -> None:
    # fully inside: untouched
    row = "x <= 5, for(block in {1, 2})"
    assert clip_block_domain(row, 168, 72) == row
    assert clip_block_domain("x <= 5", 168, 72) == "x <= 5"
    # 2 of the 4 hours of an energy budget: half the cap
    assert (
        clip_block_domain("x <= 100, for(block in {71..74})", 168, 72)
        == "x <= 50, for(block in {71, 72})"
    )
    # no hour left, and a floor that cannot be prorated
    assert clip_block_domain("x <= 100, for(block in {80, 81})", 168, 72) is None
    assert clip_block_domain("x >= 100, for(block in {72, 73})", 168, 72) is None
    # an end-of-week value moves to the new last hour
    assert (
        clip_block_domain("a >= 3, for(block in {168})", 168, 72)
        == "a >= 3, for(block in {72})"
    )


def test_clip_pampl() -> None:
    text = (
        "constraint h rhs [1, 2, 3, 4]:\n  x <= rhs;\n"
        "constraint gone:\n  y >= 1, for(block in {3, 4});\n"
        "inactive constraint off:\n  y >= 1, for(block in {3});\n"
    )
    out, disabled = clip_pampl(text, 4, 2)
    assert "constraint h rhs [1, 2]:" in out
    assert "inactive constraint gone:" in out
    assert disabled == ["gone"]


def test_phase0_days_takes_the_first_hours(tmp_path: Path) -> None:
    """[regresión] ``--phase0-days 3`` deleted every 168 h schedule: the
    demand lost ``lmax`` and G_TH its ``pmax``."""
    _, pcp = write_inputs(tmp_path)

    def _change(data: dict[str, Any]) -> None:
        system = data["system"]
        system["fuel_array"][0]["max_offtake"] = 700.0
        system["generator_array"][0]["pmax"] = [[float(h) for h in range(168)]]
        system["user_constraint_array"] = [
            {
                "uid": 1,
                "name": "late",
                "expression": 'generator("G_TH").generation >= 1, '
                "for(block in {100, 101})",
            }
        ]
        system["user_constraint_files"] = ["uc.pampl", "missing.pampl"]

    edit_json(pcp / "pcp.json", _change)
    rhs = ", ".join(str(h) for h in range(168))
    (pcp / "uc.pampl").write_text(
        f'constraint hourly rhs [{rhs}]:\n  generator("G_TH").generation <= rhs;\n',
        encoding="utf-8",
    )
    (pcp / "x.provenance.json").write_text("{}", encoding="utf-8")
    rep, case, out = build_pcp_base(tmp_path, layout=LayoutOptions(phase0_days=3))

    # hour h of the synthetic load: 90 + 30 sin(2 pi (h % 24 - 6) / 24)
    h = np.arange(72)
    load = 90.0 + 30.0 * np.sin((h % 24 - 6) / 24 * 2 * np.pi)
    got = phase0_values(case, out, "Demand", "lmax", "load_b1")
    assert got == pytest.approx(load.tolist(), abs=1e-3)
    got = phase0_values(case, out, "Generator", "pmax", "G_TH")
    assert got == pytest.approx([float(x) for x in range(72)])
    clipped = rep["pcp_week_clipped"]
    assert clipped["pcp_hours"] == 168 and clipped["hours_used"] == 72
    assert clipped["constraints_beyond_phase0"] == ["late"]
    ucs = {u["name"] for u in case["system"]["user_constraint_array"]}
    assert "hourly" in ucs and "late" not in ucs
    # 3 of the 7 days of the weekly fuel budget: 700 x 3 / 7
    coal = next(f for f in case["system"]["fuel_array"] if f["name"] == "coal")
    n = case["simulation"]["phase_array"][0]["count_stage"]
    assert sum(coal["max_offtake"][:n]) == pytest.approx(300.0)
    assert not (out / ".pcp_week").exists()


def test_pcp_shorter_than_phase0_is_an_error(tmp_path: Path) -> None:
    base, _ = write_inputs(tmp_path)
    write_pcp(tmp_path / "short", DAY, n_hours=48)
    with pytest.raises(ValueError, match="at least 72 one-hour blocks"):
        build_case(
            base,
            tmp_path / "out",
            DAY,
            tmp_path / "short",
            BuildOptions(base="pcp", layout=LayoutOptions(phase0_days=3)),
        )
