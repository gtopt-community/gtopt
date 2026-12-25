# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-daily build --battery-self-discharge`` (PCP batteries)."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_daily.battery_loss import pcp_battery_rows, restore_lithium_loss
from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.calendar import LayoutOptions
from gtopt_daily.pmin_check import reconcile_battery_close
from gtopt_daily.tests.synth import write_base, write_pcp
from gtopt_shared.battery_loss import (
    LITHIUM_ANNUAL_STANDING_LOSS,
    SELF_DISCHARGE_RECORD,
)

DAY = date(2026, 2, 10)
OFF = ([80.0] * 11 + [0.0] * 8 + [80.0] * 5) + [80.0] * 144
FULL = ([0.0] * 12 + [268.8] * 7 + [0.0] * 5) + [0.0] * 144


def _bat(uid: int, name: str, **kw: Any) -> dict[str, Any]:
    return {
        "uid": uid,
        "name": name,
        "bus": "b1",
        "emin": 0.0,
        "emax": 268.8,
        "eini": 268.8,
        "efin": 268.8,
        "efin_cost": 100.0,
        "daily_cycle": False,
        "use_state_variable": True,
        "pmax_charge": 80.0,
        "pmax_discharge": 80.0,
        "annual_standing_loss": 0.0,
        **kw,
    }


def _pampl(name: str, bat: str, head: str = "") -> str:
    vals = ", ".join(f"{v:g}" for v in FULL)
    return (
        f'{head}constraint {name} rhs [{vals}]:\n  1 * battery("{bat}").energy >= 0;\n'
    )


def _pcp(tmp_path: Path) -> Path:
    """The synthetic PCP converted with explicit zeros."""
    pcp = tmp_path / "pcp"
    path = write_pcp(pcp, DAY)
    case = json.loads(path.read_text(encoding="utf-8"))
    case["system"]["battery_array"] = [
        _bat(1, "PLAIN"),
        _bat(2, "HELD", pmax_charge=[OFF]),
        _bat(3, "PHS", type="pumped_hydro"),
        _bat(4, "RATE", annual_standing_loss=0.1),
        _bat(5, "SHIPPED"),
        _bat(6, "NEW", pmax_charge=0.0),
    ]
    del case["system"]["battery_array"][5]["annual_standing_loss"]
    case["system"]["user_constraint_files"] = ["uc_operational.pampl", "gone.pampl"]
    path.write_text(json.dumps(case), encoding="utf-8")
    (pcp / "uc_operational.pampl").write_text(
        _pampl("HELD_Export", "HELD")
        + _pampl("OFF_ROW", "PLAIN", "inactive ")
        + 'constraint SOFT penalty 10: battery("NEW").energy >= 5;\n'
        + 'constraint GEN: generator("G_TH").generation >= 0;\n',
        encoding="utf-8",
    )
    (pcp / "pcp.provenance.json").write_text(
        json.dumps({SELF_DISCHARGE_RECORD: {"plexos_rate": {"SHIPPED": 0.0}}}),
        encoding="utf-8",
    )
    return pcp


def _load(pcp: Path) -> dict[str, Any]:
    data: dict[str, Any] = json.loads((pcp / "pcp.json").read_text(encoding="utf-8"))
    return data


def test_restore(tmp_path: Path) -> None:
    pcp = _pcp(tmp_path)
    case = _load(pcp)
    rows = {r["name"]: r for r in pcp_battery_rows(case, pcp)}
    assert set(rows) == {"HELD_Export", "OFF_ROW", "SOFT"}
    assert rows["OFF_ROW"]["active"] is False
    assert rows["SOFT"]["penalty_mode"] == "soft"
    rep = restore_lithium_loss(case, pcp, [24] * 7)
    assert rep["changed"] == ["PLAIN", "HELD"]
    assert rep["already_default"] == ["NEW"]
    assert rep["kept"] == {"PHS": 0.0, "RATE": 0.1, "SHIPPED": 0.0}
    assert rep["soc_hold"] == {"HELD": {"hours": "13-19", "stages": [1]}}
    by = {b["name"]: b for b in case["system"]["battery_array"]}
    assert "annual_standing_loss" not in by["PLAIN"]
    assert by["PHS"]["annual_standing_loss"] == 0.0


def test_keep_the_pcp_values(tmp_path: Path) -> None:
    pcp = _pcp(tmp_path)
    case = _load(pcp)
    rep = restore_lithium_loss(case, pcp, [168], mode="pcp")
    assert case == _load(pcp)
    assert not rep["changed"] and len(rep["kept"]) == 5
    with pytest.raises(ValueError, match="self-discharge"):
        restore_lithium_loss(case, pcp, [168], mode="x")


@pytest.mark.parametrize("stages", ["week", "day"])
def test_build(tmp_path: Path, stages: str, caplog: pytest.LogCaptureFixture) -> None:
    base = tmp_path / "base"
    write_base(base)
    out = tmp_path / "out"
    rep = build_case(
        base,
        out,
        DAY,
        _pcp(tmp_path),
        BuildOptions(name="t", base="pcp", layout=LayoutOptions(phase0_stages=stages)),
    )
    case = json.loads((out / "t.json").read_text(encoding="utf-8"))
    by = {b["name"]: b for b in case["system"]["battery_array"]}
    assert "annual_standing_loss" not in by["PLAIN"]
    assert by["PHS"]["annual_standing_loss"] == 0.0
    # no loss in the stage that holds the SoC, the default everywhere else
    assert by["HELD"]["annual_standing_loss"] == "annual_standing_loss"
    df = pd.read_parquet(out / "Battery" / "annual_standing_loss.parquet")
    assert set(df.uid) == {by["HELD"]["uid"]}
    vals = df.sort_values("stage").value.tolist()
    assert vals[0] == 0.0
    assert set(vals[1:]) == {LITHIUM_ANNUAL_STANDING_LOSS}
    assert len(vals) == len(case["simulation"]["stage_array"])
    assert rep["battery_self_discharge"]["changed"] == ["PLAIN", "HELD"]
    assert any("2 explicit zeros of the PCP case removed" in n for n in rep["notes"])
    assert any("battery HELD: a hard PCP row" in n for n in rep["notes"])
    assert "battery HELD" in caplog.text


def test_daily_close_of_a_formerly_lossless_battery(tmp_path: Path) -> None:
    """``--phase0-cycle-close equal``: efin == eini held with the 0 loss."""
    system = {
        "battery_array": [
            {"uid": 1, "name": "WAS0", "eini": 5.0, "pmax_charge": 0.0},
            {"uid": 2, "name": "PLP", "eini": 5.0, "pmax_charge": 0.0},
        ]
    }
    rows = reconcile_battery_close(
        system, tmp_path, 4, apply=False, close_no_loss=["WAS0"], n_pinned=2
    )
    assert [(r["name"], r["stages_without_loss"]) for r in rows] == [
        ("WAS0", 2),
        ("PLP", 0),
    ]
    df = pd.read_parquet(tmp_path / "Battery" / "annual_standing_loss.parquet")
    loss = LITHIUM_ANNUAL_STANDING_LOSS
    assert df[df.uid == 1].value.tolist() == [0.0, 0.0, loss, loss]
    assert set(df.uid) == {1}
