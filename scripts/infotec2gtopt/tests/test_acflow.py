# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The Q-limit outer loop of the AC check."""

from __future__ import annotations

import math
from typing import Any

import pytest

from infotec2gtopt._acflow import (
    _band_of,
    _low_buses,
    _bank,
    band_svcs,
    close_opened,
    open_named,
    target_svcs,
    _low_voltage_solution,
    _release_q_held,
    run_q_limited,
    switch_banks,
    ramp_to_full,
    virtual_svcs,
)
from infotec2gtopt._acflow import AcOptions

pp = pytest.importorskip("pandapower")


def _net(qmax: float) -> Any:
    """Slack - line - PV unit holding 1.05 p.u. with a 30 MW load."""
    net = pp.create_empty_network()
    b1, b2 = pp.create_bus(net, 110), pp.create_bus(net, 110)
    pp.create_ext_grid(net, b1, vm_pu=1.0)
    pp.create_line_from_parameters(
        net,
        b1,
        b2,
        30,
        r_ohm_per_km=0.1,
        x_ohm_per_km=0.4,
        c_nf_per_km=0,
        max_i_ka=1,
    )
    pp.create_load(net, b2, p_mw=30, q_mvar=10)
    pp.create_gen(net, b2, p_mw=10, vm_pu=1.05, min_q_mvar=-qmax, max_q_mvar=qmax)
    return net


def test_unit_past_its_limit_is_held_then_released() -> None:
    net = _net(5.0)
    held = run_q_limited(net, {"numba": False})
    assert net.converged and len(held) == 1
    assert net.res_sgen.q_mvar.iloc[0] == pytest.approx(5.0)
    assert net.res_bus.vm_pu.iloc[1] < 1.05  # the set point is lost
    _release_q_held(net, held, ok=True)
    assert bool(net.gen.in_service.iloc[0]) and net.sgen.empty
    assert net.res_gen.q_mvar.iloc[0] == pytest.approx(5.0)


def test_unit_within_limits_stays_pv() -> None:
    net = _net(500.0)
    held = run_q_limited(net, {"numba": False})
    assert net.converged and not held
    assert net.res_bus.vm_pu.iloc[1] == pytest.approx(1.05)
    assert not _release_q_held(net, held, ok=True)


def test_rounds_exhausted_or_diverged_reports_not_converged() -> None:
    net = _net(5.0)
    held = run_q_limited(net, {"numba": False}, rounds=1)
    assert not net.converged and len(held) == 1
    _release_q_held(net, held, ok=False)
    assert net.sgen.empty and bool(net.gen.in_service.iloc[0])
    net.load.p_mw = 1e5  # far past the nose
    with pytest.raises(pp.LoadflowNotConverged):
        run_q_limited(net, {"numba": False, "max_iteration": 5})
    assert net.sgen.empty and bool(net.gen.in_service.iloc[0])


