"""Regressions of the P5 reproduction.
The fixture ``p5_mini.m`` is a hand-made 4-bus MATPOWER case: branch
1-2 a line (RATE_A 250), 2-3 an ``impedance`` element (TAP 1 between
230 / 115 kV, RATE_A 142), 1-4 a trafo (TAP 0.98, RATE_A 120), 3-4 an
unrated line (RATE_A 0).
"""

import copy
import json
import os
import subprocess
from pathlib import Path
from typing import Any

import pytest

pytest.importorskip("matpowercaseframes")

# pylint: disable=wrong-import-position
from gtopt_shared import output_reader  # noqa: E402
from gtopt_shared.gtopt_binary import find_gtopt_binary  # noqa: E402
from pp2gtopt.convert import LineLossOptions, convert, load_network  # noqa: E402

FIXTURE = Path(__file__).parent / "fixtures" / "p5_mini.m"


def _convert(tmp_path: Path, **kwargs: Any) -> dict[str, Any]:
    net = load_network(FIXTURE)
    return convert(
        tmp_path / "p5.json", net=net, name="p5", solver_type="monolithic", **kwargs
    )


def _lines(data: dict[str, Any]) -> dict[str, dict[str, Any]]:
    return {ln["name"]: ln for ln in data["system"]["line_array"]}


def test_unrated_branch_has_no_tmax(tmp_path: Path) -> None:
    """#970: RATE_A = 0 -> no tmax at all (gtopt "unlimited"), never 9999."""
    data = _convert(tmp_path)
    lines = _lines(data)
    unrated = lines["l3_4"]
    assert "tmax_ab" not in unrated and "tmax_ba" not in unrated
    for ln in lines.values():
        for key in ("tmax_ab", "tmax_ba"):
            assert ln.get(key, 0.0) not in (9999, 9999.0, 99999.0)
    assert lines["l1_2"]["tmax_ab"] == pytest.approx(250.0, abs=0.1)
    assert lines["t1_4"]["tmax_ab"] == pytest.approx(120.0)


def test_unrated_trafo_and_impedance_have_no_tmax(tmp_path: Path) -> None:
    """#970: from_ppc's sn_mva = 99999 marker is "unrated", not a number."""
    net = load_network(FIXTURE)
    net.trafo.loc[:, "sn_mva"] = 99999.0
    net.impedance.loc[:, "sn_mva"] = 99999.0
    data = convert(tmp_path / "p5.json", net=net, name="p5", solver_type="monolithic")
    for ln in data["system"]["line_array"]:
        if ln["name"] != "l1_2":
            assert "tmax_ab" not in ln, ln["name"]


def test_impedance_branch_keeps_rating(tmp_path: Path) -> None:
    """#963: an ``impedance`` branch carries RATE_A (from_ppc's sn_mva)."""
    data = _convert(tmp_path)
    imp = _lines(data)["z2_3"]
    assert imp["tmax_ab"] == pytest.approx(142.0)
    assert imp["tmax_ba"] == pytest.approx(142.0)


def test_pglib_case30_impedance_ratings(tmp_path: Path) -> None:
    """#963 on PGLib-OPF v23.07 case30_ieee: 3 impedance branches, RATE_A
    142 / 267 / 210 MVA (were written as tmax 9999)."""
    net = load_network(FIXTURE.parent / "pglib_opf_case30_ieee.m")
    data = convert(tmp_path / "c.json", net=net, name="c", solver_type="monolithic")
    imp = sorted(
        ln["tmax_ab"]
        for ln in data["system"]["line_array"]
        if ln["name"].startswith("z")
    )
    assert imp == pytest.approx([142.0, 210.0, 267.0])


