# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/n1_cases.py: case JSON, goldens, reproducibility."""

from __future__ import annotations

import csv
import io
import json
import sys
from pathlib import Path
from types import SimpleNamespace

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position
import n1_cases as nc
import n1_reference as ref
from n1_reference import Contingency, FlowLimit

FAST = [
    "n1_textbook",
    "n1_ieee14",
    "ntsycs_ste_15min",
    "ntsycs_erst_list",
    "ntsycs_double_circuit",
    "ntsycs_radial_island",
    "ntsycs_sd_replacement",
    "ntsycs_hard_soft",
    "tep_n1_second_circuit",
    "tep_n1_garver",
]


@pytest.mark.parametrize("backend", ["auto", "scipy"])
@pytest.mark.parametrize("name", FAST)
def test_committed_goldens_reproduce(
    name: str, backend: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Regenerating a case matches the committed goldens (unique values,
    with tolerances) with highspy and with the scipy HiGHS fallback."""
    if backend == "scipy":
        monkeypatch.setenv("N1_REFERENCE_BACKEND", "scipy")
    assert nc.main(["--check", "--case", name]) == 0


N1_ONLY = ("contingency", "ste_rating", "lte_rating", '"monitored"')


@pytest.mark.parametrize("name", [*FAST, "n1_rts24"])
def test_n1_off_jsons_parse_without_n1(name: str) -> None:
    """N-1-off variants carry no N-1 field: they must parse on a gtopt
    without N-1 (case_lp_only_* runs every JSON under cases/)."""
    spec = json.loads((nc.CASES / name / "expected.json").read_text())
    builder = nc.CASE_BUILDERS[name]
    case = builder() if name != "n1_rts24" else None
    variants = {v.key: v for v in case.variants} if case else {}
    for key in spec:
        path = nc.CASES / name / f"{key}.json"
        if not path.exists():
            continue
        text = path.read_text()
        off = key in variants and variants[key].mode == "off"
        off = off or (not variants and "contingency_mode" not in text)
        if off:
            assert not any(tok in text for tok in N1_ONLY), key


def test_same_golden_tolerances(tmp_path: Path) -> None:
    a, b = tmp_path / "a.csv", tmp_path / "b.csv"
    head = "element,name,field,value,unique\n"
    a.write_text(head + "Generator,g,generation,1.0000001,1\nLine,l,flow,5,0\n")
    b.write_text(head + "Generator,g,generation,1,1\nLine,l,flow,-7,0\n")
    assert nc.same_golden(a, b)  # tolerance + non-unique row ignored
    b.write_text(head + "Generator,g,generation,1.1,1\nLine,l,flow,-7,0\n")
    assert not nc.same_golden(a, b)
    b.write_text(head + "Generator,h,generation,1,1\nLine,l,flow,-7,0\n")
    assert not nc.same_golden(a, b)
    b.write_text(head + "Generator,g,generation,1,1\n")
    assert not nc.same_golden(a, b)
    b.write_text(
        "element,name,field,val,unique\nGenerator,g,generation,1,1\nx,y,z,0,0\n"
    )
    assert not nc.same_golden(a, b)
    ja, jb = tmp_path / "a.json", tmp_path / "b.json"
    ja.write_text(json.dumps({"x": [1.0, {"y": True}], "s": "t"}))
    jb.write_text(json.dumps({"x": [1.0000000001, {"y": True}], "s": "t"}))
    assert nc.same_golden(ja, jb)
    jb.write_text(json.dumps({"x": [1.0, {"y": 1}], "s": "t"}))
    assert not nc.same_golden(ja, jb)
    jb.write_text(json.dumps({"x": [1.0], "s": "t"}))
    assert not nc.same_golden(ja, jb)
    ta, tb = tmp_path / "a.md", tmp_path / "b.md"
    ta.write_text("x")
    tb.write_text("y")
    assert not nc.same_golden(ta, tb)
    versions = nc.solver_versions()
    assert {"python", "numpy", "scipy", "backend"} <= versions.keys()


def test_solver_versions_cplex(monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setenv("N1_REFERENCE_BACKEND", "cplex")
    monkeypatch.setenv("N1_CPLEX_THREADS", "8")
    versions = nc.solver_versions()
    assert versions["backend"] == "cplex"
    assert versions["cplex_threads"] == "8" and versions["cplex_gap"] == "0"


def test_plan_uniqueness_detects_alternative_plan() -> None:
    """Two different, equally cheap candidates: the plan is not unique."""
    net = nc.second_circuit()
    # not identical to c2_n_s (other reactance), so no symmetry row ties them
    twin = ref.Line(
        "c3_n_s", "n", "s", 0.05, 1000.0, 1050.0, 1100.0, candidate=True, cost=50e6
    )
    net = net.replace_lines([*net.lines, twin])
    ctgs = nc.case_tep_second_circuit().variants[-1].contingencies
    res = ref.solve_copies(net, ctgs, "ste", plan_unique=True)
    assert res.status == "optimal"
    assert res.unique["plan"] is False
    s = nc.Solved(nc.Variant("alt", net), res, {})
    entry = nc.expected_entry(s)
    assert entry["plan_unique"] is False and "built_per_corridor" not in entry


def test_garver_n1_matches_literature() -> None:
    """Silva et al. 2005 (via Trpovski & Hamacher): 298 / 180 (10^3 US$)."""
    spec = json.loads((nc.CASES / "tep_n1_garver" / "expected.json").read_text())
    for key, entry in spec.items():
        if entry.get("published_objective") is not None:
            assert entry["objective"] == pytest.approx(entry["published_objective"]), (
                key
            )
    assert spec["garver_fixed_n1"]["built_per_corridor"] == {
        "b2-b6": 4,
        "b3-b5": 2,
        "b3-b6": 1,
        "b4-b6": 3,
    }
    assert spec["garver_redisp_n1"]["built_per_corridor"] == {
        "b2-b3": 1,
        "b2-b6": 1,
        "b3-b5": 2,
        "b4-b6": 3,
    }
    second = json.loads(
        (nc.CASES / "tep_n1_second_circuit" / "expected.json").read_text()
    )
    pins = [c for c in second["sc_n1"]["checks"] if c["file"] == "Line/expmod_sol"]
    assert pins == [{"file": "Line/expmod_sol", "uid": 2, "stage": 1, "value": 1}]


def test_planning_json_schema() -> None:
    net = nc.tri3()
    net = net.replace_lines(
        [*net.lines[:2], nc.Line("l2_3", "b2", "b3", 0.1, 400.0, monitored=False)]
    )
    lim = FlowLimit("sd", (("l1_2", 1.0), ("l1_3", 2.0)), hi=300.0)
    var = nc.Variant(
        "t",
        net,
        (nc.ctg("l1_2"),),
        rating="lte",
        penalty=50.0,
        auto="lines",
        islanding="error",
        limits=(lim,),
    )
    data = nc.planning_json(var)
    mo = data["options"]["model_options"]
    assert mo["contingency_mode"] == "preventive"
    assert mo["contingency_rating"] == "lte"
    assert mo["contingency_penalty"] == 50.0
    assert mo["contingency_auto"] == "lines"
    assert mo["contingency_islanding"] == "error"
    system = data["system"]
    assert system["contingency_array"] == [
        {"uid": 1, "name": "ctg_l1_2", "lines": ["l1_2"]}
    ]
    line = system["line_array"][0]
    assert (line["ste_rating_ab"], line["lte_rating_ba"]) == (300.0, 250.0)
    assert system["line_array"][2]["monitored"] is False
    assert "ste_rating_ab" not in system["line_array"][2]
    assert system["bus_array"][0]["reference_theta"] == 0
    assert system["user_constraint_array"][0]["expression"] == (
        "line('l1_2').flow + 2.0 * line('l1_3').flow <= 300.0"
    )
    off = nc.planning_json(nc.Variant("o", net, (nc.ctg("l1_2"),), mode="off"))
    assert "contingency_mode" not in off["options"]["model_options"]
    assert "contingency_array" not in off["system"]


def test_expressions_and_candidates() -> None:
    lo = FlowLimit("a", (("x", 1.0),), lo=-10.0)
    both = FlowLimit("b", (("x", 1.0),), lo=-10.0, hi=10.0)
    assert nc._expression(lo) == "line('x').flow >= -10.0"  # pylint: disable=protected-access
    assert nc._expression(both) == "-10.0 <= line('x').flow <= 10.0"  # pylint: disable=protected-access
    data = nc.planning_json(nc.Variant("sc", nc.second_circuit(), mode="off"))
    cand = data["system"]["line_array"][1]
    assert cand["expcap"] == 1000.0 and cand["integer_expmod"] is True
    assert cand["annual_capcost"] == pytest.approx(50.0e6 / 1000.0)
    assert data["options"]["model_options"]["candidate_line_kvl_disjunctive"]


def test_json_round_trip(tmp_path: Path) -> None:
    """The written JSON read back gives the same reference objective."""
    var = nc.Variant("rt", nc.pjm5(), mode="off")
    path = tmp_path / "rt.json"
    path.write_text(json.dumps(nc.planning_json(var)), encoding="utf-8")
    back = nc._from_gtopt(path)  # pylint: disable=protected-access
    assert ref.solve_ptdf(back).objective == pytest.approx(17479.896925381)
    assert nc._from_gtopt(path, voll=5.0).voll == 5.0  # pylint: disable=protected-access


def test_hand_calculations() -> None:
    net = nc.corridor()
    limits = nc.corridor_transfer_limit(net)
    assert min(limits.values()) == pytest.approx(960.0)
    assert min(limits, key=limits.__getitem__) == "c1_n_s|c2_n_s"
    sd = nc.sd_limit(net)
    # corridor share of the 960 MW transfer (weak path x = 0.6 vs 0.02)
    assert sd.hi == pytest.approx(960.0 * 0.6 / 0.62, rel=1e-6)


def test_expected_entry_status_mismatch() -> None:
    var = nc.Variant("x", nc.two_bus_mustrun(), (nc.ctg("c1_n_s"),))
    with pytest.raises(RuntimeError, match="reference is infeasible"):
        nc.expected_entry(nc.solve_variant(var))
    ok = nc.Variant("y", nc.tri3(), expect="infeasible", mode="off")
    with pytest.raises(RuntimeError, match="expected infeasible"):
        nc.expected_entry(nc.solve_variant(ok))
    err = nc.solve_variant(nc.Variant("z", nc.tri3(), expect="error"))
    assert nc.expected_entry(err) == {"description": "", "expect": "error"}


def test_pandapower_cross_check(tmp_path: Path) -> None:
    pytest.importorskip("pandapower")
    s = nc.solve_variant(
        nc.Variant("t", nc.tri3(), nc.n1_all(nc.tri3())), pandapower=True
    )
    assert s.cross["pandapower_err"] < 1e-6
    nc.write_case(nc.case_hard_soft(), tmp_path, pandapower=True)
    with (tmp_path / "ntsycs_hard_soft" / "reference" / "pandapower_check.csv").open(
        newline="", encoding="utf-8"
    ) as fh:
        rows = list(csv.DictReader(fh))
    assert [r["variant"] for r in rows] == ["hs_soft_100", "hs_soft_10"]
    assert all(r["within_1e-6"] == "1" for r in rows)


def test_fmt_and_summary(tmp_path: Path) -> None:
    assert nc._fmt(-0.0) == "0"  # pylint: disable=protected-access
    assert nc._fmt(1.5) == "1.5"  # pylint: disable=protected-access
    case = nc.case_hard_soft()
    solved = nc.write_case(case, tmp_path)
    lines = nc.summary_lines(solved)
    assert lines[2].startswith("| `hs_hard` | infeasible")
    with (
        tmp_path / case.directory / "reference" / "hs_soft_100_post_contingency.csv"
    ).open(newline="", encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert {r["violation"] for r in rows} == {"50"}
    assert not (
        tmp_path / case.directory / "reference" / "hs_hard_dispatch.csv"
    ).exists()


def test_check_detects_differences(
    tmp_path: Path, capsys: pytest.CaptureFixture
) -> None:
    assert (
        nc.main(["--case", "ntsycs_hard_soft", "--root", str(tmp_path), "--summary"])
        == 0
    )
    assert "hs_soft_10" in capsys.readouterr().out
    target = tmp_path / "ntsycs_hard_soft" / "expected.json"
    target.write_text("{}", encoding="utf-8")
    (tmp_path / "ntsycs_hard_soft" / "hs_hard.json").unlink()
    assert (
        nc.main(["--check", "--case", "ntsycs_hard_soft", "--root", str(tmp_path)]) == 1
    )
    err = capsys.readouterr().err
    assert "differs: expected.json" in err and "missing: hs_hard.json" in err


def fake_rts(cache: Path) -> None:
    """Minimal RTS-GMLC-like source files (3 buses of area 1)."""
    cache.mkdir(parents=True)
    files = {
        "bus.csv": [
            ["Bus ID", "Area", "MW Load"],
            ["101", "1", "0"],
            ["102", "1", "100"],
            ["103", "1", "50"],
            ["201", "2", "10"],
        ],
        "branch.csv": [
            [
                "UID",
                "From Bus",
                "To Bus",
                "X",
                "Cont Rating",
                "LTE Rating",
                "STE Rating",
            ],
            ["A1", "101", "102", "0.1", "100", "110", "120"],
            ["A2", "102", "103", "0.1", "100", "110", "120"],
            ["A3", "101", "103", "0.1", "100", "110", "120"],
            ["AB1", "103", "201", "0.1", "100", "110", "120"],
        ],
        "gen.csv": [
            [
                "GEN UID",
                "Bus ID",
                "Unit Type",
                "PMax MW",
                "Fuel Price $/MMBTU",
                "HR_avg_0",
                "VOM",
            ],
            ["101_STEAM_1", "101", "STEAM", "300", "2", "10000", "1"],
            ["103_HYDRO_1", "103", "HYDRO", "20", "", "NA", "NA"],
            ["102_PV_1", "102", "PV", "50", "0", "0", "0"],
            ["201_CT_1", "201", "CT", "50", "1", "1", "1"],
        ],
    }
    for name, rows in files.items():
        buf = io.StringIO()
        csv.writer(buf, lineterminator="\n").writerows(rows)
        (cache / name).write_text(buf.getvalue(), encoding="utf-8")


def test_rts24_parser(tmp_path: Path) -> None:
    fake_rts(tmp_path / "c")
    net = nc.rts24(tmp_path / "c", load_factor=0.5, rating_factor=0.5)
    assert net.buses == ("101", "102", "103")
    assert [ln.name for ln in net.lines] == ["A1", "A2", "A3"]
    assert (net.lines[0].rate, net.lines[0].lte, net.lines[0].ste) == (50.0, 55.0, 60.0)
    assert [(g.name, g.cost) for g in net.gens] == [
        ("101_STEAM_1", 21.0),
        ("103_HYDRO_1", 0.0),
    ]
    assert [(d.name, d.p) for d in net.loads] == [("d102", 50.0), ("d103", 25.0)]


def test_rts24_download(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    src = tmp_path / "src"
    fake_rts(src)

    class Resp(io.BytesIO):
        def __enter__(self):
            return self

        def __exit__(self, *exc):
            return False

    def urlopen(url: str, timeout: float):  # pylint: disable=unused-argument
        return Resp((src / url.rsplit("/", 1)[1]).read_bytes())

    monkeypatch.setattr(nc.urllib.request, "urlopen", urlopen)
    rows = nc._rts_rows("bus.csv", tmp_path / "dl")  # pylint: disable=protected-access
    assert rows[1]["Bus ID"] == "102"
    assert (tmp_path / "dl" / "bus.csv").exists()


def test_rts24_case_variants(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    fake_rts(tmp_path / "c")
    real = nc.rts24
    monkeypatch.setattr(nc, "rts24", lambda: real(tmp_path / "c"))
    case = nc.case_rts24()
    assert case.fetched
    assert [v.key for v in case.variants] == [
        "rts24_base",
        "rts24_n1_ste",
        "rts24_n1_lte",
        "rts24_n1_normal",
    ]
    assert len(case.variants[1].contingencies) == 3


def test_tep_binato_with_stub(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    buses = [(1, 100.0, None, 0.0), (2, 0.0, None, 50.0)]
    corr = [(1, 2, 1, 0.1, 100.0, 5.0, 2)]
    stub = SimpleNamespace(
        thesis_text=lambda cache: "text",
        parse_system=lambda text, b, c: (list(buses), list(corr)),
        LOAD_ERRATA={"south46": {2: 60.0}},
    )
    monkeypatch.setattr(nc, "_tep_module", lambda: stub)
    case = nc.case_tep_binato(tmp_path)
    keys = [v.key for v in case.variants]
    assert keys == [
        "ieee24_base",
        "ieee24_n1_corrective",
        "south46_base",
        "south46_n1_corrective",
    ]
    assert case.variants[2].net.loads[0].p == 60.0
    assert case.variants[1].contingencies == (Contingency("ctg_1_2", ("e1_2_1",)),)
    solved = nc.solve_variant(case.variants[1])
    assert solved.result.status == "optimal"
    assert solved.result.built == {"c1_2_1": 1, "c1_2_2": 0}
    # benchmark variants: record only, never solved without --benchmark
    assert case.variants[1].benchmark is not None
    seen: list[str] = []
    real = nc.solve_variant

    def spy(v: nc.Variant, pandapower: bool = False) -> nc.Solved:
        seen.append(v.key)
        return real(v, pandapower)

    monkeypatch.setattr(nc, "solve_variant", spy)
    nc.write_case(case, tmp_path / "out")
    assert seen == ["ieee24_base", "south46_base"]
    spec = json.loads(
        (tmp_path / "out" / "tep_n1_binato" / "expected.json").read_text()
    )
    bench = spec["ieee24_n1_corrective"]
    assert bench["expect"] == "benchmark"
    assert bench["published_objective"] == 441.0
    assert bench["partial"]["status"].startswith("stopped")
    assert not (
        tmp_path / "out" / "tep_n1_binato" / "ieee24_n1_corrective.json"
    ).exists()
    seen.clear()
    nc.write_case(case, tmp_path / "bench", benchmark=True)
    assert len(seen) == 4
    spec = json.loads(
        (tmp_path / "bench" / "tep_n1_binato" / "expected.json").read_text()
    )
    assert spec["south46_n1_corrective"]["solved"]["expect"] == "optimal"


def test_tep_network_conventions() -> None:
    net, ctgs = nc.tep_network(
        "t", [(1, 10.0, 5.0, 0.0), (2, 0.0, None, 5.0)], [(1, 2, 0, 0.2, 50.0, 7.0, 2)]
    )
    assert [ln.name for ln in net.lines] == ["c1_2_1", "c1_2_2"]
    assert ctgs == (Contingency("ctg_1_2", ("c1_2_1",)),)
    assert net.gens[0].pmin == net.gens[0].pmax == 5.0
    assert (net.duration, net.voll) == (8760.0, 1.0)


def test_double_outage_shedding_and_failed_cross_check(
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    net = nc.pjm5()
    ctgs = (*nc.n1_all(net), nc.ctg("l1_4", "l1_5"))
    s = nc.solve_variant(nc.Variant("pjm_n2", net, ctgs))
    assert any(p.contingency == "ctg_l1_4+l1_5" for p in s.result.post)
    assert "lodf_err" in nc.expected_entry(s)["cross_checks"]
    shed = nc.solve_variant(
        nc.Variant("tri_n", nc.tri3(), nc.n1_all(nc.tri3()), rating="normal")
    )
    entry = nc.expected_entry(shed)
    fails = [c for c in entry["checks"] if c["file"] == "Demand/fail_sol"]
    assert fails and fails[0]["value"] == pytest.approx(50.0)
    monkeypatch.setattr(nc, "_lodf_err", lambda *a: 1.0)
    bad = nc.solve_variant(nc.Variant("tri_bad", nc.tri3(), nc.n1_all(nc.tri3())))
    with pytest.raises(RuntimeError, match="cross-check failed"):
        nc.expected_entry(bad)


def test_variant_filter(tmp_path: Path) -> None:
    args = ["--case", "ntsycs_hard_soft", "--variant", "hs_soft_10"]
    assert nc.main([*args, "--root", str(tmp_path)]) == 0
    spec = json.loads((tmp_path / "ntsycs_hard_soft" / "expected.json").read_text())
    assert list(spec) == ["hs_soft_10"]


def test_backend_and_threads_options(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.delenv("N1_REFERENCE_BACKEND", raising=False)
    monkeypatch.delenv("N1_CPLEX_THREADS", raising=False)
    args = ["--case", "ntsycs_hard_soft", "--backend", "scipy", "--threads", "2"]
    assert nc.main([*args, "--root", str(tmp_path)]) == 0
    assert nc.os.environ["N1_REFERENCE_BACKEND"] == "scipy"
    assert nc.os.environ["N1_CPLEX_THREADS"] == "2"
    monkeypatch.delenv("N1_BIG_M", raising=False)
    big = ["--case", "tep_n1_second_circuit", "--big-m", "shortest_path"]
    assert nc.main([*big, "--root", str(tmp_path)]) == 0
    assert nc.os.environ["N1_BIG_M"] == "shortest_path"
    monkeypatch.delenv("N1_BIG_M")
    monkeypatch.delenv("N1_REFERENCE_BACKEND")
