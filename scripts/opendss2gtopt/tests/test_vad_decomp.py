# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unit tests of the decomposed VAD study (fake solver, no gtopt binary)."""

from __future__ import annotations

import copy
import json
import math
import stat
from pathlib import Path

import pytest

from opendss2gtopt import vad_decomp as vd
from opendss2gtopt import vad_decomp_run as vr
from opendss2gtopt.dss_parser import DssParser, parse_dss
from opendss2gtopt.feeders import synthetic_feeder_dss
from opendss2gtopt.network import build_network
from opendss2gtopt.vad_time import TypicalDay

from .vad_fake import FakeGtopt

DATA = Path(__file__).parent / "data"


def _synth(n: int = 12, seed: int = 1, shape: str = "residential") -> vd.FeederSpec:
    net = build_network(DssParser().parse_text(synthetic_feeder_dss(n, seed=seed)))
    return vd.FeederSpec(tag=f"s{n}_{seed}", net=net, shape=shape)


def _tiny() -> vd.FeederSpec:
    return vd.FeederSpec(
        tag="tiny", net=build_network(parse_dss(DATA / "tiny_feeder.dss"))
    )


def _cases(opt: vd.DecompOptions | None = None) -> list[vd.FeederCase]:
    opt = opt or vd.DecompOptions()
    return [
        vd.build_feeder_case(s, opt) for s in (_synth(), _synth(14, 2, "commercial"))
    ]


# ── case building ───────────────────────────────────────────────────────


def test_feeder_case_head_equivalent() -> None:
    opt = vd.DecompOptions()
    fc = vd.build_feeder_case(_synth(), opt)
    s = fc.planning["system"]
    src = s["bus_array"][0]
    assert src["name"] == vd.HEAD_SRC and src["reference_voltage"] == pytest.approx(
        1.03
    )
    head = next(b for b in s["bus_array"] if b["name"] == fc.head_bus)
    assert "reference_theta" not in head and "vmin_pu" not in head
    link = s["line_array"][0]
    assert link["name"] == vd.HEAD_LINK and link["bus_b"] == fc.head_bus
    assert fc.head_kv == pytest.approx(13.2)
    assert all(b["voltage"] == pytest.approx(13.2) for b in s["bus_array"])
    gen = next(g for g in s["generator_array"] if g["name"] == vd.SOURCE)
    assert gen["bus"] == vd.HEAD_SRC and gen["gcost"] == pytest.approx(opt.price())
    assert fc.nblocks == 24
    # residential shape: the 20:00 block is the peak, night much lower
    d = s["demand_array"][0]["lmax"][0]
    assert d[20] == pytest.approx(max(d)) and d[3] < 0.5 * d[20]


def test_rebase_keeps_per_unit() -> None:
    spec = _synth()
    native = vd.build_feeder_case(spec, vd.DecompOptions(mv_kv=None))
    based = vd.build_feeder_case(spec, vd.DecompOptions(mv_kv=24.94))
    for a, b in zip(
        native.planning["system"]["line_array"], based.planning["system"]["line_array"]
    ):
        za = a["resistance"] / a["voltage"] ** 2
        zb = b["resistance"] / b["voltage"] ** 2
        assert za == pytest.approx(zb)
    pl = {"system": {"bus_array": [], "line_array": []}}
    vd.rebase(pl, 1.0)  # no-op


def test_strip_substation_ieee34_like() -> None:
    dss = (
        "Clear\nNew Circuit.s basekv=69 pu=1.05 bus1=sb MVAsc3=200\n"
        "New Transformer.sub phases=3 windings=2 buses=[sb, h] kVs=[69 24.9] "
        "kVAs=[2500 2500] XHL=8\n"
        "New Line.l1 bus1=h bus2=b1 r1=0.3 x1=0.6 units=km length=2\n"
        "New Load.d bus1=b1 phases=3 kV=24.9 kW=500 pf=0.9\n"
        "Set VoltageBases=[69, 24.9]\nCalcVoltageBases\n"
    )
    net = build_network(DssParser().parse_text(dss))
    fc = vd.build_feeder_case(vd.FeederSpec("s34", net), vd.DecompOptions())
    names = [ln["name"] for ln in fc.planning["system"]["line_array"]]
    assert "sub" not in names and fc.head_bus == "h"
    # the substation's export sink moves with the source generator
    sink = next(
        d for d in fc.planning["system"]["demand_array"] if d["name"] == "source_export"
    )
    assert sink["bus"] == "h"
    assert all(b["name"] != "sb" for b in fc.planning["system"]["bus_array"])
    kept = vd.build_feeder_case(
        vd.FeederSpec("s34", net), vd.DecompOptions(strip_substation=False)
    )
    assert "sub" in [ln["name"] for ln in kept.planning["system"]["line_array"]]


