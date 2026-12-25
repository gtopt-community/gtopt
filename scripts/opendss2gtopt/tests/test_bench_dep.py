# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the multistage DEP validation builder (``bench_dep``).

The synthetic workbooks are ``dep_fixture.write_workbook``.
"""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pytest

from opendss2gtopt import bench_dep as bd
from opendss2gtopt.tests.dep_fixture import KINDS
from opendss2gtopt.tests.dep_fixture import write_workbook as _write


@pytest.fixture(name="ids")
def _ids(tmp_path: Path) -> bd.DepData:
    return bd.parse(_write(tmp_path / "ids.xlsx"))


@pytest.fixture(name="colours")
def _colours(tmp_path: Path) -> bd.DepData:
    return bd.parse(_write(tmp_path / "col.xlsx", style="colours"))


def test_parse_ids_workbook(ids: bd.DepData) -> None:
    assert (ids.kv, ids.pf, ids.rate) == (10.0, 0.9, 0.1)
    assert ids.branches[2] == (1, 2, 2.0)
    assert ids.kind == {1: "fixed", 2: "replaceable"}
    assert ids.existing[2].cap == 2.0 and ids.existing[2].opex == 400
    assert [c.cap for c in ids.new_alts] == [2.0, 4.0]
    assert ids.repl_alts[0].cost_km == 20000
    assert ids.feeder_life == 20.0
    assert [s.node for s in ids.substations] == [4, 5]
    assert ids.substations[0].life == 50
    assert [t.cap for t in ids.transformers] == [2.0, 3.0]
    assert ids.levels == [(0.7, 2000.0), (1.0, 6760.0)]
    assert ids.prices == {0: [50.0, 70.0]}
    assert ids.peaks[3] == [0.0, 0.8]
    assert ids.stages == 2
    assert ids.switchable is None
    assert ids.load_scale == 1.0


def test_parse_colour_workbook(colours: bd.DepData) -> None:
    assert colours.kind == KINDS
    assert set(colours.existing) == {0}
    assert colours.prices == {4: [50.0, 70.0], 5: [52.0, 72.0]}
    assert colours.substations[1].life is None  # "Inf"
    assert colours.switchable == {1, 3}
    assert colours.load_scale == pytest.approx(1e-3)  # kW detected
    assert colours.peaks[1] == pytest.approx([1.0, 1.2])


def test_parse_load_unit_override(tmp_path: Path) -> None:
    path = _write(tmp_path / "w.xlsx", style="colours")
    assert bd.parse(path, load_unit="MW").peaks[1] == [1000.0, 1200.0]
    assert bd.parse(_write(tmp_path / "i.xlsx"), "kW").peaks[1][0] == 1e-3


def test_parse_rejects_other_workbooks(tmp_path: Path) -> None:
    openpyxl = pytest.importorskip("openpyxl")
    wb = openpyxl.Workbook()
    wb.active.title = "net"
    for name in ("Feeders", "Substations", "Load"):
        wb.create_sheet(name)
    path = tmp_path / "empty.xlsx"
    wb.save(path)
    with pytest.raises(RuntimeError, match="not a DEP workbook"):
        bd.parse(path)


def test_crf_and_discount_factors() -> None:
    assert bd.crf(0.1, None) == 0.1
    assert bd.crf(0.1, 1) == pytest.approx(1.1)
    disc = bd.discount_factors(0.1, 3)
    assert disc[:2] == pytest.approx([1 / 1.1, 1 / 1.21])
    assert disc[2] == pytest.approx(1 / 1.21 / 0.1)
    # an annual cost from stage t on is worth 1/(r(1+r)^(t-1)) (eq. (1))
    for t in (1, 2, 3):
        assert sum(disc[t - 1 :]) == pytest.approx(1 / (0.1 * 1.1 ** (t - 1)))


def test_classify(ids: bd.DepData, colours: bd.DepData) -> None:
    assert bd.classify(ids) == {
        1: "fixed",
        2: "replaceable",
        3: "new",
        4: "new",
        5: "new",
    }
    assert bd.classify(colours) == KINDS
    got = bd.classify(ids, existing={1, 2, 3}, replaceable={3})
    assert got == {1: "fixed", 2: "fixed", 3: "replaceable", 4: "new", 5: "new"}
    ids.kind.clear()
    with pytest.raises(RuntimeError, match="--existing"):
        bd.classify(ids)


def _by_name(case: dict[str, Any], array: str) -> dict[str, dict[str, Any]]:
    return {e["name"]: e for e in case["system"][array]}


def test_build_costs_and_time(ids: bd.DepData) -> None:
    case = bd.build(ids, bd.classify(ids), switch_emulation=False)
    sim = case["simulation"]
    assert [b["duration"] for b in sim["block_array"]] == [2000, 6760] * 2
    assert [s["discount_factor"] for s in sim["stage_array"]] == pytest.approx(
        bd.discount_factors(0.1, 2)
    )
    lines = _by_name(case, "line_array")
    assert lines["l1"]["switchable"] is True  # all switchable (24-node)
    assert "switchable" not in lines["l2"]  # replaced lines cannot switch
    alt = lines["l2_A1"]
    assert alt["replaces"] == "l2"
    rr = bd.crf(0.1, 20)
    # annuity from the year after the build + the opex change (500 - 400)
    assert alt["annual_capcost"] * alt["expcap"] == pytest.approx(
        rr * 20000 * 2.0 / 1.1 + 100
    )
    assert lines["l3_A2"]["resistance"] == pytest.approx(0.6)
    assert lines["l3_A1"]["bus_b"] == "n3"
    gens = _by_name(case, "generator_array")
    assert gens["s4"]["pmax"] == 1.5
    assert "s5" not in gens  # no initial capacity
    tr = gens["s5_A2"]
    annual = (bd.crf(0.1, 50) * 140000 + bd.crf(0.1, 15) * 400000) / 1.1 + 2000
    assert tr["annual_capcost"] * tr["expcap"] == pytest.approx(annual)
    assert tr["gcost"] == [[45.0, 63.0], [45.0, 63.0]]  # pf x price
    dem = _by_name(case, "demand_array")
    assert dem["d3"]["lmax"] == [[0.0, 0.0], pytest.approx([0.56, 0.8])]
    buses = _by_name(case, "bus_array")
    assert "active" not in buses["n3"]
    root = f"n{bd.OPT_UID + 3}"  # node 3 has no load at stage 1
    assert buses[root]["reference_voltage"] == 1.05
    assert lines["opt3"]["bus_a"] == root and lines["opt3"]["switchable"]
    assert "opt1" not in lines
    assert buses["n4"]["reference_voltage"] == 1.05
    ucs = {u["name"]: u["expression"] for u in case["system"]["user_constraint_array"]}
    assert "for(stage = 2, block = 3)" in ucs["one_option_l3"]
    assert "generator('s4_A1').capainst" in ucs["one_transformer_s4"]
    model = case["options"]["model_options"]
    assert model["network_model"] == "lindistflow"
    assert model["ldf_radiality"] is True


def test_build_switch_emulation(colours: bd.DepData) -> None:
    kinds = bd.classify(colours)
    case = bd.build(colours, kinds, vband=(0.9, 1.1), alternatives=1)
    lines = _by_name(case, "line_array")
    buses = _by_name(case, "bus_array")
    # branch 3 (2-3, new, switchable): 2-x3 candidate + x3-3 switch
    aux = f"n{bd.AUX_UID + 3}"
    assert lines["l3_A1"]["bus_b"] == aux
    assert lines["sw3"] == {
        **lines["sw3"],
        "bus_a": aux,
        "bus_b": "n3",
        "switchable": True,
        "tmax_ab": 2.0,
    }
    assert buses[aux]["vmin_pu"] == 0.9
    assert "l3_A2" not in lines  # alternatives=1
    assert "one_option_l3" not in json.dumps(case)
    # branch 1 (fixed, switchable): switchable in place, no auxiliary bus
    assert lines["l1"]["switchable"] is True
    assert "sw1" not in lines
    # branch 5 (new, not switchable): plain candidate
    assert lines["l5_A1"]["bus_b"] == "n5"
    # prices per substation
    gens = _by_name(case, "generator_array")
    assert gens["s5_A1"]["gcost"][0] == pytest.approx([46.8, 64.8])


def test_build_switch_emulation_on_replaceable(ids: bd.DepData) -> None:
    case = bd.build(ids, bd.classify(ids))
    lines = _by_name(case, "line_array")
    aux = f"n{bd.AUX_UID + 2}"
    assert lines["l2"]["bus_b"] == aux
    assert lines["l2_A1"]["bus_b"] == aux
    assert lines["sw2"]["tmax_ab"] == 4.0  # largest of existing + options
    no_rad = bd.build(ids, bd.classify(ids), radiality=False)
    assert no_rad["options"]["model_options"]["ldf_radiality"] is False


def _write_stream(path: Path, rows: list[tuple[int, int, int, float]]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    text = ["scenario,stage,block,uid,value"]
    text += [f"1,{st},{b},{u},{v}" for st, b, u, v in rows]
    path.write_text("\n".join(text) + "\n", encoding="utf-8")


def _fake_output(case: dict[str, Any], out: Path) -> None:
    lines = _by_name(case, "line_array")
    gens = _by_name(case, "generator_array")
    _write_stream(
        out / "Line" / "capainst_sol.csv",
        [
            (1, 0, lines["l3_A1"]["uid"], 0.0),
            (2, 0, lines["l3_A1"]["uid"], 2.0),
            (1, 0, lines["l2_A1"]["uid"], 4.0),
            (2, 0, lines["l2_A1"]["uid"], 4.0),
        ],
    )
    _write_stream(
        out / "Generator" / "capainst_sol.csv",
        [(2, 0, gens["s5_A1"]["uid"], 2.0)],
    )
    _write_stream(
        out / "Generator" / "generation_sol.csv",
        [(1, 1, gens["s4"]["uid"], 1.0), (2, 4, gens["s5_A1"]["uid"], 2.0)],
    )
    _write_stream(out / "Demand" / "fail_sol.csv", [(2, 4, 1, 0.5)])


def test_summarize(ids: bd.DepData, tmp_path: Path) -> None:
    kinds = bd.classify(ids)
    case = bd.build(ids, kinds)
    _fake_output(case, tmp_path / "out")
    summ = bd.summarize(case, ids, tmp_path / "out")
    assert summ["plan"] == {"2-3": "A1-T2", "1-2": "A1-T1", "s5": "A1-T2"}
    disc = bd.discount_factors(0.1, 2)
    rr = bd.crf(0.1, 20)
    inv = rr * 20000 * 2.0 / 1.1 * sum(disc)  # replacement at T1
    inv += rr * 15000 * 1.5 / 1.1 * disc[1]  # new feeder at T2
    inv += (bd.crf(0.1, 50) * 140000 + bd.crf(0.1, 15) * 300000) / 1.1 * disc[1]
    assert summ["table"]["investment"] == pytest.approx(inv / 1e6)
    opex = 100 * sum(disc) + 350 * disc[1] + 1000 * disc[1]
    assert summ["table"]["operating_assets"] == pytest.approx(opex / 1e6)
    energy = 45.0 * 1.0 * 2000 * disc[0] + 63.0 * 2.0 * 6760 * disc[1]
    assert summ["table"]["operating_energy"] == pytest.approx(energy / 1e6)
    assert summ["unserved_mwh"] == pytest.approx(0.5 * 6760)
    assert bd.existing_opex(ids, kinds) == pytest.approx(800 * sum(disc) / 1e6)
    empty = bd.summarize(case, ids, tmp_path / "none")
    assert not empty["plan"] and empty["table"]["total"] == 0.0


def test_main_writes_and_summarizes(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    wb = _write(tmp_path / "w.xlsx")
    out = tmp_path / "case"
    assert bd.main([str(wb), "-o", str(out), "--name", "c", "--system", "24"]) == 0
    assert "2 stages x 2 levels" in capsys.readouterr().out
    case = json.loads((out / "c.json").read_text(encoding="utf-8"))
    _fake_output(case, tmp_path / "out")
    args = [str(wb), "-o", str(out), "--name", "c", "--system", "24"]
    assert bd.main([*args, "--summarize", str(tmp_path / "out")]) == 0
    text = capsys.readouterr().out
    assert "simplified (no reliability terms)" in text
    assert "Fig. 3 builds matched: 1 of" in text
    assert "unserved energy: 3380.000 MWh" in text
    assert (
        bd.main(
            [
                str(wb),
                "-o",
                str(out),
                "--summarize",
                str(tmp_path / "out"),
                "--name",
                "c",
            ]
        )
        == 0
    )
    assert "paper" not in capsys.readouterr().out


def test_main_existing_lists(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    wb = _write(tmp_path / "w.xlsx", style="colours")
    out = tmp_path / "case"
    args = [str(wb), "-o", str(out), "--existing", "1,2", "--replaceable", "all"]
    args += ["--vband", "0.9,1.1", "--no-radiality", "--no-switch-emulation"]
    assert bd.main(args) == 0
    assert "'replaceable': 2" in capsys.readouterr().out
    args = [str(wb), "-o", str(out), "--system", "54", "--replaceable", "2"]
    assert bd.main(args) == 0  # Fig. 2 existing set: ids 1-5 are in it
    assert "{'fixed': 4, 'replaceable': 1, 'new': 0}" in capsys.readouterr().out


def test_main_check_options(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    """--check-options prints the options and reads / writes nothing."""
    out = tmp_path / "out"
    with pytest.raises(SystemExit) as exc:
        bd.main([str(tmp_path / "missing.xlsx"), "-o", str(out), "--check-options"])
    assert exc.value.code == 0
    doc = json.loads(capsys.readouterr().out)
    assert doc["options"]["name"] == "dep"
    assert not out.exists()
