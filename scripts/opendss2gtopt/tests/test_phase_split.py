# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the phase-decoupled network split."""

from __future__ import annotations

import math
from collections import defaultdict
from pathlib import Path

import pytest

from opendss2gtopt.csv_feeder import read_csv_feeder, to_dss
from opendss2gtopt.dss_parser import DssParser, parse_dss
from opendss2gtopt.network import Network, build_network
from opendss2gtopt.phase_split import split_phases
from opendss2gtopt.tests.eulv_fixture import write_feeder

DATA = Path(__file__).parent / "data"


def _net(tmp_path: Path) -> Network:
    return build_network(
        DssParser().parse_text(to_dss(read_csv_feeder(write_feeder(tmp_path))))
    )


def _ldf(net: Network) -> dict[str, float]:
    """Lossless LinDistFlow |V| [p.u.] of a radial *net* at nominal loads."""
    kids = defaultdict(list)
    for br in net.branches:
        kids[br.bus_a].append(br)
    p: dict[str, float] = defaultdict(float)
    q: dict[str, float] = defaultdict(float)
    for ld in net.loads:
        p[ld.bus] += ld.p_mw
        q[ld.bus] += ld.q_mvar

    def total(bus: str) -> tuple[float, float]:
        tp, tq = p[bus], q[bus]
        for br in kids[bus]:
            a, b = total(br.bus_b)
            tp, tq = tp + a, tq + b
        return tp, tq

    w = {net.source_bus: net.source_pu**2}
    stack = [net.source_bus]
    while stack:
        a = stack.pop()
        for br in kids[a]:
            fp, fq = total(br.bus_b)
            w[br.bus_b] = w[a] - 2.0 * (br.r * fp + br.x * fq) / br.kv**2
            stack.append(br.bus_b)
    return {k: math.sqrt(v) for k, v in w.items()}


def test_split_topology_and_impedances(tmp_path: Path) -> None:
    net = _net(tmp_path)
    sp = split_phases(net)
    assert "sourcebus" in sp.buses  # the MV side stays balanced
    assert {"1_a", "1_b", "1_c", "4_c"} <= set(sp.buses)
    assert "1" not in sp.buses
    br = {b.name: b for b in sp.branches}
    # self impedance (2 Z1 + Z0) / 3 per km, x 3 at the line-to-line base
    zs_r = (2 * 0.446 + 1.505) / 3.0 * 0.1
    assert br["LINE1_a"].r == pytest.approx(3.0 * zs_r, rel=1e-6)
    assert (br["LINE1_b"].bus_a, br["LINE1_b"].bus_b) == ("1_b", "2_b")
    xf = next(b for b in net.branches if b.kind == "transformer")
    assert br[f"{xf.name}_a"].bus_a == "sourcebus"
    assert br[f"{xf.name}_a"].r == pytest.approx(3.0 * xf.r)
    assert br[f"{xf.name}_a"].rating_mva == pytest.approx(xf.rating_mva / 3.0)
    loads = {ld.name.upper(): ld for ld in sp.loads}
    assert loads["LOAD1"].bus == "3_a"
    assert loads["LOAD2"].bus == "4_b"
    assert loads["LOAD3"].bus == "4_c"


def test_pos_seq_impedance(tmp_path: Path) -> None:
    sp = split_phases(_net(tmp_path), impedance="pos-seq")
    line1 = next(b for b in sp.branches if b.name == "LINE1_a")
    assert line1.r == pytest.approx(3.0 * 0.446 * 0.1, rel=1e-6)
    with pytest.raises(ValueError, match="unknown impedance"):
        split_phases(_net(tmp_path), impedance="bogus")


def test_single_phase_drop_is_exact(tmp_path: Path) -> None:
    """One loaded phase: the split drop is 2 Zs P / V_ph^2 (no neutral shift)."""
    net = _net(tmp_path)
    net.loads = [ld for ld in net.loads if ld.name.upper() == "LOAD1"]
    v = _ldf(split_phases(net))
    vb = _ldf(net)
    p, q = net.loads[0].p_mw, net.loads[0].q_mvar
    vph2 = (0.416 / math.sqrt(3.0)) ** 2
    zs = {"r": (2 * 0.446 + 1.505) / 3.0 * 0.1 + (2 * 1.15 + 1.2) / 3.0 * 0.05}
    zs["x"] = (2 * 0.071 + 0.083) / 3.0 * 0.1 + 0.088 * 0.05
    drop_lines = 2.0 * (zs["r"] * p + zs["x"] * q) / vph2
    assert v["1_a"] ** 2 - v["3_a"] ** 2 == pytest.approx(drop_lines, rel=1e-6)
    # the unloaded phases only see the shared MV drop
    assert v["3_b"] == pytest.approx(v["1_b"])
    # the balanced equivalent spreads the load over three phases: a third
    # of the drop (and Z1 < Zs)
    drop_bal = vb["1"] ** 2 - vb["3"] ** 2
    assert drop_bal < drop_lines / 3.0