def test_held_units_released_when_a_later_round_diverges(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    net = _net(5.0)
    calls = {"n": 0}
    real = pp.runpp

    def flaky(n: Any, **kw: Any) -> None:
        calls["n"] += 1
        if calls["n"] == 2:
            raise pp.LoadflowNotConverged("round 2")
        real(n, **kw)

    monkeypatch.setattr(pp, "runpp", flaky)
    with pytest.raises(pp.LoadflowNotConverged):
        run_q_limited(net, {"numba": False})
    assert net.sgen.empty and bool(net.gen.in_service.iloc[0])


def test_unit_without_q_range_is_pq_from_the_start() -> None:
    """A wind / solar sheet without a power factor (qmin = qmax = 0)."""
    net = _net(0.0)
    held = run_q_limited(net, {"numba": False})
    assert net.converged and len(held) == 1
    assert net.res_sgen.q_mvar.iloc[0] == pytest.approx(0.0)
    assert net.res_sgen.p_mw.iloc[0] == pytest.approx(10.0)


def _radial(load_mw: float) -> tuple[Any, int]:
    """Slack - 60 km line - load bus; returns (net, load bus)."""
    net = pp.create_empty_network()
    b1, b2 = pp.create_bus(net, 110), pp.create_bus(net, 110)
    pp.create_ext_grid(net, b1, vm_pu=1.0)
    pp.create_line_from_parameters(
        net,
        b1,
        b2,
        60,
        r_ohm_per_km=0.1,
        x_ohm_per_km=0.4,
        c_nf_per_km=0,
        max_i_ka=1,
    )
    pp.create_load(net, b2, p_mw=load_mw, q_mvar=0.4 * load_mw)
    return net, b2


def test_low_voltage_puts_capacitors_in_and_reactors_out() -> None:
    net, bus = _radial(60.0)
    cap = _bank(pp, net, bus, 20.0, "cap", True)
    rea = _bank(pp, net, bus, -15.0, "rea", True)
    off = _bank(pp, net, bus, 50.0, "inactive", False)
    net.shunt.at[rea, "in_service"] = True
    n = switch_banks(net, [cap, rea, off], {"numba": False})
    assert n == 2
    assert bool(net.shunt.at[cap, "in_service"])
    assert not bool(net.shunt.at[rea, "in_service"])
    assert not bool(net.shunt.at[off, "in_service"])


def test_high_voltage_puts_reactors_in() -> None:
    net, bus = _radial(1.0)
    net.ext_grid.vm_pu = 1.08
    rea = _bank(pp, net, bus, -5.0, "rea", True)
    cap = _bank(pp, net, bus, 5.0, "cap", True)
    net.shunt.at[cap, "in_service"] = True
    assert switch_banks(net, [rea, cap], {"numba": False}) == 2
    assert bool(net.shunt.at[rea, "in_service"])
    assert not bool(net.shunt.at[cap, "in_service"])


def test_bank_switched_twice_stays_put() -> None:
    """A band narrower than one step: the bank toggles at most twice."""
    net, bus = _radial(60.0)
    cap = _bank(pp, net, bus, 200.0, "big", True)
    n = switch_banks(net, [cap], {"numba": False}, band=(0.999, 1.001))
    assert n == 2


def test_low_voltage_solution_flags_energised_buses_only() -> None:
    net, bus = _radial(10.0)
    pp.runpp(net, numba=False)
    assert not _low_voltage_solution(net, 0.5)
    net.res_bus.at[bus, "vm_pu"] = 1e-8
    assert _low_voltage_solution(net, 0.5)
    net.bus.at[bus, "in_service"] = False
    assert not _low_voltage_solution(net, 0.5)


def test_virtual_svc_supplies_the_deficit_past_the_nose() -> None:
    net, _ = _radial(60.0)
    net.line.length_km = 200.0  # nose near 45 MW at 0.4 Q/P
    with pytest.raises(pp.LoadflowNotConverged):
        pp.runpp(net, numba=False)
    rows, vmin = virtual_svcs(
        net, {"numba": False}, AcOptions(virtual_svc=2, svc_steps=5)
    )
    assert len(rows) == 1 and rows[0]["q_mvar"] > 10.0
    assert 0.0 < rows[0]["nose_scaling"] < 1.0 and vmin > 0.9
    assert net.gen.empty and net.load.p_mw.iloc[0] == pytest.approx(60.0)


def test_virtual_svc_gives_up_without_a_converging_scaling() -> None:
    net, _ = _radial(1e5)  # past the nose at every scaling tried
    rows, vmin = virtual_svcs(
        net, {"numba": False, "max_iteration": 3}, AcOptions(virtual_svc=1)
    )
    assert not rows and math.isnan(vmin)


def test_switching_sees_through_a_unit_holding_the_voltage() -> None:
    """A 1 MVAr unit keeps its bus at 1 p.u. by absorbing far beyond its
    limit; held at the limit the bus would be high: the reactor goes in."""
    net, bus = _radial(1.0)
    net.ext_grid.vm_pu = 1.08
    pp.create_gen(net, bus, p_mw=0.5, vm_pu=1.0, min_q_mvar=-1, max_q_mvar=1)
    rea = _bank(pp, net, bus, -20.0, "rea", True)
    assert switch_banks(net, [rea], {"numba": False}) == 1
    assert bool(net.shunt.at[rea, "in_service"])
    assert net.sgen.empty and bool(net.gen.in_service.iloc[0])


def test_ramp_reaches_full_load_and_restores_the_data() -> None:
    net, _ = _radial(40.0)
    pp.create_sgen(net, 1, p_mw=5.0)
    ramp_to_full(net, {"numba": False})
    assert net.converged
    assert net.load.p_mw.iloc[0] == pytest.approx(40.0)
    assert net.sgen.p_mw.iloc[0] == pytest.approx(5.0)
    assert net.res_load.p_mw.iloc[0] == pytest.approx(40.0)


def test_ramp_past_the_nose_raises_and_restores() -> None:
    net, _ = _radial(1e4)
    with pytest.raises(pp.LoadflowNotConverged):
        ramp_to_full(net, {"numba": False, "max_iteration": 5}, start=0.9)
    assert net.load.p_mw.iloc[0] == pytest.approx(1e4)


def test_band_of_voltage_classes() -> None:
    lo, hi = _band_of([500.0, 220.0, 110.0], AcOptions().svc_bands)
    assert list(lo) == [0.97, 0.95, 0.93] and list(hi) == [1.03, 1.05, 1.07]


def test_band_svc_lifts_a_low_bus_to_the_band_edge() -> None:
    net, bus = _radial(60.0)
    pp.runpp(net, numba=False)
    v0 = float(net.res_bus.vm_pu[bus])
    assert v0 < 0.93
    rows = band_svcs(net, {"numba": False}, AcOptions(virtual_svc=3))
    assert len(rows) == 1 and rows[0]["q_mvar"] > 5.0
    assert rows[0]["vm_before"] == pytest.approx(v0)
    assert float(net.res_bus.vm_pu[bus]) == pytest.approx(0.93, abs=1e-6)


def test_band_svc_absorbs_at_a_high_bus_and_skips_a_good_flow() -> None:
    net, _ = _radial(1.0)
    net.ext_grid.vm_pu = 1.1
    pp.runpp(net, numba=False)
    rows = band_svcs(net, {"numba": False}, AcOptions(virtual_svc=1))
    assert len(rows) == 1 and rows[0]["q_mvar"] < 0.0
    good, _ = _radial(1.0)
    pp.runpp(good, numba=False)
    assert band_svcs(good, {"numba": False}, AcOptions(virtual_svc=2)) == []


def test_band_svc_reports_nothing_when_the_flow_diverges() -> None:
    net, _ = _radial(60.0)
    pp.runpp(net, numba=False)
    assert (
        band_svcs(net, {"numba": False, "max_iteration": 0}, AcOptions(virtual_svc=1))
        == []
    )


def test_low_buses_lists_energised_hv_buses_below_the_threshold() -> None:
    net, bus = _radial(60.0)
    pp.runpp(net, numba=False)
    rows = _low_buses(net, AcOptions(low_vm_report=0.95))
    assert [r["bus"] for r in rows] == [str(net.bus.at[bus, "name"])]
    assert rows[0]["vm_pu"] < 0.95 and rows[0]["kv"] == 110.0
    assert _low_buses(net, AcOptions(low_vm_report=0.5)) == []


def test_band_svc_skips_a_star_point() -> None:
    net, bus = _radial(60.0)
    net.bus["type"] = "b"
    net.bus.at[bus, "type"] = "n"
    pp.runpp(net, numba=False)
    assert band_svcs(net, {"numba": False}, AcOptions(virtual_svc=2)) == []


def test_target_svc_holds_the_named_bus() -> None:
    net, bus = _radial(60.0)
    net.bus.at[bus, "name"] = "LOAD 110"
    pp.runpp(net, numba=False)
    opts = AcOptions(svc_mode="targets", svc_targets=(("LOAD 110", 1.0), ("NONE", 1.0)))
    rows = target_svcs(net, {"numba": False}, opts)
    assert len(rows) == 1 and rows[0]["bus"] == "LOAD 110" and rows[0]["q_mvar"] > 0
    assert float(net.res_bus.vm_pu[bus]) == pytest.approx(1.0, abs=1e-6)
    assert (
        target_svcs(net, {"numba": False}, AcOptions(svc_targets=(("NONE", 1.0),)))
        == []
    )
    fresh, b2 = _radial(60.0)
    fresh.bus.at[b2, "name"] = "LOAD 110"
    pp.runpp(fresh, numba=False)
    bad = AcOptions(svc_targets=(("LOAD 110", 1.0),))
    assert target_svcs(fresh, {"numba": False, "max_iteration": 1}, bad) == []


def test_open_named_takes_lines_out() -> None:
    net, _ = _radial(1.0)
    net.line.at[0, "name"] = "A - B 110KV C1"
    assert open_named(net, ["A - B 110KV C1", "missing"]) == ["A - B 110KV C1"]
    assert not bool(net.line.at[0, "in_service"])


def test_close_opened_restores_only_the_opened_transformers() -> None:
    net = pp.create_empty_network()
    hv, lv = pp.create_bus(net, 220), pp.create_bus(net, 66)
    for name in ("T1", "T2", "T3"):
        pp.create_transformer(net, hv, lv, "63 MVA 110/20 kV", name=name)
    net.trafo.in_service = False
    close_opened(net, ["T1", "T3"])
    assert net.trafo.in_service.tolist() == [True, False, True]
    close_opened(net, [])
    assert net.trafo.in_service.tolist() == [True, False, True]
