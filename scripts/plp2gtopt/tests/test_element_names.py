# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plp2gtopt per-element options under the shared convention.

One test per migrated option: parse (NAME=VALUE / repeatable / legacy
NAME:VALUE), resolve against the case (globs, unknown names WARN with the
closest names, ``--strict-names`` makes them errors).
"""

from __future__ import annotations

import logging
from types import SimpleNamespace
from typing import Any

import pytest

from gtopt_shared.element_options import UnknownElementError
from plp2gtopt._parsers import CEN_SPILL_DOWNSTREAM
from plp2gtopt._writer_boundary import BoundaryMixin
from plp2gtopt.element_names import resolve_element_options, spillway_key
from plp2gtopt.main import _names_text, _parse_name_value_pairs, make_parser
from plp2gtopt.tech_detect import load_overrides

CENTRALS = ["RAPEL", "COLBUN", "PANGUE", "PALMUCHO", "SolarAlmeyda"]
LINES = ["Ancoa220->Itahue154", "Ancoa500->Polpaico500", "Charrua220->Conce154"]


def _parsed() -> dict[str, Any]:
    return {
        "central_parser": SimpleNamespace(centrals=[{"name": n} for n in CENTRALS]),
        "line_parser": SimpleNamespace(lines=[{"name": n} for n in LINES]),
    }


def _parse(*argv: str):
    return make_parser().parse_args(["-i", "x", *argv])


# --------------------------------------------------------------------------
# --spill-downstream
# --------------------------------------------------------------------------
def test_spill_downstream_cli_repeatable():
    args = _parse("--spill-downstream", "RAPEL", "--spill-downstream", "PA*")
    assert args.spill_downstream == ["RAPEL", "PA*"]
    assert _names_text(args.spill_downstream) == "RAPEL,PA*"


def test_spill_downstream_glob_case_insensitive():
    opts = {"spill_downstream": "rapel,cl_pa*"}
    resolve_element_options(_parsed(), opts)
    assert opts["spill_downstream"] == "RAPEL,PANGUE,PALMUCHO"


def test_spill_downstream_unknown_warns(caplog):
    opts = {"spill_downstream": "RAPL"}
    with caplog.at_level(logging.WARNING):
        resolve_element_options(_parsed(), opts)
    assert opts["spill_downstream"] == ""
    assert "--spill-downstream" in caplog.text
    assert "closest: RAPEL" in caplog.text


def test_spill_downstream_default_never_reported(caplog):
    opts = {"spill_downstream": CEN_SPILL_DOWNSTREAM, "strict_names": True}
    with caplog.at_level(logging.WARNING):
        resolve_element_options(_parsed(), opts)
    assert opts["spill_downstream"] == CEN_SPILL_DOWNSTREAM
    assert not caplog.text


def test_spill_downstream_strict_errors():
    with pytest.raises(UnknownElementError, match="RAPL"):
        resolve_element_options(
            _parsed(), {"spill_downstream": "RAPL", "strict_names": True}
        )


def test_spillway_key():
    assert spillway_key(" cl_Rapel ") == "RAPEL"


# --------------------------------------------------------------------------
# --disable-discharge-limit-for
# --------------------------------------------------------------------------
def test_disable_discharge_limit_cli_and_resolve(caplog):
    args = _parse(
        "--disable-discharge-limit-for",
        "RAPEL,COLB*",
        "--disable-discharge-limit-for",
        "RALCOO",
    )
    assert args.disable_discharge_limit_for == ["RAPEL", "COLB*", "RALCOO"]
    opts = {
        "disable_discharge_limit_for": _names_text(args.disable_discharge_limit_for)
    }
    with caplog.at_level(logging.WARNING):
        resolve_element_options(_parsed(), opts)
    assert opts["disable_discharge_limit_for"] == "RAPEL,COLBUN"
    assert "RALCOO" in caplog.text


# --------------------------------------------------------------------------
# --tech-overrides
# --------------------------------------------------------------------------
def test_tech_overrides_equals_and_legacy_colon(caplog):
    with caplog.at_level(logging.WARNING):
        got = load_overrides("SolarAlmeyda=solar,COLBUN:hydro")
    assert got == {"SolarAlmeyda": "solar", "COLBUN": "hydro"}
    assert "deprecated" in caplog.text


def test_tech_overrides_bad_token_skipped(caplog):
    with caplog.at_level(logging.WARNING):
        assert not load_overrides("nonsense")
    assert "invalid override token" in caplog.text


def test_tech_overrides_cli_repeatable():
    args = _parse("--tech-overrides", "A=solar", "--tech-overrides", "B=wind")
    assert args.tech_overrides == ["A=solar", "B=wind"]


def test_tech_overrides_glob_and_unknown(caplog):
    opts = {"tech_overrides": {"Solar*": "solar", "PANGUE": "hydro", "NOPE": "wind"}}
    with caplog.at_level(logging.WARNING):
        resolve_element_options(_parsed(), opts)
    assert opts["tech_overrides"] == {"SolarAlmeyda": "solar", "PANGUE": "hydro"}
    assert "'NOPE'" in caplog.text


# --------------------------------------------------------------------------
# --lift-line-caps
# --------------------------------------------------------------------------
def test_lift_line_caps_cli_forms():
    args = _parse(
        "--lift-line-caps", "Ancoa*=3", "--lift-line-caps", "Charrua220->Conce154"
    )
    assert args.lift_line_caps == {"Ancoa*": 3.0, "Charrua220->Conce154": 2.0}


def test_lift_line_caps_resolve_glob_and_string():
    opts: dict[str, Any] = {
        "lift_line_caps": {"Ancoa*": 3.0, "Ancoa500->Polpaico500": 4.0}
    }
    resolve_element_options(_parsed(), opts)
    assert opts["lift_line_caps"] == {
        "Ancoa220->Itahue154": 3.0,
        "Ancoa500->Polpaico500": 4.0,
    }
    opts = {"lift_line_caps": "Charrua220->Conce154"}
    resolve_element_options(_parsed(), opts)
    assert opts["lift_line_caps"] == {"Charrua220->Conce154": 2.0}


def test_lift_line_caps_unknown_strict():
    with pytest.raises(UnknownElementError, match="closest: Ancoa220->Itahue154"):
        resolve_element_options(
            _parsed(),
            {"lift_line_caps": {"Ancoa220->Itahue15": 2.0}, "strict_names": True},
        )


# --------------------------------------------------------------------------
# --reservoir-energy-scale / --battery-energy-scale
# --------------------------------------------------------------------------
def test_energy_scale_cli_forms(caplog):
    with caplog.at_level(logging.WARNING):
        args = _parse(
            "--reservoir-energy-scale",
            "RAPEL=500,COLBUN:15000",
            "--reservoir-energy-scale",
            "RAPEL=600",
            "--battery-energy-scale",
            "BESS*=0.01",
        )
    assert args.reservoir_energy_scale == {"RAPEL": 600.0, "COLBUN": 15000.0}
    assert args.battery_energy_scale == {"BESS*": 0.01}
    assert "deprecated" in caplog.text
    assert _parse_name_value_pairs(args.reservoir_energy_scale) == {
        "RAPEL": 600.0,
        "COLBUN": 15000.0,
    }


class _Writer(BoundaryMixin):
    def __init__(self, planning: dict[str, Any]) -> None:
        self.planning = planning
        self.parser = SimpleNamespace(parsed_data={})


def _run_scales(options: dict[str, Any]) -> dict[str, float]:
    planning: dict[str, Any] = {
        "system": {
            "reservoir_array": [
                {"name": "RAPEL", "uid": 1},
                {"name": "COLBUN", "uid": 2},
            ],
            "battery_array": [
                {"name": "BESS_A", "uid": 7},
                {"name": "BESS_B", "uid": 8},
            ],
        },
        "options": {},
    }
    _Writer(planning).process_variable_scales(options)
    return {
        f"{e['name']}": e["scale"]
        for e in planning["options"].get("variable_scales", [])
        if e["variable"] == "energy"
    }


def test_energy_scale_resolved_with_globs_and_unknown(caplog):
    with caplog.at_level(logging.WARNING):
        got = _run_scales(
            {
                "reservoir_energy_scale": {"RAPEL": 500.0, "RAPL": 3.0},
                "battery_energy_scale": {"BESS_*": 0.01, "BESS_B": 0.1},
            }
        )
    assert got == {"RAPEL": 500.0, "BESS_A": 0.01, "BESS_B": 0.1}
    assert "--reservoir-energy-scale: no reservoir matches 'RAPL'" in caplog.text


def test_energy_scale_strict_errors():
    with pytest.raises(UnknownElementError, match="--battery-energy-scale"):
        _run_scales({"battery_energy_scale": {"BESS_C": 0.01}, "strict_names": True})


def test_strict_names_flag_reaches_options():
    from plp2gtopt.main import build_options  # noqa: PLC0415

    args = _parse("--strict-names")
    assert args.strict_names is True
    assert build_options(args)["strict_names"] is True


def test_list_valued_options_and_missing_parsers():
    opts: dict[str, Any] = {
        "spill_downstream": ["RAPEL", " "],
        "disable_discharge_limit_for": ["COLBUN"],
    }
    resolve_element_options(_parsed(), opts)
    assert opts["spill_downstream"] == "RAPEL"
    assert opts["disable_discharge_limit_for"] == "COLBUN"
    empty: dict[str, Any] = {"spill_downstream": None}
    resolve_element_options({}, empty)
    assert empty["spill_downstream"] is None