def test_strip_substation_skips() -> None:
    # several branches at the slack (synthetic) and a regulator (tiny) stay
    base = vd.build_feeder_case(_synth(), vd.DecompOptions(strip_substation=False))
    stripped = vd.build_feeder_case(_synth(), vd.DecompOptions())
    assert len(base.planning["system"]["line_array"]) == len(
        stripped.planning["system"]["line_array"]
    )
    pl = {
        "system": {
            "bus_array": [{"name": "a"}, {"name": "b"}],
            "line_array": [
                {"name": "t", "bus_a": "a", "bus_b": "b", "type": "transformer"}
            ],
            "demand_array": [{"name": "d", "bus": "a"}],
            "generator_array": [],
        }
    }
    vd._strip_substation(pl)  # pylint: disable=protected-access
    assert len(pl["system"]["line_array"]) == 1
    pl["system"]["demand_array"] = []
    vd._strip_substation(pl)  # pylint: disable=protected-access
    assert len(pl["system"]["line_array"]) == 1  # no source generator
    pl["system"]["line_array"][0]["type"] = "line"
    vd._strip_substation(pl)  # pylint: disable=protected-access
    assert len(pl["system"]["line_array"]) == 1


def test_apply_shape_errors_and_own_shapes() -> None:
    fc = vd.build_feeder_case(_tiny(), vd.DecompOptions())
    pl = fc.planning
    with pytest.raises(KeyError):
        vd.apply_shape(pl, "nope")
    bad = {"simulation": {"block_array": [{}]}, "system": {"demand_array": []}}
    with pytest.raises(ValueError, match="24 blocks"):
        vd.apply_shape(bad, "flat")
    # tiny_feeder's d1 has its own daily LoadShape: the class shape skips it
    spec = _tiny()
    before = vd.build_feeder_case(spec, vd.DecompOptions())
    spec.shape = "commercial"
    after = vd.build_feeder_case(spec, vd.DecompOptions())
    d_b = {d["name"]: d["lmax"] for d in before.planning["system"]["demand_array"]}
    d_a = {d["name"]: d["lmax"] for d in after.planning["system"]["demand_array"]}
    assert d_a["d1"] == d_b["d1"] and d_a["d3"] != d_b["d3"]


def test_priced_and_capped_copies() -> None:
    fc = _cases()[0]
    pl = vd.set_priced(fc, 50.0)
    src = next(g for g in pl["system"]["generator_array"] if g["name"] == vd.SOURCE)
    assert src["gcost"] == 50.0 and src["pmin"] == 0.0
    pl = vd.set_priced(fc, [float(i) for i in range(24)])
    src = next(g for g in pl["system"]["generator_array"] if g["name"] == vd.SOURCE)
    assert src["gcost"] == [[float(i) for i in range(24)]]
    with pytest.raises(ValueError, match="24 blocks"):
        vd.set_priced(fc, [1.0])
    cp = vd.set_capped(fc, [2.0] * 24)
    gens = cp["system"]["generator_array"]
    src = next(g for g in gens if g["name"] == vd.SOURCE)
    assert src["pmax"] == [[2.0] * 24] and src["gcost"] == 0.0
    deficit = next(g for g in gens if g["name"] == vd.HEAD_DEFICIT)
    assert deficit["gcost"] == pytest.approx(795.11)
    cp = vd.set_capped(fc, [2.0] * 24, deficit_cost=1.0)
    assert (
        next(
            g for g in cp["system"]["generator_array"] if g["name"] == vd.HEAD_DEFICIT
        )["gcost"]
        == 1.0
    )
    vd.set_head_voltage(cp, 1.01)
    assert cp["system"]["bus_array"][0]["reference_voltage"] == 1.01
    # the case itself is untouched
    assert next(
        g for g in fc.planning["system"]["generator_array"] if g["name"] == vd.SOURCE
    )["gcost"] == pytest.approx(97.888)


