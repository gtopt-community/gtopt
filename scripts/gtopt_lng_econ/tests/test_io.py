# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Writer, gtopt output reader, runner and CLI of gtopt_lng_econ."""

from __future__ import annotations

import csv
import json
import math
import stat
import sys
from pathlib import Path

import pytest

from gtopt_lng_econ.__main__ import main
from gtopt_lng_econ.cells import all_cells, cell
from gtopt_lng_econ.lp_ref import Result, solve
from gtopt_lng_econ.model import Case, Gen, Link, Terminal, to_planning
from gtopt_lng_econ.outputs import (
    MissingOutputError,
    line_losses,
    objective,
    read_result,
)
from gtopt_lng_econ.runner import (
    check_cell_case,
    compare,
    gtopt_supports_lng_econ,
    phantom_losses,
    run_gtopt,
    solver_status,
)
from gtopt_lng_econ.writer import price_table, readme, write_cell

from .conftest import CASES_DIR, close

# ── gtopt goldens of the LNG branch read back through the reader ────────


def _room_2s() -> Case:
    """Replica of cases/lng_room_2s (gtopt golden from HiGHS)."""
    return Case(
        "lng_room_2s",
        [[10.0], [15.0]],
        100.0,
        [Gen("gas", 500, 3.0), Gen("coal", [100, 0], 20.0), Gen("diesel", 100, 80.0)],
        terminals=[Terminal("tank", 1000, 900, [0, 600], links=[Link("gas", 1.0)])],
    )


def _flare_2s() -> Case:
    """Replica of cases/lng_flare_2s."""
    return Case(
        "lng_flare_2s",
        [[10.0], [10.0]],
        100.0,
        [Gen("gas", 30, 3.0), Gen("backup", 100, 50.0)],
        terminals=[
            Terminal(
                "tank",
                1000,
                900,
                [0, 600],
                links=[Link("gas", 1.0)],
                surplus_mode="flare",
            )
        ],
    )


@pytest.mark.parametrize(
    ("make", "fields"),
    [
        (_room_2s, ("lmp", "value", "gen", "room", "volume")),
        (_flare_2s, ("lmp", "gen", "room", "flare", "volume")),
    ],
)
def test_reference_matches_gtopt_goldens(make, fields) -> None:
    """lp_ref = the committed gtopt goldens of the LNG branch."""
    case = make()
    cdir = CASES_DIR / case.name
    if not (cdir / "output").is_dir():
        pytest.skip("repository cases/ not available")
    planning = json.loads((cdir / f"{case.name}.json").read_text(encoding="utf-8"))
    got = read_result(cdir / "output", planning, fields=fields)
    ref = solve(case)
    cmp = compare(ref, got, fields)
    assert cmp.ok, cmp.mismatches


# ── writer ───────────────────────────────────────────────────────────────


def test_write_every_cell(tmp_path: Path) -> None:
    """Every cell writes loadable JSON files and a README."""
    for c in all_cells():
        out = write_cell(c, tmp_path)
        files = sorted(p.name for p in out.iterdir())
        assert f"{c.name}.json" in files and "README.md" in files
        for f in out.glob("*.json"):
            data = json.loads(f.read_text(encoding="utf-8"))
            assert data["system"]["name"]
        assert c.name in (out / "README.md").read_text(encoding="utf-8")


def test_committed_cases_are_fresh(tmp_path: Path) -> None:
    """cases/lng_econ_* equal what the writer produces now."""
    if not CASES_DIR.is_dir():
        pytest.skip("repository cases/ not available")
    for c in all_cells():
        write_cell(c, tmp_path)
        for f in (tmp_path / c.name).iterdir():
            committed = CASES_DIR / c.name / f.name
            assert committed.exists(), committed
            assert committed.read_text(encoding="utf-8") == f.read_text(
                encoding="utf-8"
            ), f"{committed} is stale: run python -m gtopt_lng_econ write cases/"


