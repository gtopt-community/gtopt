# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Stochastic VAD on transmission price scenarios (no downloads)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt import vad_stochastic as vs

H = 8760.0


def _tplan(
    durations: list[list[float]], probs: list[float] | None = None
) -> dict[str, Any]:
    """A transmission planning: one stage per row of block durations."""
    blocks: list[dict[str, Any]] = []
    stages: list[dict[str, Any]] = []
    for k, row in enumerate(durations):
        stages.append(
            {"uid": k + 1, "first_block": len(blocks), "count_block": len(row)}
        )
        n0 = len(blocks)
        blocks += [{"uid": n0 + j + 1, "duration": d} for j, d in enumerate(row)]
    probs = probs or [1.0]
    return {
        "simulation": {
            "block_array": blocks,
            "stage_array": stages,
            "scenario_array": [
                {"uid": s + 1, "probability_factor": p} for s, p in enumerate(probs)
            ],
        },
        "system": {"bus_array": [{"uid": 7, "name": "b7"}]},
    }


def _tp(durations: list[list[float]], lmp: list[list[float]], probs=None):
    pl = _tplan(durations, probs)
    return vs.TransmissionPrices(
        grid=TimeGrid.from_planning(pl),
        lmp={7: np.asarray(lmp, dtype=float)},
        bus_uid={"b7": 7},
    )


def _vad(
    stages: list[tuple[str, list[float]]], loads: list[list[float]] | None = None
) -> dict[str, Any]:
    """A VAD planning: stages ``(name, block durations)``; one demand."""
    blocks: list[dict[str, Any]] = []
    st: list[dict[str, Any]] = []
    for k, (name, row) in enumerate(stages):
        st.append(
            {
                "uid": k + 1,
                "name": name,
                "first_block": len(blocks),
                "count_block": len(row),
            }
        )
        n0 = len(blocks)
        blocks += [{"uid": n0 + j + 1, "duration": d} for j, d in enumerate(row)]
    lmax: Any = loads if loads is not None else 1.0
    return {
        "options": {"annual_discount_rate": 0.0},
        "simulation": {"block_array": blocks, "stage_array": st},
        "system": {
            "name": "vad",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "source",
                    "bus": "b1",
                    "pmin": -1.0e4,
                    "pmax": 1.0e4,
                    "gcost": 30.0,
                    "type": "import",
                },
            ],
            "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": lmax}],
        },
    }


# ── time alignment ──────────────────────────────────────────────────────


def test_index_mode() -> None:
    tp = _tp([[1.0, 1.0]], [[5.0, 6.0], [7.0, 8.0]], [0.25, 0.75])
    vg = vs.vad_grid(_vad([("peak", [1.0, 1.0])]))
    assert vs.pick_mode(tp, vg, "auto") == "index"
    out = vs.map_prices(tp, tp.of("b7"), vg)
    assert out.tolist() == [[5.0, 6.0], [7.0, 8.0]]
    assert tp.probabilities.sum() == pytest.approx(1.0)
    vg2 = vs.vad_grid(_vad([("peak", [1.0])]))
    with pytest.raises(ValueError, match="index mode"):
        vs.map_prices(tp, tp.of(7), vg2, mode="index")


def test_hour_mode_folds_days() -> None:
    lmp = [[float(h % 24) + (24.0 if h >= 24 else 0.0) for h in range(48)]]
    tp = _tp([[1.0] * 48], lmp)
    vg = vs.vad_grid(_vad([("wd", [200.0] * 24), ("we", [165.0] * 24)]))
    assert vs.pick_mode(tp, vg, "auto") == "hour"
    out = vs.map_prices(tp, tp.of("b7"), vg)
    # hour h of both days: mean of h and h + 24
    assert out[0, :24].tolist() == pytest.approx([h + 12.0 for h in range(24)])
    assert out[0, 24:].tolist() == pytest.approx(out[0, :24].tolist())


def test_rank_mode_keeps_the_mean() -> None:
    tp = _tp([[2000.0, 6760.0]], [[100.0, 20.0]])
    vad = _vad([("d", [1.0, 1.0, 1.0, 1.0])], loads=[[1.0, 4.0, 2.0, 3.0]])
    vg = vs.vad_grid(vad)
    assert vs.pick_mode(tp, vg, "auto") == "rank"
    out = vs.map_prices(tp, tp.of("b7"), vg)[0]
    f = 2000.0 / H
    assert out[1] == pytest.approx((f * 100 + (0.25 - f) * 20) / 0.25)
    assert out[0] == pytest.approx(20.0)
    assert out.mean() == pytest.approx((2000 * 100 + 6760 * 20) / H)
    assert out[1] >= out[3] >= out[2] >= out[0]


