# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for opendss2gtopt.convert (gtopt planning JSON)."""

from __future__ import annotations

import csv
import json
import math
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt.convert import (
    EXPORT_DEMAND,
    FEEDER_ENVELOPE_MARGIN,
    _feeder_envelope,
    _pf,
    _profile,
    _rate_unrated_losses,
    build_planning,
)
from opendss2gtopt.dss_parser import DssParser, parse_dss
from opendss2gtopt.network import build_network

DATA = Path(__file__).parent / "data"


def _tiny():
    return build_network(parse_dss(DATA / "tiny_feeder.dss"))


def test_dc_planning_has_no_distribution_fields() -> None:
    p = build_planning(_tiny())
    s = p["system"]
    assert "network_model" not in p["options"]["model_options"]
    assert "capacitor_array" not in s
    assert all("vmin_pu" not in b and "shunt_q" not in b for b in s["bus_array"])
    assert all("power_factor" not in d for d in s["demand_array"])
    slack = s["bus_array"][0]
    assert slack["name"] == "src_src" and slack["reference_theta"] == 0.0
    assert s["line_array"][0]["name"] == "source_impedance"
    assert s["generator_array"][0]["name"] == "source"
    assert len(p["simulation"]["block_array"]) == 1
    assert s["battery_array"][0]["emax"] == pytest.approx(1.2)


def test_lindistflow_planning() -> None:
    p = build_planning(
        _tiny(), network_model="lindistflow", time_mode="daily", vmin=0.9
    )
    s = p["system"]
    assert p["options"]["model_options"]["network_model"] == "lindistflow"
    buses = {b["name"]: b for b in s["bus_array"]}
    assert buses["src_src"]["reference_voltage"] == pytest.approx(1.02)
    assert buses["b1"]["vmin_pu"] == 0.9 and buses["c3"]["vmax_pu"] == 1.05
    assert any("shunt_q" in b for b in s["bus_array"])
    reg = next(x for x in s["line_array"] if x["name"] == "rega")
    assert reg["tap_ratio_min"] == pytest.approx(1 / 1.1)
    assert reg["tap_ratio_max"] == pytest.approx(1 / 0.9)
    assert next(x for x in s["line_array"] if x["name"] == "sw")["type"] == "switch"
    assert "capacitor_array" not in s
    # banks fold into bus shunts (switched csw at its present 1-of-3 state)
    assert buses["c3"]["shunt_q"] >= 0.15 - 1e-9
    assert buses["b5"]["shunt_q"] >= 0.3 - 1e-9
    gens = {g["name"]: g for g in s["generator_array"]}
    assert gens["source"]["qmax"] > 0
    assert gens["g2"]["qmin"] == pytest.approx(-0.06)
    assert gens["g1"]["power_factor"] == pytest.approx(0.95)
    assert gens["pv1"]["type"] == "pv"
    assert len(s["demand_array"][0]["lmax"][0]) == 24
    assert s["generator_profile_array"][0]["generator"] == "pv1"
    assert len(p["simulation"]["block_array"]) == 24


def test_options_and_errors() -> None:
    net = _tiny()
    p = build_planning(
        net, network_model="lindistflow", optimize_taps=False, source_impedance=False
    )
    s = p["system"]
    assert s["bus_array"][0]["name"] == "src"
    assert all("tap_ratio_min" not in x for x in s["line_array"])
    with pytest.raises(ValueError):
        build_planning(net, network_model="ac")
    with pytest.raises(ValueError):
        build_planning(net, time_mode="weekly")


def test_helpers() -> None:
    assert _pf(1.0, 0.0) is None
    assert _pf(0.0, 0.0) is None
    assert _pf(0.8, -0.6) == pytest.approx(-0.8)
    net = _tiny()
    assert _profile(net, "", 3) == [1.0, 1.0, 1.0]
    assert _profile(net, "day", 1) == [1.0]
    assert len(_profile(net, "day", 48)) == 48
    assert _profile(net, "day", 12)[0] == pytest.approx(0.5)
    net.loadshapes["empty"] = []
    assert _profile(net, "empty", 2) == [1.0, 1.0]


