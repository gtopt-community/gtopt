# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Offline unit tests: parser, AC sweep, planning builder, scoring, CLI."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from mpdist2gtopt import main as cli
from mpdist2gtopt.acflow import NotRadialError, closed_branches, radial_power_flow
from mpdist2gtopt.build import BuildOptions, build_planning, default_rating
from mpdist2gtopt.cases import (
    BENCHMARKS,
    TIES_69,
    Benchmark,
    Published,
    add_ties,
    same_configuration,
)
from mpdist2gtopt.matpower import case_url, fetch_case_text, parse_case
from mpdist2gtopt.run import read_solution, run_gtopt, score, score_json

from .conftest import ring_text

# ---------------------------------------------------------------- parser


def test_parse_ohm_kw_convention(ring_m: str) -> None:
    case = parse_case(ring_m, "ring")
    assert case.base_mva == 10
    assert [b.bus_id for b in case.buses] == [1, 2, 3, 4, 5]
    assert case.slack.bus_id == 1
    assert case.load_kw == pytest.approx(2300.0)
    assert case.load_kvar == pytest.approx(1000.0)
    assert case.branches[1].r_ohm == pytest.approx(0.9)
    assert case.tie_indices() == [5]
    assert case.buses[2].vmin == pytest.approx(0.9)


def test_parse_per_unit_convention_gives_same_feeder(ring_m: str) -> None:
    ohm = parse_case(ring_m, "a")
    pu = parse_case(ring_text(per_unit=True), "b")
    for x, y in zip(ohm.branches, pu.branches, strict=True):
        assert y.r_ohm == pytest.approx(x.r_ohm)
        assert y.x_ohm == pytest.approx(x.x_ohm)
    for x, y in zip(ohm.buses, pu.buses, strict=True):
        assert y.pd_kw == pytest.approx(x.pd_kw)
        assert y.qd_kvar == pytest.approx(x.qd_kvar)


def test_parse_errors() -> None:
    with pytest.raises(ValueError, match="baseMVA"):
        parse_case("mpc.bus = [\n1 3 0 0 0 0 1 1 0 11 1 1 1;\n];", "x")
    with pytest.raises(ValueError, match="mpc.bus"):
        parse_case("mpc.baseMVA = 10;", "x")
    with pytest.raises(ValueError, match="no buses"):
        parse_case("mpc.baseMVA = 10;\nmpc.bus = [\n];\nmpc.branch = [\n];", "x")


def test_slack_must_be_unique(ring_m: str) -> None:
    case = parse_case(ring_m.replace("\t2\t1\t400", "\t2\t3\t400"), "two")
    with pytest.raises(ValueError, match="one slack"):
        _ = case.slack


def test_case_url_is_pinned_and_validated() -> None:
    assert case_url("case33bw").endswith("/matpower/8.0/data/case33bw.m")
    with pytest.raises(ValueError):
        case_url("../etc/passwd")


def test_fetch_uses_cache_without_network(tmp_path: Path, ring_m: str) -> None:
    (tmp_path / "ring-8.0.m").write_text(ring_m, encoding="utf-8")
    assert fetch_case_text("ring", tmp_path) == ring_m


def test_fetch_downloads_once(
    tmp_path: Path, ring_m: str, monkeypatch: pytest.MonkeyPatch
) -> None:
    calls: list[str] = []

    class _Resp:
        def __enter__(self) -> _Resp:
            return self

        def __exit__(self, *exc: object) -> None:
            return None

        def read(self, _n: int) -> bytes:
            return ring_m.encode()

    def fake_open(url: str, timeout: float) -> _Resp:
        calls.append(f"{url} {timeout}")
        return _Resp()

    monkeypatch.setattr("urllib.request.urlopen", fake_open)
    cache = tmp_path / "c"
    assert fetch_case_text("ring", cache) == ring_m
    assert fetch_case_text("ring", cache) == ring_m
    assert len(calls) == 1


