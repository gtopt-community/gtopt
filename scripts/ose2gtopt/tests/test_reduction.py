# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Equivalent options: inactive lines, aux sections, folded losses."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.loss_overflow import LOSS_OVERFLOW_EPS
from ose2gtopt.equivalents import drop_inactive_lines
from ose2gtopt.main import main
from ose2gtopt.reduce_plp import reduce_to_plp
from ose2gtopt.reduction import (
    EquivalentOptions,
    _main_name,
    aux_sections,
    finish_reduction,
    fold_group_losses,
    size_loss_envelopes,
)
from ose2gtopt.tests.test_reduce_plp import _build, _bus, _line, _plp, _table

#: 1 ohm at 220 kV carrying 50 MW loses R f^2 / V^2 [MW]
LOSS_50MW = 1.0 * 50.0**2 / 220.0**2


def test_options_validation() -> None:
    with pytest.raises(ValueError, match="needs --reduce-equivalent kron"):
        EquivalentOptions(equivalent="corridor", limits="ptdf")
    with pytest.raises(ValueError, match=">= 0"):
        EquivalentOptions(loss_scale=-1.0)
    assert EquivalentOptions(limits="ptdf").limits == "ptdf"
    assert EquivalentOptions().equivalent == "kron"
    assert EquivalentOptions().loss_envelope == "inherit"
    with pytest.raises(ValueError, match="loss_envelope must be"):
        EquivalentOptions(loss_envelope="bogus")
    with pytest.raises(ValueError, match="margin must be > 0"):
        EquivalentOptions(loss_envelope="proxy", loss_envelope_margin=0.0)
    with pytest.raises(ValueError, match="overflow cost must be >= 0"):
        EquivalentOptions(loss_envelope="proxy", loss_overflow_cost=-1.0)


def _unlimited_corridor_build() -> Any:
    """Two parallel lines, one unlimited with an OSE2000 envelope."""
    return _build(
        [_bus(1, "A 220"), _bus(2, "B 220")],
        [
            _line(
                1,
                "A 220",
                "B 220",
                resistance=1.0,
                use_line_losses=True,
                loss_envelope=300.0,
                loss_overflow_cost=LOSS_OVERFLOW_EPS,
            ),
            _line(
                2,
                "A 220",
                "B 220",
                resistance=1.0,
                tmax_ab=100.0,
                tmax_ba=100.0,
                use_line_losses=True,
            ),
        ],
        stages=1,
        blocks=1,
    )


@pytest.mark.parametrize("equivalent", ["corridor", "kron"])
def test_unlimited_equivalent_overflow_cost(equivalent: str) -> None:
    group = {"A 220": "A 220", "B 220": "B 220"}
    for cost, expect in ((LOSS_OVERFLOW_EPS, LOSS_OVERFLOW_EPS), (5.0, 5.0)):
        build = _unlimited_corridor_build()
        opts = EquivalentOptions(
            equivalent=equivalent, corridor_capacity="sum", loss_overflow_cost=cost
        )
        _net, extra = finish_reduction(build, dict(group), opts)
        (eq,) = build.planning["system"]["line_array"]
        # unlimited (a member is), envelope = the members' ratings
        assert "tmax_ab" not in eq
        assert eq["loss_envelope"] == pytest.approx(400.0)
        assert eq["loss_overflow_cost"] == expect
        assert extra["loss_overflow"] == {"cost": cost, "lines": 1}
    # the default is the guard, not gtopt's VOLL
    assert EquivalentOptions().loss_overflow_cost == LOSS_OVERFLOW_EPS
    # 'gtopt' (None): gtopt's default, the demand_fail_cost
    build = _unlimited_corridor_build()
    opts = EquivalentOptions(
        equivalent=equivalent, corridor_capacity="sum", loss_overflow_cost=None
    )
    _net, extra = finish_reduction(build, dict(group), opts)
    (eq,) = build.planning["system"]["line_array"]
    assert eq["loss_envelope"] == pytest.approx(400.0)
    assert "loss_overflow_cost" not in eq
    assert extra["loss_overflow"] == {"cost": None, "lines": 0}


