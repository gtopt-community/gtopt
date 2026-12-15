# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--battery-state`` / ``--battery-state-hours``: which batteries carry
their state of charge between phases (large, multi-day storage, like a
reservoir) and which close within each phase (daily cycle)."""

from __future__ import annotations

import json
import logging
import math
from pathlib import Path

import pandapower as pp
import pytest

from pp2gtopt import convert as cv
from pp2gtopt.main import main
from pp2gtopt.tests.test_monthly import LARGE_MWH, MONTHLY, _net, _year_frame


def _bat(emax: float, pdis: float) -> dict:
    return {"name": "b", "emax": emax, "pmax_charge": 50.0, "pmax_discharge": pdis}


class TestRule:
    def test_duration(self) -> None:
        assert cv.battery_duration_hours(_bat(400.0, 40.0)) == pytest.approx(10.0)
        assert cv.battery_duration_hours(_bat(400.0, 0.0)) == math.inf
        assert cv.battery_duration_hours(_bat(400.0, math.nan)) == math.inf
        assert cv.battery_duration_hours({"emax": 1.0}) == math.inf

    def test_threshold_boundary(self) -> None:
        hours = cv.DEFAULT_BATTERY_STATE_HOURS
        assert hours == 24.0
        # exactly at the threshold carries (>=), just below does not
        assert cv.battery_carries_state(_bat(24.0 * 40.0, 40.0))
        assert not cv.battery_carries_state(_bat(24.0 * 40.0 - 1e-6, 40.0))
        assert cv.battery_carries_state(_bat(24.0 * 40.0 + 1e-6, 40.0))
        # custom threshold; 0 h makes every battery carry
        assert cv.battery_carries_state(_bat(400.0, 40.0), "auto", 10.0)
        assert not cv.battery_carries_state(_bat(400.0, 40.0), "auto", 10.5)
        assert cv.battery_carries_state(_bat(1.0, 40.0), "auto", 0.0)

    def test_modes(self) -> None:
        small, large = _bat(400.0, 40.0), _bat(2000.0, 40.0)
        assert [cv.battery_carries_state(b) for b in (small, large)] == [
            False,
            True,
        ]
        assert cv.battery_carries_state(small, "carry")
        assert cv.battery_carries_state(large, "carry")
        assert not cv.battery_carries_state(small, "daily")
        assert not cv.battery_carries_state(large, "daily")
        assert cv.BATTERY_STATE_MODES == ("auto", "daily", "carry")

    @pytest.mark.parametrize("hours", [-1.0, math.nan, math.inf])
    def test_bad_threshold(self, hours: float) -> None:
        with pytest.raises(ValueError, match="threshold"):
            cv.battery_carries_state(_bat(400.0, 40.0), "auto", hours)

    def test_bad_mode(self) -> None:
        with pytest.raises(ValueError, match="unknown battery state mode"):
            cv.battery_carries_state(_bat(400.0, 40.0), "weekly")

    def test_apply_writes_fields(self) -> None:
        bats = [_bat(400.0, 40.0), _bat(2000.0, 40.0)]
        assert cv.apply_battery_state(bats) == (1, 1)
        assert bats[0]["daily_cycle"] is True
        assert "use_state_variable" not in bats[0]
        assert bats[1]["use_state_variable"] is True
        assert bats[1]["daily_cycle"] is False
        assert cv.apply_battery_state([]) == (0, 0)


@pytest.fixture(name="cases", scope="module")
def fixture_cases(tmp_path_factory) -> tuple[Path, Path]:
    base = tmp_path_factory.mktemp("bstate")
    net = _net(storage=True)  # 10 h battery
    pp.create_storage(
        net,
        5,
        p_mw=0.0,
        max_e_mwh=LARGE_MWH,
        max_p_mw=50.0,
        min_p_mw=-40.0,
        name="bess_big",
    )  # 50 h battery
    path = base / "two.json"
    pp.to_json(net, str(path))
    prof = base / "year.csv"
    _year_frame().to_csv(prof, index=False)
    return path, prof


def _convert(tmp_path: Path, cases, *extra: str) -> dict:
    net, prof = cases
    out = tmp_path / "case.json"
    argv = ["-f", str(net), "--profiles", str(prof), "-o", str(out), *extra]
    assert main([*argv, *MONTHLY, "--method", "sddp", "--no-check"]) == 0
    return json.loads(out.read_text())


def _flags(data: dict) -> dict[str, tuple]:
    return {
        b["name"]: (b.get("use_state_variable"), b.get("daily_cycle"))
        for b in data["system"]["battery_array"]
    }


CARRY = (True, False)
DAILY = (None, True)


class TestCli:
    def test_auto_default(self, tmp_path: Path, cases, caplog) -> None:
        caplog.set_level(logging.INFO, logger="pp2gtopt")
        data = _convert(tmp_path, cases)
        assert _flags(data) == {"bess1": DAILY, "bess_big": CARRY}
        assert data["options"]["sddp_options"]["max_iterations"] == 100
        assert "1 carry their state between phases" in caplog.text
        assert "1 close within each phase" in caplog.text
        assert "1 battery(ies) carry state between phases (1 daily-cycle)" in (
            caplog.text
        )
        state = json.loads((tmp_path / "case" / "pp2gtopt_state.json").read_text())
        assert state["args"]["battery_state"] == "auto"
        summary = state["extra"]["summary"]
        assert (summary["batteries_carry"], summary["batteries_daily"]) == (1, 1)

    def test_auto_threshold(self, tmp_path: Path, cases) -> None:
        data = _convert(tmp_path / "a", cases, "--battery-state-hours", "10")
        assert _flags(data) == {"bess1": CARRY, "bess_big": CARRY}
        data = _convert(tmp_path / "b", cases, "--battery-state-hours", "60")
        assert _flags(data) == {"bess1": DAILY, "bess_big": DAILY}
        assert data["options"]["sddp_options"]["max_iterations"] == 0

    def test_daily(self, tmp_path: Path, cases, caplog) -> None:
        caplog.set_level(logging.INFO, logger="pp2gtopt")
        data = _convert(tmp_path, cases, "--battery-state", "daily")
        assert _flags(data) == {"bess1": DAILY, "bess_big": DAILY}
        assert data["options"]["sddp_options"]["max_iterations"] == 0
        assert "no state between phases (2 daily-cycle battery(ies)" in caplog.text

    def test_carry(self, tmp_path: Path, cases) -> None:
        data = _convert(tmp_path, cases, "--battery-state", "carry")
        assert _flags(data) == {"bess1": CARRY, "bess_big": CARRY}
        assert data["options"]["sddp_options"]["max_iterations"] == 100

    def test_monolithic_log(self, tmp_path: Path, cases, caplog) -> None:
        caplog.set_level(logging.INFO, logger="pp2gtopt")
        net, prof = cases
        out = tmp_path / "case.json"
        argv = ["-f", str(net), "--profiles", str(prof), "-o", str(out)]
        assert main([*argv, *MONTHLY, "--battery-state", "daily", "--no-check"]) == 0
        assert "no state between phases: phases are independent" in caplog.text

    @pytest.mark.parametrize("hours", ["-1", "nan", "inf"])
    def test_bad_threshold(self, tmp_path: Path, cases, hours: str) -> None:
        net, prof = cases
        out = tmp_path / "x.json"
        argv = ["-f", str(net), "--profiles", str(prof), "-o", str(out)]
        assert main([*argv, "--battery-state-hours", hours, "--no-check"]) == 1

    def test_bad_mode(self, cases) -> None:
        net, prof = cases
        with pytest.raises(SystemExit):
            main(["-f", str(net), "--profiles", str(prof), "--battery-state", "x"])
