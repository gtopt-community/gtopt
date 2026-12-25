# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Canonical payload: pinned to the fixture shared with test_cut_audit.cpp."""

from __future__ import annotations

import pytest

from gtopt_cuts.canonical import (
    CutFormatError,
    StateKey,
    canonical_number,
    canonical_payload,
    parse_cut_csv,
    parse_state_header,
    payload_sha256,
    read_cut_csv,
    write_cut_csv,
)


def test_fixture_hash_matches_cpp(fixtures, expected):
    t = read_cut_csv(fixtures / "basic.csv")
    assert canonical_payload(t) == expected["basic_canonical"]
    assert payload_sha256(t) == expected["basic_payload_sha256"]


def test_round_trip_and_order_invariance(fixtures):
    t = read_cut_csv(fixtures / "basic.csv")
    assert payload_sha256(parse_cut_csv(write_cut_csv(t))) == payload_sha256(t)
    shuffled = parse_cut_csv(
        "rhs,scene,iteration,phase,Reservoir:rsv0,Battery:bat1,Reservoir:rsv1\n"
        "123456789.125,2,4,1,-2,7.5,0\n"
        "1e16,1,3,2,0,3,-1.0000000000000001e-05\n"
        "-5000.5,1,3,1,12,0,0.25\n"
    )
    assert payload_sha256(shuffled) == payload_sha256(t)
    t.rows[0].coeffs[0] += 1e-12
    assert payload_sha256(t) != payload_sha256(shuffled)


def test_numbers():
    assert canonical_number(-0.0) == "0"
    assert canonical_number(1e-5) == "1.0000000000000001e-05"
    assert canonical_number(1e16) == "10000000000000000"


def test_legacy_layout_and_quotes():
    t = parse_cut_csv('﻿iteration,scene,rhs,"A,1",B\r\n1,1,-5,0.25,1\r\n\r\n')
    assert not t.has_phase and t.has_iteration
    assert t.states == ["A,1", "B"]
    assert '"A,1"' in write_cut_csv(t)
    t2 = parse_cut_csv("scene,rhs,A\n1.0,2,0\n")
    assert t2.rows[0].scene == 1 and t2.rows[0].coeffs == [0.0]


@pytest.mark.parametrize(
    "text",
    [
        "",
        "scene,A\n1,2\n",
        "scene,rhs,A\n1,x,2\n",
        "scene,rhs,A\n1,inf,2\n",
        "scene,rhs,A,A\n1,1,2,3\n",
        "scene,rhs,A\n1.5,1,2\n",
        "scene,rhs,A\n1,1,2,3\n",
        "scene,rhs,\n1,1,2\n",
        # short / ragged rows are rejected, never padded with zeros
        "scene,rhs,A,B\n1,1,2\n",
        "scene,rhs,A,B\n1,1\n",
        # empty number fields are rejected (rhs and coefficients)
        "scene,rhs,A\n1,2,\n",
        "scene,rhs,A\n1,,2\n",
    ],
)
def test_errors(text):
    with pytest.raises(CutFormatError):
        parse_cut_csv(text)


def test_state_keys():
    k = parse_state_header("Reservoir:PANGUE")
    assert (k.cls, k.name, k.attribute) == ("Reservoir", "PANGUE", "efin")
    assert k.header() == "Reservoir:PANGUE"
    assert parse_state_header("VolumeRight:r:eacc").header() == "VolumeRight:r:eacc"
    assert StateKey("", "ELTORO").header() == "ELTORO"


def test_leading_name_column_is_ignored() -> None:
    """A leading ``name`` column is skipped, as the C++ loader and audit do."""
    t = parse_cut_csv("name,iteration,scene,rhs,A\nbc_1,1,2,-5,0.5\n")
    assert t.states == ["A"]
    assert len(t.rows) == 1
    assert t.rows[0].scene == 2