def test_negative_pmin_unit_is_split(tmp_path: Path) -> None:
    """#964: PMIN < 0 -> unit (pmin 0) + absorbing Demand with sink_price.

    The fixture's unit at bus 4 has PMIN -40, PMAX 50 MW, c1 = 1 USD/MWh.
    """
    data = _convert(tmp_path)
    system = data["system"]
    gens = [g for g in system["generator_array"] if g["bus"] == 4]
    assert len(gens) == 1
    gen = gens[0]
    assert gen["pmin"] == 0.0 and gen["pmax"] == pytest.approx(50.0)
    sinks = [d for d in system["demand_array"] if "sink_price" in d]
    assert len(sinks) == 1
    sink = sinks[0]
    assert sink["name"] == f"{gen['name']}_absorb"
    assert sink["bus"] == 4
    assert sink["lmax"] == pytest.approx(40.0)
    assert sink["sink_price"] == pytest.approx(gen["gcost"])
    assert "lmin" not in sink
    uids = [d["uid"] for d in system["demand_array"]]
    assert len(set(uids)) == len(uids)
    assert all(g["pmin"] >= 0.0 for g in system["generator_array"])


def test_pure_absorber_unit() -> None:
    """#964: PMAX < 0 too -> generator closed, sink lmin = -PMAX."""
    # pylint: disable=import-outside-toplevel
    from pp2gtopt.convert import _split_absorbing_units

    system: dict[str, Any] = {
        "generator_array": [
            {"uid": 1, "name": "g1", "bus": 2, "pmin": -30.0, "pmax": -10.0,
             "gcost": 7.0, "capacity": -10.0},
            {"uid": 2, "name": "g2", "bus": 1, "pmin": 0.0, "pmax": 10.0},
        ],
    }  # fmt: skip
    assert _split_absorbing_units(system) == 1
    gen = system["generator_array"][0]
    assert gen["pmin"] == 0.0 and gen["pmax"] == 0.0 and gen["capacity"] == 0.0
    (sink,) = system["demand_array"]
    assert sink["lmin"] == pytest.approx(10.0)
    assert sink["lmax"] == pytest.approx(30.0)
    assert sink["sink_price"] == pytest.approx(7.0)
    assert _split_absorbing_units({"generator_array": []}) == 0


def _ncost4(tmp_path: Path, c3: float) -> Path:
    """The fixture with its quadratic gencost written as NCOST = 4."""
    text = FIXTURE.read_text().replace("\t2\t0\t0\t3\t", f"\t2\t0\t0\t4\t{c3:g}\t")
    path = tmp_path / "p5_ncost4.m"
    path.write_text(text)
    return path


def test_ncost4_with_zero_cubic_is_trimmed(tmp_path: Path) -> None:
    """#965: NCOST = 4 with c3 = 0 (EPIGRIDS) loads like NCOST = 3."""
    ref = load_network(FIXTURE)
    net = load_network(_ncost4(tmp_path, 0.0))
    cols = ["cp0_eur", "cp1_eur_per_mw", "cp2_eur_per_mw2"]
    assert net.poly_cost[cols].to_numpy().ravel().tolist() == pytest.approx(
        ref.poly_cost[cols].to_numpy().ravel().tolist()
    )


def test_ncost4_with_cubic_term_is_rejected(tmp_path: Path) -> None:
    """#965: a real cubic term cannot be held; say so instead of crashing."""
    with pytest.raises(ValueError, match="non-zero terms above c2"):
        load_network(_ncost4(tmp_path, 0.01))


def test_trim_polynomial_gencost_edge_cases() -> None:
    # pylint: disable=import-outside-toplevel
    import numpy as np

    from pp2gtopt.convert import _trim_polynomial_gencost

    assert _trim_polynomial_gencost({}) == 0
    assert _trim_polynomial_gencost({"gencost": np.zeros((0, 7))}) == 0
    ppc = {
        "gencost": np.array(
            [
                [2, 0, 0, 5, 0, 0, 0.1, 5, 150],
                [1, 0, 0, 2, 0, 0, 100, 900, 0],  # piecewise linear: kept
            ]
        )
    }
    assert _trim_polynomial_gencost(ppc) == 1
    assert ppc["gencost"][0].tolist() == [2, 0, 0, 3, 0.1, 5, 150, 0]
    assert ppc["gencost"][1].tolist() == [1, 0, 0, 2, 0, 0, 100, 900]