def test_three_phase_loads_and_der_are_shared() -> None:
    net = build_network(parse_dss(DATA / "tiny_feeder.dss"))
    sp = split_phases(net)
    by_name = defaultdict(list)
    for ld in sp.loads:
        by_name[
            ld.name.rsplit("_", 1)[0]
            if ld.name.endswith(("_a", "_b", "_c"))
            else ld.name
        ].append(ld)
    orig = {ld.name: ld for ld in net.loads}
    for name, parts in by_name.items():
        if name in orig:
            assert sum(p.p_mw for p in parts) == pytest.approx(orig[name].p_mw)
    total_gen = sum(g.p_mw for g in net.generators)
    assert sum(g.p_mw for g in sp.generators) == pytest.approx(total_gen)
    for kind in ("storages", "capacitors"):
        before = sum(i.q_mvar + i.p_mw for i in getattr(net, kind))
        after = sum(i.q_mvar + i.p_mw for i in getattr(sp, kind))
        assert after == pytest.approx(before)
    kwh = sum(s.extra.get("kwh", 0.0) for s in net.storages)
    assert sum(s.extra.get("kwh", 0.0) for s in sp.storages) == pytest.approx(kwh)
    steps = sum(sum(c.extra.get("steps", [])) for c in net.capacitors)
    assert sum(sum(c.extra.get("steps", [])) for c in sp.capacitors) == pytest.approx(
        steps
    )
    # every branch end exists
    for br in sp.branches:
        assert br.bus_a in sp.buses and br.bus_b in sp.buses


def test_coupled_split_carries_the_mutual_row(tmp_path: Path) -> None:
    """--phase-model coupled: each phase line gets its row of Z_abc."""
    net = _net(tmp_path)
    sp = split_phases(net, coupled=True)
    br = {b.name: b for b in sp.branches}
    line1 = br["LINE1_a"]
    assert line1.phase == "a"
    # sequence line code: Zm = (Z0 - Z1) / 3 per km, x 3 at the LL base
    rm = (1.505 - 0.446) * 0.1
    xm = (0.083 - 0.071) * 0.1
    assert [m[0] for m in line1.mutuals] == ["LINE1_b", "LINE1_c"]
    for _, r, x in line1.mutuals:
        assert r == pytest.approx(rm, rel=1e-6)
        assert x == pytest.approx(xm, rel=1e-6)
    assert br["LINE1_c"].phase == "c"
    assert [m[0] for m in br["LINE1_c"].mutuals] == ["LINE1_a", "LINE1_b"]
    # self impedance unchanged by the coupling
    plain = {b.name: b for b in split_phases(net).branches}
    assert line1.r == pytest.approx(plain["LINE1_a"].r)
    assert plain["LINE1_a"].mutuals == [] and plain["LINE1_a"].phase is None
    # transformers stay uncoupled
    xf = next(b for b in net.branches if b.kind == "transformer")
    assert br[f"{xf.name}_a"].mutuals == []
    assert br[f"{xf.name}_a"].phase is None
    with pytest.raises(ValueError, match="self impedance"):
        split_phases(net, impedance="pos-seq", coupled=True)


def test_coupled_planning_fields(tmp_path: Path) -> None:
    """The converter writes ldf_phase / ldf_mutual_* and the option."""
    from opendss2gtopt.convert import build_planning  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    sp = split_phases(_net(tmp_path), coupled=True)
    pl = build_planning(sp, network_model="lindistflow")
    assert pl["options"]["model_options"]["ldf_phase_model"] == "coupled"
    lines = {ln["name"]: ln for ln in pl["system"]["line_array"]}
    ln = lines["LINE1_b"]
    assert ln["ldf_phase"] == "b"
    assert ln["ldf_mutual_lines"] == ["LINE1_a", "LINE1_c"]
    assert len(ln["ldf_mutual_resistance"]) == 2
    assert len(ln["ldf_mutual_reactance"]) == 2
    for other in ln["ldf_mutual_lines"]:
        assert ln["name"] in lines[other]["ldf_mutual_lines"]
    # the DC model ignores the coupling
    dc = build_planning(sp, network_model="dc")
    assert "ldf_phase_model" not in dc["options"]["model_options"]
    assert all("ldf_mutual_lines" not in x for x in dc["system"]["line_array"])


def test_split_wye_capacitor_keeps_its_rating() -> None:
    """A 3-phase wye bank split per phase keeps Q/3 per phase at 1 p.u.

    Each phase unit of a wye bank rated kV (line to line) is rated
    kV/sqrt(3): the split refers its rating to the phase voltage, so
    ``finalize_capacitor_ratings`` does not divide it by 3 again.
    """
    from opendss2gtopt.network import finalize_capacitor_ratings  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    net = build_network(parse_dss(DATA / "tiny_feeder.dss"))
    three = [c for c in net.capacitors if c.nphases == 3]
    if not three:
        pytest.skip("tiny feeder has no 3-phase capacitor")
    cap = three[0]
    total = cap.q_mvar
    sp = split_phases(net)
    parts = [c for c in sp.capacitors if c.name.startswith(cap.name)]
    finalize_capacitor_ratings(sp)
    finalize_capacitor_ratings(net)
    assert sum(c.q_mvar for c in parts) == pytest.approx(cap.q_mvar, rel=1e-9)
    assert total > 0.0
