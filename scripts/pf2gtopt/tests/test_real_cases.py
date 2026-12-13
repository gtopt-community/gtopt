# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Public DGS exports (external) and end-to-end gtopt solves.

The external files are VeraGrid's DGS test exports (MPL-2.0), kept out
of the repository under ``$PF2GTOPT_DGS_DIR`` (default
``~/data/fuentes/powerfactory_dgs/veragrid``); the tests skip without
them.  The solves are marked ``integration`` and skip without gtopt.
"""

from __future__ import annotations

import json
from pathlib import Path

import pytest

from gtopt_shared.output_reader import read_stream_pandas
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from pf2gtopt.dgs_reader import read_dgs
from pf2gtopt.network import ConvertOptions, extract_network
from pf2gtopt.pf2gtopt import convert_pf_case
from pf2gtopt.tests.conftest import external_dgs
from psse2gtopt.raw_parser import parse_raw

_PSSE_IEEE39 = (
    Path(__file__).parents[2] / "psse2gtopt" / "tests" / "data" / "ieee39.raw"
)


def _stream(out_dir: Path, stem: str) -> list[dict[str, object]]:
    """Rows of result stream @p stem, whatever gtopt's output layout."""
    frame = read_stream_pandas(out_dir, stem)
    assert frame is not None, f"{stem} not written under {out_dir}"
    rows: list[dict[str, object]] = frame.to_dict("records")
    return rows


def _bus_vm(out_dir: Path, names: dict[int, str]) -> dict[str, float]:
    return {
        names[int(str(r["uid"]))]: float(str(r["value"]))
        for r in _stream(out_dir, "Bus/vac_sol")
    }


def _gtopt() -> str:
    gtopt = gtopt_binary()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    return gtopt


def test_ieee39_against_matpower_case39() -> None:
    """Per-unit branch data equal MATPOWER case39 (psse2gtopt fixture).

    DIgSILENT's IEEE 39 example differs from MATPOWER in three places
    (transformer 20-34 reactance doubled, line 25-26 charging, and the
    11-12 / 13-12 taps modelled on the other winding, i.e. the reciprocal
    ratio); everything else must agree to 1e-4 p.u.
    """
    net = extract_network(read_dgs(external_dgs("IEEE_39.dgs")))
    case = parse_raw(_PSSE_IEEE39)
    ref: dict[frozenset[int], tuple[float, float]] = {}
    for br in case.branches:
        ref[frozenset((br.from_bus, br.to_bus))] = (br.x, br.b)
    for tr in case.transformers:
        ref[frozenset((tr.bus_i, tr.bus_j))] = (tr.x12, 0.0)
    num = {k: int(b.name.split()[-1]) for k, b in net.buses.items()}
    assert len(net.branches) == len(ref) == 46
    differ = []
    for br in net.branches:
        x_ref, b_ref = ref[frozenset((num[br.bus_a], num[br.bus_b]))]
        zb = br.kv**2 / 100.0
        if (
            abs(br.x_ohm / zb - x_ref) > 1e-4
            or abs(br.charging_mvar / 100.0 - b_ref) > 1e-3
        ):
            differ.append(br.name)
    assert differ == ["Line 25 - 26", "Trf 20 - 34"]
    assert sum(ld.p for ld in net.loads) == pytest.approx(6097.1, abs=0.1)


@pytest.mark.parametrize(
    ("name", "buses", "branches", "units", "loads"),
    [
        ("IEEE_39.dgs", 39, 46, 10, 19),
        ("IEEE_14.dgs", 14, 21, 5, 11),
        ("nine_bus_avr_pss.dgs", 9, 9, 3, 3),
        ("IEEE118_v2_test.dgs", 118, 179, 54, 99),
    ],
)
def test_external_counts(
    name: str, buses: int, branches: int, units: int, loads: int
) -> None:
    net = extract_network(read_dgs(external_dgs(name)))
    assert (len(net.buses), len(net.branches), len(net.units), len(net.loads)) == (
        buses,
        branches,
        units,
        loads,
    )


def test_cen_export() -> None:
    """The CEN national export (DGS 7.0, 16 MB) converts in one piece."""
    net = extract_network(read_dgs(external_dgs("CEN_dgs_v2.dgs")))
    assert len(net.buses) > 3000 and len(net.units) > 300
    assert net.topology.couplers_closed > 10000
    # Non-ref dispatch + losses balance the load: the operating point is real.
    assert sum(u.p0 for u in net.units) >= sum(ld.p for ld in net.loads)


