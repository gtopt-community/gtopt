# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""User constraints written as native fields (``--plexos-native-ucs``)."""

from __future__ import annotations

import copy
import json
import subprocess
from pathlib import Path
from typing import Any

import pytest
from gtopt_shared.testing.built_gtopt import resolve_built_gtopt

from plexos2gtopt import _uc_exact_native as E
from plexos2gtopt._uc_native import NativeReport, native_names


def _st(name: str, attr: str = "status") -> str:
    return f'commitment("{name}").{attr}'


def _gen(name: str) -> str:
    return f'generator("{name}").generation'


def _uc(name: str, expression: str, **extra: Any) -> dict[str, Any]:
    return {"uid": 1, "name": name, "expression": expression, **extra}


def _system() -> dict[str, Any]:
    return {
        "generator_array": [
            {"uid": i, "name": n, "pmax": 100.0}
            for i, n in enumerate(("A", "B", "C", "GAS", "DIE", "GNL"), start=1)
        ],
        "commitment_array": [
            {"uid": 1, "name": "uc_A", "generator": "A", "initial_status": 1.0},
            {"uid": 2, "name": "uc_B", "generator": "B", "startup_cost": 9.0},
            {"uid": 3, "name": "uc_C", "generator": "C"},
            {
                "uid": 4,
                "name": "uc_cfg",
                "initial_status": 1.0,
                "members": [
                    {"generator": "DIE", "name": "uc_DIE"},
                    {"generator": "GNL"},
                ],
            },
            {"uid": 5, "name": "uc_dem", "demand": "D"},
        ],
        "plant_array": [
            {"uid": 7, "name": "P", "generator_names": ["B", "A"], "pmax": 150.0}
        ],
        "line_array": [
            {"uid": 1, "name": "L", "tmax_ab": 300.0, "tmax_ba": 200.0},
            {
                "uid": 2,
                "name": "SOFT",
                "tmax_ab": 9.0,
                "tmax_ba": 9.0,
                "overload_penalty": 1.0,
            },
            {"uid": 3, "name": "OPEN"},
        ],
    }


def _run(
    *ucs: dict[str, Any],
    system: dict[str, Any] | None = None,
    flowgates: bool = True,
    **options: Any,
) -> tuple[dict[str, Any], dict[str, dict[str, Any]], NativeReport]:
    system = _system() if system is None else system
    report = NativeReport()
    out = E.promote_exact_rows(
        system, ucs, report, model_options=options, flowgates=flowgates
    )
    return system, {u["name"]: u for u in out}, report


def _by_uid(system: dict[str, Any]) -> dict[str, Any]:
    """The commitments give their generators by uid."""
    uids = {g["name"]: g["uid"] for g in system["generator_array"]}
    for c in system["commitment_array"]:
        for gate in c.get("members") or [c]:
            if "generator" in gate:
                gate["generator"] = uids[gate["generator"]]
    return system


def _by_name(system: dict[str, Any], key: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in system[key]}


def test_unit_off_is_removed() -> None:
    """The commitment goes, and its terms leave the other rows."""
    system, rows, report = _run(
        _uc("OFF", f"-1 * {_st('uc_C')} = 0"),
        _uc("SUM", f"2 * {_st('uc_C')} + 1 * {_st('uc_B')} >= 1", rhs=[[0, 1]]),
        _uc("ALONE", f"1 * {_st('uc_C')} <= 1"),
        _uc("STUB", f"1 * {_st('uc_C')} >= 1", active=False),
    )
    assert "uc_C" not in _by_name(system, "commitment_array")
    assert _by_name(system, "generator_array")["C"]["pmax"] == 0.0
    assert rows == {
        "SUM": _uc("SUM", f"1 * {_st('uc_B')} >= 1", rhs=[[0, 1]]),
    }
    assert list(native_names(report)) == ["OFF"]


def test_variant_off_leaves_its_configuration() -> None:
    system, rows, _ = _run(_uc("OFF", f"1 * {_st('uc_DIE')} <= 0"))
    assert not rows
    config = _by_name(system, "commitment_array")["uc_cfg"]
    assert [m["generator"] for m in config["members"]] == ["GNL"]
    assert _by_name(system, "generator_array")["DIE"]["pmax"] == 0.0


