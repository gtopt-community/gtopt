# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Commit-gated hydro plant floors (``--hydro-min-gate commit``)."""

from __future__ import annotations

import pytest

from plexos2gtopt import parsers as P
from plexos2gtopt._hydro_min_gate import gate_hydro_min_rows
from plexos2gtopt.entities import CommitmentSpec, UserConstraintSpec

_MACHI = (
    'generator("MACHICURA_U1").generation + generator("MACHICURA_U2").generation >= 12'
)


def _hydro(name: str) -> bool:
    return name.startswith(("MACHICURA", "PANGUE", "COLBUN"))


def _commits(*gens: str) -> tuple[CommitmentSpec, ...]:
    return tuple(CommitmentSpec(generator_name=g) for g in gens)


def test_constant_floor_gated_per_unit() -> None:
    uc = UserConstraintSpec(name="MACHICURAmin", expression=_MACHI)
    out, rep = gate_hydro_min_rows(
        (uc,), _commits("MACHICURA_U1", "MACHICURA_U2"), _hydro
    )
    assert [u.name for u in out] == [
        "MACHICURAmin_gate_MACHICURA_U1",
        "MACHICURAmin_gate_MACHICURA_U2",
    ]
    assert out[0].expression.endswith(
        '- 12 * commitment("uc_MACHICURA_U1").status >= 0'
    )
    assert out[0].rhs_profile == ()
    assert rep.gated == {"MACHICURAmin": ["MACHICURA_U1", "MACHICURA_U2"]}


def test_profile_floor_uses_big_m() -> None:
    uc = UserConstraintSpec(
        name="MACHICURAmin", expression=_MACHI, rhs_profile=(12.0, 0.0, 6.0)
    )
    out, _ = gate_hydro_min_rows((uc,), _commits("MACHICURA_U1"), _hydro)
    # U2 has no commitment -> the plant is always on: kept as is.
    assert out == (uc,)
    out, _ = gate_hydro_min_rows(
        (uc,), _commits("MACHICURA_U1", "MACHICURA_U2"), _hydro
    )
    assert out[0].rhs_profile == (0.0, -12.0, -6.0)
    assert '- 12 * commitment("uc_MACHICURA_U1").status >= 0' in out[0].expression


@pytest.mark.parametrize(
    ("name", "expr", "kw", "why"),
    [
        ("COLBUNmax", 'generator("COLBUN_U1").generation <= 300', {}, None),
        ("MACHICURAmin", 'generator("MACHICURA_U1").generation <= 5', {}, "not"),
        ("MACHICURAmin", 'generator("MACHICURA_U1").generation >= 0', {}, "<= 0"),
        ("MACHICURAmin", 'generator("X").generation >= 3', {}, "no committed"),
        ("MACHICURAmin", _MACHI, {"active": False}, None),
        ("MACHICURAmin", _MACHI, {"daily_sum": True}, None),
        ("MACHICURAmin", _MACHI, {"penalty": 100.0}, None),
        ("RAPELmin", _MACHI, {}, None),
    ],
)
def test_rows_left_alone(name: str, expr: str, kw: dict, why: str | None) -> None:
    uc = UserConstraintSpec(name=name, expression=expr, **kw)
    out, rep = gate_hydro_min_rows(
        (uc,), _commits("MACHICURA_U1", "MACHICURA_U2", "COLBUN_U1"), _hydro
    )
    assert out == (uc,)
    if why is not None:
        assert why in rep.ungated[name]


def test_gate_option_env(monkeypatch: pytest.MonkeyPatch) -> None:
    for val, exp in (("none", "none"), ("commit", "commit"), ("bogus", "none")):
        monkeypatch.setenv("GTOPT_HYDRO_MIN_GATE", val)
        P._hydro_min_gate.cache_clear()
        try:
            assert P._hydro_min_gate() == exp
        finally:
            P._hydro_min_gate.cache_clear()
