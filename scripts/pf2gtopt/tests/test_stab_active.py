# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Explicit in-service status of the synchronous units (``active``)."""

from __future__ import annotations

from typing import Any

from pf2gtopt.dgs_reader import parse_dgs_text
from pf2gtopt.gtopt_writer import WriterOptions, build_planning
from pf2gtopt.network import extract_network
from pf2gtopt.stab_network import build_stab_network
from pf2gtopt.tests.dgs_builder import synthetic_case


def _case(zero_mw: str | None = None) -> dict[str, Any]:
    b = synthetic_case()
    if zero_mw is not None:
        _, rows = b.sections["ElmSym"]
        row = next(r for r in rows if r[1] == zero_mw)
        row[5] = 0  # pgini
    net = extract_network(parse_dgs_text(b.render()))
    _, maps = build_planning(net, WriterOptions(name="t"))
    return build_stab_network(net, maps, "t").case


def test_synchronous_units_are_active() -> None:
    gens = {g["name"]: g for g in _case()["generator_array"]}
    # ElmSym in service (outserv = 0): active = true, right after the name
    for name in ("G1", "G2", "G3", "G4"):
        assert gens[name]["active"] is True
        assert list(gens[name])[:3] == ["uid", "name", "active"]
    # out of service (G5, outserv = 1) and motors (M1) are not converted
    assert "G5" not in gens
    assert "M1" not in gens
    # converter / static units carry no status (not machines)
    others = [g for n, g in gens.items() if n not in ("G1", "G2", "G3", "G4")]
    assert others
    assert all("active" not in g for g in others)


def test_zero_mw_synchronous_unit_stays_active() -> None:
    # a reference unit or a condenser at pgini = 0: in service, spinning
    gens = {g["name"]: g for g in _case(zero_mw="G4")["generator_array"]}
    assert gens["G4"]["pgen"] == 0.0
    assert gens["G4"]["active"] is True
