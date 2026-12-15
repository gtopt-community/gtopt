# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--controllable-pst`` / ``--pst`` of plexos2gtopt (default off)."""

import pytest

from gtopt_shared.pst_table import PstRange, build_pst_table

from ..main import make_parser


def _parse(*argv: str):
    return make_parser().parse_args(list(argv))


def test_default_off() -> None:
    args = _parse()
    assert args.controllable_pst == "off"
    assert args.pst is None
    assert not build_pst_table(args.controllable_pst, args.pst)


def test_bare_flag_is_builtin_table() -> None:
    args = _parse("--controllable-pst")
    table = build_pst_table(args.controllable_pst, args.pst)
    assert table["CNavia220->CNavia220_Aux_D"] == PstRange(-18.5, 18.5)


def test_pst_repeatable() -> None:
    args = _parse("--pst", "A->B:-5:5", "--pst", "C->D:0:10")
    assert args.pst == ["A->B:-5:5", "C->D:0:10"]
    assert build_pst_table(args.controllable_pst, args.pst) == {
        "A->B": PstRange(-5.0, 5.0),
        "C->D": PstRange(0.0, 10.0),
    }


def test_pst_bad_range_rejected() -> None:
    with pytest.raises(SystemExit):
        _parse("--pst", "A->B:5:-5")
