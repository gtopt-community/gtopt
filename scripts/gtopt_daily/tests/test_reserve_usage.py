# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily build --bess-energy-usage``."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path
from typing import Any

import pytest

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.reserve_usage import drop_energy_usage
from gtopt_daily.tests.synth import write_base, write_pcp

DAY = date(2026, 2, 10)


def _reserves() -> dict[str, Any]:
    return {
        "battery_array": [
            {
                "uid": 1,
                "name": "BAT",
                "bus": "b1",
                "emin": 0.0,
                "emax": 100.0,
                "eini": 50.0,
                "pmax_charge": 50.0,
                "pmax_discharge": 50.0,
                "reserve_sustain_hours": 1.0,
                "reserve_energy_usage_up": 0.1,
            }
        ],
        "reserve_zone_array": [
            {"uid": 1, "name": "CSF", "urreq": 5.0, "urcost": 1000.0}
        ],
        "reserve_provision_array": [
            {
                "uid": 1,
                "name": "p_bat",
                "generator": "BAT_gen",
                "reserve_zones": ["CSF"],
                "urmax": 50.0,
                "ur_energy_usage": [[0.3] * 168],
                "dr_energy_usage": 0.3,
            },
            {
                "uid": 2,
                "name": "p_th",
                "generator": "G_TH",
                "reserve_zones": ["CSF"],
                "urmax": 10.0,
            },
        ],
    }


def test_drop_and_keep() -> None:
    system = _reserves()
    rep = drop_energy_usage(system, "pcp")
    assert rep["coefficients"] == 3 and rep["elements"] == ["BAT", "p_bat"]
    assert system == _reserves()
    rep = drop_energy_usage(system)
    assert (rep["mode"], rep["coefficients"]) == ("off", 3)
    assert "energy_usage" not in json.dumps(system)
    assert system["battery_array"][0]["reserve_sustain_hours"] == 1.0
    assert drop_energy_usage(system)["coefficients"] == 0
    with pytest.raises(ValueError, match="bess energy usage"):
        drop_energy_usage(system, "x")


@pytest.mark.parametrize(("mode", "word"), [("off", "dropped"), ("pcp", "KEPT")])
def test_build(tmp_path: Path, mode: str, word: str) -> None:
    write_base(tmp_path / "base")
    path = write_pcp(tmp_path / "pcp", DAY)
    pcp = json.loads(path.read_text(encoding="utf-8"))
    pcp["system"] |= _reserves()
    path.write_text(json.dumps(pcp), encoding="utf-8")
    out = tmp_path / "out"
    rep = build_case(
        tmp_path / "base",
        out,
        DAY,
        tmp_path / "pcp",
        BuildOptions(name="t", base="pcp", bess_energy_usage=mode),
    )
    text = (out / "t.json").read_text(encoding="utf-8")
    assert ("energy_usage" in text) == (mode == "pcp")
    bat = json.loads(text)["system"]["battery_array"][0]
    assert bat["reserve_sustain_hours"] == 1.0
    assert rep["bess_energy_usage"]["coefficients"] == 3
    assert any(f"2 elements {word}" in n for n in rep["notes"])