def test_kron_fill_in_overflow_cost() -> None:
    names = ["A 220", "B 220", "C 220"]
    lines = [
        _line(
            i + 1,
            n,
            "h 220",
            10.0,
            resistance=1.0,
            use_line_losses=True,
            loss_segments=3,
            tmax_ab=100.0 * (i + 1),
            tmax_ba=100.0 * (i + 1),
        )
        for i, n in enumerate(names)
    ]
    group = {n: n for n in names} | {"h 220": "A 220"}
    for cost in (LOSS_OVERFLOW_EPS, None):
        build = _build(
            [_bus(i + 1, n) for i, n in enumerate([*names, "h 220"])],
            [dict(ln) for ln in lines],
        )
        opts = EquivalentOptions(kron_resistance="complex", loss_overflow_cost=cost)
        _net, extra = finish_reduction(build, dict(group), opts)
        out = build.planning["system"]["line_array"]
        (fill,) = [ln for ln in out if "kron" in ln["name"]]
        # an unlimited fill-in with the largest adjacent envelope
        assert "tmax_ab" not in fill and fill["loss_envelope"] > 0
        assert fill.get("loss_overflow_cost") == cost
        # limited corridors (envelope = tmax): nothing to price
        for ln in out:
            if "kron" not in ln["name"]:
                assert "loss_overflow_cost" not in ln
        assert extra["loss_overflow"]["lines"] == (1 if cost is not None else 0)


def test_drop_inactive_lines() -> None:
    build = _build(
        [_bus(1, "A 220"), _bus(2, "B 220")],
        [
            _line(1, "A 220", "B 220", active="active"),  # on in stage 2
            _line(2, "A 220", "B 220", active="active"),  # never on
            _line(3, "A 220", "B 220", active=False),
            _line(4, "A 220", "B 220", active=True),
            _line(5, "A 220", "B 220"),
        ],
    )
    for stage in (1, 2):
        build.schedules.add("Line", "active", 1, float(stage == 2), stage=stage)
        build.schedules.add("Line", "active", 2, 0.0, stage=stage)
    assert drop_inactive_lines(build) == [2, 3]
    uids = [ln["uid"] for ln in build.planning["system"]["line_array"]]
    assert uids == [1, 4, 5]
    assert set(build.schedules.cols[("Line", "active")]["uid"]) == {1}
    assert not drop_inactive_lines(build)


def test_main_name_and_aux_sections() -> None:
    assert _main_name("Ancoa Aux S 500") == "Ancoa 500"
    assert _main_name("Ancoa Aux 500") == "Ancoa 500"
    assert _main_name("Pan de Azucar Aux 220") == "Pan de Azucar 220"
    assert _main_name("Ancoa 500") is None
    assert _main_name("Aux") is None
    buses = ["Ancoa 500", "Ancoa Aux S 500", "Far Aux 500", "Far 500", "Lone Aux 220"]
    lines = [
        _line(1, "Ancoa 500", "x 500", 0.0001),  # jumper through a third bar
        _line(2, "x 500", "Ancoa Aux S 500", 0.0001),
        _line(3, "Far Aux 500", "Far 500", 50.0),  # a real line, not a jumper
    ]
    for ln in lines:
        ln["voltage"] = 500.0
    kept = ["Ancoa 500", "Ancoa Aux S 500", "Far Aux 500", "Lone Aux 220"]
    assert aux_sections(buses, lines, kept) == {"Ancoa Aux S 500": "Ancoa 500"}


def _loss_build() -> Any:
    buses = [_bus(1, "K 220"), _bus(2, "m 220"), _bus(3, "Z 220")]
    lines = [
        _line(1, "K 220", "m 220", 10.0, resistance=1.0, use_line_losses=True),
        _line(2, "K 220", "Z 220", 10.0, resistance=1.0, use_line_losses=True),
        _line(3, "Z 220", "Z 220", 1.0),  # a loop: ignored
    ]
    elements = {
        "demand_array": [
            {"uid": 1, "name": "d", "bus": "m 220", "lmax": "lmax"},
            {"uid": 2, "name": "off", "bus": "nowhere"},
        ],
        "generator_array": [
            {"uid": 1, "name": "g", "bus": "K 220", "pmax": "pmax"},
            {"uid": 2, "name": "h", "bus": "K 220", "capacity": 0.0},
            {"uid": 3, "name": "z", "bus": "Z 220", "pmax": True},
        ],
    }
    build = _build(buses, lines, elements=elements)
    for stage, blocks in ((1, (1, 2)), (2, (3, 4))):
        build.schedules.add("Generator", "pmax", 1, 100.0, stage=stage)
        for block in blocks:
            # two scenarios: averaged to 50 MW
            for scen, val in ((1, 40.0), (2, 60.0)):
                build.schedules.add(
                    "Demand", "lmax", 1, val, stage=stage, block=block, scenario=scen
                )
    return build


