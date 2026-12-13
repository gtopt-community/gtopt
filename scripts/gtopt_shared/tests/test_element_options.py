# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests for :mod:`gtopt_shared.element_options`."""

from __future__ import annotations

import argparse
import logging

import pytest

from gtopt_shared.element_options import (
    ElementListAction,
    ElementValueAction,
    ElementValues,
    UnknownElementError,
    add_strict_names_argument,
    closest_names,
    expand_values,
    is_glob,
    on_unknown_policy,
    parse_name_value,
    parse_name_values,
    resolve_names,
    resolve_values,
    split_names,
    unknown_names_message,
)

NAMES = ["RAPEL", "COLBUN", "CANUTILLAR", "PANGUE", "PALMUCHO", "B_LaMina"]


# --------------------------------------------------------------------------
# parsing
# --------------------------------------------------------------------------
@pytest.mark.parametrize(
    ("text", "expected"),
    [
        (None, []),
        ("", []),
        ("A", ["A"]),
        (" A , B ,, C ", ["A", "B", "C"]),
    ],
)
def test_split_names(text, expected):
    assert split_names(text) == expected


@pytest.mark.parametrize(
    ("tok", "glob"),
    [("RAPEL", False), ("RA*", True), ("R?PEL", True), ("[RC]*", True)],
)
def test_is_glob(tok, glob):
    assert is_glob(tok) is glob


def test_parse_name_value_equals():
    assert parse_name_value(" RAPEL = 500 ", option="--x") == ("RAPEL", "500")


def test_parse_name_value_splits_at_last_equals():
    assert parse_name_value("A=B=3", option="--x") == ("A=B", "3")


def test_parse_name_value_colon_rejected_without_legacy():
    with pytest.raises(ValueError, match="expected NAME=VALUE"):
        parse_name_value("RAPEL:500", option="--x")


def test_parse_name_value_legacy_colon_warns(caplog):
    with caplog.at_level(logging.WARNING):
        got = parse_name_value("RAPEL:500", option="--x", legacy_colon=True)
    assert got == ("RAPEL", "500")
    assert "deprecated" in caplog.text
    assert "NAME=VALUE" in caplog.text


def test_parse_name_value_legacy_colon_last_colon():
    got = parse_name_value("a:b:7", option="--x", legacy_colon=True)
    assert got == ("a:b", "7")


@pytest.mark.parametrize("tok", ["=5", "A=", "plain", " = "])
def test_parse_name_value_malformed(tok):
    with pytest.raises(ValueError, match="--x"):
        parse_name_value(tok, option="--x", legacy_colon=True)


def test_parse_name_values_repeat_and_override():
    got = parse_name_values(["A=1,B=2", "A=3"], float, option="--x")
    assert got == {"A": 3.0, "B": 2.0}
    assert list(got) == ["A", "B"]


def test_parse_name_values_single_string_and_none():
    assert parse_name_values("A=1", int, option="--x") == {"A": 1}
    assert not parse_name_values(None, int, option="--x")


def test_parse_name_values_bad_value():
    with pytest.raises(ValueError, match="bad value in 'A=x'"):
        parse_name_values("A=x", float, option="--x")


def test_parse_name_values_bare_value():
    got = parse_name_values("L1,L2=3", float, option="--x", bare_value=2.0)
    assert got == {"L1": 2.0, "L2": 3.0}


# --------------------------------------------------------------------------
# argparse actions
# --------------------------------------------------------------------------
def _list_parser(default=None):
    p = argparse.ArgumentParser()
    p.add_argument("--sel", action=ElementListAction, default=default)
    return p


def test_list_action_comma_and_repeat():
    ns = _list_parser().parse_args(["--sel", "A,B", "--sel", "C"])
    assert ns.sel == ["A", "B", "C"]


def test_list_action_default_untouched():
    assert _list_parser("X,Y").parse_args([]).sel == "X,Y"
    assert _list_parser(None).parse_args([]).sel is None


def test_list_action_first_occurrence_replaces_default():
    ns = _list_parser("X,Y").parse_args(["--sel", "A"])
    assert ns.sel == ["A"]
    default = ["X"]
    ns = _list_parser(default).parse_args(["--sel", "A", "--sel", "B"])
    assert ns.sel == ["A", "B"]
    assert default == ["X"]