def test_mean_mode_and_years() -> None:
    tp = _tp([[H], [H]], [[10.0, 30.0]])
    vad = _vad([("y1_d", [365.0]), ("y2_d", [365.0]), ("y3_d", [365.0])])
    vg = vs.vad_grid(vad)
    assert vg.year == [0, 1, 2]
    out = vs.map_prices(tp, tp.of("b7"), vg, mode="mean")
    assert out[0].tolist() == [10.0, 30.0, 30.0]  # year 3 holds the last
    out = vs.map_prices(tp, tp.of("b7"), vg, mode="mean", year_offset=1)
    assert out[0].tolist() == [30.0, 30.0, 30.0]
    with pytest.raises(ValueError, match="unknown mode"):
        vs.pick_mode(tp, vg, "bogus")


def test_year_overlap_weights_monthly_stages() -> None:
    # 24 monthly stages over two years: year 1 = the first 12
    tp = _tp([[H / 12]] * 24, [[1.0] * 12 + [3.0] * 12])
    w0 = vs._year_weights(tp, 0)  # pylint: disable=protected-access
    assert w0[:12].sum() == pytest.approx(H)
    assert w0[12:].sum() == pytest.approx(0.0)
    short = _tp([[100.0]], [[4.0]])
    assert vs._year_weights(short, 0).tolist() == [100.0]  # pylint: disable=protected-access


def test_missing_bus_and_probabilities() -> None:
    tp = _tp([[1.0]], [[1.0]], [2.0])
    assert tp.probabilities.tolist() == [1.0]
    with pytest.raises(KeyError, match="no balance dual"):
        tp.of("nope")
    with pytest.raises(KeyError):
        tp.of(99)
    bad = _tp([[1.0]], [[1.0]], [0.0])
    with pytest.raises(ValueError, match="sum to 0"):
        _ = bad.probabilities


# ── reduction ───────────────────────────────────────────────────────────


def test_reduce_keeps_extremes() -> None:
    prof = np.asarray([[1.0, 1.0], [1.1, 1.0], [5.0, 5.0], [0.0, 0.0], [1.0, 1.2]])
    probs = [0.3, 0.3, 0.05, 0.05, 0.3]
    med, p = vs.reduce_scenarios(prof, probs, 3)
    assert 2 in med and 3 in med  # the hottest and the coldest
    assert sum(p) == pytest.approx(1.0)
    med1, p1 = vs.reduce_scenarios(prof, probs, 1)
    assert med1 in ([0], [1], [4]) and p1 == pytest.approx([1.0])
    medall, _ = vs.reduce_scenarios(prof, probs, 9)
    assert medall == [0, 1, 2, 3, 4]
    with pytest.raises(ValueError):
        vs.reduce_scenarios(prof, probs, 0)


# ── case building ───────────────────────────────────────────────────────


def test_stochastic_case_structure() -> None:
    vad = _vad([("d", [1.0, 1.0])])
    vad["system"]["generator_profile_array"] = [
        {"uid": 1, "name": "pv", "generator": "source", "profile": [[[0.5, 0.6]]]}
    ]
    prices = {"source": np.asarray([[10.0, 11.0], [20.0, 21.0]])}
    pl = vs.stochastic_case(vad, prices, [1.0, 3.0], export_cap=2.0)
    sc = pl["simulation"]["scenario_array"]
    assert [s["probability_factor"] for s in sc] == [0.25, 0.75]
    gens = {g["name"]: g for g in pl["system"]["generator_array"]}
    assert set(gens) == {"source_s1", "source_s2"}
    assert gens["source_s2"]["gcost"] == [[20.0, 21.0]]
    assert gens["source_s1"]["pmin"] == 0.0
    prof = {p["name"]: p for p in pl["system"]["generator_profile_array"]}
    assert prof["source_s2_gate"]["profile"] == [[[0.0, 0.0]], [[1.0, 1.0]]]
    assert prof["pv"]["profile"] == [[[0.5, 0.6]], [[0.5, 0.6]]]
    exp = [d for d in pl["system"]["demand_array"] if d.get("type") == "export"]
    assert len(exp) == 2 and len(pl["system"]["demand_profile_array"]) == 2
    # offset = sum_k sum_b d_b fcost_k lmax (probabilities sum to 1)
    assert vs.export_offset(pl) == pytest.approx(2.0 * (10 + 11 + 20 + 21))
    det = vs.stochastic_case(vad, {"source": prices["source"][:1]}, [1.0])
    assert [g["name"] for g in det["system"]["generator_array"]] == ["source"]
    assert "generator_profile_array" in det["system"]
    assert "demand_profile_array" not in det["system"]
    with pytest.raises(ValueError, match="shape"):
        vs.stochastic_case(vad, {"source": np.zeros((1, 5))}, [1.0])
    with pytest.raises(KeyError):
        vs.stochastic_case(vad, {"nope": np.zeros((1, 2))}, [1.0])