def test_unit_on_before_the_horizon_is_pinned() -> None:
    """Its shutdown cost stays in the objective."""
    system, rows, report = _run(_uc("OFF", f"1 * {_st('uc_A')} = 0"))
    assert not rows
    assert _by_name(system, "commitment_array")["uc_A"]["fixed_status"] == 0.0
    assert "on before the first block" in report.exact[0]["target"]


def _changed(kind: str, name: str, **fields: Any) -> dict[str, Any]:
    system = _system()
    _by_name(system, kind)[name].update(fields)
    return system


@pytest.mark.parametrize(
    ("system", "unit", "extra", "reason"),
    [
        (_system(), "uc_dem", None, "not the status of one generator"),
        (_system(), "gone", None, "not the status of one generator"),
        (_system(), "uc_cfg", None, "not the status of one generator"),
        (
            _changed("commitment_array", "uc_C", must_run=True),
            "uc_C",
            None,
            "commitment schedule",
        ),
        (
            _changed("commitment_array", "uc_A", min_up_time=5.0, initial_hours=2.0),
            "uc_A",
            None,
            "on before the first block",
        ),
        (
            {**_system(), "reserve_provision_array": [{"name": "R", "g": ["DIE"]}]},
            "uc_DIE",
            None,
            "reserve_provision R uses it",
        ),
        (
            _changed("generator_array", "DIE", expmod=2.0),
            "uc_DIE",
            None,
            "not a plain pmax",
        ),
        (
            _changed("generator_array", "DIE", pmin=2.0),
            "uc_DIE",
            None,
            "minimum output",
        ),
        (
            _changed(
                "commitment_array",
                "uc_cfg",
                members=[{"generator": "DIE", "name": "uc_DIE"}],
            ),
            "uc_DIE",
            None,
            "only variant",
        ),
        (_system(), "uc_DIE", f"sum({_st('uc_DIE')}) <= 1", "row OTHER"),
        (_system(), "uc_DIE", f"1 * {_st('uc_DIE')} >= 1", "row OTHER"),
    ],
)
def test_unit_off_refusals(
    system: dict[str, Any], unit: str, extra: str | None, reason: str
) -> None:
    before = copy.deepcopy(system)
    ucs = [_uc("OFF", f"1 * {_st(unit)} = 0")]
    if extra:
        ucs.append(_uc("OTHER", extra))
    after, rows, report = _run(*ucs, system=system)
    assert "OFF" in rows
    assert after == before
    assert reason in report.left[0]["reason"]


def test_unit_used_elsewhere_is_pinned() -> None:
    """A soft row that only names the unit keeps the unit in the case."""
    system, rows, _ = _run(
        _uc("OFF", f"1 * {_st('uc_C')} = 0"),
        _uc("PAID", f"1 * {_st('uc_C')} >= 1", penalty=5.0),
    )
    assert set(rows) == {"PAID"}
    assert _by_name(system, "commitment_array")["uc_C"]["fixed_status"] == 0.0


def test_no_starts() -> None:
    system, rows, report = _run(
        _uc("NEVER", f"2 * {_st('uc_B', 'startup')} <= 0"),
        _uc("HOURS", f"1 * {_st('uc_A', 'startup')} <= 0", rhs=[[0, 1, 1]]),
        _uc("MEMBER", f"1 * {_st('uc_DIE', 'startup')} <= 0"),
        _uc("ONE", f"1 * {_st('uc_A', 'startup')} <= 1"),
    )
    assert set(rows) == {"HOURS", "MEMBER"}
    cmt = _by_name(system, "commitment_array")["uc_B"]
    assert (cmt["max_starts"], cmt["starts_scope"]) == (0, "horizon")
    reasons = {r["name"]: r["reason"] for r in report.left}
    assert "2 of 3 blocks" in reasons["HOURS"]
    assert "not a whole commitment" in reasons["MEMBER"]
    system = _changed("commitment_array", "uc_B", min_starts=1)
    _, rows, _ = _run(_uc("NEVER", f"1 * {_st('uc_B', 'startup')} <= 0"), system=system)
    assert set(rows) == {"NEVER"}


