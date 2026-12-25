# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Running counters and typical-period weights (hand-computed values)."""

from __future__ import annotations

import copy
import json
from pathlib import Path

import pandas as pd
import pytest

from gtopt_compare_runs.reader import Run
from gtopt_usage import counter_table, read_counter_csv, usage_table
from gtopt_usage.accounting import stage_periods
from gtopt_usage.main import main
from gtopt_usage.tests.test_gtopt_usage import HPY, PLANNING, _sscc_run


def _run(out: Path, period_hours: float | None = None) -> Path:
    """Stage 2 (4 h) optionally samples a typical period of ``period_hours``."""
    _sscc_run(out)
    plan = copy.deepcopy(PLANNING)
    if period_hours is not None:
        plan["simulation"]["stage_array"][1]["period_hours"] = period_hours
    (out / "planning.json").write_text(json.dumps(plan), encoding="utf-8")
    return out


def _g1(df: pd.DataFrame) -> pd.DataFrame:
    return df[df["name"] == "G1"].reset_index(drop=True)


def test_counts_scale_with_the_periods_a_stage_represents(tmp_path: Path) -> None:
    plain = usage_table(Run.load(_run(tmp_path / "a")), hours_per_year=HPY)
    run = Run.load(_run(tmp_path / "b", period_hours=1.0))
    typical = usage_table(run, hours_per_year=HPY)
    assert list(stage_periods(run)) == [1.0, 4.0]
    for col in ("starts", "shutdowns", "ramp_mw"):
        assert _g1(typical)[col][0] == pytest.approx(_g1(plain)[col][0])
        assert _g1(typical)[col][1] == pytest.approx(4.0 * _g1(plain)[col][1])
    for col in ("hours", "energy_mwh", "pmin_hours", "reserve_up_mwh"):
        assert list(_g1(typical)[col]) == pytest.approx(list(_g1(plain)[col]))


def test_counter_table_running_totals(tmp_path: Path) -> None:
    run = Run.load(_run(tmp_path / "a"))
    df = counter_table(
        run, initial={"G1": {"hours": 100.0, "starts": 7.0}}, hours_per_year=HPY
    )
    g1 = _g1(df)
    assert list(g1["hours_total"]) == pytest.approx([104.0, 106.0])
    assert list(g1["starts_total"]) == pytest.approx([7.0, 7.5])
    assert list(g1["end_h"]) == pytest.approx([4.0, 8.0])
    assert list(df[df["name"] == "B1"]["efc_total"]) == pytest.approx([1.0, 2.0])
    use = usage_table(run, hours_per_year=HPY)
    last = df.groupby("name").tail(1).set_index("name")
    for name, total in use.groupby("name")["energy_mwh"].sum().items():
        assert last.loc[name, "energy_mwh_total"] == pytest.approx(total)


def test_idle_stage_keeps_the_total(tmp_path: Path) -> None:
    out = _run(tmp_path / "a")
    for f in out.glob("*/*.parquet"):
        rows = pd.read_parquet(f)
        rows[rows["stage"] == 1].to_parquet(f, index=False)
    g1 = _g1(counter_table(Run.load(out), hours_per_year=HPY))
    assert list(g1["hours"]) == pytest.approx([4.0, 0.0])
    assert list(g1["hours_total"]) == pytest.approx([4.0, 4.0])


def test_unknown_initial_unit_is_an_error(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="NOPE"):
        counter_table(Run.load(_run(tmp_path / "a")), initial={"NOPE": {"hours": 1}})


@pytest.mark.parametrize(
    ("text", "match"),
    [
        ("name,hours\nG1,1\n", "columns must be"),
        ("unit,km\nG1,1\n", "unknown: km"),
        ("unit,hours\nG1,-1\n", "negative"),
    ],
)
def test_bad_initial_csv(tmp_path: Path, text: str, match: str) -> None:
    f = tmp_path / "i.csv"
    f.write_text(text, encoding="utf-8")
    with pytest.raises(ValueError, match=match):
        read_counter_csv(f)


def test_counter_cli(tmp_path: Path) -> None:
    out = _run(tmp_path / "a")
    ini = tmp_path / "i.csv"
    ini.write_text("unit,hours,starts\nG1,50,\n", encoding="utf-8")
    argv = ["counter", str(out), "--initial", str(ini), "--csv", str(tmp_path / "o")]
    assert main(argv) == 0
    got = _g1(pd.read_csv(tmp_path / "o" / "counters.csv"))
    assert list(got["hours_total"]) == pytest.approx([54.0, 56.0])
    assert list(got["starts_total"]) == pytest.approx([0.0, 0.5])
    assert main(["counter", str(out)]) == 0
