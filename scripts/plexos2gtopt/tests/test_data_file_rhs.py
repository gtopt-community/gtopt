# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Data-File RHS and dated windows of plain ``RHS`` rows (synthetic).

The CEN PCP BESS fixed schedules (``GEN_BAT_<x>`` / ``LOAD_BAT_<x>``):
``RHS`` tagged with the ``GenFixedLoad`` Data File and dated to one day,
so PLEXOS pins the battery to the hourly ``Gen_FixedLoad.csv`` values on
that day and frees it afterwards.  The converter used to read the static
placeholder ``0`` and pin the battery to 0 all week.

Also: a must-run commitment requirement ``Σ status >= 1`` inside a dated
window (``Commit_Nueva_Renca``) whose RHS is 0 at the horizon start was
written as an inactive tautology and never enforced.
"""

from __future__ import annotations

from datetime import datetime
from pathlib import Path

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt.entities import UserConstraintSpec
from plexos2gtopt.tests.cov_parsers_kit import bundle
from plexos2gtopt.tests.test_cov_parsers_uc import UcKit

DAY1 = datetime(2026, 3, 9)
DAY2 = datetime(2026, 3, 10)
BIG = P.DATA_FILE_RHS_OPEN_BOUND


class Kit(UcKit):
    """UcKit + a ``GenFixedLoad`` Data File."""

    def __init__(self) -> None:
        super().__init__()
        self.db.horizon_start = DAY1
        self.df = self.obj("Data File", "GenFixedLoad")
        df_coll = self.coll("System", "Data File", "Data Files")
        self.data(
            self.sys_mid("Data File", self.df),
            self.prop(df_coll, "Filename"),
            0.0,
            text="Data\\Gen_FixedLoad.csv",
        )
        self.gen = self.obj("Generator", "G")

    def file_con(  # pylint: disable=too-many-arguments
        self,
        name: str,
        *,
        sense: float | None = None,
        frm: datetime | None = DAY1,
        to: datetime | None = DAY1,
    ) -> int:
        """``generation(G) <sense> RHS`` with a dated Data-File RHS row."""
        oid = self.con(name, sense=sense, rhs=None)
        mid = self.sys_mid("Constraint", oid)
        self.data(mid, self.p_rhs, 0.0, date_from=frm, date_to=to, tags=[self.df])
        self.term("Generator", self.gen, oid, "Generation Coefficient", 1.0)
        return oid


def _csv(*names: str) -> str:
    lines = ["NAME,YEAR,MONTH,DAY,PERIOD,BAND,VALUE"]
    for name in names:
        for d in (9, 10):
            for h in range(1, 25):
                value = 50.0 if 10 <= h <= 15 else 0.0
                lines.append(f"{name},2026,3,{d},{h},1,{value + d - 9}")
    return "\n".join(lines) + "\n"


def _ucs(
    kit: Kit, tmp_path: Path, csv: str, **kw: object
) -> dict[str, UserConstraintSpec]:
    b = bundle(tmp_path, {"Gen_FixedLoad.csv": csv}, n_days=2)
    out = P.extract_user_constraints(
        kit.db,
        b,
        pmax_profiles_by_gen={"G": (300.0,) * 48},
        # Sense unset = PLEXOS equality (native reserve mode, the default).
        sense_zero_op="=",
        **kw,  # type: ignore[arg-type]
    )
    return {u.name: u for u in out}


def test_one_day_equality_schedule_split(tmp_path: Path) -> None:
    kit = Kit()
    kit.file_con("GEN_BAT_X")
    out = _ucs(kit, tmp_path, _csv("GEN_BAT_X"))
    upper = out["GEN_BAT_X"]
    lower = out["GEN_BAT_X" + P.DATA_FILE_GE_SUFFIX]
    assert " <= " in upper.expression and " >= " in lower.expression
    assert upper.active is not False and lower.active is not False
    day1 = [50.0 if 10 <= h <= 15 else 0.0 for h in range(1, 25)]
    assert upper.rhs_profile == tuple(day1 + [BIG] * 24)
    assert lower.rhs_profile == tuple(day1 + [-BIG] * 24)
    # The representative scalar is a scheduled value, not the placeholder 0.
    assert upper.expression.endswith("<= 50")


def test_whole_horizon_window_single_row(tmp_path: Path) -> None:
    kit = Kit()
    kit.file_con("CAP", sense=-1.0, frm=None, to=None)
    out = _ucs(kit, tmp_path, _csv("CAP"))
    assert "CAP" + P.DATA_FILE_GE_SUFFIX not in out
    prof = out["CAP"].rhs_profile
    assert prof[10] == 50.0 and prof[24] == 1.0 and prof[33] == 51.0


def test_partial_le_and_ge_open_one_side(tmp_path: Path) -> None:
    kit = Kit()
    kit.file_con("LE", sense=-1.0)
    kit.file_con("GE", sense=1.0, frm=DAY2, to=DAY2)
    out = _ucs(kit, tmp_path, _csv("LE", "GE"))
    assert out["LE"].rhs_profile[24:] == (BIG,) * 24
    assert out["GE"].rhs_profile[:24] == (-BIG,) * 24
    assert out["GE"].rhs_profile[33] == 51.0
    assert "LE_ge" not in out and "GE_ge" not in out


def test_window_outside_horizon_not_formulated(tmp_path: Path) -> None:
    kit = Kit()
    old = datetime(2026, 1, 1)
    kit.file_con("OLD", frm=old, to=old)
    out = _ucs(kit, tmp_path, _csv("OLD"))
    assert "OLD" not in out


def test_legacy_mode_keeps_placeholder(tmp_path: Path) -> None:
    kit = Kit()
    kit.file_con("GEN_BAT_X")
    out = _ucs(kit, tmp_path, _csv("GEN_BAT_X"), rhs_period_resolution="legacy")
    assert "GEN_BAT_X_ge" not in out
    assert out["GEN_BAT_X"].expression.endswith("= 0")


def test_windowed_rhs_rows_helper() -> None:
    assert P._windowed_rhs_rows([1.0, 2.0], "=") == ("=", (1.0, 2.0), ())
    assert P._windowed_rhs_rows([1.0, None], "=") == (
        "<=",
        (1.0, BIG),
        (1.0, -BIG),
    )


def test_must_run_commit_window_is_enforced(tmp_path: Path) -> None:
    """``Σ status >= 1`` on [D 06:00, D+1 00:00]; RHS 0 at the start."""
    kit = UcKit()
    kit.db.horizon_start = DAY1
    gen = kit.obj("Generator", "G")
    con = kit.con("Commit_X", sense=1.0, rhs=0.0)
    mid = kit.sys_mid("Constraint", con)
    kit.data(mid, kit.p_rhs, 1.0, date_from=datetime(2026, 3, 9, 6), date_to=DAY2)
    kit.term("Generator", gen, con, "Units Generating Coefficient", 1.0)
    b = bundle(tmp_path, n_days=3)
    out = {
        u.name: u
        for u in P.extract_user_constraints(
            kit.db,
            b,
            emitted_names={
                "Generator": frozenset({"G"}),
                "Commitment": frozenset({"uc_G"}),
            },
        )
    }
    uc = out["Commit_X"]
    assert "status" in uc.expression and ">=" in uc.expression
    assert uc.active is not False
    on = [i + 1 for i, v in enumerate(uc.rhs_profile) if v == 1.0]
    # hours 7..48: 06:00 of day 1 through the whole of day 2 (midnight
    # date_to covers that day).
    assert on[0] == 7
    assert on[-1] == 48
    assert len(on) == 42


def _bat_con(kit: Kit, name: str, prop: str) -> None:
    """``battery(B).<charge|discharge> = RHS`` with a dated Data-File RHS."""
    bat = kit.obj("Battery", "B")
    oid = kit.con(name, sense=None, rhs=None)
    mid = kit.sys_mid("Constraint", oid)
    kit.data(mid, kit.p_rhs, 0.0, date_from=DAY1, date_to=DAY1, tags=[kit.df])
    kit.term("Battery", bat, oid, prop, 1.0)


def test_battery_schedule_free_by_default(tmp_path: Path) -> None:
    """--battery-schedules free: a fixed battery program is not formulated."""
    kit = Kit()
    _bat_con(kit, "LOAD_BAT_B", "Load Coefficient")
    out = _ucs(kit, tmp_path, _csv("LOAD_BAT_B"))
    rows = [u for n, u in out.items() if n.startswith("LOAD_BAT_B")]
    assert rows, "the program row is still emitted (inactive)"
    assert all(u.active is False for u in rows)


def test_battery_schedule_fixed_keeps_program(tmp_path: Path) -> None:
    """--battery-schedules fixed (legacy cen): the program stays active."""
    kit = Kit()
    _bat_con(kit, "GEN_BAT_B", "Generation Coefficient")
    out = _ucs(kit, tmp_path, _csv("GEN_BAT_B"), battery_schedules="fixed")
    rows = [u for n, u in out.items() if n.startswith("GEN_BAT_B")]
    assert rows and all(u.active is not False for u in rows)
    assert all("battery(" in u.expression for u in rows)


def test_battery_schedule_free_keeps_generator_schedule(tmp_path: Path) -> None:
    """Only battery programs are freed; a generator Data-File row stays."""
    kit = Kit()
    kit.file_con("GEN_FIX")
    out = _ucs(kit, tmp_path, _csv("GEN_FIX"))
    assert out["GEN_FIX"].active is not False


def test_battery_schedule_unknown_mode(tmp_path: Path) -> None:
    kit = Kit()
    with pytest.raises(ValueError, match="battery_schedules"):
        _ucs(kit, tmp_path, _csv("X"), battery_schedules="bogus")
