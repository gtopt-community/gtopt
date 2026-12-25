# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Emission and phase-0 options on ``--base pcp``."""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_daily.main import main
from gtopt_daily.pcp_overlay import OverlayOptions
from gtopt_daily.tests.pcp_build import (
    DAY,
    build_pcp_base,
    edit_json,
    phase0_values,
    write_inputs,
)


def test_emission_price_on_pcp_base(tmp_path: Path) -> None:
    """[regresión] ``--emission-price`` left the PCP zone without a price."""
    _, pcp = write_inputs(tmp_path)
    rep, case, _ = build_pcp_base(tmp_path, emission_price=35.0)
    (zone,) = case["system"]["emission_zone_array"]
    assert zone["price"] == 35.0
    assert rep["emissions"]["price_usd_per_tco2e"] == 35.0

    edit_json(pcp / "pcp.json", lambda d: d["system"].pop("emission_zone_array"))
    with pytest.raises(ValueError, match="no 'global_ghg' emission zone"):
        build_pcp_base(tmp_path, emission_price=35.0, force=True)


def test_no_emissions_on_pcp_base(tmp_path: Path) -> None:
    """[regresión] ``--no-emissions`` left the zone and the fuel factors."""
    write_inputs(tmp_path)
    rep, case, _ = build_pcp_base(tmp_path, emissions=False)
    assert "emission_zone_array" not in case["system"]
    assert not any("emission_factors" in f for f in case["system"]["fuel_array"])
    assert rep["emissions"] == {"enabled": False}
    with pytest.raises(ValueError, match="exclude each other"):
        build_pcp_base(tmp_path, emissions=False, emission_price=35.0, force=True)


@pytest.mark.parametrize("hydro_units", ["units", "absorb"])
def test_phase0_demand_and_pmax_plp_on_pcp_base(
    tmp_path: Path, hydro_units: str
) -> None:
    """[regresión] ``--phase0-demand plp`` / ``--phase0-pmax plp`` were
    ignored: phase 0 kept the PCP week."""
    write_inputs(tmp_path)
    ov = OverlayOptions(demand="plp", pmax="plp")
    _, case, out = build_pcp_base(tmp_path, overlay=ov, hydro_units=hydro_units)
    # PLP load of bus b1 by hour of day: 60 (0-7 h), 100 (8-17 h), 120 (18-23 h)
    day = [60.0] * 8 + [100.0] * 10 + [120.0] * 6
    got = phase0_values(case, out, "Demand", "lmax", "load_b1")
    assert got == pytest.approx(day * 7)
    # G_TH: PLP 100 MW (PCP 90); hydro plant G_HY: PLP 60 MW (PCP unit 55)
    assert set(phase0_values(case, out, "Generator", "pmax", "G_TH")) == {100.0}
    hydro = "g_hy" if hydro_units == "units" else "G_HY"
    assert set(phase0_values(case, out, "Generator", "pmax", hydro)) == {60.0}


def test_unknown_phase0_mode_on_pcp_base(tmp_path: Path) -> None:
    write_inputs(tmp_path)
    with pytest.raises(ValueError, match="phase-0 demand mode 'x'"):
        build_pcp_base(tmp_path, overlay=OverlayOptions(demand="x"))


def test_cli_emission_options_conflict(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    base_dir, pcp = write_inputs(tmp_path)
    argv = ["build", "--date", DAY.isoformat(), "--plp-case", str(base_dir)]
    argv += ["--pcp-case", str(pcp), "-o", str(tmp_path / "out")]
    assert main([*argv, "--no-emissions", "--emission-price", "35"]) == 2
    assert "exclude each other" in capsys.readouterr().err
