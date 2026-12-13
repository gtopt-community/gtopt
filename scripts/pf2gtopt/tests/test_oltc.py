# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Automatic tap changers moved to their band (``--oltc-adjust``)."""

from __future__ import annotations

import csv
import json
from pathlib import Path

import numpy as np
import pytest

from gtopt_shared.acflow import solve
from pf2gtopt.dgs_reader import parse_dgs_text
from pf2gtopt.gtopt_writer import WriterOptions, build_planning
from pf2gtopt.network import extract_network
from pf2gtopt.oltc import adjust_taps, describe
from pf2gtopt.pf2gtopt import convert_pf_case
from pf2gtopt.stab_network import build_stab_network
from pf2gtopt.tests.dgs_builder import LOAD_COLS, DgsBuilder

TERM = ["ID(a:40)", "loc_name(a:40)", "uknom(r)"]
XNET = ["ID(a:40)", "loc_name(a:40)", "bustp(a:2)", "pgini(r)", "usetp(r)"]
TYP2 = [
    "ID(a:40)",
    "loc_name(a:40)",
    "strn(r)",
    "utrn_h(r)",
    "utrn_l(r)",
    "uktr(r)",
    "pcutr(r)",
    "nntap0(i)",
    "dutap(r)",
    "phitr(r)",
    "tap_side(i)",
    "itapch(i)",
    "ntpmn(i)",
    "ntpmx(i)",
]
ELM2 = [
    "ID(a:40)",
    "loc_name(a:40)",
    "typ_id(p)",
    "nntap(i)",
    "ntrcn(i)",
    "t2ldc(i)",
    "usetp(r)",
    "usp_low(r)",
    "usp_up(r)",
    "i_auto(i)",
]


def _two_winding(
    *,
    tap_side: int = 0,
    ntrcn: int = 1,
    t2ldc: int = 1,
    pmin: int = -8,
    pmax: int = 8,
    phi: float = 0.0,
) -> DgsBuilder:
    """Grid (220 kV) - 100 MVA 220/66 kV, 12 % - 80 MW + 40 MVAr at 66 kV."""
    b = DgsBuilder()
    b.add("ElmTerm", TERM, [1, "HV", 220], [2, "LV", 66])
    b.add("ElmXnet", XNET, [10, "Grid", "SL", 0, 1.0])
    b.connect(10, 0, 1)
    b.add(
        "TypTr2",
        TYP2,
        [20, "T", 100, 220, 66, 12, 300, 0, 1.25, phi, tap_side, 1, pmin, pmax],
    )
    b.add("ElmTr2", ELM2, [21, "TR", 20, 0, ntrcn, t2ldc, 1.0, 0.99, 1.01, 0])
    b.connect(21, 0, 1).connect(21, 1, 2)
    b.add("ElmLod", LOAD_COLS, [30, "Ld", None, "PQ", 80, 40, None, None, 0, None, 0])
    b.connect(30, 0, 2)
    return b


def _three_winding(ictrlside: int = 0, t3ldc: int = 1) -> DgsBuilder:
    """Grid (220 kV) - 220/110/13.8 kV, HV tap, controls the 110 kV bus
    loaded with 90 MW + 45 MVAr."""
    b = DgsBuilder()
    b.add("ElmTerm", TERM, [1, "HV", 220], [2, "MV", 110], [3, "LV", 13.8])
    b.add("ElmXnet", XNET, [10, "Grid", "SL", 0, 1.0])
    b.connect(10, 0, 1)
    cols = ["ID(a:40)", "loc_name(a:40)"]
    vals: list[object] = [40, "T3"]
    for attr, triple in (
        ("strn3", (150, 150, 50)),
        ("utrn3", (220, 110, 13.8)),
        ("uktr3", (12, 8, 10)),
        ("pcut3", (200, 150, 80)),
        ("n3tp0", (10, 0, 3)),
        ("du3tp", (1.25, 0, 2.5)),
        ("ph3tr", (0, 0, 0)),
        ("n3tmn", (1, 0, 1)),
        ("n3tmx", (19, 0, 5)),
    ):
        for s, v in zip("hml", triple, strict=True):
            cols.append(f"{attr}_{s}(r)")
            vals.append(v)
    b.add("TypTr3", cols, vals)
    b.add(
        "ElmTr3",
        [
            "ID(a:40)",
            "loc_name(a:40)",
            "typ_id(p)",
            "nt3nm(i)",
            "n3tap_h(i)",
            "n3tap_l(i)",
            "ntrcn(i)",
            "ictrlside(i)",
            "t3ldc(i)",
            "usetp(r)",
            "usp_low(r)",
            "usp_up(r)",
            "i_auto_hl(i)",
        ],
        [41, "TR3", 40, 1, 10, 3, 1, ictrlside, t3ldc, 1.0, 0.99, 1.01, 2],
    )
    b.connect(41, 0, 1).connect(41, 1, 2).connect(41, 2, 3)
    b.add("ElmLod", LOAD_COLS, [30, "Ld", None, "PQ", 90, 45, None, None, 0, None, 0])
    b.connect(30, 0, 2)
    return b