def test_list_action_empty_clears():
    ns = _list_parser("X,Y").parse_args(["--sel", ""])
    assert ns.sel == []
    ns = _list_parser().parse_args(["--sel", "A", "--sel", "", "--sel", "B"])
    assert ns.sel == ["B"]


def test_list_action_nargs_list():
    p = argparse.ArgumentParser()
    p.add_argument("--sel", action=ElementListAction, nargs="+")
    assert p.parse_args(["--sel", "A", "B,C"]).sel == ["A", "B", "C"]


def _value_parser(default=None, **kw):
    p = argparse.ArgumentParser(exit_on_error=False)
    p.add_argument("--val-for", action=ElementValueAction, default=default, **kw)
    return p


def test_value_action_repeat_and_comma():
    ns = _value_parser(value_type=float).parse_args(
        ["--val-for", "A=1,B=2", "--val-for", "A=5"]
    )
    assert ns.val_for == {"A": 5.0, "B": 2.0}


def test_value_action_default_replaced():
    p = _value_parser(default={"Z": "9"})
    assert p.parse_args([]).val_for == {"Z": "9"}
    assert p.parse_args(["--val-for", "A=1"]).val_for == {"A": "1"}


def test_value_action_choices():
    p = _value_parser(value_choices=("cap", "hard"))
    assert p.parse_args(["--val-for", "A=hard"]).val_for == {"A": "hard"}
    with pytest.raises(argparse.ArgumentError, match="invalid choice 'soft'"):
        p.parse_args(["--val-for", "A=soft"])


def test_value_action_bad_token():
    with pytest.raises(argparse.ArgumentError, match="expected NAME=VALUE"):
        _value_parser().parse_args(["--val-for", "A"])


def test_value_action_legacy_colon(caplog):
    p = _value_parser(value_type=float, legacy_colon=True)
    with caplog.at_level(logging.WARNING):
        ns = p.parse_args(["--val-for", "A:1,B=2"])
    assert ns.val_for == {"A": 1.0, "B": 2.0}
    assert "deprecated" in caplog.text


def test_value_action_bare_value_and_nargs():
    p = argparse.ArgumentParser()
    p.add_argument(
        "--lift", action=ElementValueAction, value_type=float, bare_value=2.0, nargs="+"
    )
    assert p.parse_args(["--lift", "L1", "L2=4"]).lift == {"L1": 2.0, "L2": 4.0}


def test_value_action_metavar_default():
    p = _value_parser()
    assert "NAME=VALUE" in p.format_help()


def test_strict_names_argument():
    p = argparse.ArgumentParser()
    add_strict_names_argument(p)
    assert p.parse_args([]).strict_names is False
    ns = p.parse_args(["--strict-names"])
    assert ns.strict_names is True
    assert on_unknown_policy(ns) == "error"
    assert on_unknown_policy(p.parse_args([])) == "warn"
    assert on_unknown_policy({"strict_names": True}) == "error"
    assert on_unknown_policy({}) == "warn"


# --------------------------------------------------------------------------
# suggestions
# --------------------------------------------------------------------------
def test_closest_names_case_first():
    assert closest_names("rapel", NAMES)[0] == "RAPEL"


def test_closest_names_typo():
    assert "PANGUE" in closest_names("PANGE", NAMES)


def test_closest_names_none():
    assert not closest_names("ZZZZZZZ", NAMES)


def test_unknown_names_message():
    msg = unknown_names_message(
        ["RAPL", "QQQQQQ"], NAMES, option="--x", kind="reservoir"
    )
    assert msg.startswith("--x: no reservoir matches")
    assert "'RAPL' (closest: RAPEL)" in msg
    assert "'QQQQQQ' (no close match)" in msg


# --------------------------------------------------------------------------
# resolve_names
# --------------------------------------------------------------------------
def test_resolve_names_exact_order_and_dedup():
    got = resolve_names(["PANGUE", "RAPEL", "RAPEL"], NAMES, option="--x")
    assert got == ["RAPEL", "PANGUE"]