def test_loss_segments() -> None:
    """lindistflow defaults to 16 loss segments; dc keeps gtopt's default."""
    mo = build_planning(_tiny())["options"]["model_options"]
    assert "loss_segments" not in mo
    mo = build_planning(_tiny(), network_model="lindistflow")["options"]
    assert mo["model_options"]["loss_segments"] == 16
    mo = build_planning(_tiny(), loss_segments=4)["options"]["model_options"]
    assert mo["loss_segments"] == 4


def _unrated_resistive(planning: dict) -> list[str]:
    keys = ("tmax_ab", "tmax_ba", "capacity", "loss_envelope")
    return [
        ln["name"]
        for ln in planning["system"]["line_array"]
        if ln.get("resistance", 0.0) > 0.0 and not any(k in ln for k in keys)
    ]


def test_unrated_lines_get_loss_envelope() -> None:
    """No emitted resistive line falls into gtopt's lossless fallback.

    The source impedance and the switch carry the feeder envelope: the
    rating of the branches at the source bus (``l1``, 6.48 MVA).
    """
    p = build_planning(_tiny(), network_model="lindistflow")
    assert not _unrated_resistive(p)
    by = {ln["name"]: ln for ln in p["system"]["line_array"]}
    head = by["l1"]["tmax_ab"]
    assert by["source_impedance"]["loss_envelope"] == pytest.approx(head)
    assert by["sw"]["loss_envelope"] == pytest.approx(head)
    # the envelope only shapes the losses: the flow stays uncapped
    assert "tmax_ab" not in by["source_impedance"]
    assert "loss_envelope" not in by["l1"]


def test_feeder_envelope_without_head_rating() -> None:
    """No rated branch at the source: 1.25 x (load/pf + DER + battery)."""
    dss = (
        "Clear\n"
        "New Circuit.u basekv=12.47 pu=1.0 MVAsc3=200 bus1=s\n"
        "New Line.a bus1=s bus2=b r1=0.3 x1=0.6 length=1 units=km normamps=0\n"
        "New Load.d bus1=b kV=12.47 kW=800 kvar=600\n"
        "Set voltagebases=[12.47]\n"
        "Calcvoltagebases\n"
    )
    net = build_network(DssParser().parse_text(dss))
    p = build_planning(net, network_model="lindistflow", export_sink=True)
    env = _feeder_envelope(net, p["system"]["demand_array"], [{}], [])
    assert env == pytest.approx(FEEDER_ENVELOPE_MARGIN * 1.0, rel=1e-3)
    sink = p["system"]["demand_array"][-1]
    assert sink["type"] == "export" and sink["lmax"] == [[pytest.approx(env)]]
    assert not _unrated_resistive(p)
    assert not _feeder_envelope(net, [], [{}], []) > 0.0
    lines = [{"name": "z", "resistance": 0.0}]
    _rate_unrated_losses(lines, 0.0)
    _rate_unrated_losses(lines, 2.0)
    assert "loss_envelope" not in lines[0]


_RING = """
Clear
New Circuit.ring basekv=12.47 pu=1.0 phases=3 bus1=src MVAsc3=2000
New Line.a bus1=src bus2=b1 r1=0.2 x1=0.4 units=km length=1 normamps=300
New Line.b bus1=b1 bus2=b2 r1=0.2 x1=0.4 units=km length=1 normamps=300
New Line.c bus1=src bus2=b3 r1=0.2 x1=0.4 units=km length=1 normamps=300
New Line.tie bus1=b2 bus2=b3 r1=0.2 x1=0.4 units=km length=1 {tie}
New Load.d bus1=b2 phases=3 kV=12.47 kW=1000 pf=0.9
Set VoltageBases=[12.47]
{cmd}
"""


def _ring(tie: str = "", cmd: str = "", **kw: Any) -> dict[str, Any]:
    net = build_network(DssParser().parse_text(_RING.format(tie=tie, cmd=cmd)), **kw)
    return build_planning(net, network_model="lindistflow")


def _tie(p: dict[str, Any]) -> dict[str, Any] | None:
    return next((ln for ln in p["system"]["line_array"] if ln["name"] == "tie"), None)