def test_stochastic_case_replaces_the_converter_export_sink() -> None:
    """the converter's static sink_price sink (list lmax) at the
    boundary bus is dropped; a sink elsewhere stays and adds no offset."""
    vad = _vad([("d", [1.0, 1.0])])
    vad["system"]["generator_array"][0]["pmin"] = 0.0
    dems = vad["system"]["demand_array"]
    dems.append(
        {
            "uid": 9,
            "name": "source_export",
            "type": "export",
            "bus": "b1",
            "lmax": [[3.0, 3.0]],
            "sink_price": 50.0,
        }
    )
    dems.append({**dems[-1], "uid": 10, "name": "other_sink", "bus": "b2"})
    prices = {"source": np.asarray([[10.0, 11.0], [20.0, 21.0]])}
    pl = vs.stochastic_case(vad, prices, [1.0, 1.0], export_cap=2.0)
    names = [d["name"] for d in pl["system"]["demand_array"]]
    assert "source_export" not in names and "other_sink" in names
    assert "source_s1_export" in names and "source_s2_export" in names
    # only the per-scenario fcost exports carry the constant
    assert vs.export_offset(pl) == pytest.approx(2.0 * (10 + 11 + 20 + 21))
    off = vs.stochastic_case(vad, prices, [1.0, 1.0])
    assert [d["name"] for d in off["system"]["demand_array"]] == [
        n for n in names if not n.endswith(("_s1_export", "_s2_export"))
    ]
    assert vs.export_offset(off) == pytest.approx(0.0)
    one = vs.single_scenario(pl, 1)
    assert one["simulation"]["scenario_array"][0]["probability_factor"] == 1.0
    prof1 = {p["name"]: p for p in one["system"]["generator_profile_array"]}
    assert prof1["source_s2_gate"]["profile"] == [[[1.0, 1.0]]]


def test_broadcast_rejects_files() -> None:
    system = {"generator_profile_array": [{"name": "p", "profile": "pv.parquet"}]}
    with pytest.raises(ValueError, match="file-backed"):
        vs.broadcast_scenarios(system, 2)


def test_pin_plan_and_discount() -> None:
    vad = _vad([("y1_d", [365.0]), ("y2_d", [365.0])])
    vad["simulation"]["annual_discount_rate"] = 0.1
    vad["simulation"]["stage_array"][1]["discount_factor"] = 0.5
    disc = vs.stage_discount(vad)
    assert disc[0] == 1.0
    assert disc[1] == pytest.approx(1.1 ** (-365 / H) * 0.5)
    pl = vs.pin_plan(vad, {"line_array:l1": [0.0, 2.5]})
    exprs = [u["expression"] for u in pl["system"]["user_constraint_array"]]
    assert len(exprs) == 4
    assert exprs[2].startswith("line('l1').capainst <= 2.500006003")
    assert "for(stage = 2, block = 2)" in exprs[2]


def test_read_transmission_and_cli(tmp_path: Path) -> None:
    out = tmp_path / "t"
    (out / "Bus").mkdir(parents=True)
    tpl = _tplan([[1.0, 1.0]], [0.5, 0.5])
    (out / "planning.json").write_text(json.dumps(tpl), encoding="utf-8")
    rows = ["scenario,stage,block,uid,value"]
    for s, vals in ((1, (10, 20)), (2, (30, 40))):
        rows += [f"{s},1,{b + 1},7,{v}" for b, v in enumerate(vals)]
    (out / "Bus" / "balance_dual_s0_p0.csv").write_text("\n".join(rows) + "\n")
    tp = vs.read_transmission(out)
    assert tp.of("b7").tolist() == [[10.0, 20.0], [30.0, 40.0]]
    (tmp_path / "empty").mkdir()
    with pytest.raises(ValueError, match="balance_dual"):
        vs.read_transmission(tmp_path / "empty", tpl)
    vad = _vad([("peak", [1.0, 1.0])])
    vpath = tmp_path / "vad.json"
    vpath.write_text(json.dumps(vad), encoding="utf-8")
    mpath = tmp_path / "map.csv"
    mpath.write_text("vad_generator,transmission_bus\nsource,b7\n")
    assert vs.read_map(mpath) == {"source": "b7"}
    (tmp_path / "bad.csv").write_text("# nothing\n")
    with pytest.raises(ValueError, match="empty"):
        vs.read_map(tmp_path / "bad.csv")
    rc = vs.main(
        [str(vpath), str(out), "--map", str(mpath), "-o", str(tmp_path / "o"),
         "--write-only", "--scenarios", "1,2"]
    )  # fmt: skip
    assert rc == 0
    mean = json.loads((tmp_path / "o" / "price_k1_mean.json").read_text())
    assert mean["system"]["generator_array"][0]["gcost"] == [[10.0, 20.0]]
    mean2 = json.loads((tmp_path / "o" / "price_k2_mean.json").read_text())
    assert mean2["system"]["generator_array"][0]["gcost"] == [[20.0, 30.0]]
    sto = json.loads((tmp_path / "o" / "price_k2_stochastic.json").read_text())
    assert len(sto["simulation"]["scenario_array"]) == 2
    rc = vs.main(
        [str(vpath), str(out), "--bus", "b7", "-o", str(tmp_path / "o2"),
         "--write-only", "--transmission-planning", str(out / "planning.json")]
    )  # fmt: skip
    assert rc == 0
    assert vs.main([str(vpath), str(out), "-o", str(tmp_path / "o3")]) == 2
    vad["system"]["generator_array"][0]["type"] = "thermal"
    vpath.write_text(json.dumps(vad), encoding="utf-8")
    assert (
        vs.main([str(vpath), str(out), "--bus", "b7", "-o", str(tmp_path / "o4")]) == 2
    )


