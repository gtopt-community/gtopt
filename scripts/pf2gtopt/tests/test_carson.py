# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tower-geometry line parameters (modified Carson) and the TypGeo path."""

from __future__ import annotations

import math

import numpy as np
import pytest

from pf2gtopt.carson import (
    EPS0,
    Conductor,
    Wire,
    circuit_params,
    potential_matrix,
    sequence_value,
    series_matrix,
)
from pf2gtopt.dgs_reader import parse_dgs_text
from pf2gtopt.network import extract_network
from pf2gtopt.tests.dgs_builder import DgsBuilder

FT = 0.3048
MILE = 1609.344
INCH = 0.0254

# Kersting, Distribution System Modeling and Analysis, Example 4.1:
# 336,400 26/7 ACSR phases (GMR 0.0244 ft, 0.306 ohm/mile), 4/0 6/1 ACSR
# neutral (GMR 0.00814 ft, 0.592 ohm/mile); a, b, c at x = 0, 2.5, 7 ft,
# 28 ft high, neutral at x = 4 ft, 24 ft; 60 Hz, 100 ohm-m.
_PH = Conductor(r=0.306 / MILE, gmr=0.0244 * FT, radius=0.721 / 2 * INCH)
_NE = Conductor(r=0.592 / MILE, gmr=0.00814 * FT, radius=0.563 / 2 * INCH)
_PHASES = [
    Wire(0.0, 28 * FT, _PH),
    Wire(2.5 * FT, 28 * FT, _PH),
    Wire(7.0 * FT, 28 * FT, _PH),
]
_EARTH = [Wire(4.0 * FT, 24 * FT, _NE)]
_ZABC = np.array(
    [
        [0.4576 + 1.0780j, 0.1560 + 0.5017j, 0.1535 + 0.3849j],
        [0.1560 + 0.5017j, 0.4666 + 1.0482j, 0.1580 + 0.4236j],
        [0.1535 + 0.3849j, 0.1580 + 0.4236j, 0.4615 + 1.0651j],
    ]
)


def test_kersting_example_4_1_series_impedance() -> None:
    z = series_matrix(_PHASES, _EARTH, 60.0, 100.0) * MILE  # ohm/mile
    assert np.abs(z - _ZABC).max() < 2e-4
    z1 = sequence_value(z)
    assert z1.real == pytest.approx(0.3061, abs=2e-4)
    assert z1.imag == pytest.approx(0.6270, abs=2e-4)


def test_shunt_of_one_wire_over_earth() -> None:
    """C = 2πε0 / ln(2h/r) for a single conductor (image method)."""
    w = Wire(0.0, 10.0, Conductor(r=1e-4, gmr=0.004, radius=0.005))
    p = potential_matrix([w], [])
    assert 1.0 / p[0, 0] == pytest.approx(2.0 * math.pi * EPS0 / math.log(20.0 / 0.005))


def test_kersting_example_5_1_shunt_admittance() -> None:
    """y_abc [µS/mile] of Example 5.1 (same line), within 0.3 %."""
    c = np.linalg.inv(potential_matrix(_PHASES, _EARTH))
    y = 2.0 * math.pi * 60.0 * c * MILE * 1e6
    ref = np.array(
        [
            [5.6711, -1.8362, -0.7033],
            [-1.8362, 5.9774, -1.1690],
            [-0.7033, -1.1690, 5.3911],
        ]
    )
    assert np.abs(y - ref).max() < 0.03


def test_bundle_equivalents() -> None:
    single = Conductor(r=0.1e-3, gmr=0.01, radius=0.012)
    assert single.bundle() == (0.1e-3, 0.01, 0.012)
    two = Conductor(r=0.1e-3, gmr=0.01, radius=0.012, n_sub=2, d_sub=0.4)
    r, gmr, rad = two.bundle()
    assert r == pytest.approx(0.05e-3)
    assert gmr == pytest.approx(math.sqrt(0.01 * 0.4))
    assert rad == pytest.approx(math.sqrt(0.012 * 0.4))