@pytest.mark.integration
def test_synthetic_solves(synthetic_path: Path, tmp_path: Path) -> None:
    gtopt = _gtopt()
    paths = convert_pf_case(
        {"input": synthetic_path, "output_dir": tmp_path / "case", "ac_check": "report"}
    )
    cost = solve_cost(gtopt, paths["planning"], tmp_path / "out")
    # every unit 10 $/MWh, the negative load is a 0 $/MWh injection used in
    # full: 10 x (237 MW load - 15 MW injection) x 1 h
    assert cost == pytest.approx(2220.0, rel=1e-6)
    volts = [float(str(r["value"])) for r in _stream(tmp_path / "out", "Bus/vac_sol")]
    assert len(volts) == 8 and all(0.8 < v < 1.2 for v in volts)


@pytest.mark.integration
def test_ieee39_load_flow_replica(tmp_path: Path) -> None:
    """Fixed dispatch + AC check reproduces the PowerFactory load flow.

    With G 02 (bus 31) as slack, gtopt's AC check matches pandapower's
    Newton solution of the same data to 2.4e-4 p.u. / 0.001 deg (see
    docs/scripts/pf2gtopt.md); here: convergence, the PV set-points and
    the AC losses (46.25 MW) are checked.
    """
    gtopt = _gtopt()
    paths = convert_pf_case(
        {
            "input": external_dgs("IEEE_39.dgs"),
            "output_dir": tmp_path / "case",
            "dispatch": "fixed",
            "ac_check": "report",
            "ac_q_limits": False,
            "reference_units": ["G 02"],
        }
    )
    out = tmp_path / "out"
    cost = solve_cost(gtopt, paths["planning"], out)
    assert cost == pytest.approx(60971.0, rel=1e-6)  # 10 $/MWh x 6097.1 MW
    planning = json.loads(paths["planning"].read_text(encoding="utf-8"))
    names = {b["uid"]: b["name"] for b in planning["system"]["bus_array"]}
    vm = _bus_vm(out, names)
    assert vm["Bus 31"] == pytest.approx(0.982, abs=1e-6)
    assert vm["Bus 39"] == pytest.approx(1.03, abs=1e-6)
    assert vm["Bus 20"] == pytest.approx(0.9755, abs=5e-4)
    slack = [
        float(str(r["value"]))
        for r in _stream(out, "ac_check_units")
        if r["kind"] == "slack_mw"
    ]
    assert slack == [pytest.approx(46.25, abs=0.05)]


@pytest.mark.integration
def test_wscc9_load_flow(tmp_path: Path) -> None:
    """WSCC 9-bus: the textbook load flow (Anderson & Fouad) to 1e-4 p.u."""
    gtopt = _gtopt()
    paths = convert_pf_case(
        {
            "input": external_dgs("nine_bus_avr_pss.dgs"),
            "output_dir": tmp_path / "case",
            "dispatch": "fixed",
            "ac_check": "report",
        }
    )
    out = tmp_path / "out"
    solve_cost(gtopt, paths["planning"], out)
    planning = json.loads(paths["planning"].read_text(encoding="utf-8"))
    names = {b["uid"]: b["name"] for b in planning["system"]["bus_array"]}
    vm = _bus_vm(out, names)
    textbook = {
        "Bus 4": 1.0258,
        "Bus 5": 0.9956,
        "Bus 6": 1.0127,
        "Bus 7": 1.0258,
        "Bus 8": 1.0159,
        "Bus 9": 1.0324,
    }
    for bus, v in textbook.items():
        assert vm[bus] == pytest.approx(v, abs=1e-4)


@pytest.mark.integration
def test_ieee39_opf_with_tie_option(tmp_path: Path) -> None:
    gtopt = _gtopt()
    paths = convert_pf_case(
        {
            "input": external_dgs("IEEE_39.dgs"),
            "output_dir": tmp_path / "case",
            "missing_impedance": "tie",
        }
    )
    assert solve_cost(gtopt, paths["planning"], tmp_path / "out") == pytest.approx(
        60971.0
    )


def test_convert_options_roundtrip() -> None:
    assert ConvertOptions().missing_impedance == "skip"
