# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS ``t_data`` row resolution (``--plexos-row-resolution``).

Synthetic databases only.  The model ``RUN`` holds Scenario ``SC_ON``;
Scenario ``SC_OFF`` exists but is not in the model.  ``DF`` is a Data File
object and ``VAR`` a Variable: tags of those classes say where a value
comes from and never deactivate a row.

``plexos`` (default) semantics:

* a row tagged only with Scenarios outside the Model does not exist;
* a row tagged with an active Scenario replaces the base row;
* dated rows apply only inside their window, latest ``date_from`` wins;
* bands are respected.

``legacy`` reproduces the pre-fix picks (lowest ``data_id``, tag-blind
coefficients, any tag read as a Scenario).
"""

from __future__ import annotations

import json
import logging
import subprocess
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import pytest

from plexos2gtopt.entities import GeneratorSpec
from plexos2gtopt.main import make_parser
from plexos2gtopt.parsers import (
    _apply_scenario_commit_rows,
    _horizon_value,
    _index_coefficient_rows,
    _uc_optimality,
    extract_batteries,
    extract_case,
    resolve_include_in_st,
)
from plexos2gtopt.plexos2gtopt import convert_plexos_bundle
from plexos2gtopt.plexos_xml import ROW_RESOLUTION_MODES, PlexosDb
from plexos2gtopt.tests import horizon_fixture as fx
from plexos2gtopt.tests.cov_parsers_kit import DbKit, bundle

START = datetime(2026, 11, 7)


class _Kit:
    """A :class:`DbKit` with a Model, two Scenarios and source objects."""

    def __init__(self, mode: str = "plexos") -> None:
        self.k = DbKit()
        model = self.k.obj("Model", "RUN")
        self.on = self.k.obj("Scenario", "SC_ON")
        self.off = self.k.obj("Scenario", "SC_OFF")
        self.k.mem("Model", "Scenario", model, self.on, coll_name="Scenarios")
        self.df = self.k.obj("Data File", "DF")
        self.var = self.k.obj("Variable", "VAR")
        self.k.db.horizon_start = START
        self.k.db.row_resolution = mode

    def db(self) -> PlexosDb:
        return self.k.reset_indexes()


def _both(build: Any) -> dict[str, Any]:
    """``{mode: build(_Kit(mode))}`` for both modes."""
    return {mode: build(_Kit(mode)) for mode in ROW_RESOLUTION_MODES}


# ── scenario classification ──────────────────────────────────────────


def test_active_scenarios_come_from_the_model() -> None:
    kit = _Kit()
    assert kit.db().active_scenarios == {kit.on}


def test_tag_classes_split_scenarios_from_sources() -> None:
    kit = _Kit()
    gen = kit.k.obj("Generator", "G1")
    did = kit.k.sysprop("Generator", gen, "Max Capacity", 5.0, tags=[kit.df, kit.on])
    db = kit.db()
    assert db.scenario_tags(did) == [kit.on]
    assert db.source_tags(did) == [kit.df]


@pytest.mark.parametrize(
    ("tags", "plexos", "legacy"),
    [
        ([], 1, 1),
        (["on"], 0, 0),
        (["off"], 2, 2),
        (["df"], 1, 2),  # a Data File tag is not an inactive Scenario
        (["var"], 1, 2),
        (["df", "off"], 2, 2),
        (["df", "on"], 0, 0),
    ],
)
def test_row_tier_by_tag_class(tags: list[str], plexos: int, legacy: int) -> None:
    for mode, want in (("plexos", plexos), ("legacy", legacy)):
        kit = _Kit(mode)
        gen = kit.k.obj("Generator", "G1")
        ids = [getattr(kit, t) for t in tags]
        kit.k.sysprop("Generator", gen, "Max Capacity", 5.0, tags=ids)
        db = kit.db()
        assert db.row_tier(db.data_rows[-1]) == want, mode


# ── static_property ──────────────────────────────────────────────────


def _battery_cycles(kit: _Kit) -> float:
    bat = kit.k.obj("Battery", "B1")
    kit.k.sysprop("Battery", bat, "Max Cycles Day", 1.0, tags=[kit.off])
    kit.k.sysprop("Battery", bat, "Max Cycles Day", 10.0)
    return kit.db().static_property("Battery", bat, "Max Cycles Day")


def test_inactive_scenario_row_does_not_win_the_lowest_data_id() -> None:
    assert _both(_battery_cycles) == {"plexos": 10.0, "legacy": 1.0}


def _ramp_only_inactive(kit: _Kit) -> float:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Max Ramp Down", 0.4, tags=[kit.off])
    return kit.db().static_property("Generator", gen, "Max Ramp Down", default=-7.0)


def test_property_only_under_an_inactive_scenario_reads_the_default() -> None:
    assert _both(_ramp_only_inactive) == {"plexos": -7.0, "legacy": 0.4}


def _active_replaces_base(kit: _Kit) -> float:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Min Up Time", 4.0)
    kit.k.sysprop("Generator", gen, "Min Up Time", 6.0, tags=[kit.on])
    return kit.db().static_property("Generator", gen, "Min Up Time")


def test_active_scenario_row_replaces_the_base_row() -> None:
    assert _both(_active_replaces_base) == {"plexos": 6.0, "legacy": 4.0}


def _expired_window(kit: _Kit) -> float:
    ww = kit.k.obj("Waterway", "W1")
    kit.k.sysprop(
        "Waterway",
        ww,
        "Max Flow Penalty",
        3.6,
        date_from=START - timedelta(days=60),
        date_to=START - timedelta(days=30),
    )
    kit.k.sysprop("Waterway", ww, "Max Flow Penalty", -1.0)
    return kit.db().static_property("Waterway", ww, "Max Flow Penalty")


def test_expired_dated_row_does_not_apply() -> None:
    assert _both(_expired_window) == {"plexos": -1.0, "legacy": 3.6}


def _latest_date_from(kit: _Kit) -> float:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Min Down Time", 2.0)
    kit.k.sysprop(
        "Generator", gen, "Min Down Time", 3.0, date_from=START - timedelta(days=9)
    )
    kit.k.sysprop(
        "Generator", gen, "Min Down Time", 5.0, date_from=START - timedelta(days=1)
    )
    return kit.db().static_property("Generator", gen, "Min Down Time")


def test_latest_date_from_wins_over_older_and_undated_rows() -> None:
    assert _both(_latest_date_from) == {"plexos": 5.0, "legacy": 2.0}


def test_date_to_at_midnight_covers_that_whole_day() -> None:
    kit = _Kit()
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Min Up Time", 1.0)
    kit.k.sysprop("Generator", gen, "Min Up Time", 8.0, date_to=START)
    db = kit.db()
    db.horizon_start = START + timedelta(hours=5)
    assert db.static_property("Generator", gen, "Min Up Time") == 8.0


def test_source_tagged_row_is_kept() -> None:
    kit = _Kit()
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Max Capacity", 50.0, tags=[kit.df])
    assert kit.db().static_property("Generator", gen, "Max Capacity") == 50.0


def test_static_property_does_not_reorder_the_cached_rows() -> None:
    kit = _Kit()
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Max Capacity", 9.0)
    kit.k.sysprop("Generator", gen, "Max Capacity", 7.0)
    db = kit.db()
    mid = db.system_membership_id("Generator", gen)
    assert mid is not None
    rows = db.data_for(mid, db.data_rows[-1].property_id)
    rows.reverse()
    before = [r.data_id for r in rows]
    db.static_property("Generator", gen, "Max Capacity")
    assert [r.data_id for r in rows] == before


def test_band_one_is_read_and_other_bands_ignored() -> None:
    kit = _Kit()
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Heat Rate", 9.0, band=2)
    kit.k.sysprop("Generator", gen, "Heat Rate", 7.0)
    assert kit.db().static_property("Generator", gen, "Heat Rate") == 7.0


def test_ties_and_sentinels_are_summarised(caplog: pytest.LogCaptureFixture) -> None:
    kit = _Kit()
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Min Up Time", 3.0)
    kit.k.sysprop("Generator", gen, "Min Up Time", 4.0)
    kit.k.sysprop("Generator", gen, "Max Ramp Up", 1.0e30)
    db = kit.db()
    assert db.static_property("Generator", gen, "Min Up Time") == 3.0
    assert db.static_property("Generator", gen, "Max Ramp Up", default=-2.0) == -2.0
    with caplog.at_level(logging.WARNING, logger="plexos2gtopt.plexos_xml"):
        db.log_row_resolution_summary()
    text = caplog.text
    assert "several live rows tie" in text and "Generator.G1.Min Up Time" in text
    assert "sentinel" in text and "Generator.G1.Max Ramp Up" in text


# ── bands ────────────────────────────────────────────────────────────


def _bands(kit: _Kit) -> list[tuple[int, float]]:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Offer Price", 10.0)
    kit.k.sysprop("Generator", gen, "Offer Price", 99.0, band=2, tags=[kit.off])
    kit.k.sysprop("Generator", gen, "Offer Price", 20.0, band=3)
    kit.k.sysprop("Generator", gen, "Offer Price", 25.0, band=3, tags=[kit.on])
    return kit.db().band_values("Generator", gen, "Offer Price")


def test_band_values_resolve_each_band() -> None:
    assert _both(_bands) == {
        "plexos": [(1, 10.0), (3, 25.0)],
        "legacy": [(1, 10.0), (2, 99.0), (3, 20.0)],
    }


# ── hourly profile of a dated in-horizon override ────────────────────


def test_dated_override_covering_day_two_gives_a_profile() -> None:
    kit = _Kit()
    bat = kit.k.obj("Battery", "B1")
    kit.k.sysprop("Battery", bat, "Max Cycles Day", 1.0)
    kit.k.sysprop(
        "Battery",
        bat,
        "Max Cycles Day",
        2.0,
        date_from=START + timedelta(days=1),
        date_to=START + timedelta(days=1),
    )
    db = kit.db()
    prof = db.static_property_profile("Battery", bat, "Max Cycles Day", 72)
    assert prof == (1.0,) * 24 + (2.0,) * 24 + (1.0,) * 24
    db.row_resolution = "legacy"
    assert not db.static_property_profile("Battery", bat, "Max Cycles Day", 72)


def test_undated_property_has_no_profile() -> None:
    kit = _Kit()
    bat = kit.k.obj("Battery", "B1")
    kit.k.sysprop("Battery", bat, "Max Cycles Day", 1.0)
    assert not kit.db().static_property_profile("Battery", bat, "Max Cycles Day", 48)


def _battery_db(kit: _Kit, *, dated_capacity: bool) -> PlexosDb:
    node = kit.k.obj("Node", "N1")
    bat = kit.k.obj("Battery", "B1")
    kit.k.rel("Battery", bat, "Node", node, coll_name="Nodes")
    for pname, val in (("Max Power", 10.0), ("Capacity", 40.0)):
        kit.k.sysprop("Battery", bat, pname, val)
    kit.k.sysprop("Battery", bat, "Max Cycles Day", 1.0)
    kit.k.sysprop(
        "Battery", bat, "Max Cycles Day", 2.0, date_from=START + timedelta(days=1)
    )
    if dated_capacity:
        kit.k.sysprop(
            "Battery",
            bat,
            "Capacity",
            20.0,
            date_from=START + timedelta(days=1),
            date_to=START + timedelta(days=1),
        )
    return kit.db()


def test_battery_takes_dated_cycles_and_capacity(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    db = _battery_db(_Kit(), dated_capacity=True)
    with caplog.at_level(logging.WARNING):
        (spec,) = extract_batteries(db, bundle(tmp_path, n_days=3))
    assert spec.max_cycles_day == 2.0
    assert "Max Cycles Day varies" in caplog.text
    assert spec.emax == 40.0
    assert spec.emax_profile == (40.0,) * 24 + (20.0,) * 24 + (40.0,) * 24

    legacy = _battery_db(_Kit("legacy"), dated_capacity=True)
    (old,) = extract_batteries(legacy, bundle(tmp_path / "l", n_days=3))
    assert old.max_cycles_day == 1.0
    assert old.emax_profile == ()


# ── constraint coefficients / RHS ────────────────────────────────────


def _coefficients(kit: _Kit) -> dict[str, float]:
    k = kit.k
    con = k.obj("Constraint", "UC1")
    g1 = k.obj("Generator", "G1")
    g2 = k.obj("Generator", "G2")
    g3 = k.obj("Generator", "G3")
    coll = k.coll("Generator", "Constraint", "Constraints")
    pid = k.prop(coll, "Generation Coefficient")
    k.data(k.mem("Generator", "Constraint", g1, con, coll_name="Constraints"), pid, 1)
    m2 = k.mem("Generator", "Constraint", g2, con, coll_name="Constraints")
    k.data(m2, pid, -1.0, tags=[kit.off])
    m3 = k.mem("Generator", "Constraint", g3, con, coll_name="Constraints")
    k.data(m3, pid, 0.17)
    k.data(m3, pid, 0.18, tags=[kit.on])
    db = kit.db()
    per = _index_coefficient_rows(db, coll, pid, db.object_by_id(), START)
    return dict(per[con])


def test_coefficients_drop_inactive_rows_and_take_the_active_scenario() -> None:
    assert _both(_coefficients) == {
        "plexos": {"G1": 1.0, "G3": 0.18},
        "legacy": {"G1": 1.0, "G2": -1.0, "G3": 0.17},
    }


def test_rhs_keeps_a_data_file_tagged_row() -> None:
    """Base 5 plus a Data File row: both are live (min = the RHS rule)."""
    for mode, want in (("plexos", 3.0), ("legacy", 3.0)):
        kit = _Kit(mode)
        con = kit.k.obj("Constraint", "UC1")
        kit.k.sysprop("Constraint", con, "RHS", 5.0)
        kit.k.sysprop("Constraint", con, "RHS", 3.0, tags=[kit.df])
        db = kit.db()
        rows = db.data_rows[-2:]
        kept = [r for r in rows if db.row_tier(r) < 2]
        assert len(kept) == (2 if mode == "plexos" else 1)
        assert _horizon_value(rows, START, prefer_min=True, db=db) == want


def test_horizon_value_expired_fallback_is_noted() -> None:
    kit = _Kit()
    con = kit.k.obj("Constraint", "UC1")
    kit.k.sysprop("Constraint", con, "RHS", 7.0, date_to=START - timedelta(days=3))
    db = kit.db()
    assert _horizon_value(db.data_rows[-1:], START, db=db, label="UC1.RHS") == 7.0
    assert "UC1.RHS" in next(iter(db._notes.values()))  # pylint: disable=protected-access


def test_horizon_value_inactive_only_rows_have_no_value() -> None:
    kit = _Kit()
    con = kit.k.obj("Constraint", "UC1")
    kit.k.sysprop("Constraint", con, "RHS", 7.0, tags=[kit.off])
    db = kit.db()
    assert _horizon_value(db.data_rows[-1:], START, db=db) is None
    db.row_resolution = "legacy"
    assert _horizon_value(db.data_rows[-1:], START, db=db) == 7.0


def test_include_in_st_ignores_source_tags() -> None:
    """A Data-File-tagged ``0`` is a base row in ``plexos`` (excludes)."""
    out = {}
    for mode in ROW_RESOLUTION_MODES:
        kit = _Kit(mode)
        con = kit.k.obj("Constraint", "UC1")
        kit.k.sysprop("Constraint", con, "Include in ST Schedule", 0.0, tags=[kit.df])
        db = kit.db()
        out[mode] = resolve_include_in_st(db, db.data_rows[-1:], db.active_scenarios)
    assert out == {"plexos": False, "legacy": True}


def _uco(kit: _Kit) -> int | None:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Unit Commitment Optimality", 0.0, tags=[kit.var])
    kit.k.sysprop("Generator", gen, "Unit Commitment Optimality", 1.0, tags=[kit.off])
    db = kit.db()
    return _uc_optimality(db, gen, db.active_scenarios)


def test_uc_optimality_source_tag_is_not_a_scenario() -> None:
    assert _both(_uco) == {"plexos": 0, "legacy": None}


# ── Commit: active-Scenario static row over the Data File series ────


def _commit(kit: _Kit) -> dict[str, list[float]]:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Commit", -1.0, tags=[kit.df])
    kit.k.sysprop("Generator", gen, "Commit", 1.0, tags=[kit.on])
    spec = GeneratorSpec(object_id=gen, name="G1", bus_name="N1")
    return _apply_scenario_commit_rows(kit.db(), (spec,), {"G1": [-1.0] * 24}, 24)


def test_active_scenario_commit_overrides_the_csv() -> None:
    assert _both(_commit) == {
        "plexos": {"G1": [1.0] * 24},
        "legacy": {"G1": [-1.0] * 24},
    }


# ── option plumbing / end to end ─────────────────────────────────────


def test_cli_option_default_and_choices() -> None:
    parser = make_parser()
    args = parser.parse_args(["-i", "x"])
    assert args.plexos_row_resolution == "plexos"
    args = parser.parse_args(["-i", "x", "--plexos-row-resolution", "legacy"])
    assert args.plexos_row_resolution == "legacy"
    with pytest.raises(SystemExit):
        parser.parse_args(["-i", "x", "--plexos-row-resolution", "bogus"])


def test_extract_case_rejects_unknown_mode(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="row_resolution"):
        extract_case(bundle(tmp_path), row_resolution="bogus")


def _tag_battery_rows(k: DbKit) -> None:
    """A Model, two Scenarios and Scenario-tagged ``BAT1`` cycle rows.

    The mini bundle's untagged ``Max Cycles Day = 1`` (lowest ``data_id``)
    becomes ``0.5`` tagged with the inactive Scenario; an untagged ``1.5``
    and an active-Scenario ``2`` follow.  ``plexos`` -> 2, ``legacy`` ->
    0.5 (both below the writer's reachable 3 cycles/day).
    """
    model = k.obj("Model", "RUN")
    on = k.obj("Scenario", "SC_ON")
    off = k.obj("Scenario", "SC_OFF")
    k.mem("Model", "Scenario", model, on, coll_name="Scenarios")
    bat = next(o.object_id for o in k.db.objects if o.name == "BAT1")
    pid = k.prop(k.coll("System", "Battery", "Batteries"), "Max Cycles Day")
    mid = k.sys_mid("Battery", bat)
    first = next(
        r for r in k.db.data_rows if r.membership_id == mid and r.property_id == pid
    )
    first.value = 0.5
    k.db.tag_for_data[first.data_id] = [off]
    k.sysprop("Battery", bat, "Max Cycles Day", 1.5)
    k.sysprop("Battery", bat, "Max Cycles Day", 2.0, tags=[on])


def _convert(tmp_path: Path, mode: str) -> dict[str, Any]:
    root = tmp_path / "bundle"
    if not root.exists():
        fx.write_bundle(root, fx.build(_tag_battery_rows))
    out = tmp_path / mode
    options: dict[str, Any] = {
        "input_bundle": root,
        "output_dir": out,
        "output_file": out / "mini.json",
        "horizon_mode": "hourly",
        "horizon_days": 1,
        "lp_relax": True,
        "run_check": False,
        "plexos_row_resolution": mode,
    }
    assert convert_plexos_bundle(options) == 0
    return json.loads((out / "mini.json").read_text())


def _bat1(planning: dict[str, Any]) -> dict[str, Any]:
    return next(b for b in planning["system"]["battery_array"] if b["name"] == "BAT1")


def test_e2e_scenario_tagged_battery_rows(tmp_path: Path) -> None:
    plexos = _convert(tmp_path, "plexos")
    legacy = _convert(tmp_path, "legacy")
    assert _bat1(plexos).get("max_cycles_day") == pytest.approx(2.0)
    assert _bat1(legacy).get("max_cycles_day") == pytest.approx(0.5)


def test_e2e_solve_plexos_mode(tmp_path: Path) -> None:
    """Optional LP solve of the converted mini case (HiGHS; never CLP)."""
    from gtopt_shared.testing.roundtrip import (  # pylint: disable=import-outside-toplevel
        gtopt_binary,
    )

    binary = gtopt_binary()
    if binary is None:
        pytest.skip("gtopt binary not available (set GTOPT_BIN)")
    _convert(tmp_path, "plexos")
    proc = subprocess.run(
        [binary, "mini.json", "--solver", "highs", "-d", "res"],
        cwd=tmp_path / "plexos",
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, (proc.stdout + proc.stderr)[-4000:]


def _uco_base_and_active(kit: _Kit) -> int | None:
    gen = kit.k.obj("Generator", "G1")
    kit.k.sysprop("Generator", gen, "Unit Commitment Optimality", 0.0)
    kit.k.sysprop("Generator", gen, "Unit Commitment Optimality", 2.0, tags=[kit.on])
    db = kit.db()
    return _uc_optimality(db, gen, db.active_scenarios)


def test_uc_optimality_active_scenario_wins_in_both_modes() -> None:
    assert _both(_uco_base_and_active) == {"plexos": 2, "legacy": 2}


def test_commit_rows_without_scenario_or_property_are_untouched() -> None:
    kit = _Kit()
    g1 = kit.k.obj("Generator", "G1")
    g2 = kit.k.obj("Generator", "G2")
    specs = tuple(
        GeneratorSpec(object_id=g, name=n, bus_name="N1")
        for g, n in ((g1, "G1"), (g2, "G2"))
    )
    csv = {"G1": [0.0] * 24}
    # No ``Commit`` property at all.
    assert _apply_scenario_commit_rows(kit.db(), specs, csv, 24) is csv
    kit.k.sysprop("Generator", g1, "Commit", 1.0)  # base row only
    # G2: active-Scenario 1 from hour 12 (date window), no CSV row.
    kit.k.sysprop(
        "Generator",
        g2,
        "Commit",
        1.0,
        tags=[kit.on],
        date_from=START + timedelta(hours=12),
    )
    out = _apply_scenario_commit_rows(kit.db(), specs, csv, 24)
    assert out["G1"] == [0.0] * 24
    assert out["G2"] == [-1.0] * 12 + [1.0] * 12


def test_horizon_value_tie_is_noted() -> None:
    kit = _Kit()
    con = kit.k.obj("Constraint", "UC1")
    kit.k.sysprop("Constraint", con, "Sense", 1.0)
    kit.k.sysprop("Constraint", con, "Sense", -1.0)
    db = kit.db()
    assert _horizon_value(db.data_rows[-2:], START, db=db, label="UC1.Sense") == 1.0
    notes = db._notes  # pylint: disable=protected-access
    assert any("UC1.Sense" in v for v in notes.values())


def test_horizon_value_only_sentinels_is_none() -> None:
    kit = _Kit()
    con = kit.k.obj("Constraint", "UC1")
    kit.k.sysprop("Constraint", con, "Penalty Price", 1.0e30)
    db = kit.db()
    assert _horizon_value(db.data_rows[-1:], START, db=db) is None