def test_upstream_fixed_profiles() -> None:
    opt = vd.DecompOptions(integer=True)
    fc = _cases(opt)[0]
    p = [1.0] * 12 + [0.0] + [2.0] * 11
    q = [0.5] * 12 + [0.0] + [0.0] * 11
    up = vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", p, q)])
    s = up["system"]
    tr = next(ln for ln in s["line_array"] if ln["name"] == vd.UP_TR)
    assert tr["integer_expmod"] and tr["capacity"] == 16.0
    assert tr["tap_ratio_min"] == 0.9
    dems = s["demand_array"]
    assert len(dems) == 2  # one per power factor: 0.8944 and unity
    pf = next(d for d in dems if "power_factor" in d)
    assert pf["power_factor"] == pytest.approx(round(1 / math.sqrt(1.25), 4))
    tot = [sum(d["lmax"][0][t] for d in dems) for t in range(24)]
    assert tot == pytest.approx(p)
    assert all(d["forced"] for d in dems)
    mv = next(b for b in s["bus_array"] if b["name"] == vd.UP_MV)
    assert mv["vmin_pu"] == mv["vmax_pu"] == pytest.approx(1.03)
    with pytest.raises(ValueError, match="wrong length"):
        vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", [1.0], [1.0])])
    with pytest.raises(ValueError, match="< 0"):
        vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", [-1.0] * 24, q)])
    assert vd.transformer_day_cost(opt) == pytest.approx(
        367856 * (0.07265 + 0.047) / 365, rel=1e-3
    )


def test_master_cuts() -> None:
    opt = vd.DecompOptions()
    fc = _cases(opt)[0]
    p = [1.0] * 24
    cuts = {
        "f": [
            vd.Cut(value=10.0, p=[1.0] * 24, slope=[0.0] * 24),
            vd.Cut(value=20.0, p=[0.5] * 24, slope=[-2.0] + [0.0] * 23),
        ]
    }
    m = vd.build_upstream(
        opt,
        fc.planning,
        [vd.HeadProfile("f", p, p)],
        cuts=cuts,
        trust={"f": [0.25] * 24},
    )
    s = m["system"]
    assert all(st["chronological"] for st in m["simulation"]["stage_array"])
    dn = next(g for g in s["generator_array"] if g["name"] == "f_dn")
    up = next(d for d in s["demand_array"] if d["name"] == "f_up")
    assert dn["pmax"] == [[0.25] * 24] and up["lmax"] == [[0.25] * 24]
    names = [dv["name"] for dv in s["decision_variable_array"]]
    assert names == ["alpha_f", "acc_f_1"]  # flat cut: no accumulator
    ucs = {u["name"]: u["expression"] for u in s["user_constraint_array"]}
    assert (
        ucs["cut_f_0"]
        == "decision_variable('alpha_f').value >= 10.000000000, for(block = 24)"
    )
    # rhs = 20 + (-2) * (1 - 0.5)
    assert ucs["cut_f_1"].endswith(">= 19.000000000, for(block = 24)")
    assert "+2.0000000000 * demand('f_up').load" in ucs["cutacc_f_1_b1"]
    assert "-2.0000000000 * generator('f_dn')" in ucs["cutacc_f_1_b1"]
    assert "demand" not in ucs["cutacc_f_1_b2"]
    assert "e" not in ucs["cut_f_1"].split(">=")[1].split(",")[0]
    with pytest.raises(ValueError, match="wrong length"):
        vd.build_upstream(
            opt,
            fc.planning,
            [vd.HeadProfile("f", p, p)],
            cuts={"f": [vd.Cut(1.0, [1.0], [1.0])]},
        )
    free = vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", p, p)], cuts=cuts)
    up = next(d for d in free["system"]["demand_array"] if d["name"] == "f_up")
    assert up["lmax"] == vd.BIG
    assert up["sink_price"] == 0.0 and "fcost" not in up


def test_monolithic_merge() -> None:
    opt = vd.DecompOptions()
    cases = _cases(opt)
    pl = vd.build_monolithic(opt, cases)
    s = pl["system"]
    names = [b["name"] for b in s["bus_array"]]
    assert vd.HEAD_SRC not in " ".join(names) and len(names) == len(set(names))
    links = [ln for ln in s["line_array"] if ln["name"].endswith(vd.HEAD_LINK)]
    assert len(links) == 2 and all(ln["bus_a"] == vd.UP_MV for ln in links)
    assert not any(g["name"].endswith("_source") for g in s["generator_array"])
    uids = [ln["uid"] for ln in s["line_array"]]
    assert uids == list(range(1, len(uids) + 1))
    bats = s["battery_array"]
    assert all(b["bus"].startswith(("s12_1_", "s14_2_")) for b in bats)
    with pytest.raises(ValueError):
        vd.build_monolithic(opt, [])