def test_fold_group_losses() -> None:
    build = _loss_build()
    group = {"K 220": "K 220", "m 220": "K 220", "Z 220": "Z 220"}
    fold = fold_group_losses(build, group, loss_scale=2.0)
    assert fold.groups == 1
    assert fold.folded_mw == pytest.approx(4 * 2.0 * LOSS_50MW, abs=1e-3)
    demand = build.planning["system"]["demand_array"][-1]
    assert demand["name"] == "losses K 220" and demand["bus"] == "K 220"
    rows = [r for r in _table(build, "Demand", "lmax") if r[2] == demand["uid"]]
    assert len(rows) == 4
    assert rows[0][3] == pytest.approx(2.0 * LOSS_50MW, rel=1e-6)

    # nothing inside a group has losses: nothing folded
    build = _loss_build()
    alone = {"K 220": "K 220", "m 220": "m 220", "Z 220": "Z 220"}
    assert fold_group_losses(build, alone).groups == 0
    # zero losses (no load): no demand added
    build = _loss_build()
    build.schedules.cols.pop(("Demand", "lmax"))
    assert fold_group_losses(build, group).groups == 0


def test_finish_reduction_with_aux_and_losses() -> None:
    buses = [_bus(1, "A 500"), _bus(2, "A Aux S 500"), _bus(3, "B 500")]
    lines = [
        _line(1, "A 500", "A Aux S 500", 0.0001, voltage=500.0),
        _line(2, "A Aux S 500", "B 500", 10.0, tmax_ab=100.0, tmax_ba=100.0),
    ]
    build = _build(buses, lines)
    group = {"A 500": "A 500", "A Aux S 500": "A Aux S 500", "B 500": "B 500"}
    opts = EquivalentOptions(merge_aux_sections=True, fold_losses=True)
    net, extra = finish_reduction(
        build,
        group,
        opts,
        inactive=[9],
        forced=[("A Aux S 500", "A 500"), ("A Aux S 500", "B 500")],
        corridor_limits={
            ("A Aux S 500", "B 500"): (50.0, 40.0),
            ("A 500", "A Aux S 500"): (1.0, 1.0),
        },
    )
    assert extra["aux_sections"] == {"A Aux S 500": "A 500"}
    assert extra["inactive_lines"] == 1 and extra["losses"]["groups"] == 0
    assert group["A Aux S 500"] == "A 500"
    (line,) = build.planning["system"]["line_array"]
    assert (line["tmax_ab"], line["tmax_ba"]) == (50.0, 40.0)
    assert any(r.rule == "never-active" for r in net.linemap)


def test_plp_mode_drops_inactive_and_folds(tmp_path: Path, flat_dir: Path) -> None:
    build = _loss_build()
    build.planning["system"]["line_array"].append(
        _line(9, "m 220", "Z 220", 1.0, active=False)
    )
    plp = _plp(["K220", "Z220"], [("K220", "Z220", 300.0, 300.0)])
    report = reduce_to_plp(build, plp, options=EquivalentOptions(fold_losses=True))
    assert report.equivalents["inactive_lines"] == 1
    assert report.equivalents["losses"]["groups"] == 1
    assert report.lines_full == 4

    keep = tmp_path / "keep.csv"
    keep.write_text("bar\nNorte 220\n", encoding="utf-8")
    out = tmp_path / "red"
    argv = [
        "convert", str(flat_dir), "-o", str(out), "--last-stage", "2007-02",
        "--simulations", "1", "--method", "monolithic",
        "--reduce-network", "ose", "--reduce-losses", "fold",
        "--fold-loss-scale", "2", "--merge-aux-sections",
        "--keep-bars", str(keep),
    ]  # fmt: skip
    assert main(argv) == 0
    rep: dict[str, Any] = json.loads((out / "reduce_ose_report.json").read_text())
    assert rep["equivalents"]["losses"]["loss_scale"] == 2.0
    assert "aux_sections" in rep["equivalents"]


