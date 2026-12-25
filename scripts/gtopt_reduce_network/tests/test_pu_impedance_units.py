# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``line_impedance_units = "pu"``: a line without voltage is per-unit on
the system base, so its equivalent keeps gtopt's x_tau."""

from __future__ import annotations

import math

import pytest

from gtopt_reduce_network._io import Case
from gtopt_reduce_network._network_map import errors, verify_network_map
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_reduce_network._topology import build_line_graph, default_line_voltage

_GROUPS = {1: "A", 2: "A", 3: "A", 4: "B", 5: "B", 6: "B"}


def _x_tau(case: Case, line: dict) -> float:
    """gtopt's X / V² of a line (V² = S_base on a p.u. line without V)."""
    v = line.get("voltage")
    v2 = float(v) ** 2 if v else default_line_voltage(case) ** 2
    return float(line["reactance"]) / v2


def _pu(case: Case, base: float | None = None) -> Case:
    out = case.deepcopy()
    mo: dict = {"line_impedance_units": "pu"}
    if base is not None:
        mo["ac_check_base_mva"] = base
    out.options["model_options"] = mo
    return out


def test_default_voltage(two_clusters_case: Case) -> None:
    assert default_line_voltage(two_clusters_case) == 1.0
    assert default_line_voltage(_pu(two_clusters_case)) == pytest.approx(10.0)
    assert default_line_voltage(_pu(two_clusters_case, 400.0)) == pytest.approx(20.0)
    assert default_line_voltage(_pu(two_clusters_case, -1.0)) == pytest.approx(10.0)


def test_graph_reads_pu_on_system_base(two_clusters_case: Case) -> None:
    g_ohm = build_line_graph(two_clusters_case)
    g_pu = build_line_graph(_pu(two_clusters_case))
    # x_pu = X·100/V²: V = 1 reads 0.05 as 5 p.u.; V² = 100 keeps 0.05
    assert g_ohm.line_x[0] == pytest.approx(5.0)
    assert g_pu.line_x[0] == pytest.approx(0.05)


@pytest.mark.parametrize("pu", [False, True])
def test_equivalent_keeps_gtopt_x_tau(two_clusters_case: Case, pu: bool) -> None:
    case = _pu(two_clusters_case) if pu else two_clusters_case
    result = reduce_case(case, ReduceConfig(target_buses=0, bus_groups=dict(_GROUPS)))
    (eq,) = result.case.array("line_array")
    tie = next(ln for ln in case.array("line_array") if int(ln["uid"]) == 3)
    # gtopt refuses a voltage on a line of a "pu" case
    assert ("voltage" in eq) is not pu
    assert math.isclose(_x_tau(result.case, eq), _x_tau(case, tie), rel_tol=1e-12)
    issues = verify_network_map(
        case, result.case, result.busmap, result.linemap, result.aggregator
    )
    assert not errors(issues)
