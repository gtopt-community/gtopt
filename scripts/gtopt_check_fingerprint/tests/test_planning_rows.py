"""planning_network_rows: the Python mirror of acpf::network_rows."""

import pytest

from gtopt_check_fingerprint._network import NetworkRow, network_hash
from gtopt_check_fingerprint._planning_rows import planning_network_rows


def _two_bus(per_unit: bool, x_ohm: float = 48.4, extra: list | None = None) -> dict:
    """The C++ test fixture (test_ac_network.cpp, ``two_bus``)."""
    line = {"uid": 5, "name": "l12", "bus_a": 1, "bus_b": 2, "shunt_q": 12}
    if per_unit:
        line.update(resistance=4.84 / 484.0, reactance=x_ohm / 484.0)
    else:
        line.update(voltage=220, resistance=4.84, reactance=x_ohm)
    return {
        "system": {
            "bus_array": [
                {"uid": 1, "name": "b1", "voltage": 220},
                {"uid": 2, "name": "b2", "voltage": 220},
            ],
            "line_array": [line, *(extra or [])],
        }
    }


def test_ohm_and_per_unit_rows_hash_alike() -> None:
    ohm = planning_network_rows(_two_bus(False))
    pu = planning_network_rows(_two_bus(True), pu_base_mva=100.0)
    assert network_hash(ohm) == network_hash(pu)
    assert ohm[2] == NetworkRow(
        kind="ac", uid=5, bus_a=1, bus_b=2,
        r=pytest.approx(1e-4), x=pytest.approx(1e-3), b=12.0,
    )  # fmt: skip
    assert [r.kind for r in ohm] == ["bus", "bus", "ac"]
    assert ohm[0].kv == 220.0
    assert network_hash(planning_network_rows(_two_bus(False, 48.4 * 1.000001))) != (
        network_hash(ohm)
    )


def test_dc_link_inactive_and_unknown_lines() -> None:
    extra = [
        {"uid": 6, "name": "hvdc", "bus_a": "b1", "bus_b": "b2"},
        {"uid": 7, "bus_a": 1, "bus_b": 2, "reactance": 1.0, "active": 0},
        {"uid": 8, "bus_a": 1, "bus_b": 9, "reactance": 1.0},
        {"uid": 9, "bus_a": 1, "bus_b": 1, "reactance": 1.0},
        {"uid": 10, "bus_a": 2, "bus_b": 1, "reactance": 2.0, "active": [0, 1]},
    ]
    rows = planning_network_rows(_two_bus(False, extra=extra))
    assert [(r.kind, r.uid) for r in rows[2:]] == [("ac", 5), ("dc", 6)]
    rows1 = planning_network_rows({"system": _two_bus(False, extra=extra)["system"]}, 1)
    assert [(r.kind, r.uid) for r in rows1[2:]] == [("ac", 5), ("dc", 6), ("ac", 10)]
    assert rows1[-1].x == pytest.approx(0.02)  # per-unit line on 100 MVA


def test_stage_schedules_tap_shift_and_shunts() -> None:
    planning = {
        "bus_array": [
            {"uid": 1, "shunt_q": [[5.0, 6.0], [7.0]]},
            {"uid": 2, "voltage": 110, "shunt_q": -3},
        ],
        "line_array": [
            {
                "uid": 1,
                "bus_a": 1,
                "bus_b": 2,
                "voltage": [110, 220],
                "reactance": [12.1, 48.4],
                "tap_ratio": 0.98,
                "phase_shift_deg": -5,
                "active": True,
            },
        ],  # fmt: skip
    }
    r0 = planning_network_rows(planning, 0)
    r1 = planning_network_rows(planning, 1)
    assert (r0[0].b, r1[0].b, r0[0].kv, r0[1].b) == (5.0, 7.0, 0.0, -3.0)
    assert r0[2].x == pytest.approx(1e-3) and r1[2].x == pytest.approx(1e-3)
    assert (r0[2].tap, r0[2].shift_deg) == (0.98, -5.0)


def test_file_schedule_is_rejected() -> None:
    planning = {"bus_array": [{"uid": 1, "shunt_q": "shunt_file"}]}
    with pytest.raises(ValueError, match="Bus 1"):
        planning_network_rows(planning)
    assert planning_network_rows({"bus_array": [{"uid": 1, "shunt_q": [[]]}]})[0].b == 0
