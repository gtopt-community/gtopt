# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exact simplification of the user constraints (``--auxiliary-ucs``)."""

from __future__ import annotations

import random
from typing import Any

import pytest

from plexos2gtopt import _uc_simplify as S
from plexos2gtopt._uc_native import NativeReport


def _gen(name: str, attr: str = "generation") -> str:
    return f'generator("{name}").{attr}'


def _dv(name: str) -> str:
    return f'decision_variable("{name}").value'


def _uc(name: str, expression: str, **extra: Any) -> dict[str, Any]:
    return {"uid": len(name) + 100, "name": name, "expression": expression, **extra}


def _system(**extra: Any) -> dict[str, Any]:
    return {
        "generator_array": [
            {"name": "A", "pmax": 100.0},
            {"name": "B", "pmax": 80.0},
            {"name": "BIG", "pmax": 375.0, "initial_generation": 390.0},
            {"name": "SOLAR", "pmax": [[0.0, 50.0]]},
            {"name": "GROW", "pmax": 10.0, "expmod": 5.0},
        ],
        "line_array": [
            {"name": "L", "tmax_ab": 300.0, "tmax_ba": 200.0},
            {"name": "OPEN"},
        ],
        "battery_array": [{"name": "BAT", "pmax_discharge": 80.0, "pmax_charge": 60.0}],
        **extra,
    }


def _simplify(
    ucs: list[dict[str, Any]], **extra: Any
) -> tuple[dict[str, dict[str, Any]], NativeReport]:
    report = NativeReport()
    out = S.simplify_user_constraints(_system(**extra), ucs, report)
    return {u["name"]: u for u in out}, report


@pytest.mark.parametrize(
    ("expression", "kept"),
    [
        (f"1 * {_gen('A')} + 1 * {_gen('B')} <= 180", False),
        (f"1 * {_gen('A')} + 1 * {_gen('B')} <= 179", True),
        (f"1 * {_gen('A')} >= 0", False),
        (f"1 * {_gen('A')} >= 1", True),
        ('1 * line("L").flow <= 300', False),
        ('-1 * line("L").flow <= 199', True),
        ('1 * line("L").flow >= -200', False),
        ('1 * line("OPEN").flow <= 9000', True),
        ('1 * line("GONE").flow <= 9000', True),
        ('1 * battery("BAT").charge <= 60', False),
        ('1 * battery("BAT").energy <= 1e6', True),
        ('1 * reserve_provision("P").up >= 0', False),
        ('1 * reserve_provision("P").up <= 9000', True),
        ('1 * commitment("uc_A").status <= 1', False),
        (f"1 * {_gen('GROW')} <= 10", True),
        (f"1 * {_gen('A')} = 100", True),
        (f"1 * {_gen('A')} - 1 * {_gen('A', 'generation_prev')} <= 100", False),
        # The state before the first block may lie above pmax.
        (f"1 * {_gen('BIG', 'generation_prev')} <= 375", True),
    ],
)
def test_redundant_rows(expression: str, kept: bool) -> None:
    """A row goes only when the bounds satisfy it."""
    out, report = _simplify([_uc("ROW", expression)])
    assert ("ROW" in out) is kept
    assert len(report.never_binding) == (0 if kept else 1)


def test_redundant_per_block_and_soft_rows() -> None:
    """Blocks are compared one by one; special rows are left alone."""
    row = f"1 * {_gen('SOLAR')} <= 1"
    ucs = [
        _uc("NIGHT", row, rhs=[[0.0, 50.0]]),
        _uc("SWAPPED", row, rhs=[[50.0, 0.0]]),
        _uc("SOFT", f"1 * {_gen('A')} <= 100", penalty=5.0, slack_name="s"),
        _uc("DAILY", f"1 * {_gen('A')} <= 100", daily_sum=True),
        _uc("STUB", f"1 * {_gen('A')} <= 100", active=False),
        _uc("LENGTH", row, rhs=[[50.0, 50.0, 50.0]]),
        _uc("FILE", row, rhs="some_table"),
        _uc("SUM", "sum(generator(all).generation) <= 1"),
    ]
    out, _ = _simplify(ucs)
    assert set(out) == {"SWAPPED", "DAILY", "STUB", "LENGTH", "FILE", "SUM"}


def _contingency() -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    dvs = [{"name": "C", "lower_bound": 300.0, "upper_bound": 400.0}, {"name": "LIM"}]
    ucs = [
        _uc(
            "BIG_Cmp", f"-1 * {_gen('BIG')} - 1 * {_dv('LIM')} + 1 * {_dv('C')} >= 8.4"
        ),
        _uc(
            "A_Comparison", f"-1 * {_gen('A')} - 1 * {_dv('LIM')} + 1 * {_dv('C')} >= 0"
        ),
        _uc("L_def", f"-1 * {_gen('B')} + 1 * {_dv('LIM')} = 0"),
        _uc("Together", f"1 * {_dv('LIM')} + 1 * {_dv('C')} <= 400"),
    ]
    return dvs, ucs


def test_largest_unit_rows() -> None:
    """``C`` and ``L`` go: the rows act on the units themselves."""
    dvs, ucs = _contingency()
    out, report = _simplify(ucs, decision_variable_array=dvs)
    assert out["BIG_Cmp"]["expression"] == (
        f"2 * {_gen('B')} + 1 * {_gen('BIG')} <= 391.6"
    )
    # A (100) + 2 x B (80) <= 400 never binds, B <= 400 - 300 neither.
    assert set(out) == {"BIG_Cmp"}
    assert {e["variable"] for e in report.eliminated} == {"C", "LIM"}