def test_ac_flag_writes_ac_data(tmp_path: Path) -> None:
    """#966: --ac writes what a gtopt AC-OPF needs (fixture values)."""
    data = _convert(tmp_path, ac=True)
    system = data["system"]
    lines = _lines(data)
    # every branch in physical units
    for ln in lines.values():
        assert ln["voltage"] > 0 and "resistance" in ln
    l12 = lines["l1_2"]
    assert l12["shunt_q"] == pytest.approx(17.6)  # BR_B 0.176 x 100 MVA
    assert l12["smax"] == pytest.approx(250.0)
    assert l12["angle_max_deg"] == pytest.approx(30.0)
    assert l12["resistance"] == pytest.approx(0.01 * 230.0**2 / 100.0)
    unrated = lines["l3_4"]
    assert "smax" not in unrated and "angle_max_deg" not in unrated
    assert unrated["shunt_q"] == pytest.approx(15.8)
    assert lines["z2_3"]["smax"] == pytest.approx(142.0)
    buses = {b["uid"]: b for b in system["bus_array"]}
    assert buses[2]["shunt_q"] == pytest.approx(5.0)  # BS +5 MVAr
    assert buses[4]["shunt_q"] == pytest.approx(-10.0)  # reactor
    assert (buses[4]["vmin_pu"], buses[4]["vmax_pu"]) == pytest.approx((0.95, 1.05))
    assert buses[3]["voltage"] == pytest.approx(115.0)
    qload = {d["bus"]: d["qload"] for d in system["demand_array"] if "qload" in d}
    assert qload == pytest.approx({2: 30.0, 3: 35.0, 4: 20.0})
    gens = {g["bus"]: g for g in system["generator_array"]}
    assert (gens[1]["qmin"], gens[1]["qmax"], gens[1]["vset"]) == pytest.approx(
        (-300.0, 300.0, 1.02)
    )
    assert (gens[2]["qmin"], gens[2]["qmax"], gens[2]["vset"]) == pytest.approx(
        (-50.0, 100.0, 1.01)
    )


def test_ac_off_by_default(tmp_path: Path) -> None:
    """Without --ac the DC output is unchanged (no AC fields)."""
    data = _convert(tmp_path)
    for ln in data["system"]["line_array"]:
        assert not {"voltage", "shunt_q", "smax", "angle_max_deg"} & set(ln)
    for g in data["system"]["generator_array"]:
        assert not {"qmin", "qmax", "vset"} & set(g)


def test_ac_reactive_only_load_and_pandapower_net(tmp_path: Path) -> None:
    """#966: a Q-only load is kept with --ac; a native pandapower net (no
    MATPOWER branch matrix) takes charging from c_nf_per_km, smax from
    the rating, and sgen units share their bus's vset."""
    # pylint: disable=import-outside-toplevel
    import pandapower as pp
    import pandapower.networks as pn

    net = pn.case9()
    pp.create_load(net, 5, p_mw=0.0, q_mvar=12.0)
    pp.create_sgen(net, 1, p_mw=0.0, max_p_mw=20.0, min_p_mw=0.0,
                   min_q_mvar=-5.0, max_q_mvar=5.0)  # fmt: skip
    pp.create_shunt(net, 4, q_mvar=0.0, p_mw=1.5)
    data = convert(tmp_path / "c9.json", net=net, name="c9",
                   solver_type="monolithic", ac=True)  # fmt: skip
    system = data["system"]
    q_only = [d for d in system["demand_array"] if d.get("qload") == 12.0]
    assert len(q_only) == 1 and q_only[0]["lmax"] == [[0.0]]
    row = net.line.loc[1]  # line 0 (1-4) has no charging
    kv = float(net.bus.loc[int(row["from_bus"]), "vn_kv"])
    expect = (
        kv**2
        * 2
        * 3.141592653589793
        * float(net.f_hz)
        * float(row["c_nf_per_km"])
        * 1e-9
        * float(row["length_km"])
    )
    line = system["line_array"][1]
    assert line["shunt_q"] == pytest.approx(expect, rel=1e-6)
    assert line["smax"] == line["tmax_ab"]
    sgen = [g for g in system["generator_array"] if g["bus"] == 2 and g["uid"] > 3]
    assert sgen and sgen[0]["qmax"] == 5.0
    assert sgen[0]["vset"] == pytest.approx(float(net.gen.loc[0, "vm_pu"]))