@pytest.mark.parametrize(("tie", "cmd"), [("enabled=no", ""), ("", "Open Line.tie 1")])
def test_tie_switches(tie: str, cmd: str, caplog: pytest.LogCaptureFixture) -> None:
    # default: the open tie is dropped (today's conversion)
    assert _tie(_ring(tie, cmd)) is None
    # switchable: kept as a rated switchable line
    sw = _tie(_ring(tie, cmd, tie_switches="switchable"))
    assert sw is not None and sw["switchable"] is True
    assert sw["tmax_ab"] == sw["tmax_ba"] > 0.0
    # closed: an ordinary line that closes a loop -> warning
    with caplog.at_level("WARNING"):
        closed = _ring(tie, cmd, tie_switches="closed")
    ln = _tie(closed)
    assert ln is not None and "switchable" not in ln
    assert "loop" in caplog.text


def test_tie_switches_close_command_and_errors() -> None:
    p = _ring("", "Open Line.tie 1\nClose Line.tie 1")
    assert _tie(p) is not None  # closed again: in service
    with pytest.raises(ValueError, match="tie_switches"):
        build_network(
            DssParser().parse_text(_RING.format(tie="", cmd="")),
            tie_switches="bogus",
        )


def test_ldf_loop_rows_option(caplog: pytest.LogCaptureFixture) -> None:
    net = build_network(DssParser().parse_text(_RING.format(tie="", cmd="")))
    with caplog.at_level("WARNING"):
        p = build_planning(net, network_model="lindistflow", ldf_loop_rows="auto")
    assert p["options"]["model_options"]["ldf_loop_rows"] == "auto"
    assert "loop" not in caplog.text
    dc = build_planning(net, ldf_loop_rows="auto")
    assert "ldf_loop_rows" not in dc["options"]["model_options"]


def test_open_tie_dropped_under_dc(caplog: pytest.LogCaptureFixture) -> None:
    net = build_network(
        DssParser().parse_text(_RING.format(tie="enabled=no", cmd="")),
        tie_switches="switchable",
    )
    with caplog.at_level("WARNING"):
        p = build_planning(net)
    assert _tie(p) is None
    assert "open tie dropped" in caplog.text


_PV_SURPLUS = """
Clear
New Circuit.pvx basekv=12.47 pu=1.0 phases=3 bus1=src MVAsc3=2000
New Line.l1 bus1=src bus2=b1 r1=0.1 x1=0.2 units=km length=1 normamps=400
New Load.d1 bus1=b1 phases=3 kV=12.47 kW=100 pf=1
New PVSystem.pv1 phases=3 bus1=b1 kV=12.47 Pmpp=500 kVA=500 irradiance=1
"""


def _pv_surplus_net():
    return build_network(DssParser().parse_text(_PV_SURPLUS))


def test_export_sink_is_off_by_default() -> None:
    """The default substation only imports: one Demand per load, no sink."""
    s = build_planning(_pv_surplus_net())["system"]
    assert [d["name"] for d in s["demand_array"]] == ["d1"]
    assert s["generator_array"][0]["pmin"] == 0.0
    off = build_planning(_pv_surplus_net(), export_cap=0.0)["system"]
    assert all(d.get("type") != "export" for d in off["demand_array"])
    for kw in ({"export_cap": 0.3}, {"export_price": 5.0}):
        with pytest.raises(ValueError, match="export_sink"):
            build_planning(_pv_surplus_net(), **kw)


def test_substation_is_import_generator_plus_export_sink() -> None:
    s = build_planning(_pv_surplus_net(), export_sink=True)["system"]
    src = s["generator_array"][0]
    assert src["name"] == "source" and src["pmin"] == 0.0
    assert all(g.get("pmin", 0.0) >= 0.0 for g in s["generator_array"])
    exp = next(d for d in s["demand_array"] if d["name"] == EXPORT_DEMAND)
    assert exp["type"] == "export" and exp["bus"] == src["bus"]
    # default cap = feeder-head rating (400 A at 12.47 kV), price = import
    assert exp["lmax"] == [[pytest.approx(math.sqrt(3) * 12.47 * 0.4, rel=1e-6)]]
    assert exp["sink_price"] == pytest.approx(50.0) and "fcost" not in exp
    # the feeder loads keep their uids; the sink comes last
    assert s["demand_array"][-1] is exp and exp["uid"] == len(s["demand_array"])