def test_exclusive_configurations() -> None:
    system, rows, _ = _run(
        _uc("P", f"1 * {_st('uc_C')} + 1 * {_st('uc_DIE')} <= 1"),
        _uc("SAME", f"2 * {_st('uc_A')} + 2 * {_st('uc_B')} <= 2"),
        _uc("TWO", f"1 * {_st('uc_A')} + 1 * {_st('uc_B')} <= 2"),
        _uc("DEMAND", f"1 * {_st('uc_A')} + 1 * {_st('uc_dem')} <= 1"),
        _uc("MIXED", f"1 * {_st('uc_A')} + 2 * {_st('uc_B')} <= 1"),
        system=_by_uid(_system()),
    )
    assert set(rows) == {"DEMAND", "MIXED"}
    assert system["plant_array"] == [
        {
            "uid": 7,
            "name": "P",
            "generator_names": ["B", "A"],
            "pmax": 150.0,
            "uniq_mutex": True,
        },
        # The name P is taken.
        {
            "uid": 8,
            "name": "P_row",
            "generator_names": ["C", "DIE"],
            "uniq_mutex": True,
        },
    ]


def test_exclusive_configurations_by_name() -> None:
    """Commitments that give their generator by name (the CEN form)."""
    system, rows, _ = _run(_uc("U", f"1 * {_st('uc_A')} + 1 * {_st('uc_C')} <= 1"))
    assert not rows
    plant = _by_name(system, "plant_array")["U"]
    assert plant["uniq_mutex"] is True
    assert set(plant["generator_names"]) == {"A", "C"}


def test_unit_off_by_uid() -> None:
    system, rows, _ = _run(
        _uc("OFF", f"1 * {_st('uc_C')} = 0"), system=_by_uid(_system())
    )
    assert not rows
    assert _by_name(system, "generator_array")["C"]["pmax"] == 0.0


def test_generation_caps() -> None:
    system, rows, report = _run(
        _uc("SMALLER", f"2 * {_gen('A')} + 2 * {_gen('B')} <= 240"),
        _uc("LARGER", f"1 * {_gen('A')} + 1 * {_gen('B')} <= 199"),
        _uc("NEW", f"-1 * {_gen('C')} - 1 * {_gen('GAS')} >= -90"),
        _uc("HOURS", f"1 * {_gen('C')} <= 90", rhs=[[90, 80]]),
        _uc("NEGATIVE", f"1 * {_gen('C')} <= -1"),
        _uc("GONE", f"1 * {_gen('Z')} <= 1"),
        _uc("MIN", f"1 * {_gen('C')} >= 1"),
        _uc("FIXED", f"1 * {_gen('C')} = 90"),
        _uc("SOFT", f"1 * {_gen('C')} <= 90", penalty=100.0),
    )
    assert set(rows) == {"HOURS", "NEGATIVE", "GONE", "MIN", "FIXED", "SOFT"}
    assert [p.get("pmax") for p in system["plant_array"]] == [120.0, 90.0]
    assert {r["name"] for r in report.left} == {"HOURS", "NEGATIVE", "GONE"}