def _envelope_build() -> Any:
    buses = [_bus(1, "K 220"), _bus(2, "Z 220"), _bus(3, "W 220")]
    lossy = {"resistance": 1.0, "use_line_losses": True, "loss_segments": 3}
    lines = [
        _line(1, "K 220", "Z 220", 10.0, tmax_ab=500.0, tmax_ba=500.0, **lossy),
        _line(2, "K 220", "Z 220", 10.0, tmax_ab=500.0, tmax_ba=500.0, **lossy),
        _line(3, "K 220", "W 220", 10.0, tmax_ab=300.0, tmax_ba=300.0, **lossy),
    ]
    elements = {
        "demand_array": [
            {"uid": 1, "name": "z", "bus": "Z 220", "lmax": 50.0},
            {"uid": 2, "name": "w", "bus": "W 220", "lmax": 20.0},
        ],
        "generator_array": [{"uid": 1, "name": "g", "bus": "K 220", "pmax": 100.0}],
    }
    return _build(buses, lines, elements=elements)


@pytest.mark.parametrize("equivalent", ["corridor", "kron"])
def test_proxy_loss_envelope(equivalent: str) -> None:
    group = {"K 220": "K 220", "Z 220": "Z 220", "W 220": "W 220"}
    # inherit (default): the parallel corridor spreads its segments to tmax
    build = _envelope_build()
    _net, extra = finish_reduction(
        build, dict(group), EquivalentOptions(equivalent=equivalent)
    )
    assert "loss_envelope" not in extra
    assert not any(
        "loss_envelope" in ln or "loss_overflow_cost" in ln
        for ln in build.planning["system"]["line_array"]
    )
    # limited corridors without an envelope: no overflow tier to price
    assert extra["loss_overflow"]["lines"] == 0

    build = _envelope_build()
    opts = EquivalentOptions(
        equivalent=equivalent, loss_envelope="proxy", loss_envelope_margin=2.0
    )
    _net, extra = finish_reduction(build, dict(group), opts)
    lines = {
        frozenset((ln["bus_a"], ln["bus_b"])): ln
        for ln in build.planning["system"]["line_array"]
    }
    corridor = lines[frozenset(("K 220", "Z 220"))]
    # proxy dispatch: g covers 70 MW of demand; 50 MW go to Z
    assert corridor["loss_envelope"] == pytest.approx(100.0)
    assert corridor["use_line_losses"] is True
    # its loss above the envelope is physical: the small guard, not the VOLL
    assert corridor["loss_overflow_cost"] == LOSS_OVERFLOW_EPS
    assert extra["loss_overflow"] == {"cost": LOSS_OVERFLOW_EPS, "lines": 1}
    # a single-member line keeps its own (OSE2000) envelope
    assert "loss_envelope" not in lines[frozenset(("K 220", "W 220"))]
    sizing = extra["loss_envelope"]
    assert sizing["equivalents"] == 1 and sizing["sized"] == 1
    assert sizing["envelope_before_mw"] == pytest.approx(1000.0)
    assert sizing["envelope_after_mw"] == pytest.approx(100.0)


def test_proxy_loss_envelope_never_grows() -> None:
    group = {"K 220": "K 220", "Z 220": "Z 220", "W 220": "W 220"}
    build = _envelope_build()
    net, _extra = finish_reduction(build, dict(group), EquivalentOptions())
    # a margin so large that the proxy envelope passes the inherited one
    sizing = size_loss_envelopes(build, net, 50.0)
    assert sizing.equivalents == 1 and sizing.sized == 0
    assert sizing.envelope_before_mw == 0.0
    sizing = size_loss_envelopes(build, net, 1.0, overflow_cost=0.1)
    assert sizing.sized == 1
    (corridor,) = [
        ln for ln in build.planning["system"]["line_array"] if ln["bus_b"] == "Z 220"
    ]
    assert corridor["loss_envelope"] == pytest.approx(50.0)
    assert corridor["loss_overflow_cost"] == 0.1
    # no stages: nothing to size
    build.planning["simulation"]["stage_array"] = []
    assert size_loss_envelopes(build, net, 1.5).sized == 0