def _run(b: DgsBuilder) -> tuple[object, dict, dict[str, float], list]:
    """Adjust the taps; (network, case, bus vm by name, moves)."""
    net = extract_network(parse_dgs_text(b.render()))
    _, maps = build_planning(net, WriterOptions(name="t"))
    case = build_stab_network(net, maps, "t").case
    result = adjust_taps(net, case, maps.bus)
    lf = solve(case)
    assert lf.converged
    vm = {
        bus["name"]: float(v)
        for bus, v in zip(case["bus_array"], np.abs(lf.v), strict=True)
    }
    return net, case, vm, result.moves


def _vm(b: DgsBuilder, name: str) -> float:
    net = extract_network(parse_dgs_text(b.render()))
    _, maps = build_planning(net, WriterOptions(name="t"))
    case = build_stab_network(net, maps, "t").case
    lf = solve(case)
    i = next(k for k, bus in enumerate(case["bus_array"]) if bus["name"] == name)
    return float(abs(lf.v[i]))


@pytest.mark.parametrize(("tap_side", "sign"), [(0, -1), (1, +1)])
def test_two_winding_lv_control(tap_side: int, sign: int) -> None:
    """HV tap: down raises the LV bus; LV tap: up raises it."""
    b = _two_winding(tap_side=tap_side)
    assert _vm(b, "LV") < 0.99  # the exported neutral tap is below the band
    net, case, vm, moves = _run(b)
    (mv,) = moves
    assert mv.status == "in_band" and 0.99 <= vm["LV"] <= 1.01
    assert mv.steps * sign > 0 and mv.bus == "LV"
    assert mv.v_before < 0.99 and mv.v_after == pytest.approx(vm["LV"])
    (br,) = net.branches  # type: ignore[attr-defined]
    (line,) = case["line_array"]
    assert line["tap"] == pytest.approx(br.tap_ratio)
    f = 1.0 + mv.steps * 0.0125
    expected = 220.0 / 220.0 * (f if tap_side == 0 else 1.0 / f)
    assert br.tap_ratio == pytest.approx(expected)
    assert "OLTC tap 0 ->" in describe(mv)


def test_two_winding_hv_control_and_limits() -> None:
    """Controlled HV (t2ldc 0) at the stiff grid bus: already in band;
    a short range stops at the limit."""
    _, _, _, moves = _run(_two_winding(t2ldc=0))
    assert moves[0].steps == 0 and moves[0].status == "in_band"
    _, _, vm, moves = _run(_two_winding(pmin=-1, pmax=1))
    assert moves[0].steps == -1 and moves[0].status == "at_limit"
    assert vm["LV"] < 0.99


def test_not_automatic_or_not_adjustable() -> None:
    """ntrcn 0 (only the autotransformer flag), no range or a
    phase-shifting tap: nothing to adjust."""
    _, _, _, moves = _run(_two_winding(ntrcn=0))
    assert not moves
    net = extract_network(parse_dgs_text(_two_winding(pmin=0, pmax=0).render()))
    assert net.branches[0].oltc is None
    assert net.approximations["automatic tap changer without range"] == 1
    net = extract_network(parse_dgs_text(_two_winding(phi=30.0).render()))
    assert net.approximations["automatic phase-shifting tap not adjusted"] == 1
    net = extract_network(parse_dgs_text(_two_winding(phi=180.0).render()))
    oltc = net.branches[0].oltc
    assert oltc is not None and oltc.du_pct == pytest.approx(-1.25)


def test_three_winding_hv_tap_controls_mv() -> None:
    b = _three_winding()
    assert _vm(b, "MV") < 0.99
    net, _, vm, moves = _run(b)
    (mv,) = moves
    assert mv.branch == "TR3_hv" and mv.bus == "MV"
    assert mv.status == "in_band" and 0.99 <= vm["MV"] <= 1.01
    assert mv.steps < 0  # fewer HV turns raise the MV side
    leg = next(br for br in net.branches if br.name == "TR3_hv")  # type: ignore[attr-defined]
    assert leg.oltc is not None and leg.oltc.pos == 10 + mv.steps