@pytest.mark.parametrize("flowgates", [True, False])
def test_line_limits(flowgates: bool) -> None:
    flow = 'line("{}").flow'
    system, rows, report = _run(
        _uc("AB", f"2 * {flow.format('L')} <= 500"),
        _uc("BA", f"-1 * {flow.format('L')} <= 0", rhs=[[150, 100]]),
        _uc("AGAIN", f"1 * {flow.format('L')} <= 40"),
        _uc("FORCED", f"-1 * {flow.format('L')} <= -5"),
        _uc("BAND", f"1 * {flow.format('SOFT')} <= 5"),
        _uc("OPEN", f"1 * {flow.format('OPEN')} <= 5"),
        _uc("GONE", f"1 * {flow.format('GONE')} <= 5"),
        _uc("EQ", f"1 * {flow.format('L')} = 5"),
        flowgates=flowgates,
    )
    others = {"AGAIN", "FORCED", "BAND", "OPEN"}
    assert set(rows) == {"GONE", "EQ"} | (set() if flowgates else others)
    line = _by_name(system, "line_array")["L"]
    assert line["security_limit_ab"] == 250.0
    assert line["security_limit_ba"] == [[150, 100]]
    assert "ste_rating_ab" not in line
    assert len(report.left) == (1 if flowgates else 5)
    gates = {
        g["name"]: (g["lines"], g.get("max_flow"), g.get("min_flow"))
        for g in system.get("flowgate_array", [])
    }
    assert gates == (
        {
            "AGAIN": (["L"], 40.0, None),
            "FORCED": (["L"], None, 5.0),
            "BAND": (["SOFT"], 5.0, None),
            "OPEN": (["OPEN"], 5.0, None),
        }
        if flowgates
        else {}
    )


@pytest.mark.parametrize(
    ("mode", "rating", "fields", "promoted"),
    [
        ("preventive", "normal", {}, False),
        ("preventive", "normal", {"monitored": False}, True),
        ("report", "ste", {}, True),
        ("report", "ste", {"lte_rating_ab": 400.0}, False),
        ("corrective", "ste", {}, False),
    ],
)
def test_line_limit_under_contingencies(
    mode: str, rating: str, fields: dict[str, Any], promoted: bool
) -> None:
    """The post-contingency limit of the line does not move: where a field
    of the line would change it, the row is a flowgate."""
    system, rows, _ = _run(
        _uc("ROW", '1 * line("L").flow <= 250'),
        system=_changed("line_array", "L", **fields),
        contingency_mode=mode,
        contingency_rating=rating,
    )
    assert not rows
    line = _by_name(system, "line_array")["L"]
    assert ("security_limit_ab" in line) is promoted
    assert ("flowgate_array" in system) is not promoted
    if promoted and rating == "ste":
        assert (line["ste_rating_ab"], line["ste_rating_ba"]) == (300.0, 200.0)


def test_flowgate_names_are_unique() -> None:
    system = _changed("line_array", "L", overload_penalty=1.0)
    system["flowgate_array"] = [{"uid": 4, "name": "ROW", "lines": ["L", "OPEN"]}]
    system, rows, _ = _run(
        _uc("ROW", '-1 * line("L").flow <= 0', rhs=[[7, 8]]), system=system
    )
    assert not rows
    assert system["flowgate_array"][1] == {
        "uid": 5,
        "name": "ROW_row",
        "description": "PLEXOS ROW",
        "lines": ["L"],
        "min_flow": [[-7.0, -8.0]],
    }


def test_only_written_rows_count() -> None:
    """A family the user turned off is not enforced through an element."""
    report = NativeReport()
    system = _system()
    ucs = [_uc("U", f"1 * {_st('uc_A')} + 1 * {_st('uc_C')} <= 1")]
    assert E.promote_exact_rows(system, ucs, report, selected=lambda _: False) == ucs
    assert system == _system()
    assert report.as_dict()["exact_to_native"] == []
    assert "exact_to_native" not in NativeReport().as_dict()


# ── the same optimum ──────────────────────────────────────────────────────

_BLOCKS = 6