def test_circuit_params_typical_220kv() -> None:
    """A flat 220 kV single circuit: x ≈ 0.4 ohm/km, b ≈ 2.8 µS/km."""
    con = Conductor(r=0.0913e-3, gmr=9.81e-3, radius=12.6e-3)
    phases = [Wire(x, 20.0, con) for x in (-6.0, 0.0, 6.0)]
    par = circuit_params(phases, [], 50.0)
    # without earth wires the earth-return term cancels in Zs - Zm
    assert par.z.real == pytest.approx(0.0913, rel=1e-9)
    assert 0.35 < par.z.imag < 0.45
    assert 2.5 < par.b < 3.2


def _geo_case(earth_con: int | None) -> DgsBuilder:
    b = DgsBuilder()
    b.add(
        "ElmTerm",
        ["ID(a:40)", "loc_name(a:40)", "uknom(r)"],
        [1, "A", 220],
        [2, "B", 220],
    )
    b.add(
        "TypCon",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "sline(r)",
            "ncsub(i)",
            "dsubc(r)",
            "rpha(r)",
            "diaco(r)",
            "erpha(r)",
        ],
        [3, "Grosbeak", 0.53, 1, 0.1, 0.0913, 25.2, 9.81288],
        [4, "OPGW", 1.0, 1, 0.1, 0.345, 12.71, 6.0],
    )
    b.add(
        "TypGeo",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "nlear(i)",
            "nlcir(i)",
            "xy_e:0:0(r)",
            "xy_e:0:1(r)",
            *(f"xy_c:0:{k}(r)" for k in range(7)),
            *(f"xy_c:1:{k}(r)" for k in range(7)),
        ],
        [
            5,
            "G",
            1,
            2,
            0.0,
            36.4,
            3,
            4.45,
            4.45,
            4.45,
            19.0,
            23.85,
            28.7,
            3,
            -4.45,
            -4.45,
            -4.45,
            19.0,
            23.85,
            28.7,
        ],
    )
    b.add(
        "ElmTow",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "pGeo:SIZEROW(i)",
            "pGeo:0(p)",
            "plines:SIZEROW(i)",
            "plines:0(p)",
            "plines:1(p)",
            "pCon_e:SIZEROW(i)",
            "pCon_e:0(p)",
            "sag_c:SIZEROW(i)",
            "sag_c:0(r)",
            "sag_c:1(r)",
            "pCon_c:SIZEROW(i)",
            "pCon_c:0(p)",
            "pCon_c:1(p)",
        ],
        [6, "Tw", 1, 5, 2, 7, 8, 1, earth_con, 2, 3.0, 3.0, 2, 3, 3],
    )
    b.add(
        "ElmLne",
        ["ID(a:40)", "loc_name(a:40)", "dline(r)"],
        [7, "C1", 10],
        [8, "C2", 10],
    )
    b.add("ElmXnet", ["ID(a:40)", "loc_name(a:40)"], [9, "x"])
    for lid in (7, 8):
        b.connect(lid, 0, 1).connect(lid, 1, 2)
    b.connect(9, 0, 1)
    return b


def test_typgeo_tower_coupling() -> None:
    net = extract_network(parse_dgs_text(_geo_case(4).render()))
    c1 = next(br for br in net.branches if br.name == "C1")
    c2 = next(br for br in net.branches if br.name == "C2")
    assert c1.note == "ElmTow/TypGeo"
    # the mirrored circuits are equal; 10 km of a 220 kV vertical circuit
    assert c1.x_ohm == pytest.approx(c2.x_ohm)
    assert 3.5 < c1.x_ohm < 5.0
    assert c1.r_ohm > 0.0913 * 10
    assert c1.charging_mvar > 0.0
    assert c1.rate_mva == pytest.approx(math.sqrt(3) * 220 * 0.53)
    assert (
        net.approximations["TypGeo by modified Carson, earth resistivity 100 ohm-m"]
        == 2
    )


def test_typgeo_earth_wire_without_conductor() -> None:
    net = extract_network(parse_dgs_text(_geo_case(None).render()))
    assert "C1" in {br.name for br in net.branches}
    assert (
        net.approximations["TypGeo earth wire without a conductor type (left out)"] == 2
    )