def test_planning_shapes() -> None:
    """SDDP phases / scenes, profiles, reservoir twin, gas, lines, CO₂."""
    c = cell("lng_econ_sddp_flare")
    p = to_planning(c.case, "sddp", scenario_caps=c.stochastic)
    assert len(p["simulation"]["phase_array"]) == 6
    assert len(p["simulation"]["scene_array"]) == 2
    assert p["system"]["generator_profile_array"][0]["generator"] == "solar"
    twin = cell("lng_econ_hydro_twin").variants["reservoir"]
    pt = to_planning(twin)
    assert (
        "reservoir_array" in pt["system"] and "lng_terminal_array" not in pt["system"]
    )
    assert pt["options"]["model_options"]["spill_om_cost"] == 0
    g = to_planning(cell("lng_econ_gas_congested").case)["system"]
    assert {"gas_node_array", "gas_pipe_array", "gas_supply_array"} <= set(g)
    lo = to_planning(cell("lng_econ_loss_reroute").variants["tsf_eps01"])
    assert lo["options"]["model_options"]["loss_thermal_cost"] == 0.1
    assert len(lo["system"]["line_array"]) == 2
    co2 = to_planning(cell("lng_econ_co2_switch").case)["system"]
    assert co2["emission_zone_array"][0]["price"] == 50.0
    sp = to_planning(cell("lng_econ_spot_marginal").case)["system"]
    assert sp["lng_terminal_array"][0]["spot_cargo_volume"] == 10000
    res = to_planning(cell("lng_econ_resale").case)["system"]
    assert res["lng_terminal_array"][0]["diversion_value"] == 214.0
    fl = cell("lng_econ_room_flare").case
    fl.terminals[0].flare_om = 1.2
    fl.terminals[0].flare_rate_max = 50.0
    fs = to_planning(fl)["system"]
    fj = fs["lng_terminal_array"][0]
    # Gas-side flare in km³ of gas (0.6 km³/m³ LNG) on its own gas node.
    assert fj["gas_node"] == "gnl_gas"
    assert fs["gas_node_array"][0]["name"] == "gnl_gas"
    assert fj["flare_cost"] == pytest.approx(2.0)
    assert fj["flare_capacity"] == pytest.approx(30.0)
    assert "spillway_cost" not in fj and "gas_pipe_array" not in fs
    # A reroute terminal always carries its net-back.
    rr = to_planning(cell("lng_econ_room_reroute").case)["system"]
    assert rr["lng_terminal_array"][0]["diversion_value"] == pytest.approx(197.95)
    ef = to_planning(cell("lng_econ_degenerate_hard").variants["ecost"])
    assert ef["system"]["lng_terminal_array"][0]["ecost"] == 1e-3
    nr = to_planning(cell("lng_econ_hydro_twin").case)
    assert nr["system"]["lng_terminal_array"][0]["room_bound"] is False


def test_reservoir_twin_rejects_bad_terminal() -> None:
    """The twin needs one link, uniform delivery and a flare."""
    t = Terminal("t", 10, 0, [0], links=[], as_reservoir=True)
    with pytest.raises(ValueError):
        to_planning(Case("x", [[1.0]], 1.0, [Gen("g", 1, 1.0)], terminals=[t]))


def test_readme_infeasible_and_price_table() -> None:
    """Infeasible README, price table rows."""
    assert "infeasible" in readme(cell("lng_econ_room_hard_infeasible"))
    table = price_table(all_cells())
    assert "lng_econ_spot_marginal" in table and "67.20" in table


# ── output reader on a synthetic output dir ──────────────────────────────