def _case() -> dict[str, Any]:
    """Two configurations, a cheap unit held off, a start ban and a line."""
    demand = [120.0, 260.0, 330.0, 300.0, 180.0, 90.0]
    gens = [
        ("CC1", "b1", 160.0, 20.0),
        ("CC2", "b1", 240.0, 24.0),
        ("OFF", "b1", 200.0, 1.0),
        ("ON", "b1", 50.0, 2.0),
        ("BAN", "b2", 80.0, 5.0),
        ("PEAK", "b2", 400.0, 90.0),
        ("S1", "b1", 60.0, 3.0),
        ("S2", "b1", 60.0, 4.0),
    ]
    units = [
        ("CC1", {"pmin": 60.0, "startup_cost": 500.0}),
        ("CC2", {"pmin": 100.0, "startup_cost": 800.0}),
        ("OFF", {"pmin": 10.0, "startup_cost": 10.0}),
        (
            "ON",
            {"pmin": 10.0, "shutdown_cost": 70.0, "initial_status": 1.0},
        ),
        ("BAN", {"pmin": 20.0, "startup_cost": 1.0}),
    ]
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_kirchhoff": False,
                "demand_fail_cost": 1000.0,
                "scale_objective": 1000.0,
            },
        },
        "simulation": {
            "block_array": [{"uid": i + 1, "duration": 1} for i in range(_BLOCKS)],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": _BLOCKS,
                    "chronological": True,
                }
            ],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "exact",
            "bus_array": [{"uid": 1, "name": "b1"}, {"uid": 2, "name": "b2"}],
            "generator_array": [
                {"uid": i, "name": n, "bus": b, "pmin": 0.0, "pmax": p, "gcost": c}
                for i, (n, b, p, c) in enumerate(gens, start=1)
            ],
            "commitment_array": [
                {"uid": i, "name": f"uc_{g}", "generator": g, **data}
                for i, (g, data) in enumerate(units, start=1)
            ],
            "demand_array": [{"uid": 1, "name": "d", "bus": "b2", "lmax": [demand]}],
            "line_array": [
                {
                    "uid": 1,
                    "name": "L",
                    "bus_a": "b1",
                    "bus_b": "b2",
                    "tmax_ab": 400.0,
                    "tmax_ba": 400.0,
                }
            ],
            "user_constraint_array": [
                {"uid": i, "name": n, "expression": x, **extra}
                for i, (n, x, extra) in enumerate(
                    (
                        ("Off", f"-1 * {_st('uc_OFF')} = 0", {}),
                        ("OffOn", f"-1 * {_st('uc_ON')} = 0", {}),
                        ("Ban", f"1 * {_st('uc_BAN', 'startup')} <= 0", {}),
                        (
                            "Uniq",
                            f"1 * {_st('uc_CC1')} + 1 * {_st('uc_CC2')} <= 1",
                            {},
                        ),
                        ("Cap", f"1 * {_gen('S1')} + 1 * {_gen('S2')} <= 70", {}),
                        (
                            "Line",
                            '1 * line("L").flow <= 290',
                            {"rhs": [[290.0, 290.0, 280.0, 200.0, 290.0, 290.0]]},
                        ),
                    ),
                    start=1,
                )
            ],
        },
    }


def _solve(gtopt: Path, case: dict[str, Any], run: Path) -> float:
    run.mkdir()
    (run / "case.json").write_text(json.dumps(case), encoding="utf-8")
    done = subprocess.run(
        [str(gtopt), "case.json"], cwd=run, capture_output=True, text=True, check=False
    )
    assert done.returncode == 0, done.stdout[-3000:] + done.stderr[-2000:]
    pd = pytest.importorskip("pandas")
    solution = pd.read_csv(next(run.rglob("solution.csv")), skipinitialspace=True)
    assert int(solution["status"].iloc[0]) == 0
    return float(solution["obj_value"].iloc[0])


@pytest.mark.integration
@pytest.mark.parametrize("by_uid", [True, False])
def test_same_optimum(tmp_path: Path, by_uid: bool) -> None:
    """The rows and the fields give one MIP optimum; without them it moves."""
    gtopt = resolve_built_gtopt()
    if gtopt is None:
        pytest.skip("no compiled gtopt")
    rows = _case()
    if by_uid:
        _by_uid(rows["system"])
    fields = copy.deepcopy(rows)
    report = NativeReport()
    system = fields["system"]
    system["user_constraint_array"] = E.promote_exact_rows(
        system, system["user_constraint_array"], report
    )
    assert len(report.exact) == 6
    free = _case()
    del free["system"]["user_constraint_array"]
    with_rows = _solve(gtopt, rows, tmp_path / "rows")
    assert _solve(gtopt, fields, tmp_path / "fields") == pytest.approx(
        with_rows, rel=1e-6
    )
    assert _solve(gtopt, free, tmp_path / "free") < 0.99 * with_rows
