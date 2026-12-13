# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/psps_ops_benchmark.py (tiny synthetic case, no solver)."""

from __future__ import annotations

import contextlib
import io
import json
import subprocess
import sys
from pathlib import Path

import pyarrow.csv as pacsv
import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import psps_ops_benchmark as pb  # pylint: disable=wrong-import-position
from gtopt_shared.testing.output_partitions import (  # pylint: disable=wrong-import-position
    LAYOUTS,
    long_table,
    write_stream,
)

# 3 buses (b3 out of service), 2 gens (g2 off), 3 branches (br3 off).
_M = """\
function mpc = tiny
mpc.version = '2';
mpc.baseMVA = 100.0;
mpc.risk_weight = .25

%% bus data
mpc.bus = [
\t1\t3\t0.0\t0.0\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
\t2\t1\t200.0\t10.0\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
\t3\t4\t50.0\t0.0\t0\t0\t1\t1\t0\t230\t1\t1.1\t0.9;
];
%column_names%  power_risk base_risk
mpc.bus_risk = [
  1.0 0.5;  % b1
  2.0 0.0;
  4.0 0.0;
];

mpc.gen = [
\t1\t0\t0\t0\t0\t1\t100\t1\t300\t50;
\t2\t0\t0\t0\t0\t1\t100\t0\t100\t0;
];

mpc.branch = [
\t1\t2\t0.01\t0.1\t0\t250\t250\t250\t0\t0\t1\t-30\t30;
\t1\t2\t0.0\t0.2\t0\t0\t0\t0\t0\t0\t1\t-30\t30;
\t2\t3\t0.0\t0.2\t0\t100\t100\t100\t0\t0\t1\t-30\t30;
];
%column_names%  power_risk base_risk
mpc.branch_risk = [
\t3.0 1.0;
\t0.0 0.0;
\t9.0 0.0;
];
"""


def _net() -> pb.Network:
    return pb.parse_matpower(_M)


def test_parse_matpower() -> None:
    net = _net()
    assert net.base_mva == 100.0
    assert net.risk_weight == 0.25
    assert len(net.buses) == 3 and len(net.gens) == 2 and len(net.branches) == 3
    assert net.buses[0]["power_risk"] == 1.0 and net.buses[0]["base_risk"] == 0.5
    # no gen_risk table: build_ops defaults
    assert net.gens[0]["power_risk"] == pb.DEFAULT_RISK
    assert net.gens[0]["pmin"] == 50.0
    assert net.branches[0]["rate_a"] == 250.0


def test_parse_matpower_errors() -> None:
    with pytest.raises(ValueError, match="missing"):
        pb.parse_matpower("mpc.bus = [\n1 1 0 0;\n];\n")
    bad = _M.replace("  4.0 0.0;\n", "")
    with pytest.raises(ValueError, match="risk table"):
        pb.parse_matpower(bad)


def test_active_elements_and_loads() -> None:
    net = _net()
    buses, gens, branches = pb.active_elements(net)
    assert buses == [1, 2]
    assert gens == [1]
    assert branches == [1, 2]  # branch 3 touches the type-4 bus
    loads = pb.loads(net)
    assert [d["bus"] for d in loads] == [2]
    assert loads[0]["power_risk"] == pb.DEFAULT_RISK


def test_dc_reactance() -> None:
    assert pb.dc_reactance(0.0, 0.2) == pytest.approx(0.2)
    assert pb.dc_reactance(0.01, 0.1) == pytest.approx(0.101)
    with pytest.raises(ValueError, match="zero-reactance"):
        pb.dc_reactance(0.1, 0.0)


