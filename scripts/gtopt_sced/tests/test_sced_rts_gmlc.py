# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Integration: RTS-GMLC 2020-07-13, hourly UC -> 5/15-min SCED replay.

Needs the RTS-GMLC data cached by ``cases/sced_rts_gmlc/make_case.py``
(no download here): set ``GTOPT_RTS_GMLC_DIR`` to that cache directory.
No published real-time reference exists (internal sub-hourly
dispatch analysis, §3), so the checks are self-consistency: every
window optimal, ramps hold, little unserved energy, and the real-time
cost of the window close to the day-ahead cost of the same hours.
"""

from __future__ import annotations

import csv
import itertools
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

import pytest

from gtopt_shared import output_reader
from gtopt_sced.main import main

REPO = Path(__file__).resolve().parents[3]
MAKE_CASE = REPO / "cases" / "sced_rts_gmlc" / "make_case.py"
START, SPAN = 360, 120  # 06:00-08:00: morning load + solar ramp

pytestmark = pytest.mark.integration


def _rows(path: Path) -> list[dict[str, str]]:
    with path.open(encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))


@pytest.fixture(name="rts", scope="module")
def fixture_rts(tmp_path_factory: pytest.TempPathFactory) -> dict[str, Path]:
    cache = os.environ.get("GTOPT_RTS_GMLC_DIR")
    if not cache or not (Path(cache) / "rt_load.csv").exists():
        pytest.skip("GTOPT_RTS_GMLC_DIR with the RTS-GMLC cache not set")
    exe = shutil.which("gtopt")
    if exe is None:
        pytest.skip("gtopt binary not available")
    out = tmp_path_factory.mktemp("rts")
    subprocess.run(
        [sys.executable, str(MAKE_CASE), "--cache", cache, "--out-dir", str(out)],
        check=True,
    )
    up = out / "up"
    subprocess.run(
        [
            exe,
            str(out / "sced_rts_gmlc.json"),
            "-d",
            str(up),
            "--set",
            "output_format=csv",
            "--set",
            "output_compression=uncompressed",
        ],
        check=True,
    )
    return {"dir": out, "up": up, "exe": Path(exe)}


def _run(rts: dict[str, Path], out: Path, minutes: int, steps: int, *extra: str) -> int:
    return main(
        [
            "sced",
            str(rts["dir"] / "sced_rts_gmlc.json"),
            "--upstream-out",
            str(rts["up"]),
            "--interval-minutes",
            str(minutes),
            "--horizon",
            str(60 // minutes),
            "--start-minute",
            str(START),
            "--steps",
            str(steps),
            "--snapshots",
            str(rts["dir"] / "snapshots_5min.csv"),
            "--resample",
            "linear",
            "--out",
            str(out),
            "--gtopt",
            str(rts["exe"]),
            *extra,
        ]
    )


def test_rts_gmlc_tiered_recommit(rts: dict[str, Path]) -> None:
    """The wind shortfall at 06:00 triggers a fast-start re-commitment."""
    lp = rts["dir"] / "tiered_lp"
    mip = rts["dir"] / "tiered_mip"
    assert _run(rts, lp, 5, 3) == 0
    assert _run(rts, mip, 5, 3, "--recommit-on-shortfall", "1") == 0
    lp_fail = [float(r["fail_mw"]) for r in _rows(lp / "intervals.csv")]
    mip_iv = _rows(mip / "intervals.csv")
    mip_fail = [float(r["fail_mw"]) for r in mip_iv]
    assert lp_fail[0] > 100.0  # the LP cannot cover the first interval
    assert mip_iv[0]["recommitted"] == "1"
    assert mip_fail[0] < 0.5 * lp_fail[0]
    assert sum(mip_fail) < sum(lp_fail)


@pytest.mark.parametrize("minutes", [5, 15])
def test_rts_gmlc_realtime_redispatch(rts: dict[str, Path], minutes: int) -> None:
    out = rts["dir"] / f"sced{minutes}"
    case = rts["dir"] / "sced_rts_gmlc.json"
    rc = main(
        [
            "sced",
            str(case),
            "--upstream-out",
            str(rts["up"]),
            "--interval-minutes",
            str(minutes),
            "--horizon",
            str(60 // minutes),
            "--start-minute",
            str(START),
            "--steps",
            str(SPAN // minutes),
            "--snapshots",
            str(rts["dir"] / "snapshots_5min.csv"),
            "--resample",
            "linear",
            "--out",
            str(out),
            "--gtopt",
            str(rts["exe"]),
        ]
    )
    assert rc == 0
    iv = _rows(out / "intervals.csv")
    assert len(iv) == SPAN // minutes
    planning = json.loads(case.read_text(encoding="utf-8"))
    system = planning["system"]
    peak = sum(max(max(day) for day in d["lmax"]) for d in system["demand_array"])
    # Start transient: the first window jumps from the day-ahead state to
    # the REAL_TIME wind (~1 GW lower); the committed units close it
    # within 10 min (see test_rts_gmlc_tiered_recommit).
    unserved = max(float(r["fail_mw"]) for r in iv if float(r["minute"]) >= START + 10)
    assert unserved <= 0.01 * peak
    ramp = {c["generator"]: c["ramp_up"] / 60.0 for c in system["commitment_array"]}
    disp: dict[str, list[float]] = {}
    for r in _rows(out / "dispatch.csv"):
        disp.setdefault(r["generator"], []).append(float(r["mw"]))
    for gen, mw in disp.items():
        if gen in ramp:
            for a, b in itertools.pairwise(mw):
                assert abs(b - a) <= ramp[gen] * minutes + 1e-4, gen
    # Real-time vs day-ahead cost of the same hours.  The REAL_TIME wind
    # of that morning is far below the day-ahead forecast, so the RT
    # cost is higher; the extra cost must be the thermal energy that
    # replaced the missing zero-cost energy, at thermal prices.
    cost = {g["name"]: float(g["gcost"]) for g in system["generator_array"]}
    names = {int(g["uid"]): g["name"] for g in system["generator_array"]}
    rt_mwh = {g: sum(mw) * minutes / 60 for g, mw in disp.items()}
    da_mwh: dict[str, float] = {}
    hours = range(START // 60 + 1, (START + SPAN) // 60 + 1)  # block uids
    gen = output_reader.read_stream_pandas(rts["up"], "Generator/generation_sol")
    assert gen is not None
    for blk, uid, val in zip(gen["block"], gen["uid"], gen["value"], strict=True):
        if int(blk) in hours:
            g = names[int(uid)]
            da_mwh[g] = da_mwh.get(g, 0.0) + float(val)
    rt_cost = sum(cost[g] * v for g, v in rt_mwh.items())
    da_cost = sum(cost[g] * v for g, v in da_mwh.items())
    paid = {g for g in cost if cost[g] > 0}
    d_thermal = sum(rt_mwh.get(g, 0.0) - da_mwh.get(g, 0.0) for g in paid)
    assert d_thermal > 0.0
    used = [cost[g] for g in paid if rt_mwh.get(g, 0.0) > 1e-6]
    implied = (rt_cost - da_cost) / d_thermal
    assert min(used) - 1e-6 <= implied <= max(used) + 1e-6
