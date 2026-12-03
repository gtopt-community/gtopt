# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Representative-day selection (duration-curve MILP, peak forced)."""

from __future__ import annotations

import json
import math
from pathlib import Path

import numpy as np
import pytest

from opendss2gtopt import vad_days as vdays
from opendss2gtopt import vad_time as vt
from opendss2gtopt.vad_decomp import LOAD_SHAPES


def _year(n_days: int = 60) -> dict[str, np.ndarray]:
    rng = np.random.default_rng(1)
    res, com = [], []
    for d in range(n_days):
        season = 1.0 + 0.3 * math.cos(2 * math.pi * d / n_days)
        wk = 0.7 if d % 7 in (5, 6) else 1.0
        res += [
            season * v * (1 + 0.05 * rng.standard_normal())
            for v in LOAD_SHAPES["residential"]
        ]
        com += [wk * v for v in LOAD_SHAPES["commercial"]]
    res[24 * 17 + 20] = 3.0  # the annual peak: day 18
    return {"residential": np.array(res), "commercial": np.array(com)}


def _csv(path: Path, series: dict[str, np.ndarray]) -> Path:
    names = list(series)
    rows = ["hour," + ",".join(names)]
    for h in range(len(series[names[0]]) + 5):  # 5 extra hours: cut
        vals = [f"{series[n][h % len(series[n])]:.6f}" for n in names]
        rows.append(f"{h}," + ",".join(vals))
    path.write_text("\n".join(rows) + "\n", encoding="utf-8")
    return path


def test_select_forces_peak_and_matches_curves() -> None:
    series = _year()
    sel = vdays.select_days(series, 4, bins=10)
    assert sel.peak_day == 17 and 17 in sel.days and len(sel.days) == 4
    assert sum(sel.weights) == pytest.approx(60.0)
    free = vdays.select_days(series, 4, bins=10, force_peak=False)
    assert free.error <= sel.error + 1e-9
    more = vdays.select_days(series, 8, bins=10)
    assert more.error <= sel.error + 1e-9
    with pytest.raises(ValueError, match="n_days"):
        vdays.select_days(series, 0)
    flat = {"x": np.ones(48)}
    assert vdays.select_days(flat, 1).error == pytest.approx(0.0, abs=1e-9)


def test_days_json_and_expand(tmp_path: Path) -> None:
    series = _year()
    sel = vdays.select_days(series, 3, bins=8)
    days = vdays.to_days(series, sel)
    assert sum(d.weight for d in days) == pytest.approx(365.0)
    out = tmp_path / "days.json"
    vdays.write_days(days, out, error=sel.error)
    back = vt.load_days_csv(out)
    assert [d.name for d in back] == [d.name for d in days]
    pk = next(d for d in back if d.name == "peak")
    assert pk.profile("residential") is not None and pk.profile("nope") is None
    assert max(pk.profile("residential") or ()) == pytest.approx(1.0)
    pl = {
        "simulation": {
            "block_array": [{"duration": 1}] * 24,
            "stage_array": [{"uid": 1}],
        },
        "system": {"demand_array": [{"lmax": [[2.0] * 24]}]},
    }
    vt.expand_time(pl, back, cls="residential")
    assert pl["simulation"]["stage_array"][0]["name"] == "peak"
    assert max(pl["system"]["demand_array"][0]["lmax"][0]) == pytest.approx(2.0)
    data = json.loads(out.read_text())
    data["days"][0]["profiles"]["residential"] = [1.0]
    out.write_text(json.dumps(data), encoding="utf-8")
    with pytest.raises(ValueError, match="24 values"):
        vt.load_days_json(out)
    out.write_text(json.dumps({"days": []}), encoding="utf-8")
    with pytest.raises(ValueError, match="no typical days"):
        vt.load_days_json(out)


def test_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    src = _csv(tmp_path / "s.csv", _year(30))
    out = tmp_path / "d.json"
    assert vdays.main([str(src), "-n", "3", "--bins", "6", "-o", str(out)]) == 0
    assert "peak" in capsys.readouterr().out and out.is_file()
    assert vdays.main([str(src), "-n", "99", "-o", str(out)]) == 2
    bad = tmp_path / "b.csv"
    bad.write_text("a\n1\n", encoding="utf-8")
    assert vdays.main([str(bad), "-o", str(out)]) == 2
    bad.write_text(
        "hour\n" + "\n".join(str(i) for i in range(30)) + "\n", encoding="utf-8"
    )
    with pytest.raises(ValueError, match="no data"):
        vdays.read_series(bad)
    bad.write_text(
        "a,b\n" + "\n".join(f"{i},{i if i < 26 else ''}" for i in range(48)) + "\n",
        encoding="utf-8",
    )
    with pytest.raises(ValueError, match="different length"):
        vdays.read_series(bad)
