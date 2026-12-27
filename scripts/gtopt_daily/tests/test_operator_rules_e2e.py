# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Operating rules that gtopt can hold as constraint text, and those it cannot.

Rules of the literature and of other tools (SDDP, PLEXOS) without an order in
the shipped files.  Two hydro units with a lake and a gas unit, 48 hours: every
rule is broken without its text and holds with it.  The rules that need a new
variable declare a ``DecisionVariable`` in the case.  The last test keeps the
message of gtopt for what the language does not have.
"""

from __future__ import annotations

import json
import os
import subprocess
from collections.abc import Callable, Sequence
from dataclasses import dataclass, field
from datetime import datetime
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.output_reader import read_stream_pandas

from gtopt_daily.tests import test_instructions_e2e as cen

TOL = 1e-3
LATER = ", for(block in {2..48})"
P1, P2 = "generator('U1').generation", "generator('U2').generation"
FLOW = "turbine('U1').flow + turbine('U2').flow"
ON1, ON2 = "commitment('uc_U1').status", "commitment('uc_U2').status"
Z1, Z2 = "decision_variable('z1').value", "decision_variable('z2').value"
BINARY = [{"name": f"z{k}", "upper_bound": 1, "integer": True} for k in (1, 2)]


@dataclass
class Result:
    """Tables block x uid of the solution."""

    path: Path

    def __call__(self, name: str) -> pd.DataFrame:
        blocks = range(1, 49)
        sol = read_stream_pandas(self.path / "out", name)
        if sol is None:
            return pd.DataFrame(0.0, index=blocks, columns=[1, 2, 11, 21])
        wide = sol.pivot_table(index="block", columns="uid", values="value")
        columns = sorted({1, 2, *wide.columns})
        return wide.reindex(index=blocks, columns=columns).fillna(0.0)

    @property
    def power(self) -> pd.DataFrame:
        """Generation of the two hydro units [MW]."""
        return self("Generator/generation_sol")

    @property
    def flow(self) -> pd.Series:
        """Water of the two units [m3/s]."""
        return self("Turbine/flow_sol")[[1, 2]].sum(axis=1)

    @property
    def volume(self) -> pd.Series:
        """Volume of the lake [hm3]."""
        return self("Reservoir/energy_sol")[1]

    @property
    def status(self) -> pd.DataFrame:
        """Units on."""
        return self("Commitment/status_sol") > 0.5

    def reserve(self, unit: int, way: str = "u") -> pd.Series:
        """Up (u) or down (d) reserve of a unit [MW]."""
        table = self(f"ReserveProvision/{way}provision_sol")
        return table.get(10 * unit + 1, pd.Series(0.0, index=table.index))


@dataclass
class Rule:
    """The text of a rule, its new variables and the check of the solution."""

    text: Sequence[str]
    holds: Callable[[Result], bool]
    variables: Sequence[dict[str, Any]] = ()
    change: Callable[[dict[str, Any]], None] | None = None
    options: dict[str, Any] = field(default_factory=dict)


def _dear(system: dict[str, Any]) -> None:
    """The hydro units do not run by themselves and give no reserve."""
    for g in system["generator_array"][:2]:
        g["gcost"] = 90.0
    system["reserve_zone_array"] = []
    system["reserve_provision_array"] = []


def _two_buses(system: dict[str, Any]) -> None:
    """Cheap gas behind two parallel lines."""
    system["bus_array"].append({"uid": 2, "name": "b2"})
    system["generator_array"][2].update(bus=2, gcost=0.5)
    system["line_array"] = [
        {
            "uid": k,
            "name": f"L{k}",
            "bus_a": "b2",
            "bus_b": "b",
            "tmax_ab": 400.0,
            "tmax_ba": 400.0,
            "reactance": 0.1,
        }
        for k in (1, 2)
    ]


def _much_reserve(system: dict[str, Any]) -> None:
    system["reserve_zone_array"][0]["urreq"] = 150.0
    for p in system["reserve_provision_array"]:
        p["urmax"] = 150.0


def _dear_reserve(system: dict[str, Any]) -> None:
    system["reserve_zone_array"][0]["urreq"] = 15.0
    for p in system["reserve_provision_array"]:
        p["urcost"] = 1.0


def _in_band(r: Result) -> bool:
    for k in (1, 2):
        up, down = r.reserve(k), r.reserve(k, "d")
        gives = up + down > TOL
        inside = (r.power[k] - down >= 40 - TOL) & (r.power[k] + up <= 90 + TOL)
        if (gives & ~inside).any():
            return False
    return True


def _hours_above(r: Result, limit: float) -> int:
    high = (r.power[1] > limit + TOL).to_numpy()
    return max(high[:24].sum(), high[24:].sum())


def _cap_by_volume(system: dict[str, Any]) -> None:
    """A limit of 40 MW: the lake starts with less than 95 hm3."""
    system["operation_table_array"] = [
        {
            "uid": 1,
            "name": "band",
            "inputs": [{"name": "v", "volume": "P"}],
            "outputs": [{"name": "cap", "expr": "if(v >= 95, 100, 40)"}],
        }
    ]


#: Hours that count in the mean: not those of 8:00 to 20:00 of the first day.
COUNTED = [*range(8), *range(20, 48)]
W = "decision_variable('w').value"

RULES = {
    "flow_ramp_20_m3s_per_hour": Rule(
        [
            f"abs({FLOW} - turbine('U1').flow_prev - turbine('U2').flow_prev)"
            f" <= 20{LATER}"
        ],
        lambda r: r.flow.diff().abs().max() <= 20 + TOL,
    ),
    "volume_drop_0_1_hm3_per_hour": Rule(
        [f"reservoir('P').volume_prev - reservoir('P').volume <= 0.1{LATER}"],
        lambda r: (-r.volume.diff()).max() <= 0.1 + TOL,
    ),
    "flow_range_50_m3s": Rule(  # hydropeaking: largest less smallest flow
        [
            f"{FLOW} - decision_variable('high').value <= 0",
            f"{FLOW} - decision_variable('low').value >= 0",
            "decision_variable('high').value - decision_variable('low').value <= 50",
        ],
        lambda r: r.flow.max() - r.flow.min() <= 50 + TOL,
        [{"name": n, "upper_bound": 1000, "scope": "stage"} for n in ("high", "low")],
    ),
    "if_u1_is_off_u2_gives_50_mw": Rule(
        [f"{P2} + 50 * {ON1} >= 50"],
        lambda r: bool((r.status[1] | (r.power[2] >= 50 - TOL)).all()),
        change=_dear,
    ),
    "inertia_800_mws": Rule(
        [f"900 * {ON1} + 600 * {ON2} >= 800"],
        lambda r: bool((900 * r.status[1] + 600 * r.status[2] >= 800).all()),
        change=_dear,
    ),
    "reserve_only_from_40_to_90_mw": Rule(
        [
            row
            for k, (p, z) in enumerate(((P1, Z1), (P2, Z2)), start=1)
            for row in (
                f"{p} - reserve_provision('U{k}_RSF').dn - 40 * {z} >= 0",
                f"{p} + reserve_provision('U{k}_RSF').up + 300 * {z} <= 390",
                f"reserve_provision('U{k}_RSF').up - 20 * {z} <= 0",
                f"reserve_provision('U{k}_RSF').dn - 20 * {z} <= 0",
            )
        ],
        _in_band,
        BINARY,
    ),
    "two_units_with_5_mw_of_agc": Rule(
        [f"{Z1} + {Z2} >= 2"]
        + [
            f"reserve_provision('U{k}_RSF').up - 5 * {z} >= 0"
            for k, z in ((1, Z1), (2, Z2))
        ],
        lambda r: all((r.reserve(k) >= 5 - TOL).all() for k in (1, 2)),
        BINARY,
        _dear_reserve,
    ),
    "4_hours_a_day_above_60_mw": Rule(
        [f"{P1} - 300 * {Z1} <= 60", f"sum{{b in day}} {Z1} <= 4"],
        lambda r: _hours_above(r, 60) <= 4,
        BINARY[:1],
    ),
    "reserve_of_stopped_units": Rule(
        [
            f"reserve_provision('U{k}_RSF').up + 150 * {on} <= 150"
            for k, on in ((1, ON1), (2, ON2))
        ],
        lambda r: all(((r.reserve(k) <= TOL) | ~r.status[k]).all() for k in (1, 2)),
        change=_much_reserve,
    ),
    "corridor_of_two_lines_150_mw": Rule(
        ["line('L1').flow + line('L2').flow <= 150"],
        lambda r: bool((r("Line/flow_sol")[[1, 2]].sum(axis=1) <= 150 + TOL).all()),
        change=_two_buses,
        options={"use_single_bus": False, "use_kirchhoff": False},
    ),
    "emission_budget_1000_t": Rule(
        [f"sum{{b in stage}} dur[b] * (0.4 * {P1} + 0.9 * {P2}) <= 1000"],
        lambda r: 0.4 * r.power[1].sum() + 0.9 * r.power[2].sum() <= 1000 + 0.1,
    ),
    "above_30_m3s_only_with_69_hm3": Rule(  # a rule by band of volume
        [f"{FLOW} - 1000 * {Z1} <= 30", f"reservoir('P').volume - 69 * {Z1} >= 0"],
        lambda r: bool(((r.flow <= 30 + TOL) | (r.volume >= 69 - TOL)).all()),
        BINARY[:1],
    ),
    "mean_without_some_hours": Rule(  # a sum takes all the blocks of a stage
        [
            f"{W} - ({FLOW}) >= 0, for(block in {{1..8, 21..48}})",
            f"sum{{b in stage}} dur[b] * {W} <= {60 * len(COUNTED)}",
        ],
        lambda r: r.flow.iloc[COUNTED].mean() <= 60 + TOL,
        [{"name": "w", "upper_bound": 1000}],
    ),
    "changes_of_power_200_mw_a_day": Rule(  # a sum of abs() is refused
        [
            f"{W} - {P1} + generator('U1').generation_prev >= 0{LATER}",
            f"{W} + {P1} - generator('U1').generation_prev >= 0{LATER}",
            f"sum{{b in stage}} {W} <= 200",
        ],
        lambda r: r.power[1].diff().abs().sum() <= 200 + TOL,
        [{"name": "w", "upper_bound": 1000}],
    ),
    "limit_of_a_table_and_a_binary": Rule(  # table x binary is refused
        [
            f"{P1} <= operation_table('band').cap",
            f"{P1} - 300 * {Z1} <= 0",
            f"sum{{b in day}} {Z1} <= 20",
        ],
        lambda r: r.power[1].max() <= 40 + TOL and _hours_above(r, 0) <= 20,
        BINARY[:1],
        _cap_by_volume,
    ),
}


def _solve(
    path: Path, rule: Rule, text: Sequence[str]
) -> subprocess.CompletedProcess[str]:
    path.mkdir()
    order = cen.Order("P", [], demand=(60.0, 500.0), inflow=100.0)
    with pytest.MonkeyPatch.context() as patch:
        patch.setitem(cen.PLANTS, "P", (["U1", "U2"], (0.0, 100.0)))
        patch.setattr(cen, "SERVICES", ("RSF",))
        system = cen._case(order, [list(order.demand) * 24])
    for g in system["generator_array"][:2]:
        g["initial_generation"] = 0.0
    system["commitment_array"] = [
        {
            "uid": k,
            "name": f"uc_U{k}",
            "generator": f"U{k}",
            "pmin": 10.0,
            "noload_cost": 50.0,
            "startup_cost": 5.0,
            "initial_status": 0.0,
        }
        for k in (1, 2)
    ]
    if rule.change:
        rule.change(system)
    if text:
        system["decision_variable_array"] = [
            {"uid": k, "lower_bound": 0, **v}
            for k, v in enumerate(rule.variables, start=1)
        ]
        system["user_constraint_array"] = [
            {"uid": k, "name": f"rule{k}", "expression": row}
            for k, row in enumerate(text, start=1)
        ]
    model = {"use_single_bus": True, "demand_fail_cost": 1000.0, **rule.options}
    case = {
        "options": {
            "method": "monolithic",
            "input_directory": ".",
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_directory": "out",
            "model_options": model,
        },
        "simulation": cen._simulation(cen._layout("hours", datetime(2026, 1, 5), 1)),
        "system": system,
    }
    (path / "t.json").write_text(json.dumps(case), encoding="utf-8")
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    return subprocess.run(
        [exe, "t.json"], cwd=path, capture_output=True, text=True, check=False
    )


@pytest.mark.integration
@pytest.mark.parametrize("name", RULES)
def test_the_rule_holds(tmp_path: Path, name: str) -> None:
    """Broken without the text, held with it."""
    rule = RULES[name]
    for label, text in (("without", ()), ("with", rule.text)):
        res = _solve(tmp_path / label, rule, text)
        assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]
        assert rule.holds(Result(tmp_path / label)) == (label == "with"), label


@pytest.mark.integration
@pytest.mark.parametrize(
    ("text", "message"),
    [
        (
            f"if reservoir('P').volume > 50 then ({P1}) else (0 * {P1}) <= 60",
            "unknown if-condition coordinate",
        ),
        (f"abs({P1} - generator('U1').generation_prev) >= 30{LATER}", "non-convex"),
        (f"{ON1} * {P1} <= 60", "non-linear product"),
        (f"sum{{b in quarter}} dur[b] * {P1} <= 60", "unknown time window 'quarter'"),
        (
            "sum{b in window(3)} commitment('uc_U1').startup <= 1",
            "unknown time window 'window'",
        ),
        ("turbine('U2').flow - prev(turbine('U1').flow, 3) = 0", "expected ')'"),
        (
            f"sum{{b in {{1..8, 20..30}}}} dur[b] * {P1} <= 60",
            "expected a time window",
        ),
        (
            f"sum{{b in day}} abs({P1} - generator('U1').generation_prev) <= 60",
            "Duplicate LP column metadata",
        ),
        (f"{P1} - commitment('uc_U1').pmin <= 60", "cannot resolve element reference"),
        (
            f"{P1} - operation_table('band').cap * {Z1} <= 0",
            "data of the right-hand side",
        ),
    ],
)
def test_what_the_language_does_not_have(
    tmp_path: Path, text: str, message: str
) -> None:
    """gtopt refuses the text and says why; nothing is dropped in silence."""
    rule = Rule([text], lambda _: True, BINARY, _cap_by_volume)
    res = _solve(tmp_path / "case", rule, [text])
    assert res.returncode != 0
    assert message in res.stdout + res.stderr
