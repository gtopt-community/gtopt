# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS shadow units of gas / steam turbines -> ``Commitment.status_sum``.

The equivalence tests solve two MIPs with HiGHS (scipy): the PLEXOS form
(shadow generator, equality row) and the native form.  The small model below
is written from the formulation, not from gtopt: it also checks the hand
numbers of ``cases/uc_machine_status``.
"""

from __future__ import annotations

import copy
import json
from pathlib import Path
from typing import Any

import numpy as np
import pytest
from scipy.optimize import LinearConstraint, milp
from scipy.sparse import lil_matrix

from plexos2gtopt import _uc_exact_native as E
from plexos2gtopt._fuel_variants import merge_fuel_variants
from plexos2gtopt._uc_native import NativeReport, parse_linear

_CASES = Path(__file__).resolve().parents[3] / "cases" / "uc_machine_status"
_VOLL = 1.0e5


class _Model:
    """Rows and columns of a small MIP."""

    def __init__(self) -> None:
        self.cost: list[float] = []
        self.upper: list[float] = []
        self.integer: list[int] = []
        self.rows: list[tuple[dict[int, float], float, float]] = []

    def col(self, cost: float = 0.0, upper: float = 1.0, integer: int = 0) -> int:
        self.cost.append(cost)
        self.upper.append(upper)
        self.integer.append(integer)
        return len(self.cost) - 1

    def row(self, terms: dict[int, float], low: float, high: float) -> None:
        self.rows.append((terms, low, high))

    def solve(self) -> tuple[float, np.ndarray]:
        matrix = lil_matrix((len(self.rows), len(self.cost)))
        for i, (terms, _, _) in enumerate(self.rows):
            for j, v in terms.items():
                matrix[i, j] = v
        res = milp(
            np.array(self.cost),
            constraints=LinearConstraint(
                matrix.tocsr(), [r[1] for r in self.rows], [r[2] for r in self.rows]
            ),
            bounds=(0.0, np.array(self.upper)),
            integrality=np.array(self.integer),
            options={"mip_rel_gap": 1e-9},
        )
        assert res.success, res.message
        return float(res.fun), res.x


def _commitment(m: _Model, c: dict[str, Any], n: int) -> dict[str, list[int]]:
    """u / v / w of one commitment: logic, minimum times, count of starts."""
    first = float(c.get("initial_status", 0.0))
    u = [m.col(c.get("noload_cost", 0.0), integer=1) for _ in range(n)]
    v = [m.col(c.get("startup_cost", 0.0), integer=1) for _ in range(n)]
    w = [m.col(c.get("shutdown_cost", 0.0), integer=1) for _ in range(n)]
    for t in range(n):
        terms = {u[t]: 1.0, v[t]: -1.0, w[t]: 1.0}
        rhs = first if t == 0 else 0.0
        if t:
            terms[u[t - 1]] = -1.0
        m.row(terms, rhs, rhs)
        m.row({v[t]: 1.0, w[t]: 1.0}, 0.0, 1.0)
        for field, cols, sign, top in (
            ("min_up_time", v, -1.0, 0.0),
            ("min_down_time", w, 1.0, 1.0),
        ):
            span = int(c.get(field, 0))
            if span:
                row = {cols[k]: 1.0 for k in range(max(0, t - span + 1), t + 1)}
                row[u[t]] = sign
                m.row(row, -np.inf, top)
    if "max_starts" in c:
        m.row(dict.fromkeys(v, 1.0), 0.0, float(c["max_starts"]))
    return {"status": u, "startup": v, "shutdown": w}


def _solve(system: dict[str, Any]) -> tuple[float, dict[str, float]]:
    """Optimum [$] and the starts of every commitment (blocks of 1 h)."""
    load = system["demand_array"][0]["lmax"][0]
    n = len(load)
    m = _Model()
    power = {
        g["name"]: [
            m.col(g["gcost"], float(g.get("pmax", g.get("capacity")))) for _ in load
        ]
        for g in system["generator_array"]
    }
    top = {g["name"]: float(g.get("pmax", g.get("capacity"))) for g in
           system["generator_array"]}  # fmt: skip
    for t, value in enumerate(load):
        balance = {cols[t]: 1.0 for cols in power.values()}
        balance[m.col(_VOLL, value)] = 1.0
        m.row(balance, value, value)
    refs: dict[str, dict[str, list[int]]] = {}
    for c in system["commitment_array"]:
        refs[c["name"]] = _commitment(m, c, n)
        gates = c.get("members") or ([c] if "generator" in c else [])
        for gate in gates:
            u = refs[c["name"]]["status"]
            if gate is not c:
                u = [m.col() for _ in load]
                refs[gate["name"]] = {"status": u}
            for t in range(n):
                p = power[gate["generator"]][t]
                m.row({p: 1.0, u[t]: -top[gate["generator"]]}, -np.inf, 0.0)
                m.row({p: 1.0, u[t]: -gate.get("pmin", 0.0)}, 0.0, np.inf)
        if "members" in c:
            for t in range(n):
                share = {refs[k["name"]]["status"][t]: 1.0 for k in c["members"]}
                share[refs[c["name"]]["status"][t]] = -1.0
                m.row(share, 0.0, 0.0)
    for c in system["commitment_array"]:
        if "status_sum" in c:
            for t in range(n):
                row = {
                    refs[k["commitment"]]["status"][t]: k.get("coefficient", 1.0)
                    for k in c["status_sum"]
                }
                row[refs[c["name"]]["status"][t]] = -1.0
                m.row(row, 0.0, 0.0)
    for uc in system.get("user_constraint_array", []):
        plain = parse_linear(uc["expression"])
        assert plain is not None
        low = -np.inf if plain.op == "<=" else plain.rhs
        high = np.inf if plain.op == ">=" else plain.rhs
        for t in range(n):
            m.row(
                {
                    refs[name][attr][t]: coef
                    for (_, name, attr), coef in plain.terms.items()
                },
                low,
                high,
            )
    value, x = m.solve()
    starts = {
        name: float(sum(x[j] for j in cols["startup"]))
        for name, cols in refs.items()
        if "startup" in cols
    }
    return value, starts


def _ref(name: str, attr: str = "status") -> str:
    return f'commitment("{name}").{attr}'


def _plexos(load: list[float], **tg: Any) -> dict[str, Any]:
    """Open cycle (two fuels), closed cycle, and shadow units TG and TV."""
    gens = [
        ("OC_DIE", 90.0, 50.0),
        ("OC_GNL", 60.0, 50.0),
        ("CC", 40.0, 100.0),
        ("P", 300.0, 500.0),
        ("TG", 0.0, 0.01),
        ("TV", 0.0, 0.01),
    ]
    rows = [
        (
            "ConfTG",
            f"-1 * {_ref('uc_TG')} + 1 * {_ref('uc_DIE')} + 1 * {_ref('uc_GNL')}"
            f" + 1 * {_ref('uc_CC')} = 0",
        ),
        ("ConfTV", f"-1 * {_ref('uc_TV')} + 1 * {_ref('uc_CC')} = 0"),
        ("Security", f"1 * {_ref('uc_cfg_TG')} >= 0"),
    ]
    return {
        "demand_array": [{"uid": 1, "name": "d", "lmax": [load]}],
        "generator_array": [
            {"uid": i, "name": n, "bus": 1, "gcost": c, "pmax": p}
            for i, (n, c, p) in enumerate(gens, start=1)
        ],
        "commitment_array": [
            {
                "uid": 1,
                "name": "uc_cfg_OC",
                "members": [
                    {"generator": "OC_DIE", "name": "uc_DIE", "pmin": 10.0},
                    {"generator": "OC_GNL", "name": "uc_GNL", "pmin": 10.0},
                ],
            },
            {"uid": 2, "name": "uc_CC", "generator": "CC", "pmin": 40.0},
            {
                "uid": 3,
                "name": "uc_cfg_TG",
                "startup_cost_mode": "member",
                "members": [
                    {
                        "generator": "TG",
                        "name": "uc_TG",
                        "pmin": 0.01,
                        "startup_cost": 1000.0,
                    }
                ],
                "ramp_up": 5.0,
                "initial_power": 0.0,
                **tg,
            },
            {
                "uid": 4,
                "name": "uc_TV",
                "generator": "TV",
                "pmin": 0.01,
                "startup_cost": 500.0,
            },
        ],
        "user_constraint_array": [
            {"uid": i, "name": n, "expression": x}
            for i, (n, x) in enumerate(rows, start=1)
        ],
    }


def _native(system: dict[str, Any]) -> tuple[dict[str, Any], NativeReport]:
    out, report = copy.deepcopy(system), NativeReport()
    out["user_constraint_array"] = E.promote_exact_rows(
        out, out["user_constraint_array"], report
    )
    return out, report


def test_shadow_units_become_machines() -> None:
    """The rows and the generators of 0.01 MW go; the names stay."""
    system, report = _native(_plexos([30.0], shutdown_cost=200.0, min_up_time=3))
    assert [g["name"] for g in system["generator_array"]] == [
        "OC_DIE",
        "OC_GNL",
        "CC",
        "P",
    ]
    machines = {c["name"]: c for c in system["commitment_array"] if "status_sum" in c}
    description = machines["uc_TG"].pop("description")
    assert "'TG'" in description
    assert machines["uc_TG"] == {
        "uid": 3,
        "name": "uc_TG",
        "startup_cost": 1000.0,
        "shutdown_cost": 200.0,
        "min_up_time": 3,
        "status_sum": [{"commitment": "uc_cfg_OC"}, {"commitment": "uc_CC"}],
    }
    assert machines["uc_TV"]["status_sum"] == [{"commitment": "uc_CC"}]
    # the row on the old configuration reads the machine
    assert system["user_constraint_array"] == [
        {"uid": 3, "name": "Security", "expression": f"1 * {_ref('uc_TG')} >= 0"}
    ]
    assert [e["target"] for e in report.exact] == [
        "Commitment(uc_TG).status_sum, no generator TG (0.01 MW)",
        "Commitment(uc_TV).status_sum, no generator TV (0.01 MW)",
    ]


@pytest.mark.parametrize(
    ("load", "fields"),
    [
        ([30.0, 100.0, 30.0], {}),
        ([30.0, 0.0, 30.0], {"shutdown_cost": 200.0}),
        ([30.0, 0.0, 30.0, 30.0], {"min_up_time": 2, "max_starts": 1}),
        ([30.0, 0.0, 30.0, 0.0, 0.0, 30.0], {"min_down_time": 2}),
        ([150.0, 30.0, 120.0, 0.0, 45.0], {"shutdown_cost": 50.0, "min_up_time": 3}),
    ],
)
def test_same_optimum(load: list[float], fields: dict[str, Any]) -> None:
    """The energy of the shadow units is the only difference."""
    plexos = _plexos(load, **fields)
    native, _ = _native(plexos)
    # the model gives the start cost of the only member to its configuration
    entry = plexos["commitment_array"][2]
    entry["startup_cost"] = entry["members"][0]["startup_cost"]
    before, starts_before = _solve(plexos)
    after, starts_after = _solve(native)
    # two units of 0.01 MW, worth the peaker (300 $/MWh) at most
    assert before - 1e-6 <= after <= before + 0.02 * 300.0 * len(load) + 1e-6
    assert starts_after["uc_TG"] == pytest.approx(starts_before["uc_cfg_TG"])
    assert starts_after["uc_TV"] == pytest.approx(starts_before["uc_TV"])
    # and with no energy in them the optimum is the same
    for g in plexos["generator_array"][-2:]:
        g["pmax"] = 0.0
    for c in (
        plexos["commitment_array"][2]["members"][0],
        plexos["commitment_array"][3],
    ):
        c["pmin"] = 0.0
    assert _solve(plexos)[0] == pytest.approx(after, rel=1e-9)


@pytest.mark.parametrize("name", ["switch", "restart", "max_starts", "exclusive"])
def test_hand_numbers_of_the_case(name: str) -> None:
    """``cases/uc_machine_status`` against the model of this file."""
    system = json.loads((_CASES / f"{name}.json").read_text("utf-8"))["system"]
    expected = json.loads((_CASES / "expected.json").read_text("utf-8"))[name]
    value, starts = _solve(system)
    assert value == pytest.approx(expected["objective"])
    for check in expected["checks"]:
        if check["file"] == "Commitment/startup_sol":
            unit = {3: "TG", 4: "TV"}[check["uid"]]
            assert starts[unit] == pytest.approx(check["sum"])


def _changed(edit: Any) -> tuple[dict[str, Any], NativeReport]:
    system = _plexos([30.0])
    edit(system)
    return _native(system)


def test_shadow_generator_stays_when_used() -> None:
    """The row leaves in any case: the unit follows the sum."""
    edits = {
        "it has a real output": lambda s: s["generator_array"][4].update(pmax=5.0),
        "its capacity is not a plain pmax": lambda s: s["generator_array"][4].update(
            capmax=1.0
        ),
        "its commitment has rules for the output": lambda s: s["commitment_array"][
            2
        ].update(wear_hour_cost=1.0),
        "its costs are schedules": lambda s: s["commitment_array"][2].update(
            startup_cost=[[1.0]]
        ),
        "reserve_provision r uses it": lambda s: s.update(
            reserve_provision_array=[{"uid": 1, "name": "r", "generator": "TG"}]
        ),
        "the row OUT reads its output": lambda s: s["user_constraint_array"].append(
            {
                "uid": 9,
                "name": "OUT",
                "expression": '1 * generator("TG").generation + '
                '1 * generator("CC").generation <= 90',
            }
        ),
    }
    for reason, edit in edits.items():
        system, report = _changed(edit)
        assert any(reason in e["target"] for e in report.exact), reason
        entry = next(c for c in system["commitment_array"] if c["uid"] == 3)
        assert entry["members"] and entry["status_sum"], reason
        assert any(g["name"] == "TG" for g in system["generator_array"])


def test_inactive_row_forgets_the_generator() -> None:
    """A row PLEXOS does not use (Generation_Calculation) keeps nothing."""
    expression = '1 * generator("TG").generation + 1 * generator("CC").generation = 0'
    alone = '1 * generator("TG").generation <= 5'
    system, _ = _changed(
        lambda s: s["user_constraint_array"].extend(
            {"uid": i, "name": n, "expression": x, "active": False}
            for i, n, x in ((8, "ALONE", alone), (9, "OUT", expression))
        )
    )
    assert len(system["user_constraint_array"]) == 2
    assert "TG" not in {g["name"] for g in system["generator_array"]}
    assert system["user_constraint_array"][-1]["expression"] == (
        '1 * generator("CC").generation = 0'
    )


def test_rows_the_statuses_keep() -> None:
    """One stop per hour of one unit is always true; of two units it is not."""

    def edit(s: dict[str, Any]) -> None:
        one = f"1 * {_ref('uc_TG', 'shutdown')}"
        two = f"{one} + 1 * {_ref('uc_TV', 'shutdown')}"
        for i, (name, left) in enumerate((("ONE", one), ("TWO", two)), start=8):
            s["user_constraint_array"].append(
                {"uid": i, "name": name, "expression": f"{left} <= 1"}
            )

    system, report = _changed(edit)
    names = {u["name"] for u in system["user_constraint_array"]}
    assert names == {"Security", "TWO"}
    assert [e["name"] for e in report.never_binding] == ["ONE"]


def test_member_costs_add_up() -> None:
    system, _ = _changed(lambda s: s["commitment_array"][2].update(startup_cost=11.0))
    entry = next(c for c in system["commitment_array"] if c["uid"] == 3)
    assert entry["startup_cost"] == 1011.0


def test_rows_that_stay() -> None:
    """Every refusal keeps its row and gives the reason."""

    def row(expression: str) -> Any:
        return lambda s: s["user_constraint_array"].__setitem__(
            0, {"uid": 1, "name": "ConfTG", "expression": expression}
        )

    def second_member(s: dict[str, Any]) -> None:
        s["commitment_array"][2]["members"].append({"generator": "P", "name": "uc_P"})

    edits = {
        "uc_NO is not a commitment of the case": row(
            f"-1 * {_ref('uc_NO')} + 1 * {_ref('uc_CC')} = 0"
        ),
        "uc_NO is not a commitment": row(
            f"-1 * {_ref('uc_TG')} + 1 * {_ref('uc_NO')} = 0"
        ),
        "uc_CC is not the commitment of a unit": lambda s: (
            row(f"-1 * {_ref('uc_CC')} + 1 * {_ref('uc_TV')} = 0")(s),
            s["commitment_array"][1].update(demand="d"),
        ),
        "uc_TG is one of several variants of uc_cfg_TG": second_member,
        "uc_TG already has a sum": lambda s: s["commitment_array"][2].update(
            status_sum=[{"commitment": "uc_CC"}]
        ),
        "uc_cfg_TG is a variant of the same unit as uc_TG": row(
            f"-1 * {_ref('uc_TG')} + 1 * {_ref('uc_cfg_TG')} = 0"
        ),
        "uc_TV is a machine itself": lambda s: (
            row(f"-1 * {_ref('uc_TG')} + 1 * {_ref('uc_TV')} = 0")(s),
            s["commitment_array"][3].update(status_sum=[{"commitment": "uc_CC"}]),
        ),
        "uc_CC is a term of another machine": lambda s: s[
            "user_constraint_array"
        ].append(
            {
                "uid": 9,
                "name": "LAST",
                "expression": f"-1 * {_ref('uc_CC')} + 1 * {_ref('uc_GNL')} = 0",
            }
        ),
    }
    for reason, edit in edits.items():
        system, report = _changed(edit)
        left = [e for e in report.left if reason in e["reason"]]
        assert left, (reason, report.left)
        names = {u["name"] for u in system["user_constraint_array"]}
        assert left[0]["name"] in names


def test_other_shapes_are_no_machines() -> None:
    for expression in (
        f"1 * {_ref('uc_CC')} + 1 * {_ref('uc_TG')} = 1",
        f"1 * {_ref('uc_CC')} - 1 * {_ref('uc_TG')} <= 0",
        f"1 * {_ref('uc_CC')} + 1 * {_ref('uc_TG')} = 0",
        f"1 * {_ref('uc_CC', 'startup')} - 1 * {_ref('uc_TG')} = 0",
        f"1 * {_ref('uc_CC')} + 1 * {_ref('uc_TV')} - 1 * {_ref('uc_TG')}"
        f" - 1 * {_ref('uc_GNL')} = 0",
    ):
        row = E.read_row({"uid": 1, "name": "x", "expression": expression})
        assert row is not None
        assert E.machine_terms(row) is None


def test_coefficients_and_sign() -> None:
    """The machine is the lone term, whichever its sign."""
    row = E.read_row(
        {
            "uid": 1,
            "name": "x",
            "expression": f"2 * {_ref('uc_TG')} - 1 * {_ref('uc_CC')}"
            f" - 2 * {_ref('uc_GNL')} = 0",
        }
    )
    assert row is not None
    assert E.machine_terms(row) == ("uc_TG", {"uc_CC": 0.5, "uc_GNL": 1.0})
    system, _ = _changed(
        lambda s: s["user_constraint_array"].__setitem__(
            0,
            {
                "uid": 1,
                "name": "ConfTG",
                "expression": f"-2 * {_ref('uc_TG')} + 1 * {_ref('uc_CC')}"
                f" + 2 * {_ref('uc_GNL')} = 0",
            },
        )
    )
    entry = next(c for c in system["commitment_array"] if c["uid"] == 3)
    assert entry["status_sum"] == [
        {"commitment": "uc_CC", "coefficient": 0.5},
        {"commitment": "uc_GNL"},
    ]


# ── the machine is no fuel variant of the unit ────────────────────────────


def _turbine() -> dict[str, Any]:
    """CANDELARIA-like: two fuels and the machine, all called ``U_<fuel>``."""
    names = ("U_DIE", "U_GNL_A", "U_CA_GNL")
    return {
        "options": {"model_options": {}},
        "system": {
            "demand_array": [{"uid": 1, "name": "d", "lmax": [[100.0]]}],
            "generator_array": [
                {"uid": i, "name": n, "bus": 1, "gcost": c, "pmax": p}
                for i, (n, c, p) in enumerate(
                    zip(names, (90.0, 50.0, 0.0), (100.0, 100.0, 0.01), strict=True),
                    start=1,
                )
            ],
            "commitment_array": [
                {
                    "uid": i,
                    "name": f"uc_{n}",
                    "generator": n,
                    "startup_cost": 100.0 if n == "U_CA_GNL" else 0.0,
                }
                for i, n in enumerate(names, start=1)
            ],
            "user_constraint_array": [
                {
                    "uid": 1,
                    "name": "U_ConfCA",
                    "expression": f"-1 * {_ref('uc_U_CA_GNL')} + "
                    f"1 * {_ref('uc_U_DIE')} + 1 * {_ref('uc_U_GNL_A')} = 0",
                }
            ],
        },
    }


def test_machine_is_not_a_fuel_variant() -> None:
    """As a member it halves the unit: Σ shares = 1 and share = Σ others."""
    planning = _turbine()
    report = merge_fuel_variants(planning)
    assert report.groups == {"uc_cfg_U": ["uc_U_DIE", "uc_U_GNL_A"]}
    assert "sum of other variants (U_ConfCA)" in report.excluded["uc_U_CA_GNL"]
    cost = 100.0 * 50.0 + 100.0
    # the row kept (--plexos-native-ucs ramps|none): the fictitious generator
    # of the machine still gives its 0.01 MW
    assert _solve(planning["system"])[0] == pytest.approx(cost - 0.01 * 50.0)
    system, native = _native(planning["system"])
    assert not system["user_constraint_array"]
    assert len(native.exact) == 1
    assert _solve(system)[0] == pytest.approx(cost)
