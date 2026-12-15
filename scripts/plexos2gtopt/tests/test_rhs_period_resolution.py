# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Scenario / Data File resolution of Constraint RHS-period rows.

Synthetic reproduction of the CEN PCP ``Diesel_*`` constraints
(``RHS Day = 0`` tagged with the ``Diesel_stock`` Data File and, for most
of them, an inactive Scenario): PLEXOS formulates only the constraints
that have a row in the Data File, with RHS = file value x 1000 / day.
See :mod:`plexos2gtopt._rhs_period`.
"""

from __future__ import annotations

import logging
from datetime import datetime
from pathlib import Path

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt._empty_uc import drop_empty_user_constraints
from plexos2gtopt._rhs_period import RhsPeriodResolver
from plexos2gtopt.entities import UserConstraintSpec
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle

_CSV = (
    "NAME,YEAR,MONTH,DAY,PERIOD,Value\n"
    "D_WITHROW,2026,11,8,1,0.08\n"
    "D_WITHROW,2026,11,9,1,10\n"
    "D_WITHROW,2026,11,10,1,12\n"
    "E_DAY,2026,11,9,1,3\n"
    "E_DAY,2026,11,10,1,4\n"
    "H_HOUR,2026,11,9,1,50\n"
    "H_HOUR,2026,11,9,13,60\n"
    "D_SCEN_OFF,2026,11,9,1,10\n"
)


class Kit(DbKit):
    """Constraints with tagged ``RHS Day`` rows, a Model and a Data File."""

    def __init__(self) -> None:
        super().__init__()
        self.db.horizon_start = datetime(2026, 11, 9)
        self.sys_coll = self.coll("System", "Constraint", "Constraints")
        self.p_sense = self.prop(self.sys_coll, "Sense")
        self.p_rhs = self.prop(self.sys_coll, "RHS")
        model = self.obj("Model", "PRGdia_Full_Definitivo")
        self.s_on = self.obj("Scenario", "S_ON")
        self.s_off = self.obj("Scenario", "Escenario_Desactivador")
        self.mem("Model", "Scenario", model, self.s_on, coll_name="Scenarios")
        self.df = self.obj("Data File", "Diesel_stock")
        df_coll = self.coll("System", "Data File", "Data Files")
        self.data(
            self.sys_mid("Data File", self.df),
            self.prop(df_coll, "Filename"),
            0.0,
            text="Data\\Diesel_stock.csv",
        )
        self.fuel = self.obj("Fuel", "Diesel")
        self.gen = self.obj("Generator", "KELAR_DIE")
        self.mem("Generator", "Fuel", self.gen, self.fuel, coll_name="Fuels")

    def con(  # pylint: disable=too-many-arguments
        self,
        name: str,
        prop: str,
        value: float,
        tags: list[int],
        *,
        fuel: bool = True,
    ) -> int:
        """A ``<=`` constraint with one tagged RHS-period row."""
        oid = self.obj("Constraint", name)
        mid = self.sys_mid("Constraint", oid)
        self.data(mid, self.p_sense, -1.0)
        self.data(mid, self.prop(self.sys_coll, prop), value, tags=tags)
        if fuel:
            self.rel(
                "Fuel",
                self.fuel,
                "Constraint",
                oid,
                "Constraints",
                {"Offtake Coefficient": 1.0},
            )
        else:
            self.rel(
                "Generator",
                self.gen,
                "Constraint",
                oid,
                "Constraints",
                {"Generation Coefficient": 1.0},
            )
        return oid


def _ucs(
    kit: Kit, tmp_path: Path, csv: bool = True, **kw: object
) -> dict[str, UserConstraintSpec]:
    b = bundle(tmp_path, {"Diesel_stock.csv": _CSV} if csv else {}, n_days=2)
    out = P.extract_user_constraints(
        kit.db,
        b,
        heat_rate_by_gen={"KELAR_DIE": 1.0},
        pmax_profiles_by_gen={"KELAR_DIE": (100.0,) * 48},
        **kw,  # type: ignore[arg-type]
    )
    return {u.name: u for u in out}


def _diesel_kit() -> Kit:
    kit = Kit()
    # Kelar: Data File + inactive scenario, no CSV row -> not formulated.
    kit.con("D_KELAR", "RHS Day", 0.0, [kit.df, kit.s_off])
    # Data File + inactive scenario but WITH a CSV row: still inactive.
    kit.con("D_SCEN_OFF", "RHS Day", 0.0, [kit.df, kit.s_off])
    # Data File only, CSV row -> file value x 1000 per day.
    kit.con("D_WITHROW", "RHS Day", 0.0, [kit.df])
    # Data File only, no CSV row -> not formulated.
    kit.con("D_NOROW", "RHS Day", 0.0, [kit.df])
    # Active scenario, no Data File -> static value.
    kit.con("D_SCEN_ON", "RHS Day", 5.0, [kit.s_on])
    return kit


def test_scenario_and_data_file_filtering(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """Only rows applying to the Model and with a Data File row survive."""
    kit = _diesel_kit()
    with caplog.at_level(logging.INFO):
        out = _ucs(kit, tmp_path)
    assert "D_KELAR" not in out
    assert "D_SCEN_OFF" not in out
    assert "D_NOROW" not in out
    assert "D_WITHROW" in out and "D_SCEN_ON" in out
    assert "D_NOROW: RHS Day Data File Data\\Diesel_stock.csv has no row" in (
        caplog.text
    )
    assert "D_KELAR: RHS Day row" in caplog.text


def test_data_file_value_and_multiplier(tmp_path: Path) -> None:
    """Fuel-offtake RHS Day: file value (per day) x 1000 / 24 per hour."""
    out = _ucs(_diesel_kit(), tmp_path)
    # 10 x 1000 = 10000 is the MW "no limit" sentinel value, but a daily
    # fuel budget is a real cap: never an inactive ``0 <= 0`` stub.
    assert out["D_WITHROW"].active is not False
    assert out["D_WITHROW"].expression.endswith("<= 10000")
    prof = out["D_WITHROW"].rhs_profile
    assert len(prof) == 48
    assert prof[0] == pytest.approx(10.0 * 1000.0 / 24.0)
    assert prof[23] == pytest.approx(10.0 * 1000.0 / 24.0)
    assert prof[24] == pytest.approx(12.0 * 1000.0 / 24.0)
    # Static (non-file) RHS Day keeps the scalar x 1000 / 24.
    assert out["D_SCEN_ON"].rhs_profile[0] == pytest.approx(5.0 * 1000.0 / 24.0)


def test_legacy_mode_keeps_static_rows(tmp_path: Path) -> None:
    """``legacy`` reproduces the pre-fix ``<= 0`` rows."""
    out = _ucs(_diesel_kit(), tmp_path, rhs_period_resolution="legacy")
    assert "D_KELAR" in out and "D_NOROW" in out
    # legacy keeps the MW-sentinel stub for a 10000 daily fuel budget
    legacy_kit = Kit()
    legacy_kit.con("D_TENK", "RHS Day", 10.0, [])
    stub = _ucs(legacy_kit, tmp_path, rhs_period_resolution="legacy")["D_TENK"]
    assert stub.active is False and stub.expression == "0 <= 0"
    assert out["D_KELAR"].expression.endswith("<= 0")
    assert out["D_WITHROW"].expression.endswith("<= 0")


def test_legacy_nolimit_stub_not_written(tmp_path: Path) -> None:
    """The legacy no-limit stub (``0 <= 0``) is dropped before the
    writer like any other constant row; the real legacy rows stay."""
    out = _ucs(_diesel_kit(), tmp_path, rhs_period_resolution="legacy")
    stub_kit = Kit()
    stub_kit.con("D_TENK", "RHS Day", 10.0, [])
    out.update(_ucs(stub_kit, tmp_path, rhs_period_resolution="legacy"))
    kept, dropped = drop_empty_user_constraints(out.values())
    assert "D_TENK" in {d.name for d in dropped}
    assert not any(d.infeasible for d in dropped)
    kept_names = {uc.name for uc in kept}
    assert "D_TENK" not in kept_names
    assert {"D_KELAR", "D_WITHROW"} <= kept_names


def test_bad_mode_rejected(tmp_path: Path) -> None:
    """An unknown resolution mode raises."""
    with pytest.raises(ValueError, match="rhs_period_resolution"):
        _ucs(_diesel_kit(), tmp_path, rhs_period_resolution="bogus")


def test_missing_data_file_keeps_static_value(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """A Data File absent from the bundle warns and keeps the static row."""
    kit = Kit()
    kit.con("D_WITHROW", "RHS Day", 7.0, [kit.df])
    with caplog.at_level(logging.WARNING):
        out = _ucs(kit, tmp_path, csv=False)
    assert "not in the bundle" in caplog.text
    assert out["D_WITHROW"].rhs_profile[0] == pytest.approx(7.0 * 1000.0 / 24.0)


def test_pattern_data_file_without_object_row(tmp_path: Path) -> None:
    """A ``NAME,PATTERN,VALUE`` Data File is parsed: no row for the object
    means no value, as for a long file (PLEXOS does not formulate it)."""
    kit = Kit()
    kit.con("D_NOROW", "RHS Day", 7.0, [kit.df])
    b = bundle(
        tmp_path, {"Diesel_stock.csv": 'NAME,PATTERN,VALUE\nX,"H1-24",5\n'}, n_days=2
    )
    out = P.extract_user_constraints(
        kit.db,
        b,
        heat_rate_by_gen={"KELAR_DIE": 1.0},
        pmax_profiles_by_gen={"KELAR_DIE": (100.0,) * 48},
    )
    assert "D_NOROW" not in {u.name for u in out}


def test_pattern_data_file_res_requirement(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """``Res_Requirement.csv``-style RHS (CSF/CTF_*MinProvision): the day
    type of each horizon day from a DATE-ALIGNED ``Res_Timeslice.csv``
    (it opens the day before the 2026-11-09 horizon), never a static
    fallback."""
    kit = Kit()
    kit.con("X", "RHS Hour", 130.0, [kit.df], fuel=False)
    b = bundle(
        tmp_path,
        {
            "Diesel_stock.csv": (
                'NAME,PATTERN,VALUE\nX,"A,H1-24",11\nX,"B,H1-24",22\n'
                'X,"B,H2",23\nY,"A,H1-24",9\nY,"B,H1-24",9\n'
            ),
            "Res_Timeslice.csv": (
                "YEAR,MONTH,DAY,A,B\n2026,11,8,-1,0\n2026,11,9,0,-1\n2026,11,10,-1,0\n"
            ),
        },
        n_days=2,
    )
    with caplog.at_level(logging.INFO):
        out = P.extract_user_constraints(
            kit.db,
            b,
            heat_rate_by_gen={"KELAR_DIE": 1.0},
            pmax_profiles_by_gen={"KELAR_DIE": (100.0,) * 48},
        )
    (uc,) = [u for u in out if u.name == "X"]
    assert uc.rhs_profile[0] == pytest.approx(22.0)  # 11-09 = B, not A
    assert uc.rhs_profile[1] == pytest.approx(23.0)
    assert uc.rhs_profile[24] == pytest.approx(11.0)  # 11-10 = A
    assert uc.rhs_profile[25] == pytest.approx(11.0)
    assert uc.rhs_profile[2] == pytest.approx(22.0)
    assert "timeslice-pattern Data File" in caplog.text
    assert "using the static value" not in caplog.text


def test_daily_energy_rhs_day_from_data_file(tmp_path: Path) -> None:
    """Generation LHS + Data-File RHS Day: per-day profile x 1000 (GWh)."""
    kit = Kit()
    kit.con("E_DAY", "RHS Day", 0.0, [kit.df], fuel=False)
    out = _ucs(kit, tmp_path)
    uc = out["E_DAY"]
    assert uc.daily_sum
    assert uc.rhs_profile[:24] == tuple([3000.0] * 24)
    assert uc.rhs_profile[24:48] == tuple([4000.0] * 24)


def test_rhs_hour_from_data_file(tmp_path: Path) -> None:
    """A Data-File RHS Hour becomes an hourly profile (no scale)."""
    kit = Kit()
    kit.con("H_HOUR", "RHS Hour", 0.0, [kit.df], fuel=False)
    out = _ucs(kit, tmp_path)
    prof = out["H_HOUR"].rhs_profile
    assert prof[0] == pytest.approx(50.0)
    assert prof[11] == pytest.approx(50.0)
    assert prof[12] == pytest.approx(60.0)


def test_rhs_week_inactive_scenario_dropped(tmp_path: Path) -> None:
    """RHS Week tagged only with an inactive Scenario is not formulated."""
    kit = Kit()
    kit.con("W_OFF", "RHS Week", 1.0, [kit.s_off], fuel=False)
    kit.con("W_ON", "RHS Week", 1.0, [kit.s_on], fuel=False)
    out = _ucs(kit, tmp_path)
    assert "W_OFF" not in out
    assert "W_ON" in out
    assert "W_OFF" in _ucs(kit, tmp_path, rhs_period_resolution="legacy")


def test_rhs_custom_inactive_scenario_dropped(tmp_path: Path) -> None:
    """RHS Custom tagged only with an inactive Scenario is not formulated."""
    kit = Kit()
    kit.con("C_OFF", "RHS Custom", 1.0, [kit.s_off])
    assert "C_OFF" not in _ucs(kit, tmp_path)


def test_resolver_direct(tmp_path: Path) -> None:
    """The resolver alone: hourly series, unformulated flag, cache, legacy."""
    kit = _diesel_kit()
    b = bundle(tmp_path, {"Diesel_stock.csv": _CSV})
    res = RhsPeriodResolver(
        kit.db, b, kit.db.active_scenario_ids(), datetime(2026, 11, 9).date(), 48
    )
    coll = kit.db.collection_for("System", "Constraint")
    assert coll is not None
    pid = kit.db.property_by_name(coll.collection_id, "RHS Day")
    assert pid is not None
    by_name = {o.name: o.object_id for o in kit.db.objects_of_class("Constraint")}

    def rows(name: str) -> list:  # type: ignore[type-arg]
        mid = kit.db.system_membership_id("Constraint", by_name[name])
        assert mid is not None
        return kit.db.data_for(mid, pid)

    ok = res.resolve(rows("D_WITHROW"), "D_WITHROW", "RHS Day")
    assert [r.value for r in ok.rows] == [10.0]
    assert ok.hourly is not None and ok.hourly[24] == 12.0
    # second call is served from the cache
    assert res.resolve(rows("D_WITHROW"), "D_WITHROW", "RHS Day").hourly
    off = res.resolve(rows("D_KELAR"), "D_KELAR", "RHS Day")
    assert off.unformulated and not off.rows
    assert not res.resolve([], "X", "RHS Day").unformulated
    legacy = RhsPeriodResolver(kit.db, b, set(), None, 24, mode="legacy")
    assert legacy.resolve(rows("D_KELAR"), "D_KELAR", "RHS Day").rows
    none_bundle = RhsPeriodResolver(kit.db, None, set(), None, 24)
    assert none_bundle.resolve(rows("D_NOROW"), "D_NOROW", "RHS Day").rows


def test_res_requirement_helpers(tmp_path: Path) -> None:
    from datetime import date  # pylint: disable=import-outside-toplevel

    from plexos2gtopt._res_requirement import (  # pylint: disable=import-outside-toplevel
        _parse_res_timeslice_csv,
        res_requirement_names,
    )

    long_f = tmp_path / "l.csv"
    long_f.write_text("NAME,YEAR,MONTH,DAY,PERIOD,VALUE\nX,2026,1,1,1,1\n")
    assert not res_requirement_names(long_f)
    ts = tmp_path / "ts.csv"
    ts.write_text("YEAR,MONTH,DAY,A,B\n2026,1,1,-1,0\nx,1,2,0,-1\n2026,1,3,0,1\n")
    assert _parse_res_timeslice_csv(ts, n_days=3, start=date(2026, 1, 2)) == [
        "",
        "B",
        "",
    ]


def test_pattern_data_file_without_timeslice(tmp_path: Path) -> None:
    """A day-type term with no timeslice definition file is an error, never
    a silent static fallback."""
    from plexos2gtopt._timeslice_pattern import (  # pylint: disable=import-outside-toplevel
        PatternError,
    )

    kit = Kit()
    kit.con("X", "RHS Hour", 130.0, [kit.df], fuel=False)
    b = bundle(
        tmp_path, {"Diesel_stock.csv": 'NAME,PATTERN,VALUE\nX,"A,H1",11\n'}, n_days=2
    )
    with pytest.raises(PatternError, match="unresolved timeslice pattern"):
        P.extract_user_constraints(
            kit.db,
            b,
            heat_rate_by_gen={"KELAR_DIE": 1.0},
            pmax_profiles_by_gen={"KELAR_DIE": (100.0,) * 48},
        )
