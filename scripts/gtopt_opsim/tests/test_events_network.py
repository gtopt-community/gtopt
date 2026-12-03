# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Event DSL and the DC network check."""

from __future__ import annotations

import math

import pytest

from gtopt_opsim.config import LineSpec, NetworkSpec
from gtopt_opsim.events import EventError, parse_event, parse_events, parse_time
from gtopt_opsim.network import DcNetwork, FlowResult


@pytest.mark.parametrize(
    ("text", "secs"),
    [
        ("600", 600.0),
        ("600s", 600.0),
        ("1.5m", 90.0),
        ("10min", 600.0),
        ("1h", 3600.0),
        ("10:00", 600.0),
        ("1:00:30", 3630.0),
    ],
)
def test_parse_time(text: str, secs: float) -> None:
    assert parse_time(text) == secs


@pytest.mark.parametrize("text", ["abc", "10x", "1:2:3:4", "1:a"])
def test_bad_time(text: str) -> None:
    with pytest.raises(EventError, match="bad time"):
        parse_time(text)


def test_parse_events() -> None:
    evs = parse_events(
        [
            "20m trip ccgt",
            "600 derate coal pmax=150",
            {"t": 30, "action": "engine_outage", "duration": 60},
            "5m load_step d2 mw=-12.5",
            "40m scada_freeze duration=30",
        ]
    )
    assert [e.t_s for e in evs] == [30.0, 300.0, 600.0, 1200.0, 2400.0]
    assert evs[1].params == {"mw": -12.5}
    assert evs[2].target == "coal" and evs[2].params["pmax"] == 150.0
    assert evs[3].action == "trip"


@pytest.mark.parametrize(
    ("item", "match"),
    [
        ("10", "expected"),
        ("10 explode x", "unknown action"),
        ("10 trip", "needs a target"),
        ("10 engine_outage x duration=1", "takes no target"),
        ("10 derate coal", "missing"),
        ("10 derate coal pmax=abc", "non-numeric"),
        ("10 trip a b", "unexpected"),
        ({"action": "trip"}, "missing"),
        ({"t": -1, "action": "trip", "target": "x"}, "negative"),
    ],
)
def test_bad_events(item: str | dict[str, object], match: str) -> None:
    with pytest.raises(EventError, match=match):
        parse_event(item)  # type: ignore[arg-type]


def _net() -> DcNetwork:
    return DcNetwork(
        NetworkSpec(
            check="dc",
            buses=["b1", "b2", "b3"],
            lines=[
                LineSpec("l12", "b1", "b2", 0.1, 250.0),
                LineSpec("l23", "b2", "b3", 0.1, 250.0),
                LineSpec("l13", "b1", "b3", 0.1, 50.0),
            ],
        )
    )


def test_dc_flows_triangle() -> None:
    net = _net()
    # 90 MW from b1 to b3: equal reactances -> 2/3 direct, 1/3 via b2.
    res = net.flows({"b1": 90.0, "b3": -90.0})
    assert not res.islanded
    assert res.flows["l13"] == pytest.approx(60.0)
    assert res.flows["l12"] == pytest.approx(30.0)
    assert res.flows["l23"] == pytest.approx(30.0)
    assert res.overloads(net.spec.lines) == {"l13": pytest.approx(10.0)}
    net.set_in_service("l13", False)
    res = net.flows({"b1": 90.0, "b3": -90.0})
    assert "l13" not in res.flows
    assert res.flows["l12"] == pytest.approx(90.0)
    assert net.rating("l13") == 50.0
    assert net.rating("zz") == math.inf
    with pytest.raises(KeyError):
        net.set_in_service("zz", False)


def test_dc_islanding() -> None:
    net = _net()
    net.set_in_service("l13", False)
    net.set_in_service("l23", False)
    res = net.flows({"b1": 10.0, "b3": -10.0})
    assert res.islanded and not res.flows
    net.set_in_service("l23", True)
    assert not net.flows({"b1": 10.0, "b3": -10.0}).islanded
    assert not FlowResult().overloads([])


def test_single_bus_network() -> None:
    net = DcNetwork(NetworkSpec(check="dc", buses=["b1"], lines=[]))
    assert not net.flows({"b1": 5.0}).flows
