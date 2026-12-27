# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Instructions that take their units from a row of the PCP, solved.

Each one is solved twice on two days hour by hour: without it, and the
solution must break the order; with it, and the solution must follow it.  The
row of the PCP carries a limit that never binds, so only the instruction can
make the difference.
"""

from __future__ import annotations

import json
import os
import re
import subprocess
from collections.abc import Callable
from dataclasses import dataclass
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import pandas as pd
import pytest
from gtopt_shared.output_reader import read_stream_pandas

from gtopt_daily.calendar import Layout, NewStage
from gtopt_daily.instructions import DEFAULT_FILE, add_instructions

HOURS = 48
TOL = 1e-4
_BLOCK = re.compile(r"{% call instruccion\(\s*id='(\w+)'.*?{% endcall %}", re.S)


def _sum(units: dict[str, float], *attributes: str) -> str:
    return " + ".join(
        f'{w:g} * commitment("uc_{u}").{a}'
        for a in attributes
        for u, w in units.items()
    )


GUACOLDA = {f"GUACOLDA_{k}": 1.0 for k in range(1, 6)}
WEIGHTS = {"GUACOLDA_1": 1.0, "CAMPICHE": 0.45, "NEHUENCO_1_TV": 0.55}
LINES = {"Charrua500->Ancoa500": "Charrua500", "EntreRios500->Ancoa500": "EntreRios500"}
_FLOW = " + ".join(f'1 * line("{name}").flow' for name in LINES)
_BACK = " - ".join(f'1 * line("{name}").flow' for name in LINES)

Run = dict[str, pd.DataFrame]


@dataclass
class Order:
    """The row of the PCP, its units and what the instruction asks for."""

    rows: dict[str, str]
    units: tuple[str, ...]
    check: Callable[[Run], bool]
    gcost: float = 10.0
    #: The generation is at Ancoa and the demand in the south.
    south: bool = False


def _starts_in(first: int, last: int) -> Callable[[Run], bool]:
    """Some start, and all of them from *first*:00 to *last*:00."""

    def check(r: Run) -> bool:
        hours = [t % 24 for t in r["startup"].index[r["startup"].sum(axis=1) > 0.5]]
        return bool(hours) and all(first <= h < last for h in hours)

    return check


def _a_day(limit: int, *names: str) -> Callable[[Run], bool]:
    def check(r: Run) -> bool:
        moves = sum(r[n].sum(axis=1) for n in names)
        return bool((moves.groupby(moves.index // 24).sum() <= limit + TOL).all())

    return check


def _in_a_window(hours: int, limit: int, name: str) -> Callable[[Run], bool]:
    def check(r: Run) -> bool:
        moves = r[name].sum(axis=1).rolling(hours, min_periods=1).sum()
        return bool((moves <= limit + TOL).all())

    return check


def _in_service(r: Run) -> bool:
    return bool(((r["status"] * pd.Series(WEIGHTS)).sum(axis=1) >= 1 - TOL).all())


def _transfer(r: Run) -> bool:
    flow = r["flow"].sum(axis=1).abs()
    return bool((flow <= 1800 + TOL).all() and flow.max() > 1700)


ORDERS: dict[str, Order] = {
    "nueva_ventanas_partidas": Order(
        {"NVentanas_starting": _sum({"NUEVA_VENTANAS": 1}, "startup") + " <= 9"},
        ("NUEVA_VENTANAS",),
        _starts_in(15, 20),
    ),
    "campiche_partidas": Order(
        {"Campiche_starting": _sum({"CAMPICHE": 1}, "startup") + " <= 9"},
        ("CAMPICHE",),
        _starts_in(15, 20),
    ),
    "nueva_renca_partidas": Order(
        {
            "IL_2023001676_NUEVA_RENCA_partidas": _sum(
                {"NUEVA_RENCA_CC_GNL": 1}, "startup"
            )
            + " <= 9"
        },
        ("NUEVA_RENCA_CC_GNL",),
        _starts_in(7, 19),
    ),
    "guacolda_maniobras": Order(
        {"Guacolda_Crew": _sum(GUACOLDA, "startup", "shutdown") + " <= 99"},
        tuple(GUACOLDA),
        _a_day(2, "startup", "shutdown"),
    ),
    "guacolda_partidas": Order(
        {"Guacolda_Crew": _sum(GUACOLDA, "startup", "shutdown") + " <= 99"},
        tuple(GUACOLDA),
        _in_a_window(12, 3, "startup"),
    ),
    "seguridad_norte": Order(
        {"NorthSecurity": _sum(WEIGHTS, "status") + " >= 0"},
        tuple(WEIGHTS),
        _in_service,
        gcost=90.0,
    ),
    "charrua_ancoa": Order(
        {
            "MINUTA_1_DAOP_Charrua_Ancoa_EntreRios_pos": f"{_FLOW} <= 9999",
            "MINUTA_1_DAOP_Charrua_Ancoa_EntreRios_neg": f"-{_BACK} <= 9999",
        },
        (),
        _transfer,
    ),
}
ORDERS["charrua_ancoa:sur"] = Order(
    ORDERS["charrua_ancoa"].rows, (), _transfer, south=True
)


def _case(order: Order) -> dict[str, Any]:
    """Units that start at 00:00 by themselves, or two lines at full load."""
    buses = ["Ancoa500", *LINES.values()]
    far = {b: 1 + k for k, b in enumerate(buses)}
    # four hours with a small demand on the second day: the units stop
    lmax = [200.0 if 28 <= h < 32 else 3000.0 for h in range(HOURS)]
    low = "Ancoa500" if order.south else "Charrua500"
    high = "Charrua500" if order.south else "Ancoa500"
    if order.units:
        low = high = "Ancoa500"
        demands = {"Ancoa500": lmax}
    elif order.south:
        demands = {b: [1300.0] * HOURS for b in LINES.values()}
    else:
        demands = {"Ancoa500": [2600.0] * HOURS}
    generators = [
        {"uid": 90, "name": "gas", "bus": far[high], "gcost": 50.0, "pmax": 6000.0}
    ]
    if order.units:
        generators += [
            {
                "uid": k,
                "name": u,
                "bus": far["Ancoa500"],
                "gcost": order.gcost,
                "pmax": 100.0,
            }
            for k, u in enumerate(order.units, start=1)
        ]
    elif order.south:
        generators += [
            {"uid": 1, "name": "cheap", "bus": far[low], "gcost": 1.0, "pmax": 6000.0},
            {
                "uid": 91,
                "name": "gas2",
                "bus": far["EntreRios500"],
                "gcost": 50.0,
                "pmax": 6000.0,
            },
        ]
    else:
        generators += [
            {"uid": k, "name": b, "bus": far[b], "gcost": 1.0, "pmax": 1300.0}
            for k, b in enumerate(LINES.values(), start=1)
        ]
    return {
        "name": "t",
        "bus_array": [{"uid": u, "name": b} for b, u in far.items()],
        "demand_array": [
            {"uid": k, "name": f"d{k}", "bus": far[b], "lmax": [value]}
            for k, (b, value) in enumerate(demands.items(), start=1)
        ],
        "generator_array": generators,
        "commitment_array": [
            {
                "uid": k,
                "name": f"uc_{u}",
                "generator": u,
                "startup_cost": 1.0,
                "shutdown_cost": 1.0,
                "pmin": 60.0,
                "initial_status": 0.0,
                "initial_hours": 100.0,
            }
            for k, u in enumerate(order.units, start=1)
        ],
        "line_array": [
            {
                "uid": k,
                "name": name,
                "bus_a": far[bus],
                "bus_b": far["Ancoa500"],
                "tmax_ab": 2000.0,
                "tmax_ba": 2000.0,
            }
            for k, (name, bus) in enumerate(LINES.items(), start=1)
        ],
        "user_constraint_array": [
            {"uid": k, "name": name, "expression": text}
            for k, (name, text) in enumerate(order.rows.items(), start=1)
        ],
    }


def _solve(path: Path, system: dict[str, Any]) -> Run:
    case = {
        "options": {
            "input_directory": ".",
            "output_format": "csv",
            "output_compression": "uncompressed",
            "output_directory": "out",
            "model_options": {"use_kirchhoff": False, "demand_fail_cost": 1000.0},
        },
        "simulation": {
            "block_array": [{"uid": h + 1, "duration": 1.0} for h in range(HOURS)],
            "stage_array": [
                {
                    "uid": 1,
                    "first_block": 0,
                    "count_block": HOURS,
                    "chronological": True,
                }
            ],
            "scenario_array": [{"uid": 1}],
        },
        "system": system,
    }
    (path / "t.json").write_text(json.dumps(case), encoding="utf-8")
    res = subprocess.run(
        [os.environ["GTOPT_BIN"], "t.json"],
        cwd=path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert res.returncode == 0, res.stdout[-2000:] + res.stderr[-2000:]

    def table(field: str, items: list[dict[str, Any]]) -> pd.DataFrame:
        sol = read_stream_pandas(path / "out", field)
        out = {}
        for k in items:
            if sol is None:  # a field that is zero everywhere is not written
                value = pd.Series(dtype=float)
            else:
                value = sol[sol["uid"] == k["uid"]].set_index("block")["value"]
            value = value.reindex(range(1, HOURS + 1), fill_value=0.0)
            out[k["name"].removeprefix("uc_")] = value.set_axis(range(HOURS))
        return pd.DataFrame(out)

    units = system["commitment_array"]
    return {
        "status": table("Commitment/status_sol", units),
        "startup": table("Commitment/startup_sol", units),
        "shutdown": table("Commitment/shutdown_sol", units),
        "flow": table("Line/flow_sol", system["line_array"]),
    }


def _blocks() -> dict[str, str]:
    text = DEFAULT_FILE.read_text(encoding="utf-8")
    return {m[1]: m[0] for m in _BLOCK.finditer(text) if "fila_pcp(" in m[0]}


def test_every_instruction_of_the_pcp_has_a_case() -> None:
    assert set(_blocks()) == {name.split(":")[0] for name in ORDERS}


@pytest.mark.integration
@pytest.mark.parametrize("name", list(ORDERS))
def test_the_instruction_is_followed(tmp_path: Path, name: str) -> None:
    exe = os.environ.get("GTOPT_BIN")
    if not exe or not Path(exe).exists():
        pytest.skip("needs GTOPT_BIN")
    order = ORDERS[name]
    text = _blocks()[name.split(":")[0]]
    source = tmp_path / "one.tampl"
    source.write_text(f"module one;\n{text}\n", encoding="utf-8")
    since = re.search(r"desde='([\d-]+)'", text)
    assert since is not None
    start = datetime.fromisoformat(since[1])
    end = start + timedelta(hours=HOURS)
    week = NewStage(0, "week", start, end, tuple((h,) for h in range(HOURS)), True)
    layout = Layout(start, start.date(), (week,), 0)
    for label in ("without", "with"):
        path = tmp_path / label
        path.mkdir()
        system = _case(order)
        if label == "with":
            rep = add_instructions(system, layout, path, source)
            assert rep is not None
            assert rep["instructions"][0]["replaces"] == sorted(order.rows)
            assert not any(u["active"] for u in system["user_constraint_array"])
        assert order.check(_solve(path, system)) == (label == "with"), label