def test_fetch_rejects_oversized(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    class _Big:
        def __enter__(self) -> _Big:
            return self

        def __exit__(self, *exc: object) -> None:
            return None

        def read(self, n: int) -> bytes:
            return b"x" * n

    monkeypatch.setattr("urllib.request.urlopen", lambda url, timeout: _Big())
    with pytest.raises(ValueError, match="larger"):
        fetch_case_text("ring", tmp_path)


# ---------------------------------------------------------------- AC sweep


def test_two_bus_sweep_satisfies_power_flow() -> None:
    text = ring_text()
    case = parse_case(text, "ring")
    case.buses[:] = case.buses[:2]
    case.branches[:] = case.branches[:1]
    res = radial_power_flow(case, [])
    zb = 11.0 * 11.0 / 10.0
    z = complex(0.4, 0.3) / zb
    s = complex(0.4, 0.2) / 10.0
    v1 = complex(res.voltages[2], 0.0)
    # |V1| solves |V1|^2 = |V0 V1* - z S|... check the losses instead:
    i = abs(s) / res.voltages[2]
    assert res.loss_kw == pytest.approx(z.real * i * i * 10_000.0, rel=1e-9)
    assert res.loss_kvar == pytest.approx(z.imag * i * i * 10_000.0, rel=1e-9)
    assert v1.real < 1.0
    assert res.vmin_bus == 2


def test_ring_configurations(ring_m: str) -> None:
    case = parse_case(ring_m, "ring")
    base = radial_power_flow(case, case.tie_indices())
    alt = radial_power_flow(case, [2])  # 2-3 open, 3 fed through the tie
    assert base.loss_kw > 0 and alt.loss_kw > 0
    assert base.loss_kw != pytest.approx(alt.loss_kw)
    assert 0.9 < base.vmin < 1.0
    assert base.iterations > 1
    assert closed_branches(case, [5]) == [1, 2, 3, 4]


def test_sweep_rejects_loops_islands_and_unknown(ring_m: str) -> None:
    case = parse_case(ring_m, "ring")
    with pytest.raises(NotRadialError, match="loop"):
        radial_power_flow(case, [])
    with pytest.raises(NotRadialError, match="not supplied"):
        radial_power_flow(case, [1, 5])
    with pytest.raises(ValueError, match="unknown"):
        radial_power_flow(case, [99])


def test_sweep_rejects_parallel_loop(ring_m: str) -> None:
    case = add_ties(parse_case(ring_m, "ring"), ((1, 2, 0.1, 0.1),))
    with pytest.raises(NotRadialError, match="loop"):
        radial_power_flow(case, [5])


def test_sweep_reports_collapse(ring_m: str) -> None:
    case = parse_case(ring_m.replace("\t2\t1\t400\t200", "\t2\t1\t4e6\t2e6"), "x")
    with pytest.raises(RuntimeError, match="converge"):
        radial_power_flow(case, [5], max_iter=5)


# ---------------------------------------------------------------- builder


def test_build_planning_maps_every_element(ring_m: str) -> None:
    case = parse_case(ring_m, "ring")
    pl = build_planning(case)
    sysd = pl["system"]
    assert len(sysd["bus_array"]) == 5
    assert sysd["bus_array"][0]["reference_voltage"] == 1.0
    assert sysd["bus_array"][1]["vmin_pu"] == pytest.approx(0.9)
    assert len(sysd["demand_array"]) == 4
    assert sysd["demand_array"][0]["qload"] == pytest.approx(0.2)
    assert all(ln["switchable"] for ln in sysd["line_array"])
    rating = default_rating(case)
    assert sysd["line_array"][0]["tmax_ab"] == pytest.approx(rating)
    mo = pl["options"]["model_options"]
    assert mo["network_model"] == "lindistflow"
    assert mo["ldf_radiality"] is True
    assert mo["loss_segments"] == 32
    assert pl["options"]["solver_options"]["mip_gap_abs"] == pytest.approx(1e-4)
    json.dumps(pl)


def test_build_options(ring_m: str) -> None:
    case = parse_case(ring_m, "ring")
    pl = build_planning(
        case,
        BuildOptions(
            switchable="ties",
            rating_mva=7.0,
            vmin_pu=0.95,
            vmax_pu=1.05,
            loss_segments=4,
            radiality_form="st_scf",
        ),
    )
    lines = pl["system"]["line_array"]
    assert [ln.get("switchable", False) for ln in lines] == [False] * 4 + [True]
    assert lines[0]["tmax_ba"] == 7.0
    assert pl["system"]["bus_array"][2]["vmin_pu"] == 0.95
    assert pl["system"]["bus_array"][2]["vmax_pu"] == 1.05
    assert pl["options"]["model_options"]["ldf_radiality_form"] == "st_scf"
    with pytest.raises(ValueError, match="switchable"):
        build_planning(case, BuildOptions(switchable="some"))


# ---------------------------------------------------------------- registry


def test_registry_and_equivalent_switches() -> None:
    assert set(BENCHMARKS) == {"case33bw", "case69", "case136ma"}
    b69 = BENCHMARKS["case69"]
    assert b69.extra_ties == TIES_69
    assert same_configuration(b69, {14, 57, 61, 69, 70})
    assert same_configuration(b69, {14, 56, 61, 69, 70})
    assert not same_configuration(b69, {14, 54, 61, 69, 70})
    assert not same_configuration(b69, {14, 61, 69, 70})
    b33 = BENCHMARKS["case33bw"]
    assert same_configuration(b33, {7, 9, 14, 32, 37})
    assert not same_configuration(b33, {7, 9, 14, 28, 32})


def test_add_ties_numbers_after_last(ring_m: str) -> None:
    case = add_ties(parse_case(ring_m, "ring"), ((2, 4, 1.0, 1.0),))
    assert case.branches[-1].index == 6
    assert case.tie_indices() == [5, 6]


# ---------------------------------------------------------------- run / score


def _write_out(out: Path, opened: list[int], supply_mw: float, ac: bool) -> None:
    (out / "Line").mkdir(parents=True)
    (out / "Bus").mkdir()
    (out / "Generator").mkdir()
    (out / "solution.csv").write_text(
        "scene,phase,status,status_name,obj_value,solve_time_s\n0,0,0,optimal,2345.6,0.25\n",
        encoding="utf-8",
    )
    hdr = '"scenario","stage","block","uid","value"\n'
    (out / "Line" / "switch_sol.csv").write_text(
        hdr + "".join(f"1,1,0,{u},{0 if u in opened else 1}\n" for u in range(1, 6)),
        encoding="utf-8",
    )
    (out / "Generator" / "generation_sol.csv").write_text(
        hdr + f"1,1,1,1,{supply_mw}\n", encoding="utf-8"
    )
    (out / "Bus" / "vsq_sol.csv").write_text(
        hdr + "1,1,1,1,1\n1,1,1,3,0.9025\n", encoding="utf-8"
    )
    if ac:
        (out / "Line" / "lossac_sol.csv").write_text(
            hdr + "1,1,1,1,0.01\n1,1,1,2,0.02\n", encoding="utf-8"
        )
        (out / "Bus" / "vac_sol.csv").write_text(
            hdr + "1,1,1,1,1.0\n1,1,1,3,0.94\n", encoding="utf-8"
        )


@pytest.mark.parametrize("ac", [True, False])
def test_read_solution_and_score(ring_m: str, tmp_path: Path, ac: bool) -> None:
    case = parse_case(ring_m, "ring")
    _write_out(tmp_path, [5], 2.345, ac)
    sol = read_solution(case, tmp_path, 1.5)
    assert sol.status == "optimal"
    assert sol.opened == [5]
    assert sol.ldf_loss_kw == pytest.approx(45.0)
    assert sol.ldf_vmin == pytest.approx(0.95)
    if ac:
        assert sol.ac_loss_kw == pytest.approx(30.0)
        assert sol.ac_vmin == pytest.approx(0.94)
    else:
        assert sol.ac_loss_kw is None and sol.ac_vmin is None
    sc = score(RING_BENCH, case, sol, "highs")
    assert sc.same_as_published
    assert sc.exact_loss_kw == pytest.approx(sc.base_exact_loss_kw)
    assert json.loads(score_json(sc))["solver"] == "highs"


def test_read_solution_without_output(ring_m: str, tmp_path: Path) -> None:
    with pytest.raises(RuntimeError, match="solution.csv"):
        read_solution(parse_case(ring_m, "ring"), tmp_path)


def _fake_gtopt(tmp_path: Path, rc: int) -> str:
    script = tmp_path / "fake_gtopt.sh"
    script.write_text(f'#!/bin/sh\necho solving "$1"\nexit {rc}\n', encoding="utf-8")
    script.chmod(0o755)
    return str(script)


def test_run_gtopt_writes_case_and_log(tmp_path: Path) -> None:
    out, wall = run_gtopt(_fake_gtopt(tmp_path, 0), {"a": 1}, tmp_path / "w", "highs")
    assert out == tmp_path / "w" / "out"
    assert wall >= 0
    assert json.loads((tmp_path / "w" / "case.json").read_text()) == {"a": 1}
    assert "solving" in (tmp_path / "w" / "gtopt.log").read_text()


def test_run_gtopt_failure(tmp_path: Path) -> None:
    with pytest.raises(RuntimeError, match="gtopt failed"):
        run_gtopt(_fake_gtopt(tmp_path, 3), {}, tmp_path / "w", "highs")


def test_find_gtopt(monkeypatch: pytest.MonkeyPatch, tmp_path: Path) -> None:
    from mpdist2gtopt.run import find_gtopt  # noqa: PLC0415

    monkeypatch.setenv("GTOPT_BIN", str(tmp_path / "missing"))
    with pytest.raises(RuntimeError, match="GTOPT_BIN"):
        find_gtopt()
    exe = _fake_gtopt(tmp_path, 0)
    monkeypatch.setenv("GTOPT_BIN", exe)
    assert find_gtopt() == exe


# ---------------------------------------------------------------- CLI


RING_BENCH = Benchmark(
    name="ring",
    matpower="ring",
    description="5-bus ring",
    published=Published(
        base_loss_kw=1.0, opt_loss_kw=1.0, opt_open=(5,), opt_vmin=0.9, source="test"
    ),
)


@pytest.fixture(name="ring_cache")
def fixture_ring_cache(
    tmp_path: Path, ring_m: str, monkeypatch: pytest.MonkeyPatch
) -> Path:
    """A cache dir holding the ring feeder, registered as benchmark "ring"."""
    monkeypatch.setitem(BENCHMARKS, "ring", RING_BENCH)
    cache = tmp_path / "cache"
    cache.mkdir()
    (cache / "ring-8.0.m").write_text(ring_m, encoding="utf-8")
    return cache


def test_cli_ac(ring_cache: Path, capsys: pytest.CaptureFixture[str]) -> None:
    assert cli.main(["--cache", str(ring_cache), "ac", "ring"]) == 0
    assert "open [5]" in capsys.readouterr().out
    assert cli.main(["--cache", str(ring_cache), "ac", "ring", "--open", "2"]) == 0
    assert "open [2]" in capsys.readouterr().out


def test_cli_build(ring_cache: Path, tmp_path: Path) -> None:
    out = tmp_path / "p.json"
    rc = cli.main(
        [
            "--cache", str(ring_cache), "build", "ring", "-o", str(out),
            "--loss-segments", "8", "--switchable", "ties", "--vmin", "0.93",
        ]
    )  # fmt: skip
    assert rc == 0
    pl = json.loads(out.read_text())
    assert pl["options"]["model_options"]["loss_segments"] == 8
    assert pl["system"]["bus_array"][1]["vmin_pu"] == 0.93


def test_cli_run_with_fake_solver(
    ring_cache: Path, tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    def fake_run(
        gtopt: str, planning: dict[str, Any], w: Path, solver: str
    ) -> tuple[Path, float]:
        assert gtopt == "gtopt" and solver == "highs"
        assert planning["system"]["name"] == "ring_recon"
        _write_out(w / "out", [5], 2.345, False)
        return w / "out", 0.1

    monkeypatch.setattr(cli, "run_gtopt", fake_run)
    monkeypatch.setattr(cli, "find_gtopt", lambda: "gtopt")
    js = tmp_path / "s.json"
    argv = ["--cache", str(ring_cache), "run", "ring", "--work"]
    assert cli.main([*argv, str(tmp_path / "w1"), "--json", str(js)]) == 0
    got = json.loads(js.read_text())
    assert got["opened"] == [5] and got["same_as_published"]
    assert cli.main([*argv, str(tmp_path / "w2")]) == 0
    # rescoring an existing work dir solves nothing
    (tmp_path / "w2" / "case.json").write_text(
        json.dumps({"system": {"line_array": [{"uid": 5, "switchable": True}]}}),
        encoding="utf-8",
    )
    monkeypatch.setattr(cli, "run_gtopt", None)
    assert cli.main([*argv, str(tmp_path / "w2"), "--no-solve"]) == 0