def test_kept_variables() -> None:
    """Cost, integrality, a soft row or another user keep the variable."""
    row = _uc("ROW", f"1 * {_gen('BIG')} - 200 * {_dv('X')} <= 0")
    base = {"name": "X", "lower_bound": 0.0, "upper_bound": 1.0}
    for dv, extra, uc in (
        ({**base, "cost": 1.0}, {}, row),
        ({**base, "integer": True}, {}, row),
        (base, {}, {**row, "penalty": 10.0}),
        (base, {}, {**row, "scope": "stage"}),
        (base, {"reserve_zone_array": [{"name": "Z", "urreq": "X"}]}, row),
    ):
        out, report = _simplify([uc], decision_variable_array=[dv], **extra)
        assert out["ROW"] == uc
        assert not report.eliminated
    out, _ = _simplify([row], decision_variable_array=[base])
    assert out["ROW"]["expression"] == f"1 * {_gen('BIG')} <= 200"


def test_unbounded_variable_and_growth() -> None:
    """A one-sided row vanishes; a projection that adds rows is skipped."""
    out, _ = _simplify(
        [_uc("FLOOR", f"1 * {_dv('I')} >= 6")], decision_variable_array=[{"name": "I"}]
    )
    assert not out
    units = ("A", "B", "BIG")
    grow = [_uc(f"lo_{g}", f"1 * {_gen(g)} - 1 * {_dv('T')} <= -5") for g in units] + [
        _uc(f"up_{g}", f"1 * {_dv('T')} + {k} * {_gen(g)} <= {20 * k}")
        for k, g in zip((2, 3, 5), units, strict=True)
    ]
    out, report = _simplify(grow, decision_variable_array=[{"name": "T"}])
    assert list(out.values()) == grow
    assert not report.eliminated


def test_new_names_and_uids_are_unique() -> None:
    """One row that meets two upper rows gives two names and two uids."""
    ucs = [
        _uc("LOW", f"1 * {_gen('BIG')} - 1 * {_dv('T')} <= 0", uid=1),
        _uc("UP1", f"1 * {_dv('T')} + 1 * {_gen('A')} <= 200", uid=2),
        _uc("UP2", f"1 * {_dv('T')} + 1 * {_gen('B')} <= 200", uid=3),
    ]
    out, _ = _simplify(ucs, decision_variable_array=[{"name": "T"}])
    assert set(out) == {"LOW", "LOW_2"}
    assert len({u["uid"] for u in out.values()}) == 2


def test_open_hours() -> None:
    """Only the "no limit" hours change, and they stay open."""
    ucs = [
        _uc("LE", '1 * line("L").flow <= 1', rhs=[[250.0, 1.0e5]]),
        _uc("GE", '1 * line("L").flow >= 1', rhs=[[-150.0, -1.0e4]]),
        _uc("UNKNOWN", '1 * line("OPEN").flow <= 1', rhs=[[250.0, 1.0e5]]),
    ]
    out, report = _simplify(ucs)
    assert out["LE"]["rhs"][0] == pytest.approx([250.0, 330.0])
    assert out["GE"]["rhs"][0] == pytest.approx([-150.0, -220.0])
    assert out["UNKNOWN"] == ucs[2]
    assert [r["hours"] for r in report.open_hours] == [1, 1]


_X: S.Ref = ("decision_variable", "X", "value")


def _fits(
    ucs: list[dict[str, Any]], point: dict[S.Ref, float], low: float, high: float
) -> float:
    """Room some ``X`` in ``[low, high]`` leaves in every row (< 0: none)."""
    room = float("inf")
    for uc in ucs:
        row = S.read_row(uc)
        assert row is not None
        rest = row.rhs[0] - sum(c * point[r] for r, c in row.terms.items() if r != _X)
        coef = row.terms.get(_X, 0.0)
        if coef == 0.0:
            room = min(room, -abs(rest) if row.equality else rest)
            continue
        if row.equality or coef > 0:
            high = min(high, rest / coef)
        if row.equality or coef < 0:
            low = max(low, rest / coef)
    return min(room, high - low)


@pytest.mark.parametrize("seed", range(40))
def test_projection_is_exact(seed: int) -> None:
    """Random rows: a dispatch fits the new rows iff some ``X`` fits the old."""
    rng = random.Random(seed)
    lower, upper = sorted(rng.uniform(-100, 200) for _ in range(2))
    dv = {"name": "X", "lower_bound": lower, "upper_bound": upper}
    ucs = []
    for i in range(rng.randint(1, 4)):
        gens = " ".join(f"{rng.choice((-2, 1, 3)):+d} * {_gen(g)}" for g in "AB")
        op = rng.choice(("<=", ">=", "=") if i == 0 else ("<=", ">="))
        coef = rng.choice((-2, -1, 1, 4))
        text = f"{coef:+d} * {_dv('X')} {gens} {op} {rng.uniform(-150, 300):.6f}"
        ucs.append(_uc(f"R{i}", text, uid=i + 1))
    out, _ = _simplify(ucs, decision_variable_array=[dv])
    new = list(out.values())
    for _ in range(200):
        point = {
            ("generator", "A", "generation"): rng.uniform(0, 100),
            ("generator", "B", "generation"): rng.uniform(0, 80),
        }
        old_room = _fits(ucs, point, lower, upper)
        new_room = _fits(new, point, lower, upper)
        if min(abs(old_room), abs(new_room)) > 1e-6:
            assert (new_room > 0) is (old_room > 0)