def test_time_mode_feeder_case() -> None:
    days = (TypicalDay("peak", 65.0, 1.0), TypicalDay("low", 300.0, 0.5, 0.5, 1.0))
    opt = vd.DecompOptions(time_mode="typical", days=days)
    fc = vd.build_feeder_case(_synth(), opt)
    sim = fc.planning["simulation"]
    assert len(sim["stage_array"]) == 2 and fc.nblocks == 48
    assert sim["block_array"][30]["duration"] == 300.0
    multi = vd.build_feeder_case(
        _synth(), vd.DecompOptions(time_mode="multiyear", days=days, years=2)
    )
    assert len(multi.planning["simulation"]["stage_array"]) == 4
    cap = vd.set_capped(multi, [1.0] * 96)
    src = next(g for g in cap["system"]["generator_array"] if g["name"] == vd.SOURCE)
    assert len(src["pmax"]) == 4 and len(src["pmax"][0]) == 24
    with pytest.raises(ValueError, match="time mode"):
        vd.build_feeder_case(_synth(), vd.DecompOptions(time_mode="nope"))


# ── reading and algorithms (fake solver) ────────────────────────────────


def test_block_weights() -> None:
    pl = {
        "options": {"annual_discount_rate": 0.1},
        "simulation": {
            "block_array": [{"duration": 2}, {"duration": 8758}, {"duration": 1}],
            "stage_array": [
                {"first_block": 0, "count_block": 2},
                {"first_block": 2, "count_block": 1, "discount_factor": 0.5},
            ],
            "scenario_array": [{"probability_factor": 1.0}],
        },
    }
    w = vr.block_weights(pl)
    assert w[:2] == [2.0, 8758.0]
    assert w[2] == pytest.approx(0.5 / 1.1)
    pl["simulation"]["scenario_array"].append({})
    with pytest.raises(ValueError, match="one scenario"):
        vr.block_weights(pl)
    assert vr.flat_profile([[1, 2], [3]], 3) == [1.0, 2.0, 3.0]
    assert vr.flat_profile([1, 2], 2) == [1.0, 2.0]
    assert vr.flat_profile(4, 2) == [4.0, 4.0]


def test_two_pass_and_monolithic(tmp_path: Path) -> None:
    opt = vd.DecompOptions()
    cases = _cases(opt)
    fake = FakeGtopt(tmp_path)
    res = vr.run_study(
        cases, opt, fake, methods=["monolithic", "two-pass"], mip=False, price_iters=1
    )
    mono, tp = res[0], res[1]
    assert mono.method == "monolithic" and mono.built
    assert tp.method == "two-pass+1" and len(tp.iterations) == 2
    # total = upstream energy + feeders' fixed 100 USD each
    assert tp.total == pytest.approx(tp.upstream + 200.0)
    assert set(tp.feeders) == {"s12_1", "s14_2"}
    assert any(k.startswith("s12_1_") for k in tp.built) and vd.UP_TR in tp.built
    assert tp.losses_mwh > 0.0
    table = vr.format_table(res)
    assert "two-pass+1" in table and "monolithic" in table
    # the second round prices the feeders at the MV price per block
    case = fake.cases["tp1_lp_s12_1"]
    src = next(g for g in case["system"]["generator_array"] if g["name"] == vd.SOURCE)
    assert isinstance(src["gcost"], list)


def test_feeder_cut_reading(tmp_path: Path) -> None:
    opt = vd.DecompOptions()
    fc = _cases(opt)[0]
    fake = FakeGtopt(tmp_path)
    priced = vr.read_feeder(fc, fake(vd.set_priced(fc, 50.0), "p", False))
    assert priced.cost == pytest.approx(100.0)
    assert priced.slope == pytest.approx([-50.0] * 24)
    assert priced.point == pytest.approx(priced.p)
    assert priced.wslope == pytest.approx([-1.0] * 24)
    cap = [0.5 * v for v in priced.p]
    capped = vr.read_feeder(fc, fake(vd.set_capped(fc, cap), "c", False))
    assert capped.point == pytest.approx(cap)
    assert capped.slope == pytest.approx([-795.0] * 24)
    cut = capped.cut()
    assert cut.value == pytest.approx(capped.cost) and cut.p == pytest.approx(cap)