def test_export_cap_and_price_options() -> None:
    net = _pv_surplus_net()
    s = build_planning(net, export_cap=0.3, export_price=-5.0, export_sink=True)[
        "system"
    ]
    exp = next(d for d in s["demand_array"] if d.get("type") == "export")
    assert exp["lmax"] == [[0.3]] and exp["sink_price"] == -5.0
    day = build_planning(net, time_mode="daily", export_price=0.0, export_sink=True)[
        "system"
    ]
    exp = next(d for d in day["demand_array"] if d.get("type") == "export")
    assert len(exp["lmax"][0]) == 24 and exp["sink_price"] == 0.0
    none = build_planning(net, export_cap=0.0, export_sink=True)["system"]
    assert all(d.get("type") != "export" for d in none["demand_array"])
    with pytest.raises(ValueError, match="export_cap"):
        build_planning(net, export_cap=-1.0, export_sink=True)


def _solve(planning: dict[str, Any], tmp_path: Path) -> dict[str, float]:
    """Solve *planning*; return {element: MW} for generators and demands."""
    gtopt = gtopt_binary()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    tmp_path.mkdir(parents=True, exist_ok=True)
    case = tmp_path / "case.json"
    case.write_text(json.dumps(planning), encoding="utf-8")
    out = tmp_path / "out"
    proc = subprocess.run(
        [gtopt, str(case), "-d", str(out), "--set", f"input_directory={tmp_path}"],
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr[-2000:]
    sys_ = planning["system"]
    res: dict[str, float] = {}
    for cls, arr, var in (
        ("Generator", "generator_array", "generation_sol"),
        ("Demand", "demand_array", "load_sol"),
    ):
        by_uid = {int(e["uid"]): e["name"] for e in sys_[arr]}
        res.update(dict.fromkeys(by_uid.values(), 0.0))  # reduced-out = 0
        for path in (out / cls).glob(f"{var}*.csv"):
            with path.open(encoding="utf-8") as fh:
                for row in csv.DictReader(fh):
                    res[by_uid[int(row["uid"])]] = float(row["value"])
    # unserved energy: every Demand fail_sol row (the sink has none)
    res["ens"] = 0.0
    for path in (out / "Demand").glob("fail_sol*.csv"):
        with path.open(encoding="utf-8") as fh:
            res["ens"] += sum(float(r["value"]) for r in csv.DictReader(fh))
    return res


@pytest.mark.integration
@pytest.mark.parametrize("network_model", ["dc", "lindistflow"])
def test_pv_surplus_exports_e2e(tmp_path: Path, network_model: str) -> None:
    """PV (0.5 MW) above the load (0.1 MW): the surplus leaves through the
    substation instead of being curtailed."""
    net = _pv_surplus_net()
    res = _solve(
        build_planning(net, network_model=network_model, export_sink=True), tmp_path
    )
    assert res["pv1"] == pytest.approx(0.5, rel=1e-6)  # no curtailment
    assert res["source"] == pytest.approx(0.0, abs=1e-6)
    assert 0.35 < res[EXPORT_DEMAND] <= 0.4 + 1e-6  # surplus less losses
    assert res["ens"] == pytest.approx(0.0, abs=1e-9)  # headroom is not ENS

    capped = _solve(
        build_planning(
            net, network_model=network_model, export_cap=0.2, export_sink=True
        ),
        tmp_path / "capped",
    )
    assert capped[EXPORT_DEMAND] == pytest.approx(0.2, rel=1e-6)
    assert capped["ens"] == pytest.approx(0.0, abs=1e-9)
    assert capped["pv1"] < 0.5 - 0.1  # the cap binds: the rest is curtailed

    blocked = _solve(
        build_planning(net, network_model=network_model),
        tmp_path / "blocked",
    )
    assert EXPORT_DEMAND not in blocked
    # the old behaviour: no way out, most of the PV is curtailed (what is
    # left covers the load and the relaxed PWL losses)
    assert blocked["pv1"] < 0.25

    if network_model == "lindistflow":  # the DC case is lossless: a tie
        worthless = _solve(
            build_planning(
                net, network_model=network_model, export_price=0.0, export_sink=True
            ),
            tmp_path / "worthless",
        )
        assert worthless["pv1"] < 0.11 + 1e-6  # zero value: losses curtail