def test_three_winding_tap_winding_choice() -> None:
    """ictrlside names the tap; without a tap there, two tapped windings
    are ambiguous (counted, not adjusted)."""
    net = extract_network(parse_dgs_text(_three_winding(ictrlside=2).render()))
    legs = {br.name: br.oltc for br in net.branches}
    assert legs["TR3_lv"] is not None and legs["TR3_hv"] is None
    lv = legs["TR3_lv"]
    assert lv is not None and not lv.tap_at_a and lv.side_a  # MV beyond the star
    net = extract_network(parse_dgs_text(_three_winding(ictrlside=1).render()))
    assert all(br.oltc is None for br in net.branches)
    assert net.approximations["automatic 3-winding tap: winding unknown"] == 1


def _dgs(tmp_path: Path, b: DgsBuilder) -> Path:
    path = tmp_path / "oltc.dgs"
    path.write_text(b.render(), encoding="utf-8")
    return path


def test_convert_option_off_and_on(tmp_path: Path) -> None:
    """Off (default): exported taps, no report; on: planning and net.json
    carry the moved tap, pf2gtopt_oltc.csv lists it."""
    dgs = _dgs(tmp_path, _two_winding())
    off = convert_pf_case({"input": dgs, "output_dir": tmp_path / "off"})
    assert "oltc" not in off
    net_off = json.loads(off["network"].read_text(encoding="utf-8"))
    assert "tap" not in net_off["line_array"][0]
    on = convert_pf_case(
        {"input": dgs, "output_dir": tmp_path / "on", "oltc_adjust": True}
    )
    net_on = json.loads(on["network"].read_text(encoding="utf-8"))
    plan = json.loads(on["planning"].read_text(encoding="utf-8"))
    tap = net_on["line_array"][0]["tap"]
    assert tap < 1.0
    line = plan["system"]["line_array"][0]
    assert line["tap_ratio"] == pytest.approx(tap, rel=1e-6)
    assert "OLTC tap 0 ->" in line["description"]
    with on["oltc"].open(encoding="utf-8", newline="") as fh:
        rows = list(csv.DictReader(fh))
    assert rows[0]["branch"] == "TR" and rows[0]["status"] == "in_band"
    assert int(rows[0]["steps"]) < 0


def test_cli_flag(tmp_path: Path) -> None:
    from pf2gtopt.main import main  # noqa: PLC0415

    dgs = _dgs(tmp_path, _two_winding())
    main([str(dgs), "-o", str(tmp_path / "cli"), "--oltc-adjust", "--no-diagram"])
    assert (tmp_path / "cli" / "pf2gtopt_oltc.csv").is_file()


def test_hunting_is_frozen() -> None:
    """A band narrower than one step: the tap reverses and is frozen."""
    b = _two_winding()
    b.sections["ElmTr2"][1][0][7:9] = [0.9995, 1.0005]
    _, _, _, moves = _run(b)
    assert moves[0].status == "frozen" and moves[0].steps != 0


def test_no_load_flow_no_adjustment(caplog: pytest.LogCaptureFixture) -> None:
    """An operating point the Newton cannot solve: nothing is moved."""
    b = _two_winding()
    b.sections["ElmLod"][1][0][4:6] = [5000, 3000]
    net = extract_network(parse_dgs_text(b.render()))
    _, maps = build_planning(net, WriterOptions(name="t"))
    case = build_stab_network(net, maps, "t").case
    result = adjust_taps(net, case, maps.bus)
    assert not result.converged and not result.moves
    assert "nothing adjusted" in caplog.text
    assert "tap" not in case["line_array"][0]


def _setup(b: DgsBuilder) -> tuple[object, dict, dict[str, int]]:
    net = extract_network(parse_dgs_text(b.render()))
    _, maps = build_planning(net, WriterOptions(name="t"))
    return net, build_stab_network(net, maps, "t").case, maps.bus


def test_round_limit_leaves_out_of_band() -> None:
    net, case, buses = _setup(_two_winding())
    result = adjust_taps(net, case, buses, max_rounds=1)  # type: ignore[arg-type]
    assert result.moves[0].steps == -1 and result.moves[0].status == "out_of_band"


def test_diverging_round_is_undone(
    monkeypatch: pytest.MonkeyPatch, caplog: pytest.LogCaptureFixture
) -> None:
    from gtopt_shared import acflow  # noqa: PLC0415

    net, case, buses = _setup(_two_winding())
    real = acflow.newton
    calls: list[int] = []

    def flaky(*args: object, **kwargs: object) -> object:
        calls.append(1)
        res = real(*args, **kwargs)  # type: ignore[arg-type]
        if len(calls) > 1:
            res.converged = False
        return res

    monkeypatch.setattr(acflow, "newton", flaky)
    result = adjust_taps(net, case, buses)  # type: ignore[arg-type]
    assert "its tap moves are undone" in caplog.text
    assert result.converged and result.moves[0].steps == 0
    assert case["line_array"][0]["tap"] == pytest.approx(1.0)
