# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: hourly UC -> rolling SCED at 1/5/15 min -> 1-min AGC.

Case ``cases/sced_3b_solar`` (3 buses, B-theta KVL, a congested line, a
solar ramp with a replayed cloud passage, a battery).  Needs the
compiled gtopt (``GTOPT_BIN`` / the in-tree build, see conftest).
"""

from __future__ import annotations

import csv
import itertools
import runpy
import shutil
import sys
from pathlib import Path

import pytest
from gtopt_shared.case_reader import GtoptCase

from gtopt_sced.main import main
from gtopt_sced.sced import ScedConfig, ScedEngine, Upstream
from gtopt_sced.snapshot import Snapshot

CASE_DIR = Path(__file__).resolve().parents[3] / "cases" / "sced_3b_solar"
CASE = CASE_DIR / "sced_3b_solar.json"
SNAPSHOTS = CASE_DIR / "snapshots_1min.csv.zst"
UNITS = CASE_DIR / "agc_units.csv"
START, SPAN = 390, 30  # 06:30 .. 07:00, the solar ramp + replayed load
RAMP_MW_MIN = {"coal": 1.5, "ccgt": 4.0, "peaker": 8.0}  # case commitments / 60


def _rows(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


@pytest.fixture(name="gtopt_exe", scope="module")
def fixture_gtopt_exe() -> str:
    exe = shutil.which("gtopt")
    if exe is None:
        pytest.skip("gtopt binary not available")
    return exe


@pytest.fixture(name="upstream_out", scope="module")
def fixture_upstream_out(
    gtopt_exe: str, tmp_path_factory: pytest.TempPathFactory
) -> Path:
    out = tmp_path_factory.mktemp("up") / "up"
    work = out.parent / "w0"
    rc = main(
        [
            "sced",
            str(CASE),
            "--upstream-out",
            str(out),
            "--solve-upstream",
            "--steps",
            "1",
            "--out",
            str(work),
            "--gtopt",
            gtopt_exe,
        ]
    )
    assert rc == 0
    return out


def _sced(gtopt_exe: str, upstream: Path, out: Path, minutes: int, *extra: str) -> Path:
    rc = main(
        [
            "sced",
            str(CASE),
            "--upstream-out",
            str(upstream),
            "--interval-minutes",
            str(minutes),
            "--horizon",
            str(60 // minutes),
            "--start-minute",
            str(START),
            "--steps",
            str(SPAN // minutes),
            "--out",
            str(out),
            "--gtopt",
            gtopt_exe,
            *extra,
        ]
    )
    assert rc == 0
    return out


@pytest.mark.parametrize("minutes", [1, 5, 15])
def test_ramps_hold_and_no_shortage(
    gtopt_exe: str, upstream_out: Path, tmp_path: Path, minutes: int
) -> None:
    out = _sced(
        gtopt_exe, upstream_out, tmp_path / "s", minutes, "--snapshots", str(SNAPSHOTS)
    )
    iv = _rows(out / "intervals.csv")
    assert len(iv) == SPAN // minutes
    assert all(r["status"] == "optimal" and r["fallback"] == "0" for r in iv)
    assert all(float(r["fail_mw"]) == pytest.approx(0.0, abs=1e-6) for r in iv)
    disp: dict[str, list[float]] = {}
    for r in _rows(out / "dispatch.csv"):
        disp.setdefault(r["generator"], []).append(float(r["mw"]))
    for gen, rate in RAMP_MW_MIN.items():
        mw = disp[gen]
        for a, b in itertools.pairwise(mw):
            assert abs(b - a) <= rate * minutes + 1e-6, gen
    lmps = [float(r["lmp"]) for r in _rows(out / "lmp.csv")]
    assert all(0.0 <= p <= 1000.0 for p in lmps)


def test_energy_consistent_across_resolutions(
    gtopt_exe: str, upstream_out: Path, tmp_path: Path
) -> None:
    """Without measurements the 1/5/15-min runs serve the same energy."""
    energy = {}
    for minutes in (1, 5, 15):
        out = _sced(gtopt_exe, upstream_out, tmp_path / f"s{minutes}", minutes)
        total = sum(float(r["mw"]) for r in _rows(out / "dispatch.csv"))
        energy[minutes] = total * minutes / 60.0
    # Thermal + solar energy over the half hour, within 2 % of each other
    # (the battery and the ramp paths differ slightly with the grid).
    for minutes in (5, 15):
        assert energy[minutes] == pytest.approx(energy[1], rel=0.02)


def test_agc_chained_on_5min_sced(
    gtopt_exe: str, upstream_out: Path, tmp_path: Path
) -> None:
    out = _sced(
        gtopt_exe, upstream_out, tmp_path / "s5", 5, "--snapshots", str(SNAPSHOTS)
    )
    for mode in ("economic", "participation"):
        agc_csv = tmp_path / f"agc_{mode}.csv"
        rc = main(
            [
                "agc",
                "--sced-out",
                str(out),
                "--units",
                str(UNITS),
                "--snapshots",
                str(SNAPSHOTS),
                "--mode",
                mode,
                "--out",
                str(agc_csv),
            ]
        )
        assert rc == 0
        rows = _rows(agc_csv)
        coal = [r for r in rows if r["unit"] == "coal"]
        assert len(coal) == 180  # every replayed minute 06:00-09:00
        for a, b in itertools.pairwise(coal):
            step = abs(float(b["setpoint"]) - float(a["setpoint"]))
            assert step <= 1.5 + 1e-9
            # Inside the +-5 MW band, unless catching up at full ramp.
            in_band = abs(float(b["regulation"])) <= 5.0 + 1e-9
            assert in_band or step == pytest.approx(1.5)
        assert all(float(r["setpoint"]) == 0.0 for r in rows if r["unit"] == "peaker")


def test_module_entry_point(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(sys, "argv", ["gtopt_sced", "--help"])
    with pytest.raises(SystemExit) as exc:
        runpy.run_module("gtopt_sced", run_name="__main__")
    assert exc.value.code == 0


TRIP_MINUTE = 1140  # 19:00, evening peak: the ccgt (on upstream) trips


@pytest.mark.parametrize("minutes", [1, 5, 15])
def test_trip_needs_recommit(
    gtopt_exe: str, upstream_out: Path, tmp_path: Path, minutes: int
) -> None:
    """A ccgt trip the LP SCED cannot cover; the MIP starts the peaker."""
    up = Upstream(GtoptCase.load(CASE), upstream_out)
    snap = Snapshot(TRIP_MINUTE, status={"ccgt": 0.0})
    base = {"interval_minutes": minutes, "horizon": 60 // minutes}
    lp = ScedEngine(up, ScedConfig(**base), tmp_path / "lp", gtopt_exe)
    lp_res = lp.dispatch(TRIP_MINUTE, snap)
    assert not lp_res.fallback
    assert lp_res.status_u["peaker_uc"][0] == pytest.approx(0.0)
    lp_short = lp_res.unserved_mw[0]
    assert lp_short > 1.0  # the LP cannot cover the trip
    tiered = ScedEngine(
        up,
        ScedConfig(**base, recommit_on_shortfall=True),
        tmp_path / "mip",
        gtopt_exe,
    )
    res = tiered.dispatch(TRIP_MINUTE, snap)
    assert res.recommitted and not res.fallback
    assert res.status_u["peaker_uc"][0] == pytest.approx(1.0)
    assert res.base_points["peaker"] > 1.0
    assert res.base_points["ccgt"] == pytest.approx(0.0, abs=1e-6)
    assert res.unserved_mw[0] < lp_short - 1.0
    # The next LP window keeps the peaker on (the plan), no MIP needed.
    nxt = tiered.dispatch(TRIP_MINUTE + minutes, snap)
    assert nxt.status_u["peaker_uc"][0] == pytest.approx(1.0)