# ── the analytic two-scenario case ──────────────────────────────────────
#
# 1 MW load, one year.  Import at 20 or 100 USD/MWh (p = 1/2 each, mean
# 60); a 1 MW local DG costs 50 USD/MWh to run and 15 USD/MWh-year to
# build.  Mean price: DG saves 10 < 15, not built.  Stochastic: it runs
# only in the 100 scenario and saves 0.5 x 50 = 25 > 15, built.
#   RP = H(15 + 0.5 x 20 + 0.5 x 50) = 50 H,  EV plan: none, EEV = 60 H
#   WS = 0.5 (20 H) + 0.5 (65 H) = 42.5 H,  VSS = 10 H,  EVPI = 7.5 H


def _analytic() -> tuple[dict[str, Any], dict[str, Any]]:
    vad = _vad([("y1_d", [H])])
    vad["system"]["generator_array"].append(
        {
            "uid": 2,
            "name": "dg",
            "bus": "b1",
            "pmax": 1.0,
            "gcost": 50.0,
            "capacity": 0.0,
            "expcap": 1.0,
            "expmod": 1.0,
            "annual_capcost": 15.0 * H,
        }
    )
    vad["options"]["model_options"] = {"use_single_bus": True, "demand_fail_cost": 1e4}
    vad["options"]["output_format"] = "csv"
    tp = _tp([[H]], [[20.0], [100.0]], [0.5, 0.5])
    det, sto, info = vs.build_cases(vad, tp, {"source": "b7"})
    assert info["mode"] == "index"
    assert info["mean_price"]["source"] == pytest.approx(60.0)
    return det, sto


def test_analytic_cases_built() -> None:
    det, sto = _analytic()
    assert det["system"]["generator_array"][0]["gcost"] == [[60.0]]
    assert len(sto["simulation"]["scenario_array"]) == 2


def test_evaluate_with_a_fake_solver(tmp_path: Path) -> None:
    det, sto = _analytic()
    calls: list[str] = []

    def solve(pl: dict[str, Any], tag: str) -> tuple[float, Path, float]:
        calls.append(tag)
        d = tmp_path / tag
        d.mkdir()
        return 1.0, d, 0.1

    r = vs.evaluate(det, sto, solve, tag="x_")
    assert calls == ["x_rp", "x_ev", "x_eev", "x_ws1", "x_ws2"]
    assert r["vss"] == 0.0 and r["evpi"] == 0.0 and r["scenarios"] == 2


BIN = gtopt_binary()


@pytest.mark.skipif(not BIN, reason="gtopt binary not available")
def test_analytic_vss_evpi(tmp_path: Path) -> None:
    from opendss2gtopt.vad_decomp_run import GtoptRunner  # noqa: PLC0415

    det, sto = _analytic()
    runner = GtoptRunner(binary=str(BIN), workdir=tmp_path, solver="highs")

    def solve(pl: dict[str, Any], tag: str) -> tuple[float, Path, float]:
        s = runner(pl, tag, False)
        return s.obj, s.out, s.seconds

    r = vs.evaluate(det, sto, solve)
    assert r["rp"]["total"] == pytest.approx(50 * H, rel=1e-6)
    assert r["rp"]["investment"] == pytest.approx(15 * H, rel=1e-6)
    assert r["rp"]["plan"]["generator_array:dg"] == pytest.approx([1.0])
    assert r["ev"]["plan"]["generator_array:dg"] == pytest.approx([0.0], abs=1e-9)
    assert r["eev"]["total"] == pytest.approx(60 * H, abs=1.0)  # pin tolerance
    assert r["vss"] == pytest.approx(10 * H, abs=1.0)  # pin tolerance
    assert r["ws"] == pytest.approx(42.5 * H, rel=1e-6)
    assert r["evpi"] == pytest.approx(7.5 * H, rel=1e-6)