def test_to_gtopt() -> None:
    case = pb.to_gtopt(_net(), 0.25, name="t", kirchhoff_mode="cycle_basis")
    system = case["system"]
    opts = case["options"]["model_options"]
    assert opts["kirchhoff_mode"] == "cycle_basis"
    assert opts["continuous_phases"] == "none"
    assert [b["name"] for b in system["bus_array"]] == ["b1", "b2"]
    lc = system["line_commitment_array"]
    assert [x["status_cost"] for x in lc] == [3000.0, 0.0]
    lines = system["line_array"]
    assert lines[0]["reactance"] == pytest.approx(0.101 / 100.0)
    assert lines[1]["tmax_ab"] == 1.0e4  # rate_a 0 = unlimited
    uc = system["commitment_array"][0]
    assert (uc["pmin"], uc["noload_cost"]) == (50.0, 100.0)
    zb = system["decision_variable_array"]
    assert [z["cost"] for z in zb] == [1000.0, 2000.0]
    assert all(z["integer"] for z in zb)
    # served MWh worth K·((1-α)/α/100 − R_d/D) = 1000·(0.03 − 0.1/200)
    d = system["demand_array"][0]
    assert d["fcost"] == pytest.approx(29.5)
    assert d["lmax"] == 200.0
    exprs = [c["expression"] for c in system["user_constraint_array"]]
    assert "commitment('uc1').status <= decision_variable('zb1').value" in exprs
    assert "demand('d2').load <= 200 * decision_variable('zb2').value" in exprs
    assert len(exprs) == 1 + 2 * 2 + 1


def test_to_gtopt_unprofitable_load_and_bad_alpha() -> None:
    # α close to 1: a served MWh is worth less than the load's own risk
    d = pb.to_gtopt(_net(), 0.999)["system"]["demand_array"][0]
    assert (d["lmax"], d["fcost"]) == (0.0, 0.0)
    with pytest.raises(ValueError, match="alpha"):
        pb.to_gtopt(_net(), 1.0)


def _write_outputs(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    out: Path,
    status: str,
    u_line: dict,
    u_gen: dict,
    load: dict,
    z_bus: dict | None = None,
    layout: str = "flat",
):
    """Single-block outputs as one ``<stem>.csv`` (``layout="flat"``) or in
    an ``output_partition`` layout (scene 0, phase 0 cell)."""
    for cls, stem, values in (
        ("LineCommitment", "status_sol", u_line),
        ("Commitment", "status_sol", u_gen),
        ("Demand", "load_sol", load),
        ("DecisionVariable", "value_sol", z_bus or {1: 1.0, 2: 1.0}),
    ):
        table = long_table([(1, 1, 1, uid, v) for uid, v in values.items()])
        if layout == "flat":
            (out / cls).mkdir(parents=True, exist_ok=True)
            pacsv.write_csv(table, out / cls / f"{stem}.csv")
        else:
            write_stream(
                out, f"{cls}/{stem}", {(0, 0): table}, layout=layout, fmt="csv"
            )
    (out / "solution.csv").write_text(
        f"scene,status_name,obj_value\n0,{status},1.0\n", encoding="utf-8"
    )


@pytest.mark.parametrize("layout", ("flat", *LAYOUTS))
def test_evaluate_and_check(tmp_path: Path, layout: str) -> None:
    _write_outputs(
        tmp_path, "optimal", {1: 1.0, 2: 0.0}, {1: 1.0}, {2: 100.0}, layout=layout
    )
    res = pb.evaluate(_net(), tmp_path)
    # buses 1.5 + 2 (all counted) + gen 0.1·1 + 0.1 + line 3 + 1 + 0
    # + load 0.1·0.5 + 0.1
    assert res.total_risk == pytest.approx(3.5 + 0.2 + 4.0 + 0.15)
    assert res.load_pu == pytest.approx(1.0)
    assert res.branch_status == {1: 1, 2: 0}
    assert (res.lines_open, res.line_risk) == (1, 3.0)
    ok = pb.Reference(res.total_risk, 0.5, {1: 1, 2: 0})
    assert not pb.check(res, ok, 1e-6)
    bad = pb.Reference(1.0, 2.0, {1: 0})
    errs = pb.check(pb.Result("infeasible", 0.0, 0.0, {1: 1}, 0.0, 0), bad, 1e-6)
    assert len(errs) == 4
    # served 100 of 200 MW at the load: calc_load = x²·pd = 0.25 · 2 pu
    assert res.calc_load_pu == pytest.approx(0.5)
    flipped = pb.Reference(res.total_risk, 0.5, {1: 0, 2: 0})
    assert len(pb.check(res, flipped, 1e-6)) == 1
    assert not pb.check(res, flipped, 1e-6, frozenset({1}))