def test_benders_converges_on_fake(tmp_path: Path) -> None:
    opt = vd.DecompOptions()
    cases = _cases(opt)
    res = vr.run_study(
        cases, opt, FakeGtopt(tmp_path), methods=["two-pass", "benders"], mip=False
    )
    tp, bd = res[0], res[1]
    assert bd.total == pytest.approx(tp.total)
    assert bd.lower_bound == pytest.approx(bd.total)
    assert bd.iterations[-1]["gap"] < 1e-3


def test_benders_trust_region_steps(tmp_path: Path) -> None:
    opt = vd.DecompOptions(integer=True)
    cases = _cases(opt)
    fake = FakeGtopt(tmp_path, moves=2)
    bd = vr.benders(
        cases,
        opt,
        fake,
        mip=True,
        max_iter=6,
        trust=vr.TrustRegion(frac=0.2),
        lagrange=False,
    )
    it = bd.iterations
    assert it[1]["box_active"] and it[1]["ub"] > it[0]["ub"]
    assert it[2]["frac"] < 0.2  # null steps shrink the box
    assert any(c.startswith("bd_final_cap_mip_") for c in fake.calls)
    assert any(c.startswith("bd_init_mip_") for c in fake.calls)
    assert bd.mip and bd.total == pytest.approx(it[0]["ub"])
    tr = vr.TrustRegion(frac=0.5)
    assert tr.box([0.0, 2.0]) == pytest.approx([0.05, 1.0])


def test_run_study_unknown_method(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="unknown method"):
        vr.run_study(
            _cases(), vd.DecompOptions(), FakeGtopt(tmp_path), methods=["x"], mip=False
        )


# ── runner and CLI ──────────────────────────────────────────────────────


def _fake_binary(tmp_path: Path, status: str = "optimal", rc: int = 0) -> str:
    exe = tmp_path / f"fake_gtopt_{status}_{rc}"
    exe.write_text(
        "#!/bin/sh\n"
        'out="$3"\nmkdir -p "$out"\n'
        f'printf "status_name,obj_value\\n{status},1.5\\n" > "$out/solution.csv"\n'
        f"echo log; exit {rc}\n",
        encoding="utf-8",
    )
    exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
    return str(exe)


def test_gtopt_runner(tmp_path: Path) -> None:
    pl = vd.set_priced(_cases()[0], 10.0)
    run = vr.GtoptRunner(
        _fake_binary(tmp_path),
        tmp_path / "w",
        solver="cplex",
        threads=2,
        lp_algorithm="barrier",
        extra=("--x",),
    )
    sol = run(pl, "a", False)
    assert sol.obj == 1.5 and (tmp_path / "w" / "a" / "log.txt").is_file()
    cmd = run.command(Path("c.json"), Path("o"), False)
    assert "--no-mip" in cmd and "barrier" in cmd and cmd[-1] == "--x"
    assert "--mip-gap" in run.command(Path("c.json"), Path("o"), True)
    assert cmd[cmd.index("--solver") + 1] == "cplex"
    auto = vr.GtoptRunner("gtopt", tmp_path / "w", solver="")
    assert "--solver" not in auto.command(Path("c.json"), Path("o"), False)
    with pytest.raises(RuntimeError, match="rc 3"):
        vr.GtoptRunner(_fake_binary(tmp_path, rc=3), tmp_path / "w")(pl, "b", True)
    with pytest.raises(RuntimeError, match="status infeasible"):
        vr.GtoptRunner(_fake_binary(tmp_path, "infeasible"), tmp_path / "w")(
            pl, "c", True
        )
    sol = vr.read_solution(pl, tmp_path / "w" / "a" / "out", 0.0)
    assert sol.first("Bus", "balance_dual", 1) == 0.0