def test_resolve_names_string_and_none():
    assert resolve_names("RAPEL,COLBUN", NAMES, option="--x") == ["RAPEL", "COLBUN"]
    assert not resolve_names(None, NAMES, option="--x")


def test_resolve_names_glob():
    got = resolve_names(["PA*", "?OLBUN"], NAMES, option="--x")
    assert got == ["COLBUN", "PANGUE", "PALMUCHO"]


def test_resolve_names_glob_disabled():
    with pytest.raises(UnknownElementError):
        resolve_names(["PA*"], NAMES, option="--x", glob=False)


def test_resolve_names_case_sensitive_default():
    with pytest.raises(UnknownElementError, match="closest: RAPEL"):
        resolve_names(["rapel"], NAMES, option="--x")


def test_resolve_names_case_insensitive():
    got = resolve_names(["rapel", "b_la*"], NAMES, option="--x", case_sensitive=False)
    assert got == ["RAPEL", "B_LaMina"]


def test_resolve_names_unknown_error():
    with pytest.raises(UnknownElementError, match=r"--x: no central matches 'RAPL'"):
        resolve_names(["RAPL"], NAMES, option="--x", kind="central")


def test_resolve_names_unknown_glob_error():
    with pytest.raises(UnknownElementError, match="'XX\\*'"):
        resolve_names(["XX*"], NAMES, option="--x")


def test_resolve_names_unknown_warn(caplog):
    with caplog.at_level(logging.WARNING):
        got = resolve_names(["RAPEL", "RAPL"], NAMES, option="--x", on_unknown="warn")
    assert got == ["RAPEL"]
    assert "closest: RAPEL" in caplog.text
    assert "--strict-names" in caplog.text


def test_resolve_names_unknown_ignore(caplog):
    with caplog.at_level(logging.WARNING):
        got = resolve_names(["RAPL"], NAMES, option="--x", on_unknown="ignore")
    assert not got
    assert not caplog.text


# --------------------------------------------------------------------------
# resolve_values
# --------------------------------------------------------------------------
def test_resolve_values_default_fallback():
    vals = resolve_values({"RAPEL": 5.0}, NAMES, default=1.0, option="--x")
    assert vals.get("RAPEL") == 5.0
    assert vals.get("COLBUN") == 1.0
    assert "RAPEL" in vals
    assert "COLBUN" not in vals


def test_resolve_values_none_spec():
    vals = resolve_values(None, NAMES, default="cap", option="--x")
    assert vals == ElementValues(default="cap", overrides={})


def test_resolve_values_exact_beats_glob_regardless_of_order():
    vals = resolve_values(
        {"PANGUE": "hard", "PA*": "soft"}, NAMES, default="cap", option="--x"
    )
    assert vals.get("PANGUE") == "hard"
    assert vals.get("PALMUCHO") == "soft"
    assert vals.get("RAPEL") == "cap"


def test_resolve_values_later_glob_wins():
    vals = resolve_values(
        {"P*": "soft", "PA*": "drop"}, NAMES, default="cap", option="--x"
    )
    assert vals.get("PANGUE") == "drop"
    vals = resolve_values(
        {"PA*": "drop", "P*": "soft"}, NAMES, default="cap", option="--x"
    )
    assert vals.get("PANGUE") == "soft"


def test_resolve_values_case_insensitive():
    vals = resolve_values(
        {"rapel": 2}, NAMES, default=0, option="--x", case_sensitive=False
    )
    assert vals.get("RAPEL") == 2


def test_resolve_values_unknown_error_and_warn(caplog):
    with pytest.raises(UnknownElementError, match="closest: PALMUCHO"):
        resolve_values({"PALMUCH": 1}, NAMES, default=0, option="--x")
    with caplog.at_level(logging.WARNING):
        vals = resolve_values(
            {"PALMUCH": 1, "RAPEL": 2},
            NAMES,
            default=0,
            option="--x",
            on_unknown="warn",
        )
    assert vals.overrides == {"RAPEL": 2}
    assert "PALMUCH" in caplog.text


def test_expand_values_only_matched():
    got = expand_values({"PA*": 1, "RAPEL": 2}, NAMES, option="--x")
    assert got == {"PANGUE": 1, "PALMUCHO": 1, "RAPEL": 2}
    assert not expand_values(None, NAMES, option="--x")
