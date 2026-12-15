# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""plexos2gtopt per-element options under the shared convention."""

from __future__ import annotations

import logging
from typing import Any

import pytest

from gtopt_shared.cli_flags import (
    DEFAULT_LIFT_LINE_CAPS_PLEXOS,
    DEFAULT_NO_LIFT_LINES_PLEXOS,
)
from gtopt_shared.element_options import UnknownElementError
from plexos2gtopt.element_names import check_element_options
from plexos2gtopt.gtopt_writer import parse_water_value_factor
from plexos2gtopt.main import _parse_cogen_must_run, make_parser

PLANNING: dict[str, Any] = {
    "system": {
        "line_array": [{"name": "A->B"}, {"name": "B->C"}],
        "reservoir_array": [{"name": "COLBUN"}, {"name": "RALCO"}],
        "generator_array": [{"name": "COGEN_1"}, {"name": "GEN_2"}],
    }
}


def _parse(*argv: str):
    return make_parser().parse_args(list(argv))


@pytest.mark.parametrize(
    ("flag", "dest"),
    [
        ("--plexos-never-drain", "plexos_never_drain"),
        ("--emission-import-buses", "emission_import_buses"),
        ("--cogen-must-run", "cogen_must_run"),
        ("--loss-tangent-lines", "loss_tangent_lines"),
        ("--loss-sos2-lines", "loss_sos2_lines"),
        ("--lift-line-caps", "lift_line_caps"),
        ("--no-lift-lines", "no_lift_lines"),
    ],
)
def test_list_options_repeatable_comma_text(flag, dest):
    args = _parse(flag, "A, B", flag, "C")
    assert getattr(args, dest) == "A,B,C"
    assert getattr(_parse(flag, ""), dest) == ""


def test_lift_defaults_kept_without_flag():
    args = _parse()
    assert args.lift_line_caps == DEFAULT_LIFT_LINE_CAPS_PLEXOS
    assert args.no_lift_lines == DEFAULT_NO_LIFT_LINES_PLEXOS


def test_water_value_factor_forms(caplog):
    args = _parse(
        "--water-value-factor", "COLBUN=0.9", "--water-value-factor", "RALCO:0.8"
    )
    assert args.water_value_factor == "COLBUN=0.9,RALCO:0.8"
    with caplog.at_level(logging.WARNING):
        got = parse_water_value_factor(args.water_value_factor)
    assert got == {"COLBUN": 0.9, "RALCO": 0.8}
    assert "deprecated" in caplog.text


def test_water_value_factor_errors():
    with pytest.raises(ValueError, match="negative"):
        parse_water_value_factor("COLBUN=-1")
    with pytest.raises(ValueError, match="expected NAME=VALUE"):
        parse_water_value_factor("COLBUN")
    assert not parse_water_value_factor(None)


def test_strict_names_flag():
    assert _parse("--strict-names").strict_names is True
    assert _parse().strict_names is False


@pytest.mark.parametrize(
    ("key", "value", "option"),
    [
        ("plexos_never_drain", "COLBUM", "--plexos-never-drain"),
        ("cogen_must_run", (frozenset({"COGEN_2"}), False), "--cogen-must-run"),
        ("loss_tangent_lines", "A->C", "--loss-tangent-lines"),
        ("loss_sos2_lines", "A->C", "--loss-sos2-lines"),
        ("lift_line_caps", "A->C", "--lift-line-caps"),
        ("no_lift_lines", "A->C", "--no-lift-lines"),
        ("water_value_factor", "COLBUM=0.9", "--water-value-factor"),
    ],
)
def test_unknown_names_warn_then_strict_error(caplog, key, value, option):
    with caplog.at_level(logging.WARNING):
        check_element_options(PLANNING, {key: value})
    assert option in caplog.text
    assert "closest:" in caplog.text
    with pytest.raises(UnknownElementError, match=option):
        check_element_options(PLANNING, {key: value, "strict_names": True})


def test_known_names_and_defaults_are_silent(caplog):
    options = {
        "plexos_never_drain": "COLBUN",
        "cogen_must_run": _parse_cogen_must_run("all"),
        "loss_tangent_lines": "A->B",
        "loss_sos2_lines": "B->C",
        "lift_line_caps": DEFAULT_LIFT_LINE_CAPS_PLEXOS,
        "no_lift_lines": DEFAULT_NO_LIFT_LINES_PLEXOS,
        "water_value_factor": "RALCO=0.9",
        "strict_names": True,
    }
    with caplog.at_level(logging.WARNING):
        check_element_options(PLANNING, options)
    assert not caplog.text


def test_cogen_string_form():
    with pytest.raises(UnknownElementError):
        check_element_options(
            PLANNING, {"cogen_must_run": "COGEN_9", "strict_names": True}
        )
    check_element_options(PLANNING, {"cogen_must_run": "ALL", "strict_names": True})
    check_element_options({}, {})