def test_parse_feeder(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    spec = vr.parse_feeder("synth20@3:rural")
    assert spec.tag == "synth20s3" and spec.shape == "rural"
    spec = vr.parse_feeder(str(DATA / "tiny_feeder.dss"))
    assert spec.tag == "tiny_feeder" and spec.shape == "flat"
    with pytest.raises(FileNotFoundError):
        vr.parse_feeder(str(tmp_path / "missing.dss"))
    monkeypatch.setenv("GTOPT_OPENDSS_FEEDERS", str(tmp_path))
    monkeypatch.setenv("GTOPT_OFFLINE", "1")
    with pytest.raises(FileNotFoundError, match="not available"):
        vr.parse_feeder("ieee34")


def test_main_write_only_and_errors(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture[str]
) -> None:
    days = tmp_path / "days.csv"
    days.write_text("name,weight,load\npeak,100,1\nlow,265,0.6\n", encoding="utf-8")
    shapes = tmp_path / "shapes.csv"
    shapes.write_text(
        "class," + ",".join(f"h{i}" for i in range(24)) + "\n"
        "flat2," + ",".join(["2"] * 24) + "\n",
        encoding="utf-8",
    )
    rc = vr.main(
        [
            "synth10:flat2",
            "-w",
            str(tmp_path / "w"),
            "--write-only",
            "--time-mode",
            "typical",
            "--typical-days",
            str(days),
            "--class-shapes",
            str(shapes),
        ]
    )
    assert rc == 0
    mono = json.loads((tmp_path / "w" / "monolithic.json").read_text())
    assert len(mono["simulation"]["stage_array"]) == 2
    assert (tmp_path / "w" / "feeder_synth10.json").is_file()
    assert vr.main(["nope.dss", "-w", str(tmp_path / "w")]) == 2
    monkeypatch.delenv("GTOPT_BIN", raising=False)
    monkeypatch.setenv("PATH", str(tmp_path))
    # The CI installs scripts editable next to the checkout, where binary
    # discovery also finds the build tree (gtopt_shared._standard_build_paths):
    # force every discovery source off so "not found" is exercised.
    monkeypatch.setattr("gtopt_shared.testing.roundtrip.gtopt_binary", lambda: None)
    assert vr.main(["synth10", "-w", str(tmp_path / "w")]) == 2
    assert "not found" in capsys.readouterr().err


def test_main_runs_with_binary(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    calls: list[str] = []

    class Runner:  # pylint: disable=too-few-public-methods
        """Stand-in for GtoptRunner backed by the fake solver."""

        def __init__(self, **_kw: object) -> None:
            self.fake = FakeGtopt(tmp_path / "fake")

        def __call__(self, pl: dict, tag: str, mip: bool) -> vr.Solved:  # type: ignore[type-arg]
            calls.append(tag)
            return self.fake(pl, tag, mip)

    monkeypatch.setattr(vr, "GtoptRunner", Runner)
    out = tmp_path / "res.json"
    rc = vr.main(
        [
            "synth10",
            "synth12@2:commercial",
            "-w",
            str(tmp_path / "w"),
            "--gtopt",
            "x",
            "--methods",
            "two-pass,benders",
            "--json",
            str(out),
        ]
    )
    assert rc == 0 and calls
    res = json.loads(out.read_text())
    assert [r["method"] for r in res] == ["two-pass", "benders"]


def test_lagrangian_bound(tmp_path: Path) -> None:
    opt = vd.DecompOptions()
    cases = _cases(opt)
    fake = FakeGtopt(tmp_path)
    fres = vr.solve_feeders(
        cases, fake, mip=False, label="p", prices={c.tag: opt.price() for c in cases}
    )
    heads = [vd.HeadProfile(t, r.p, r.q) for t, r in fres.items()]
    lam = {t: [opt.price()] * 24 for t in fres}
    lb, pres, _ = vr.lagrangian_bound(cases, opt, fake, heads, lam, label="l")
    tp, _ = vr.two_pass(cases, opt, fake, mip=False)
    assert lb == pytest.approx(tp.total) and set(pres) == set(fres)
    pl = vd.build_lagrangian(
        opt, cases[0].planning, heads, lam, {h.tag: [1.0] * 24 for h in heads}
    )
    assert "decision_variable_array" not in pl["system"]
    up = next(d for d in pl["system"]["demand_array"] if d["name"].endswith("_up"))
    assert up["fcost"] == [[opt.price()] * 24] and up["lmax"] == [[1.0] * 24]
    assert "sink_price" not in up
    fake.fill_room = True
    lb, _, _ = vr.lagrangian_bound(cases, opt, fake, heads, lam, label="l2")
    assert lb is None


# ── signed head and compact cuts (options, off by default) ──────────────


def test_signed_head_feeder_copies() -> None:
    opt = vd.DecompOptions(signed_head=True)
    fc = _cases(opt)[0]
    assert fc.export_uid is not None
    ex0 = next(
        d for d in fc.planning["system"]["demand_array"] if d["name"] == vd.HEAD_EXPORT
    )
    assert ex0["bus"] == vd.HEAD_SRC and ex0["sink_price"] == opt.price()
    pl = vd.set_priced(fc, [float(i) for i in range(24)])
    ex = next(d for d in pl["system"]["demand_array"] if d["name"] == vd.HEAD_EXPORT)
    assert ex["sink_price"] == [[float(i) for i in range(24)]]
    cap = [2.0] * 12 + [-1.5] * 12
    cp = vd.set_capped(fc, cap)
    src = next(g for g in cp["system"]["generator_array"] if g["name"] == vd.SOURCE)
    ex = next(d for d in cp["system"]["demand_array"] if d["name"] == vd.HEAD_EXPORT)
    assert src["pmax"] == [[2.0] * 12 + [0.0] * 12]
    assert ex["lmin"] == [[0.0] * 12 + [1.5] * 12] and ex["sink_price"] == 0.0
    # unsigned (default): no export sink, a negative cap is refused
    plain = _cases()[0]
    assert plain.export_uid is None
    with pytest.raises(ValueError, match="signed_head"):
        vd.set_capped(plain, cap)


def test_signed_head_upstream_and_master() -> None:
    opt = vd.DecompOptions(signed_head=True)
    fc = _cases(opt)[0]
    p = [1.0] * 12 + [-2.0] * 12
    q = [0.0] * 24
    up = vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", p, q)])
    ex = next(g for g in up["system"]["generator_array"] if g["name"] == "f_export")
    assert ex["pmin"] == ex["pmax"] == [[0.0] * 12 + [2.0] * 12]
    dem = up["system"]["demand_array"]
    assert sum(d["lmax"][0][13] for d in dem) == 0.0
    cuts = {"f": [vd.Cut(value=5.0, p=p, slope=[-1.0] * 24)]}
    m = vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", p, q)], cuts=cuts)
    dn = next(g for g in m["system"]["generator_array"] if g["name"] == "f_dn")
    assert dn["pmax"][0][0] == pytest.approx(1.0 + vd.BIG)
    assert dn["pmax"][0][20] == pytest.approx(vd.BIG)
    lag = vd.build_lagrangian(
        opt,
        fc.planning,
        [vd.HeadProfile("f", p, q)],
        {"f": [10.0] * 24},
        {"f": [3.0] * 24},
    )
    g = next(g for g in lag["system"]["generator_array"] if g["name"] == "f_dn")
    assert g["pmax"][0][0] == pytest.approx(1.0 + vd.BIG)


def test_compact_cut_form() -> None:
    opt = vd.DecompOptions(cut_form="compact")
    fc = _cases(opt)[0]
    p = [1.0] * 24
    cuts = {"f": [vd.Cut(value=20.0, p=[0.5] * 24, slope=[-2.0] + [0.0] * 23)]}
    m = vd.build_upstream(opt, fc.planning, [vd.HeadProfile("f", p, p)], cuts=cuts)
    s = m["system"]
    assert [dv["name"] for dv in s["decision_variable_array"]] == ["alpha_f"]
    (row,) = s["user_constraint_array"]
    assert row["scope"] == "stage" and row["uid"] == 1
    assert row["expression"].endswith(">= 19.000000000")
    assert "sum{b in stage} [2.0000000000, -0.0000000000" in row["expression"]
    acc = vd.build_upstream(
        vd.DecompOptions(),
        fc.planning,
        [vd.HeadProfile("f", p, p)],
        cuts=cuts,
    )
    # the running sum: one row per block plus the closing row
    assert len(acc["system"]["user_constraint_array"]) == 25
    two = copy.deepcopy(fc.planning)
    two["simulation"]["stage_array"] = [
        {"uid": 1, "first_block": 0, "count_block": 12},
        {"uid": 2, "first_block": 12, "count_block": 12},
    ]
    with pytest.raises(ValueError, match="single-stage"):
        vd.build_upstream(opt, two, [vd.HeadProfile("f", p, p)], cuts=cuts)


def test_signed_feeder_reading(tmp_path: Path) -> None:
    opt = vd.DecompOptions(signed_head=True)
    fc = _cases(opt)[0]
    fake = FakeGtopt(tmp_path)
    priced = vr.read_feeder(fc, fake(vd.set_priced(fc, 50.0), "p", False))
    assert len(priced.p) == 24