def _write_csv(path: Path, rows: list[dict[str, object]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)


LONG = ("scenario", "stage", "block", "uid", "value", "phase")


def _write_stream(
    out: Path, stem: str, rows: list[tuple[int, int, int, float]], scene: int = 0
) -> None:
    """gtopt's per-scene long layout: ``<stem>_s<scene>.csv`` with
    ``scenario, stage, block, uid, value, phase`` (scenario = scene + 1)."""
    _write_csv(
        out / f"{stem}_s{scene}.csv",
        [dict(zip(LONG, (scene + 1, *r, 1), strict=True)) for r in rows],
    )


def _fake_output(out: Path, case: Case, res: Result) -> None:
    """A gtopt-like per-scene CSV output of a reference solution, plus a
    scene-1 shard (scenario 2) holding other values."""
    planning = to_planning(case)
    sysj = planning["system"]
    nb = len(case.durations)
    sob = case.stage_of_block

    def rows(values: dict[str, list[float]], uids: dict[str, int]):
        return [
            (sob[b] + 1, b + 1, uids[n], v[b])
            for n, v in values.items()
            for b in range(nb)
        ]

    def uids(array: str, key: str = "name") -> dict[str, int]:
        return {e[key]: e["uid"] for e in sysj[array]}

    gen = uids("generator_array")
    _write_stream(out, "Generator/generation_sol", rows(res.gen, gen))
    _write_stream(out, "Bus/balance_dual", rows(res.lmp, uids("bus_array")))
    lmp2 = {k: [999.0] * nb for k in res.lmp}
    _write_stream(out, "Bus/balance_dual", rows(lmp2, uids("bus_array")), scene=1)
    _write_stream(out, "Demand/fail_sol", rows(res.fail, uids("demand_array", "bus")))
    lng = uids("lng_terminal_array")
    _write_stream(out, "LngTerminal/energy_dual", rows(res.value, lng))
    _write_stream(out, "LngTerminal/energy_sol", rows(res.volume, lng))
    _write_stream(
        out,
        "LngTerminal/room_dual",
        [(s + 1, 0, 1, r) for s, r in enumerate(res.room["gnl"]) if r is not None],
    )
    _write_csv(
        out / "solution.csv",
        [
            {
                "scene": 0,
                "phase": 0,
                "status": 0,
                "status_name": "optimal",
                "obj_value": res.objective,
                "scale_objective": 1,
            }
        ],
    )


@pytest.fixture(name="room_out")
def _room_out(tmp_path: Path) -> tuple[Path, Case, Result]:
    c = cell("lng_econ_room_hard")
    ref = solve(c.case)
    _fake_output(tmp_path, c.case, ref)
    return tmp_path, c.case, ref


def test_reader_long_per_scene(room_out: tuple[Path, Case, Result]) -> None:
    """The per-scene long layout reads back identical, per scenario."""
    out, case, ref = room_out
    planning = to_planning(case)
    got = read_result(out, planning)
    assert compare(ref, got, ("lmp", "value", "room", "gen", "volume", "fail")).ok
    assert not got.flare and not got.release  # optional, not written
    other = read_result(out, planning, scenario=2, fields=("lmp",))
    assert other.lmp["b1"][0] == 999.0
    assert objective(out, planning) == ("optimal", ref.objective)


def test_reader_missing_stream_raises(room_out: tuple[Path, Case, Result]) -> None:
    """A required stream that gtopt did not write is an error, not zeros."""
    out, case, _ = room_out
    planning = to_planning(case)
    with pytest.raises(MissingOutputError, match="LngTerminal/flare_sol"):
        read_result(out, planning, fields=("flare",))
    with pytest.raises(MissingOutputError, match="LngTerminal/diversion_sol"):
        read_result(out, planning, require=("release",))
    for shard in (out / "Bus").glob("balance_dual_s*.csv"):
        shard.unlink()
    with pytest.raises(MissingOutputError, match="Bus/balance_dual"):
        read_result(out, planning)
    with pytest.raises(MissingOutputError, match="solution.csv"):
        objective(out / "nope")


def test_reader_incomplete_stream_raises(room_out: tuple[Path, Case, Result]) -> None:
    """Missing blocks or elements of a dual stream are errors; primal
    ``_sol`` streams are sparse (absent row = 0)."""
    out, case, _ = room_out
    planning = to_planning(case)
    _write_stream(out, "Generator/generation_sol", [(1, 1, 1, 5.0)])
    gen = read_result(out, planning, fields=("gen",)).gen
    assert gen["ccgt"][0] == 5.0 and not any(gen["ccgt"][1:])  # sparse sol
    assert not any(gen["coal"])
    _write_stream(out, "Bus/balance_dual", [(1, 1, 1, 5.0)])
    with pytest.raises(MissingOutputError, match="blocks"):
        read_result(out, planning, fields=("lmp",))
    _write_stream(out, "Bus/balance_dual", [(1, 1, 99, 5.0)])
    with pytest.raises(MissingOutputError, match="no rows for uid"):
        read_result(out, planning, fields=("lmp",))
    _write_stream(out, "LngTerminal/spot_sol", [(1, 0, 1, 2.0)])
    spot = read_result(out, planning, fields=("spot",)).spot["gnl"]
    assert spot[0] == 2.0 and all(x == 0.0 for x in spot[1:])
    _write_stream(out, "LngTerminal/diversion_sol", [(1, 0, 7, 1.0)])
    release = read_result(out, planning, fields=("release",)).release["gnl"]
    assert not any(release)
    with pytest.raises(ValueError, match="unknown"):
        read_result(out, planning, fields=("nope",))
    _write_csv(out / "Line/flow_sol.csv", [{"scenario": 1, "uid:1": 1.0}])
    lossy = to_planning(cell("lng_econ_loss_reroute").case)
    with pytest.raises(ValueError, match="long form"):
        read_result(out, lossy, fields=("line_flow",))
    with pytest.raises(MissingOutputError, match="Line/loss_sol"):
        line_losses(out, lossy)
    assert line_losses(out, planning) == {}


def test_reader_non_optimal(tmp_path: Path) -> None:
    """A non-optimal run: status and objective only, no stream needed."""
    _write_csv(
        tmp_path / "solution.csv",
        [{"scene": 0, "status": 2, "status_name": "infeasible", "obj_value": 0}],
    )
    got = read_result(tmp_path, to_planning(cell("lng_econ_room_hard").case))
    assert got.status == "infeasible" and not got.lmp
    _write_csv(
        tmp_path / "solution.csv",
        [
            {
                "scene": 0,
                "status": 1,
                "status_name": "infeasible",
                "obj_value": "nan",
                "infeasible_count": 1,
            }
        ],
    )
    status, total = objective(tmp_path)
    assert status == "infeasible" and math.isnan(total)
    (tmp_path / "solution.csv").write_text("scene,obj_value\n", encoding="utf-8")
    with pytest.raises(MissingOutputError, match="no rows"):
        objective(tmp_path)


def test_compare_reports() -> None:
    """Status, objective and field mismatches are reported."""
    c = cell("lng_econ_room_hard")
    ref = solve(c.case)
    assert not compare(ref, Result(status="infeasible"), ()).ok
    assert compare(Result(status="infeasible"), Result(status="infeasible"), ()).ok
    bad = solve(c.case)
    bad.lmp["b1"][0] = 5.0
    bad.objective += 1000.0
    msgs = compare(ref, bad, ("lmp",)).mismatches
    assert len(msgs) == 2
    assert close([1.0, None], [1.0, None])


# ── runner with a fake gtopt ─────────────────────────────────────────────


FAKE = """#!{python}
# fake gtopt (mentions surplus_mode): zero solution in the per-scene layout
import csv, json, os, pathlib
p = json.loads(pathlib.Path("planning.json").read_text())
out = pathlib.Path("output")
nb = len(p["simulation"]["block_array"])
obj = float(os.environ.get("FAKE_OBJ", "5500000"))
streams = {{
    "generator_array": ["Generator/generation_sol"],
    "bus_array": ["Bus/balance_dual"],
    "demand_array": ["Demand/fail_sol"],
    "lng_terminal_array": ["LngTerminal/energy_sol", "LngTerminal/energy_dual"],
    "line_array": ["Line/flow_sol", "Line/loss_sol"],
}}
value = {{"Line/flow_sol": 150.0, "Line/loss_sol": 50.0}}
for array, stems in streams.items():
    for stem in stems:
        path = out / f"{{stem}}_s0.csv"
        path.parent.mkdir(parents=True, exist_ok=True)
        with path.open("w", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["scenario", "stage", "block", "uid", "value", "phase"])
            for e in p["system"].get(array, []):
                for b in range(nb):
                    w.writerow([1, 1, b + 1, e["uid"], value.get(stem, 0.0), 1])
    if array == "lng_terminal_array":
        with (out / "LngTerminal/room_dual_s0.csv").open("w", newline="") as fh:
            w = csv.writer(fh)
            w.writerow(["scenario", "stage", "block", "uid", "value", "phase"])
            for e in p["system"][array]:
                w.writerow([1, 2, 0, e["uid"], 0.0, 1])
with (out / "solution.csv").open("w", newline="") as fh:
    w = csv.writer(fh)
    w.writerow(["scene", "phase", "status", "status_name", "obj_value"])
    w.writerow([0, 0, 0, "optimal", obj])
(out / "solver_status.json").write_text(
    json.dumps({{"upper_bound": obj, "lower_bound": obj}})
)
"""


@pytest.fixture(name="fake_gtopt")
def _fake_gtopt(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> Path:
    exe = tmp_path / "gtopt"
    exe.write_text(FAKE.format(python=sys.executable), encoding="utf-8")
    exe.chmod(exe.stat().st_mode | stat.S_IEXEC)
    monkeypatch.setenv("GTOPT_BIN", str(exe))
    return exe


def test_runner_fake(fake_gtopt: Path, tmp_path: Path) -> None:
    """run_gtopt / solver_status / phantom_losses / check_cell_case."""
    assert gtopt_supports_lng_econ(fake_gtopt)
    c = cell("lng_econ_loss_reroute")
    planning = to_planning(c.case)
    out = run_gtopt(planning, tmp_path / "w")
    assert solver_status(out)["upper_bound"] == 5500000
    assert solver_status(tmp_path) == {}
    bad = phantom_losses(c.case, out, planning)
    assert bad and "physical" in bad[0]
    ref, _, cmp, status = check_cell_case(
        cell("lng_econ_room_hard").case, tmp_path / "s", ("lmp",), method="sddp"
    )
    assert ref.status == "optimal" and status and cmp.ok


def test_runner_fake_intervals(fake_gtopt: Path, tmp_path: Path) -> None:
    """Monolithic interval check, a replaced objective, a non-optimal ref,
    and SDDP notes against the monolithic interval (fake: zero prices)."""
    assert fake_gtopt.exists()
    c = cell("lng_econ_room_hard")
    _, got, cmp, _ = check_cell_case(c.case, tmp_path / "m", ("lmp",))
    assert got.status == "optimal" and cmp.ok
    _, _, cmp, _ = check_cell_case(c.case, tmp_path / "o", ("lmp",), ref_objective=1.0)
    assert any("objective" in m for m in cmp.mismatches)
    two = cell("lng_econ_two_terminals").case
    _, _, cmp, _ = check_cell_case(two, tmp_path / "t", ("lmp",))
    assert any("∉ [83.0000" in m for m in cmp.mismatches)
    _, _, cmp, _ = check_cell_case(two, tmp_path / "s", ("lmp",), method="sddp")
    assert cmp.notes and "∉" in cmp.notes[0]
    bad = cell("lng_econ_room_hard_infeasible").case
    ref, _, cmp, _ = check_cell_case(bad, tmp_path / "i", ("lmp",))
    assert ref.status == "infeasible" and not cmp.ok


def test_runner_without_binary(monkeypatch: pytest.MonkeyPatch) -> None:
    """No GTOPT_BIN: unsupported, and run_gtopt refuses."""
    monkeypatch.delenv("GTOPT_BIN", raising=False)
    assert not gtopt_supports_lng_econ()
    with pytest.raises(RuntimeError):
        run_gtopt({}, Path("."))


# ── CLI ───────────────────────────────────────────────────────────────────


def test_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """write / list / table / degeneracy / check."""
    assert main(["write", str(tmp_path), "--only", "lng_econ_room_hard"]) == 0
    assert (tmp_path / "lng_econ_room_hard" / "README.md").exists()
    assert main(["list"]) == 0
    assert main(["table"]) == 0
    assert main(["recovery"]) == 0
    assert main(["degeneracy"]) == 0
    out = capsys.readouterr().out
    assert "DEGENERATE" in out and "lng_econ_room_hard" in out
    assert "mean over" in out
    c = cell("lng_econ_room_hard")
    _fake_output(tmp_path / "o", c.case, solve(c.case))
    assert main(["check", "lng_econ_room_hard", str(tmp_path / "o")]) == 0
    pj = tmp_path / "p.json"
    pj.write_text(json.dumps(to_planning(c.case)), encoding="utf-8")
    assert (
        main(
            ["check", "lng_econ_room_flare", str(tmp_path / "o"), "--planning", str(pj)]
        )
        == 1
    )


def test_cli_goldens_and_cmake(
    fake_gtopt: Path,
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    """goldens copies the compared CSVs (fake gtopt), cmake lists cases."""
    assert fake_gtopt.exists()
    cases = tmp_path / "cases"
    runs = ["--workdir", str(tmp_path / "runs")]
    assert main(["goldens", str(cases), *runs, "--only", "lng_econ_room_hard"]) == 1
    assert "≠ reference" in capsys.readouterr().out
    monkeypatch.setenv("FAKE_OBJ", "5550000")
    only = ["--only", "lng_econ_degenerate_hard"]
    assert main(["goldens", str(cases), *runs, *only]) == 0
    gold = cases / "lng_econ_degenerate_hard" / "output"
    assert (gold / "solution.csv").exists()
    assert (gold / "Bus" / "balance_dual_s0.csv").exists()
    assert main(["cmake"]) == 0
    assert "add_e2e_case(lng_econ_room_hard" in capsys.readouterr().out
