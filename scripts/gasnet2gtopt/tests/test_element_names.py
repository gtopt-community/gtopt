# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--plant-pmin`` under the shared per-element convention."""

from __future__ import annotations

import argparse
import logging

import pytest

from gasnet2gtopt.__main__ import make_parser, options_from_args, resolve_plant_pmin
from gasnet2gtopt.common import BuildOptions
from gtopt_shared.element_options import UnknownElementError

DESC = {
    "gas_network": {
        "generator_gas_link_array": [
            {"generator": "NUEVA_RENCA"},
            {"generator": "NEHUENCO_1"},
            {"generator": "NEHUENCO_2"},
        ]
    }
}


def _args(*argv: str) -> argparse.Namespace:
    return make_parser().parse_args(["case.gasnet.json", "-o", "out.json", *argv])


def test_plant_pmin_repeatable_and_comma():
    args = _args("--plant-pmin", "A=1,B=2", "--plant-pmin", "A=3")
    assert options_from_args(args).plant_pmin == {"A": 3.0, "B": 2.0}


def test_plant_pmin_malformed_is_argparse_error():
    with pytest.raises(SystemExit):
        _args("--plant-pmin", "NUEVA_RENCA")


def test_plant_pmin_legacy_list_value():
    args = _args()
    args.plant_pmin = ["G=22.7"]
    assert options_from_args(args).plant_pmin == {"G": 22.7}


def test_plant_pmin_glob_and_unknown(caplog):
    opts = BuildOptions(plant_pmin={"NEHUENCO_*": 30.0, "NUEVA_RENKA": 22.0})
    with caplog.at_level(logging.WARNING):
        resolve_plant_pmin(DESC, opts)
    assert opts.plant_pmin == {"NEHUENCO_1": 30.0, "NEHUENCO_2": 30.0}
    assert "closest: NUEVA_RENCA" in caplog.text


def test_plant_pmin_strict():
    opts = BuildOptions(plant_pmin={"X": 1.0})
    with pytest.raises(UnknownElementError, match="--plant-pmin"):
        resolve_plant_pmin(DESC, opts, strict=True)
    empty = BuildOptions()
    resolve_plant_pmin(DESC, empty, strict=True)
    assert not empty.plant_pmin
    assert _args("--strict-names").strict_names is True