def test_lv_to_hv_trafo_keeps_matpower_tap_side(tmp_path: Path) -> None:
    """A MATPOWER trafo from the LV bus: from_ppc swaps it to hv -> lv but
    leaves TAP at the HV end; gtopt keeps it at the source ``from`` bus."""
    text = FIXTURE.read_text().replace(
        "\t1\t4\t0.0\t0.0576\t0.0\t120\t120\t120\t0.98\t0\t",
        "\t4\t1\t0.0\t0.0576\t0.0\t120\t120\t120\t0.98\t5\t",
    )
    assert "\t4\t1\t0.0\t0.0576" in text
    case = tmp_path / "p5_swapped.m"
    case.write_text(text)
    data = convert(
        tmp_path / "sw.json", net=load_network(case), name="sw",
        solver_type="monolithic",
    )  # fmt: skip
    trafo = _lines(data)["t4_1"]
    assert (trafo["bus_a"], trafo["bus_b"]) == (4, 1)
    assert trafo["tap_ratio"] == pytest.approx(0.98)
    assert trafo["phase_shift_deg"] == pytest.approx(5.0)
    # the non-swapped fixture trafo is unchanged
    plain = _lines(_convert(tmp_path))["t1_4"]
    assert (plain["bus_a"], plain["bus_b"], plain["tap_ratio"]) == (1, 4, 0.98)