def test_evaluate_missing_output(tmp_path: Path) -> None:
    (tmp_path / "solution.csv").write_text("status_name\noptimal\n", "utf-8")
    with pytest.raises(FileNotFoundError, match="LineCommitment"):
        pb.evaluate(_net(), tmp_path)


def test_fetch_downloads_once(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    urls: list[str] = []

    def fake_urlopen(url: str) -> contextlib.nullcontext[io.BytesIO]:
        urls.append(url)
        return contextlib.nullcontext(io.BytesIO(b"data"))

    monkeypatch.setattr(pb.urllib.request, "urlopen", fake_urlopen)
    first = pb.fetch("case14_risk", tmp_path / "c")
    second = pb.fetch("case14_risk", tmp_path / "c")
    assert first == second and first.read_bytes() == b"data"
    assert urls == [pb.DATA_URL.format(name="case14_risk")]
    assert pb.PINNED_SHA in urls[0]
    with pytest.raises(ValueError, match="unknown case"):
        pb.fetch("case9", tmp_path)


def _data(tmp_path: Path) -> Path:
    path = tmp_path / "tiny.m"
    path.write_text(_M, encoding="utf-8")
    return path


def test_main_convert_only(tmp_path: Path) -> None:
    out = tmp_path / "case.json"
    rc = pb.main(
        ["--case", "case5_risk_sys1", "--data", str(_data(tmp_path)),
         "--out", str(out)]
    )  # fmt: skip
    assert rc == 0
    case = json.loads(out.read_text(encoding="utf-8"))
    assert case["system"]["name"] == "case5_risk_sys1_a0.25_node_angle"


def _fake_gtopt(status: str, u_line: dict):
    def fake_run(cmd: list[str], check: bool, cwd: Path) -> None:
        del check, cwd
        out = Path(cmd[cmd.index("-d") + 1])
        _write_outputs(out, status, u_line, {1: 1.0}, {2: 200.0})

    return fake_run


@pytest.mark.parametrize(
    ("case", "status", "u_line", "alpha", "rc"),
    [
        ("case5_risk_sys1", "optimal", {1: 1.0, 2: 0.0}, None, 1),  # ≠ ref
        ("RTS_GMLC_risk", "optimal", {1: 1.0, 2: 0.0}, None, 0),  # report only
        ("case5_risk_sys1", "optimal", {1: 1.0, 2: 0.0}, "0.3", 0),  # sweep
    ],
)
def test_main_solve(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    case: str,
    status: str,
    u_line: dict,
    alpha: str | None,
    rc: int,
) -> None:
    monkeypatch.setattr(pb.subprocess, "run", _fake_gtopt(status, u_line))
    argv = ["--case", case, "--data", str(_data(tmp_path)), "--gtopt", "gtopt",
            "--work-dir", str(tmp_path / "w"), "--solver", "highs"]  # fmt: skip
    if alpha is not None:
        argv += ["--alpha", alpha]
    assert pb.main(argv) == rc


def test_main_reference_pass(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    monkeypatch.setattr(pb.subprocess, "run", _fake_gtopt("optimal", {1: 1, 2: 0}))
    res_risk = 3.5 + 0.2 + 4.0 + 0.2
    monkeypatch.setitem(
        pb.REFERENCE, "case5_risk_sys1", pb.Reference(res_risk, 2.0, {1: 1, 2: 0})
    )
    argv = ["--case", "case5_risk_sys1", "--data", str(_data(tmp_path)),
            "--gtopt", "gtopt", "--work-dir", str(tmp_path / "w")]  # fmt: skip
    assert pb.main(argv) == 0


def test_main_error(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    def boom(cmd: list[str], check: bool, cwd: Path) -> None:
        raise subprocess.CalledProcessError(1, cmd)

    monkeypatch.setattr(pb.subprocess, "run", boom)
    argv = ["--case", "case5_risk_sys1", "--data", str(_data(tmp_path)),
            "--gtopt", "gtopt", "--work-dir", str(tmp_path / "w")]  # fmt: skip
    assert pb.main(argv) == 2
    assert pb.main(["--case", "nope", "--data", str(tmp_path / "missing.m")]) == 2


def _golden(res: pb.Result) -> dict:
    return {
        "total_risk": res.total_risk,
        "calc_load": res.calc_load_pu,
        "served_mw": res.served_mw,
        "termination_status": "OPTIMAL",
        "load_status": {str(k): v for k, v in res.load_status.items()},
        "branch_status": {str(k): float(v) for k, v in res.branch_status.items()},
        "gen_status": {str(k): float(v) for k, v in res.gen_status.items()},
        "bus_status": {str(k): float(v) for k, v in res.bus_status.items()},
    }


def test_evaluate_statuses_and_check_golden(tmp_path: Path) -> None:
    _write_outputs(
        tmp_path, "optimal", {1: 1.0, 2: 0.0}, {1: 1.0}, {2: 100.0}, {1: 1.0, 2: 0.0}
    )
    res = pb.evaluate(_net(), tmp_path)
    assert res.served_mw == pytest.approx(100.0)
    assert res.load_status == {1: pytest.approx(0.5)}
    assert res.gen_status == {1: 1}
    assert res.bus_status == {1: 1, 2: 0}
    gold = _golden(res)
    assert not pb.check_golden(res, gold, 1e-6)
    bad = {
        **gold,
        "total_risk": 0.0,
        "calc_load": 9.0,
        "served_mw": 1.0,
        "termination_status": "INFEASIBLE",
        "load_status": {"1": 1.0, "7": 0.0},
        "branch_status": {"1": 0.0, "2": 1.0},
        "gen_status": {"1": 0.0},
        "bus_status": {"2": 1.0},
    }
    errs = pb.check_golden(res, bad, 1e-6)
    assert len(errs) == 10
    assert any("golden status" in e for e in errs)
    assert any("load 7 served None" in e for e in errs)
    # zero-risk branch 2 is an alternative optimum: not compared
    tied = pb.zero_risk(_net())
    assert tied == {"branch": frozenset({2}), "gen": frozenset(), "bus": frozenset()}
    assert len(pb.check_golden(res, bad, 1e-6, tied)) == 9
    failed = pb.Result("infeasible", 0.0, 0.0, {}, 0.0, 0)
    assert any(e == "status infeasible" for e in pb.check_golden(failed, gold, 1e-6))


def test_golden_key_and_load(tmp_path: Path) -> None:
    assert pb.golden_key(None) == "default"
    assert pb.golden_key(0.15) == "0.15"
    assert pb.golden_key(1) == "1.0"
    path = tmp_path / "g.json"
    path.write_text(json.dumps({"cases": {"c": {"default": {}}}}), "utf-8")
    assert pb.load_golden(path) == {"c": {"default": {}}}


def _golden_file(tmp_path: Path, monkeypatch: pytest.MonkeyPatch, key: str) -> Path:
    """Golden matching what the fake gtopt run of the tiny case yields."""
    monkeypatch.setattr(pb.subprocess, "run", _fake_gtopt("optimal", {1: 1, 2: 0}))
    out = tmp_path / "probe"
    _write_outputs(out, "optimal", {1: 1, 2: 0}, {1: 1.0}, {2: 200.0})
    gold = _golden(pb.evaluate(_net(), out))
    path = tmp_path / "golden.json"
    path.write_text(json.dumps({"cases": {"RTS_GMLC_risk": {key: gold}}}), "utf-8")
    return path


@pytest.mark.parametrize(
    ("alpha", "key", "rc"),
    [
        (None, "default", 0),  # own risk weight, golden matches
        ("0.3", "0.3", 0),  # sweep α, golden at that α
        ("0.3", "default", 0),  # no golden at α=0.3: reported only
    ],
)
def test_main_golden(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    alpha: str | None,
    key: str,
    rc: int,
) -> None:
    golden = _golden_file(tmp_path, monkeypatch, key)
    argv = ["--case", "RTS_GMLC_risk", "--data", str(_data(tmp_path)),
            "--gtopt", "gtopt", "--work-dir", str(tmp_path / "w"),
            "--golden", str(golden)]  # fmt: skip
    if alpha is not None:
        argv += ["--alpha", alpha]
    assert pb.main(argv) == rc


def test_main_golden_mismatch_and_errors(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture
) -> None:
    golden = _golden_file(tmp_path, monkeypatch, "default")
    data = json.loads(golden.read_text(encoding="utf-8"))
    data["cases"]["RTS_GMLC_risk"]["default"]["total_risk"] = -1.0
    golden.write_text(json.dumps(data), "utf-8")
    argv = ["--case", "RTS_GMLC_risk", "--data", str(_data(tmp_path)),
            "--gtopt", "gtopt", "--work-dir", str(tmp_path / "w"),
            "--golden", str(golden)]  # fmt: skip
    assert pb.main(argv) == 1
    assert "total risk" in capsys.readouterr().out
    golden.write_text("{", "utf-8")
    assert pb.main(argv) == 2
    assert pb.main(argv[:-1] + [str(tmp_path / "missing.json")]) == 2


def test_main_all_with_golden_adds_rts(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    golden = _golden_file(tmp_path, monkeypatch, "default")
    seen: list[str] = []
    monkeypatch.setattr(
        pb, "run_case", lambda name, *_a, **_k: seen.append(name) or False
    )
    argv = ["--data", str(_data(tmp_path)), "--golden", str(golden)]
    assert pb.main(argv) == 0
    assert seen == [*pb.REFERENCE, "RTS_GMLC_risk"]


def test_check_golden_alternative_optimum(tmp_path: Path) -> None:
    _write_outputs(tmp_path, "optimal", {1: 1.0, 2: 0.0}, {1: 1.0}, {2: 100.0})
    net = _net()
    res = pb.evaluate(net, tmp_path)
    risks = pb.element_risks(net)
    assert risks == {
        "branch": {1: 3.0, 2: 0.0},
        "gen": {1: 0.1},
        "bus": {1: 1.0, 2: 2.0},
    }
    # swap: branch 1 open, branch 2 closed -- different risk, a real error
    gold = _golden(res)
    gold["branch_status"] = {"1": 0.0, "2": 1.0}
    notes: list[str] = []
    assert len(pb.check_golden(res, gold, 1e-6, risks=risks, notes=notes)) == 2
    assert not notes
    # same swap with equal risks: an alternative optimum, reported as a note
    same = {**risks, "branch": {1: 3.0, 2: 3.0}}
    assert not pb.check_golden(res, gold, 1e-6, risks=same, notes=notes)
    assert len(notes) == 1 and "alternative optimum" in notes[0]
    # zero-risk (tied) elements count in neither side of the risk multiset
    gold["branch_status"] = {"1": 0.0, "2": 1.0, "3": 1.0}
    res.branch_status[3] = 0
    tied = {"branch": frozenset({3})}
    notes.clear()
    assert not pb.check_golden(res, gold, 1e-6, tied, risks=same, notes=notes)
    assert len(notes) == 1
    del res.branch_status[3]
    gold["branch_status"] = {"1": 0.0, "2": 1.0}
    # without a notes list the differences stay errors
    assert len(pb.check_golden(res, gold, 1e-6, risks=same)) == 2


def test_main_golden_note(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch, capsys: pytest.CaptureFixture
) -> None:
    golden = _golden_file(tmp_path, monkeypatch, "default")
    data = json.loads(golden.read_text(encoding="utf-8"))
    data["cases"]["RTS_GMLC_risk"]["default"]["bus_status"] = {"1": 1.0, "2": 1.0}
    golden.write_text(json.dumps(data), "utf-8")
    # the fake run energises both buses: equal; make it differ with equal risk
    monkeypatch.setattr(
        pb, "element_risks", lambda _n: {"bus": {1: 1.0, 2: 1.0, 3: 1.0}}
    )
    data["cases"]["RTS_GMLC_risk"]["default"]["bus_status"] = {
        "1": 1.0, "2": 0.0, "3": 1.0,
    }  # fmt: skip
    golden.write_text(json.dumps(data), "utf-8")
    argv = ["--case", "RTS_GMLC_risk", "--data", str(_data(tmp_path)),
            "--gtopt", "gtopt", "--work-dir", str(tmp_path / "w"),
            "--golden", str(golden)]  # fmt: skip
    assert pb.main(argv) == 0
    assert "note: bus" in capsys.readouterr().out


def test_main_all_without_golden(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    seen: list[str] = []
    monkeypatch.setattr(
        pb, "run_case", lambda name, *_a, **_k: seen.append(name) or False
    )
    assert pb.main(["--data", str(_data(tmp_path))]) == 0
    assert seen == list(pb.REFERENCE)
