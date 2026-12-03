# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt's in-process AC power flow against OpenDSS on the same dispatch.

Pipeline per feeder: opendss2gtopt (``lindistflow``) -> gtopt with
``model_options.ldf_ac_check = "report"`` (Bus ``vac_sol``) ->
gtopt2opendss with the solved dispatch and taps -> OpenDSS AC power
flow -> compare gtopt's AC voltages with OpenDSS's.  Both sides solve
the same balanced network, so they agree to the power-flow tolerance.
The ``meshed`` variant closes a tie line between two laterals (one
loop: compensation sweep / Newton on the gtopt side).

Skips without the ``gtopt`` binary (``GTOPT_BIN`` / PATH), the
``opendssdirect`` engine or the IEEE feeders.
"""

from __future__ import annotations

import collections
import json
import time
from pathlib import Path
from typing import Any

import pytest

from gtopt2opendss import ac
from gtopt2opendss.convert import planning_to_dss, read_dispatch
from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.results_reader import GtoptResults
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from opendss2gtopt.convert import build_planning
from opendss2gtopt.dss_parser import parse_dss
from opendss2gtopt.feeders import feeder_path
from opendss2gtopt.network import build_network

TINY = (
    Path(__file__).resolve().parents[2]
    / "opendss2gtopt"
    / "tests"
    / "data"
    / "tiny_feeder.dss"
)

FEEDERS = ["tiny", "ieee13", "ieee34", "ieee123"]
TOLERANCE = 1e-6  # p.u.


def _master(feeder: str) -> Path | None:
    if feeder == "tiny":
        return TINY
    try:
        return feeder_path(feeder)
    except (OSError, RuntimeError):
        return None


def close_tie(planning: dict[str, Any]) -> str:
    """Add a tie line between the two deepest buses of equal kV.

    The tie gets the impedance of the longest same-kV line, so the
    loop carries a real share of the flow.  Returns the tie's name.
    """
    sysd = planning["system"]
    buses = sysd["bus_array"]
    lines = sysd["line_array"]
    name = {b["uid"]: b["name"] for b in buses}
    kv = {b["name"]: float(b.get("voltage", 1.0)) for b in buses}

    def key(ref: Any) -> str:
        return name[ref] if isinstance(ref, int) else str(ref)

    adj: dict[str, list[str]] = {b["name"]: [] for b in buses}
    for ln in lines:
        a, b = key(ln["bus_a"]), key(ln["bus_b"])
        adj[a].append(b)
        adj[b].append(a)
    root = buses[0]["name"]
    depth = {root: 0}
    parent = {root: ""}
    queue = collections.deque([root])
    while queue:
        u = queue.popleft()
        for v in adj[u]:
            if v not in depth:
                depth[v] = depth[u] + 1
                parent[v] = u
                queue.append(v)
    by_depth = sorted(depth, key=lambda b: -depth[b])
    a = by_depth[0]
    b = next(
        x
        for x in by_depth[1:]
        if abs(kv[x] - kv[a]) < 1e-9 and x != parent[a] and parent[x] != a
    )
    same = [
        ln
        for ln in lines
        if abs(float(ln.get("voltage", kv[key(ln["bus_b"])])) - kv[a]) < 1e-9
        and "tap_ratio" not in ln
        and ln.get("type") not in ("transformer", "switch")
    ]
    ref = max(same, key=lambda ln: float(ln.get("resistance", 0.0)))
    uid = max(int(ln["uid"]) for ln in lines) + 1
    lines.append(
        {
            "uid": uid,
            "name": "tie",
            "bus_a": a,
            "bus_b": b,
            "voltage": kv[a],
            "resistance": float(ref.get("resistance", 0.1)),
            "reactance": float(ref.get("reactance", 0.1)),
        }
    )
    return "tie"


def run_inprocess_vs_opendss(
    master: Path, tmp: Path, *, meshed: bool = False
) -> tuple[ac.Comparison, float]:
    """Solve with the in-process AC check; compare its voltages with OpenDSS."""
    gtopt = gtopt_binary()
    assert gtopt is not None
    net = build_network(parse_dss(master))
    planning = build_planning(net, network_model="lindistflow", vmin=0.8, vmax=1.2)
    mo = planning["options"].setdefault("model_options", {})
    mo["ldf_ac_check"] = "report"
    # keep the resistance of near-zero-reactance ties (regulators,
    # switches): OpenDSS keeps it, so the AC check must too
    mo["tie_line_losses"] = True
    if meshed:
        close_tie(planning)
    case = tmp / "case.json"
    case.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp / "out"
    t0 = time.perf_counter()
    solve_cost(gtopt, case, out)
    elapsed = time.perf_counter() - t0
    res = GtoptResults(out, TimeGrid.from_planning(planning))
    assert res.has("Bus", "vac_sol")
    vac = {
        str(bus["name"]): float(res.block_of("Bus", "vac_sol", bus["uid"])[0, 0])
        for bus in planning["system"]["bus_array"]
    }
    dispatch = read_dispatch(planning, out, 0)
    sol = ac.solve_text(planning_to_dss(planning, dispatch=dispatch))
    assert sol.converged
    slack = {str(b["name"]) for b in planning["system"]["bus_array"][:1]}
    return ac.compare_voltages(vac, sol, skip=slack), elapsed


@pytest.mark.parametrize("meshed", [False, True], ids=["radial", "meshed"])
@pytest.mark.parametrize("feeder", FEEDERS)
def test_inprocess_ac_matches_opendss(
    feeder: str, meshed: bool, tmp_path: Path
) -> None:
    if gtopt_binary() is None:
        pytest.skip("gtopt binary not available")
    pytest.importorskip("opendssdirect")
    master = _master(feeder)
    if master is None:
        pytest.skip(f"feeder {feeder} not available")
    cmp, elapsed = run_inprocess_vs_opendss(master, tmp_path, meshed=meshed)
    print(
        f"{feeder} {'meshed' if meshed else 'radial'}: n={cmp.n_buses} "
        f"max|dV|={cmp.max_abs_dv:.2e} ({cmp.worst_bus}) "
        f"mean={cmp.mean_abs_dv:.2e} gtopt {elapsed:.2f} s"
    )
    assert cmp.max_abs_dv <= TOLERANCE


def test_close_tie_adds_one_loop() -> None:
    planning: dict[str, Any] = {
        "system": {
            "bus_array": [
                {"uid": 1, "name": "s", "voltage": 10},
                {"uid": 2, "name": "a", "voltage": 10},
                {"uid": 3, "name": "b", "voltage": 10},
                {"uid": 4, "name": "c", "voltage": 10},
            ],
            "line_array": [
                {"uid": 1, "name": "l1", "bus_a": 1, "bus_b": 2, "resistance": 1},
                {"uid": 2, "name": "l2", "bus_a": "a", "bus_b": "b", "resistance": 2},
                {"uid": 3, "name": "l3", "bus_a": "a", "bus_b": "c", "resistance": 3},
            ],
        }
    }
    assert close_tie(planning) == "tie"
    tie = planning["system"]["line_array"][-1]
    assert {tie["bus_a"], tie["bus_b"]} == {"b", "c"}
    assert tie["uid"] == 4
    assert tie["resistance"] == 3.0