def test_rate_a_9900_is_unrated(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """#970: MATPOWER's RATE_A = 9900 "unrated" marker -> no tmax, no smax,
    and one info line with the count."""
    src = FIXTURE.read_text(encoding="utf-8").replace(
        "\t1\t2\t0.01\t0.085\t0.176\t250\t250\t250",
        "\t1\t2\t0.01\t0.085\t0.176\t9900\t9900\t9900",
    )
    assert "9900" in src
    case = tmp_path / "p5_9900.m"
    case.write_text(src, encoding="utf-8")
    with caplog.at_level("INFO", logger="pp2gtopt.convert"):
        data = convert(
            tmp_path / "p5.json",
            net=load_network(case),
            name="p5",
            solver_type="monolithic",
            ac=True,
        )
    lines = _lines(data)
    for name in ("l1_2", "l3_4"):  # RATE_A 9900 and 0
        assert "tmax_ab" not in lines[name] and "tmax_ba" not in lines[name]
        assert "smax" not in lines[name]
    assert lines["t1_4"]["tmax_ab"] == pytest.approx(120.0)
    unrated = [r for r in caplog.records if "branch(es) unrated" in r.getMessage()]
    assert len(unrated) == 1
    assert "p5: 2 of 4 branch(es) unrated" in unrated[0].getMessage()


def test_large_real_rate_a_is_kept_with_warning(
    tmp_path: Path, caplog: pytest.LogCaptureFixture
) -> None:
    """#963 / #970: a real RATE_A above 9900 (not a placeholder) is kept
    as tmax, with one warning per case."""
    src = FIXTURE.read_text(encoding="utf-8").replace(
        "\t1\t2\t0.01\t0.085\t0.176\t250\t250\t250",
        "\t1\t2\t0.01\t0.085\t0.176\t20784.6\t20784.6\t20784.6",
    )
    case = tmp_path / "p5_big.m"
    case.write_text(src, encoding="utf-8")
    with caplog.at_level("INFO", logger="pp2gtopt.convert"):
        data = convert(
            tmp_path / "p5.json",
            net=load_network(case),
            name="p5",
            solver_type="monolithic",
        )
    assert _lines(data)["l1_2"]["tmax_ab"] == pytest.approx(20784.6, abs=0.1)
    warns = [r for r in caplog.records if "suspiciously large" in r.getMessage()]
    assert len(warns) == 1
    assert "p5: 1 branch(es)" in warns[0].getMessage()


def test_per_unit_output_declares_system_base(tmp_path: Path) -> None:
    """#968: lossless output is R / X in p.u. on 100 MVA without
    ``voltage``, declared as ``line_impedance_units = "pu"`` on that base;
    physical-unit output (losses, ``ac``) declares nothing."""
    mo = _convert(tmp_path)["options"]["model_options"]
    assert mo["line_impedance_units"] == "pu"
    assert mo["ac_check_base_mva"] == pytest.approx(100.0)
    assert all("voltage" not in ln for ln in _lines(_convert(tmp_path)).values())
    for kwargs in (
        {"losses": LineLossOptions(line_losses_mode="linear")},
        {"ac": True},
    ):
        mo = _convert(tmp_path, **kwargs)["options"]["model_options"]
        assert "line_impedance_units" not in mo
        assert "ac_check_base_mva" not in mo


def _solve_flows(gtopt: str, work: Path, data: dict[str, Any]) -> dict[str, float]:
    work.mkdir()
    (work / "c.json").write_text(json.dumps(data), encoding="utf-8")
    env = dict(os.environ)
    env.setdefault("GTOPT_SOLVER", "highs")
    subprocess.run(
        [gtopt, "c.json", "--output-directory", "out"],
        cwd=work,
        check=True,
        env=env,
        capture_output=True,
    )
    names = {int(ln["uid"]): ln["name"] for ln in data["system"]["line_array"]}
    df = output_reader.read_stream_pandas(work / "out", "Line/flow_sol")
    assert df is not None
    return {
        names[int(u)]: float(v) for u, v in zip(df["uid"], df["value"], strict=True)
    }


@pytest.mark.integration
def test_per_unit_pst_matches_physical_units(tmp_path: Path) -> None:
    """#968: a 5° PST on the p.u. output moves the same flow as on the
    Ω / kV output of the same network (the declared system base); the
    undeclared V = 1 reading (1 MVA base) would not."""
    gtopt = find_gtopt_binary()
    if gtopt is None:
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    case = tmp_path / "p5_pst.m"
    case.write_text(
        FIXTURE.read_text(encoding="utf-8").replace(
            "\t1\t4\t0.0\t0.0576\t0.0\t120\t120\t120\t0.98\t0\t",
            "\t1\t4\t0.0\t0.0576\t0.0\t120\t120\t120\t0.98\t5\t",
        ),
        encoding="utf-8",
    )
    net = load_network(case)
    pu = convert(tmp_path / "pu.json", net=net, name="p5", solver_type="monolithic")
    phys = convert(
        tmp_path / "ph.json",
        net=load_network(case),
        name="p5",
        solver_type="monolithic",
        losses=LineLossOptions(line_losses_mode="linear"),
    )
    phys["options"]["model_options"]["line_losses_mode"] = "none"
    f_pu = _solve_flows(gtopt, tmp_path / "pu", pu)
    f_ph = _solve_flows(gtopt, tmp_path / "ph", phys)
    assert f_pu == pytest.approx(f_ph, rel=1e-6, abs=1e-6)
    undeclared = copy.deepcopy(pu)
    del undeclared["options"]["model_options"]["line_impedance_units"]
    f_v1 = _solve_flows(gtopt, tmp_path / "v1", undeclared)
    assert abs(f_v1["t1_4"] - f_ph["t1_4"]) > 10.0
