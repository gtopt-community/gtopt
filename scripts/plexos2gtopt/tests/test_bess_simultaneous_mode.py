# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--bess-simultaneous-mode``: PLEXOS Battery ``Simultaneous Charge and
Discharge`` (-1 = yes, 0 = no) -> gtopt charge/discharge exclusivity.

Fixture: the synthetic CEN model of :mod:`.test_lng_inflexible_hydro_bess`
plus three PLEXOS ``Battery`` objects on node ``N1``: ``BAT_NO`` (property
0, simultaneity forbidden -- every real CEN PCP battery), ``BAT_YES``
(-1, allowed) and ``BAT_UNSET`` (no row).
"""

from __future__ import annotations

import logging
from pathlib import Path

import pytest

from plexos2gtopt import gtopt_writer as W
from plexos2gtopt import main as main_module
from plexos2gtopt import parsers as P
from plexos2gtopt.entities import BatterySpec
from plexos2gtopt.main import make_parser
from plexos2gtopt.tests.test_cli_and_loader import _make_dir_bundle
from plexos2gtopt.tests.test_lng_inflexible_hydro_bess import Model, _tank_bundle

PROP = "Simultaneous Charge and Discharge"


def _model() -> Model:
    kit = Model()
    for name, flag in (("BAT_NO", 0.0), ("BAT_YES", -1.0), ("BAT_UNSET", None)):
        oid = kit.obj("Battery", name)
        kit.mem("Battery", "Node", oid, kit.n1, coll_name="Nodes")
        kit.sysprop("Battery", oid, "Capacity", 100.0)
        kit.sysprop("Battery", oid, "Max Power", 50.0)
        kit.sysprop("Battery", oid, "Charge Efficiency", 95.0)
        kit.sysprop("Battery", oid, "Discharge Efficiency", 95.0)
        if flag is not None:
            kit.sysprop("Battery", oid, PROP, flag)
    return kit


def test_extract_batteries_reads_property(tmp_path: Path) -> None:
    kit = _model()
    got = {b.name: b for b in P.extract_batteries(kit.db, _tank_bundle(tmp_path))}
    assert got["BAT_NO"].simultaneous_allowed is False
    assert got["BAT_YES"].simultaneous_allowed is True
    assert got["BAT_UNSET"].simultaneous_allowed is None
    assert all(b.exclusive_mode == "" for b in got.values())


def _bat(name: str, allowed: bool | None, **kw: object) -> BatterySpec:
    return BatterySpec(
        object_id=1,
        name=name,
        bus_name="N1",
        simultaneous_allowed=allowed,
        **kw,  # type: ignore[arg-type]
    )


@pytest.mark.parametrize("mode", ["commitment", "envelope"])
def test_apply_mode_tags_only_forbidden(
    mode: str, caplog: pytest.LogCaptureFixture
) -> None:
    bats = (
        _bat("A", False),
        _bat("B", True),
        _bat("C", None),
        _bat("D", False, out_of_service=True),
    )
    with caplog.at_level(logging.INFO, logger=P.logger.name):
        out = P.apply_bess_simultaneous_mode(bats, mode)
    assert [b.exclusive_mode for b in out] == [mode, "", "", ""]
    assert f"mapped to {mode}" in caplog.text


def test_apply_mode_ignore_and_unknown(caplog: pytest.LogCaptureFixture) -> None:
    bats = (_bat("A", False),)
    assert P.apply_bess_simultaneous_mode(bats, "ignore") is bats
    with caplog.at_level(logging.INFO, logger=P.logger.name):
        assert P.apply_bess_simultaneous_mode((_bat("B", True),), "commitment")[
            0
        ] == _bat("B", True)
    assert "mapped to" not in caplog.text
    with pytest.raises(ValueError, match="bess_simultaneous_mode"):
        P.apply_bess_simultaneous_mode(bats, "bogus")


def test_extract_case_rejects_unknown_mode(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="bess_simultaneous_mode"):
        P.extract_case(_tank_bundle(tmp_path), bess_simultaneous_mode="bogus")


@pytest.mark.parametrize("mode", ["ignore", "commitment", "envelope"])
def test_extract_case_and_planning(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, mode: str
) -> None:
    """End to end: only BAT_NO is tagged; the planning carries the
    matching Battery / model option fields.  ``*_Uniq`` rows are not
    involved (they are thermal configuration rows in CEN PCP)."""
    kit = _model()
    monkeypatch.setattr(P, "load_xml", lambda _p: kit.db)
    monkeypatch.delenv("GTOPT_DROP_BATTERIES", raising=False)
    case = P.extract_case(_tank_bundle(tmp_path), bess_simultaneous_mode=mode)
    modes = {b.name: b.exclusive_mode for b in case.batteries}
    tagged = "" if mode == "ignore" else mode
    assert modes == {"BAT_NO": tagged, "BAT_YES": "", "BAT_UNSET": "", "BAT_X": ""}

    entries = {e["name"]: e for e in W.build_battery_array(case.batteries)}
    commit = mode == "commitment"
    assert entries["BAT_NO"].get("commitment", False) is commit
    assert entries["BAT_NO"].get("exclusive_charge_discharge", False) is commit
    for name in ("BAT_YES", "BAT_UNSET", "BAT_X"):
        assert "exclusive_charge_discharge" not in entries[name]

    planning = W.build_planning(case, name="simul")
    mopts = planning["options"]["model_options"]
    assert mopts.get("battery_energy_envelope", False) is (mode == "envelope")


def test_cli_bess_simultaneous_mode(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    parser = make_parser()
    assert parser.parse_args(["-i", "x"]).bess_simultaneous_mode == "ignore"
    with pytest.raises(SystemExit):
        parser.parse_args(["-i", "x", "--bess-simultaneous-mode", "bogus"])
    seen: list[dict] = []
    monkeypatch.setattr(
        main_module, "convert_plexos_bundle", lambda o: seen.append(o) or 0
    )
    out = tmp_path / "out"
    main_module.main(
        [
            str(_make_dir_bundle(tmp_path)),
            "-o",
            str(out),
            "--bess-simultaneous-mode",
            "envelope",
        ]
    )
    assert seen[0]["bess_simultaneous_mode"] == "envelope"
