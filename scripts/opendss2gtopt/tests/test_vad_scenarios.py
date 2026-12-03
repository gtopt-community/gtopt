# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Climate / drought / fire scenario attributes (no downloads)."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import numpy as np
import pytest

from gtopt_shared.case_reader import TimeGrid
from gtopt_shared.testing.roundtrip import gtopt_binary
from opendss2gtopt import vad_scenarios as sc
from opendss2gtopt import vad_stochastic as vs

H = 8760.0


def _cs(link: str | None = "hydrology") -> sc.ClimateSet:
    return sc.ClimateSet(
        "climate",
        link,
        [
            sc.Realisation(
                "wet",
                0.6,
                link=2001,
                features={"spei12": 1.0, "fwi": 0.0},
                rules={"demand": {"*": 1.0}},
            ),
            sc.Realisation(
                "dry",
                0.3,
                link=1998,
                features={"spei12": -2.0, "fwi": 5.0},
                rules={
                    "demand": {"type:irrigation": 1.5, "*": 1.1},
                    "generator_profile": {"pmgd_*": 0.5},
                    "line_rating": {"l1": [[0.9, 0.0]]},
                },
            ),
            sc.Realisation(
                "hot",
                0.1,
                link=1998,
                keep=True,
                features={"spei12": -1.0, "fwi": 9.0},
                rules={"demand": {"d1": [[2.0, 1.0]]}},
            ),
        ],
    )


def test_load_climate(tmp_path: Path) -> None:
    f = tmp_path / "c.json"
    f.write_text(
        json.dumps(
            {
                "dimension": "weather",
                "link": "hydrology",
                "realisations": [
                    {
                        "name": "y1",
                        "probability": 2,
                        "hydrology": 1998,
                        "keep": True,
                        "features": {"t": 30},
                        "demand": {"*": 1.2},
                    }
                ],
            }
        )
    )
    cs = sc.load_climate(f)
    assert cs.dimension == "weather" and cs.link == "hydrology"
    r = cs.realisations[0]
    assert r.link == 1998 and r.keep and r.rules == {"demand": {"*": 1.2}}
    f.write_text(json.dumps({"realisations": []}))
    with pytest.raises(ValueError, match="no realisations"):
        sc.load_climate(f)


def test_joint_tree() -> None:
    cs = _cs()
    # linked: 1998 pairs with dry + hot (0.3 / 0.1), 2001 with wet, 2010 none
    tree = sc.joint_tree([0.5, 0.25, 0.25], ["1998", "2001", "2010"], cs)
    names = [t.name for t in tree]
    assert names == ["t1_dry", "t1_hot", "t2_wet", "t3"]
    probs = [t.probability for t in tree]
    assert probs == pytest.approx([0.375, 0.125, 0.25, 0.25])
    assert tree[3].weights == pytest.approx({0: 0.6, 1: 0.3, 2: 0.1})
    assert tree[1].keep
    prod = sc.joint_tree([0.5, 0.5], [None, None], _cs(None))
    assert len(prod) == 6
    assert sum(t.probability for t in prod) == pytest.approx(1.0)
    price = sc.joint_tree([0.5, 0.5], [None, None], cs, use_climate=False)
    assert [t.price for t in price] == [0, 1]
    clim = sc.joint_tree([0.5, 0.5], [None, None], cs, use_price=False)
    assert [t.price for t in clim] == [-1, -1, -1]
    mean = sc.joint_tree([1.0], [None], cs, use_price=False, use_climate=False)
    assert mean[0].price == -1 and len(mean) == 1
    assert sc.joint_tree([1.0], [None], None)[0].weights == {}


def _plan() -> dict[str, Any]:
    return {
        "options": {"model_options": {"demand_fail_cost": 100.0}},
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1.0}, {"uid": 2, "duration": 1.0}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 2}],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.5},
                {"uid": 2, "probability_factor": 0.5},
            ],
        },
        "system": {
            "demand_array": [
                {"uid": 1, "name": "d1", "lmax": 2.0},
                {"uid": 2, "name": "pump", "type": "irrigation", "lmax": [[1.0, 3.0]]},
                {"uid": 3, "name": "x", "type": "export", "lmax": 1.0},
            ],
            "generator_array": [{"uid": 1, "name": "pmgd_a"}],
            "generator_profile_array": [
                {
                    "uid": 1,
                    "name": "pa",
                    "generator": "pmgd_a",
                    "profile": [[[0.8, 0.6]]],
                },
                {
                    "uid": 2,
                    "name": "pb",
                    "generator": "other",
                    "profile": [[[1.0, 1.0]]],
                },
            ],
            "line_array": [
                {"uid": 1, "name": "l1", "tmax_ab": 10.0},
                {"uid": 2, "name": "l2", "tmax_ab": 5.0, "expcap": 1.0},
            ],
        },
    }


def test_apply_climate_and_offset() -> None:
    cs = _cs()
    scen = [
        sc.JointScenario("wet", 0.5, 0, {0: 1.0}),
        sc.JointScenario("dry", 0.5, 0, {1: 1.0}),
    ]
    pl = _plan()
    sc.apply_climate(pl, cs, scen, [2])
    dem = {d["name"]: d for d in pl["system"]["demand_array"]}
    assert dem["pump"]["lmax"] == [[1.5, 4.5]]
    assert dem["pump"]["capacity"] == 4.5
    prof = {p["name"]: p for p in pl["system"]["demand_profile_array"]}
    assert prof["pump_climate"]["profile"] == [
        [[pytest.approx(1 / 4.5), pytest.approx(3 / 4.5)]],
        [[pytest.approx(1.5 / 4.5), 1.0]],
    ]
    assert dem["d1"]["lmax"] == [[2.2, 2.2]]
    assert "x_climate" not in prof
    gp = {p["name"]: p for p in pl["system"]["generator_profile_array"]}
    assert gp["pa"]["profile"] == [[[0.8, 0.6]], [[0.4, 0.3]]]
    assert gp["pb"]["profile"] == [[[1.0, 1.0]]]
    lines = {ln["name"]: ln for ln in pl["system"]["line_array"]}
    span = lines["l1"]["dlr"]["critical_spans"][0]
    assert span["rating"] == [[[10.0, 10.0]], [[9.0, 0.0]]]
    assert "dlr" not in lines["l2"]
    # wet: pump forced gap 0.5 + 1.5, d1 0.2 + 0.2 -> (2 + 0.4) x 100 x 0.5
    off = sc.climate_offset(pl, [2], [1.0, 1.0])
    assert off == pytest.approx(0.5 * 100 * 2.4)
    with pytest.raises(ValueError, match="already has"):
        sc.apply_climate(pl, cs, scen, [2])


def test_multiplier_shapes() -> None:
    cs = _cs()
    scen = [sc.JointScenario("w", 1.0, 0, {0: 1.0})]
    assert sc.multipliers(cs, scen, "demand", {"name": "q"}, [2]) is not None
    assert sc.multipliers(cs, scen[:1], "line_rating", {"name": "zz"}, [2]) is None
    with pytest.raises(ValueError, match="multiplier row"):
        sc._flat([[1.0]], [2])  # pylint: disable=protected-access
    assert sc._flat([1.5], [2]).tolist() == [1.5, 1.5]  # pylint: disable=protected-access
    pl = _plan()
    pl["system"]["demand_array"] = [{"uid": 1, "name": "d0", "lmax": 0.0}]
    sc.apply_climate(pl, cs, [sc.JointScenario("d", 1.0, 0, {1: 1.0})], [2])
    assert "demand_profile_array" not in pl["system"]


def test_features() -> None:
    cs = _cs()
    scen = [
        sc.JointScenario("a", 0.5, 0, {0: 1.0}),
        sc.JointScenario("b", 0.5, 0, {2: 1.0}),
    ]
    f = sc.features(cs, scen)
    assert f.shape == (2, 2)
    assert f[1, 0] > f[0, 0]  # fwi of hot > wet (sorted: fwi, spei12)
    bare = sc.ClimateSet("c", None, [sc.Realisation("r", 1.0)])
    assert sc.features(bare, scen[:1]).shape == (1, 0)


# ── through vad_stochastic ─────────────────────────────────────────────


def _vad(lmax: float = 1.0) -> dict[str, Any]:
    return {
        "options": {
            "annual_discount_rate": 0.0,
            "output_format": "csv",
            "model_options": {"use_single_bus": True, "demand_fail_cost": 1e4},
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": H}],
            "stage_array": [
                {"uid": 1, "name": "y1_d", "first_block": 0, "count_block": 1}
            ],
        },
        "system": {
            "name": "vad",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {
                    "uid": 1,
                    "name": "source",
                    "bus": "b1",
                    "pmax": 1.0e4,
                    "gcost": 30.0,
                    "type": "import",
                },
                {
                    "uid": 2,
                    "name": "dg",
                    "bus": "b1",
                    "pmax": 5.0,
                    "gcost": 50.0,
                    "capacity": 0.0,
                    "expcap": 1.0,
                    "expmod": 5.0,
                    "annual_capcost": 15.0 * H,
                },
            ],
            "demand_array": [{"uid": 1, "name": "d1", "bus": "b1", "lmax": lmax}],
        },
    }


def _tp(lmp: list[list[float]], probs: list[float], hyd=None) -> vs.TransmissionPrices:
    pl = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": H}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [
                {
                    "uid": s + 1,
                    "probability_factor": p,
                    "hydrology": (hyd or [None] * 9)[s],
                }
                for s, p in enumerate(probs)
            ],
        }
    }
    return vs.TransmissionPrices(
        TimeGrid.from_planning(pl), {7: np.asarray(lmp)}, {"b7": 7}
    )


def _weather() -> sc.ClimateSet:
    return sc.ClimateSet(
        "weather",
        None,
        [
            sc.Realisation(
                "mild", 0.5, features={"t": 20.0}, rules={"demand": {"*": 1.0}}
            ),
            sc.Realisation(
                "hot", 0.5, features={"t": 35.0}, rules={"demand": {"*": 2.0}}
            ),
        ],
    )


def test_build_cases_stochasticity_and_risk() -> None:
    tp = _tp([[100.0], [20.0]], [0.5, 0.5], hyd=[1998, 2001])
    vad = _vad()
    for st, n in (("price", 2), ("climate", 2), ("joint", 4)):
        det, sto, info = vs.build_cases(
            vad, tp, {"source": "b7"}, climate=_weather(), stochasticity=st
        )
        assert len(sto["simulation"]["scenario_array"]) == n, st
        assert info["stochasticity"] == st
        assert det["system"]["demand_array"][0]["lmax"] == [[1.5]]
    _, sto, info = vs.build_cases(
        vad,
        tp,
        {"source": "b7"},
        climate=_weather(),
        k=2,
        risk={"risk_measure": "cvar", "cvar_alpha": 0.9},
    )
    assert len(info["scenarios"]) == 2
    assert any("hot" in n for n in info["scenarios"])  # the extreme is kept
    assert sto["options"]["model_options"]["risk_measure"] == "cvar"
    with pytest.raises(ValueError, match="stochasticity"):
        vs.build_cases(vad, tp, {"source": "b7"}, stochasticity="nope")


def test_reduce_keep_first() -> None:
    prof = np.asarray([[0.0], [1.0], [2.0], [3.0]])
    med, _ = vs.reduce_scenarios(prof, [0.25] * 4, 2, keep=[1, 1])
    assert med[0] == 1 and len(med) == 2


def test_cli_with_climate(tmp_path: Path) -> None:
    out = tmp_path / "t"
    (out / "Bus").mkdir(parents=True)
    tpl = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": H}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.5},
                {"uid": 2, "probability_factor": 0.5},
            ],
        },
        "system": {"bus_array": [{"uid": 7, "name": "b7"}]},
    }
    (out / "planning.json").write_text(json.dumps(tpl))
    (out / "Bus" / "balance_dual_s0_p0.csv").write_text(
        "scenario,stage,block,uid,value\n1,1,1,7,100\n2,1,1,7,20\n"
    )
    vpath = tmp_path / "vad.json"
    vpath.write_text(json.dumps(_vad()))
    cpath = tmp_path / "c.json"
    cpath.write_text(
        json.dumps(
            {
                "realisations": [
                    {"name": "mild", "probability": 0.5, "demand": {"*": 1.0}},
                    {"name": "hot", "probability": 0.5, "demand": {"*": 2.0}},
                ]
            }
        )
    )
    rc = vs.main(
        [str(vpath), str(out), "--bus", "b7", "-o", str(tmp_path / "o"),
         "--write-only", "--climate", str(cpath),
         "--stochasticity", "price,climate,joint", "--risk", "cvar",
         "--cvar-alpha", "0.8", "--cvar-weight", "0.3"]
    )  # fmt: skip
    assert rc == 0
    got = sorted(p.name for p in (tmp_path / "o").glob("*.json"))
    assert "joint_k4_stochastic.json" in got and "climate_k2_mean.json" in got
    sto = json.loads((tmp_path / "o" / "joint_k4_stochastic.json").read_text())
    assert sto["options"]["model_options"]["cvar_weight"] == 0.3


BIN = gtopt_binary()


@pytest.mark.skipif(not BIN, reason="gtopt binary not available")
def test_weather_vss_evpi(tmp_path: Path) -> None:
    """1 or 2 MW load (p = 1/2), import 100, DG 50 + 15/h per MW.

    RP: x = 2, 30 + 0.5 x 50 + 0.5 x 100 = 105 H.  EV (1.5 MW): x = 1.5,
    EEV = 22.5 + 0.5 x 50 + 0.5 (75 + 50) = 110 H, VSS = 5 H.
    WS = 0.5 (65) + 0.5 (130) = 97.5 H, EVPI = 7.5 H.
    """
    from opendss2gtopt.vad_decomp_run import GtoptRunner  # noqa: PLC0415

    tp = _tp([[100.0]], [1.0])
    det, sto, _ = vs.build_cases(
        _vad(), tp, {"source": "b7"}, climate=_weather(), stochasticity="climate"
    )
    runner = GtoptRunner(binary=str(BIN), workdir=tmp_path, solver="highs")

    def solve(pl: dict[str, Any], tag: str) -> tuple[float, Path, float]:
        s = runner(pl, tag, False)
        return s.obj, s.out, s.seconds

    r = vs.evaluate(det, sto, solve)
    assert r["rp"]["plan"]["generator_array:dg"] == pytest.approx([2.0])
    assert r["rp"]["total"] == pytest.approx(105 * H, rel=1e-6)
    assert r["ev"]["total"] == pytest.approx(97.5 * H, rel=1e-6)
    assert r["eev"]["total"] == pytest.approx(110 * H, abs=1.0)  # pin tolerance
    assert r["vss"] == pytest.approx(5 * H, abs=1.0)  # offset, pin tolerance
    assert r["ws"] == pytest.approx(97.5 * H, rel=1e-6)
    assert r["evpi"] == pytest.approx(7.5 * H, abs=1.0)


def _manifest(tmp_path: Path) -> Path:
    d = tmp_path / "W"
    d.mkdir()
    (d / "weather_manifest.json").write_text(
        json.dumps(
            {
                "manifest_id": "abc",
                "scenarios": [
                    {"uid": 1, "name": "w1998", "weather_year": 1998,
                     "hydrology_year": 1998, "probability": 0.5},
                    {"uid": 2, "name": "w1999", "weather_year": 1999,
                     "hydrology_year": None, "probability": 0.5},
                ],
            }
        )
    )  # fmt: skip
    return d


def test_manifest(tmp_path: Path) -> None:
    d = _manifest(tmp_path)
    man = sc.load_manifest(d)
    rules: dict[str, dict[str, Any]] = {
        "1": {"keep": True, "demand": {"*": 2.0}, "features": {"t": 40}},
        "1999": {"demand": {"*": 1.0}},
        "default": {"demand": {"*": 0.5}},
    }
    cs = sc.climate_from_manifest(man, rules)
    assert [r.name for r in cs.realisations] == ["w1998", "w1999"]
    assert [r.link for r in cs.realisations] == [1998, 1999]
    assert cs.realisations[0].keep and cs.realisations[0].features == {"t": 40.0}
    assert cs.realisations[1].rules == {"demand": {"*": 1.0}}
    assert sc.climate_from_manifest(man).realisations[0].rules == {}
    assert sc.manifest_links(man, [2, 1, 3]) == [1999, 1998, None]
    # joint: uid 1 <-> w1998, uid 2 <-> w1999 (same year), no product
    tree = sc.joint_tree([0.5, 0.5], [1998, 1999], cs)
    assert [t.name for t in tree] == ["t1_w1998", "t2_w1999"]
    (tmp_path / "e.json").write_text(json.dumps({"scenarios": []}))
    with pytest.raises(ValueError, match="no scenarios"):
        sc.load_manifest(tmp_path / "e.json")


def test_cli_with_manifest(tmp_path: Path) -> None:
    out = tmp_path / "t"
    (out / "Bus").mkdir(parents=True)
    tpl = {
        "simulation": {
            "block_array": [{"uid": 1, "duration": H}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [
                {"uid": 1, "probability_factor": 0.5},
                {"uid": 2, "probability_factor": 0.5},
            ],
        },
        "system": {"bus_array": [{"uid": 7, "name": "b7"}]},
    }
    (out / "planning.json").write_text(json.dumps(tpl))
    (out / "Bus" / "balance_dual_s0_p0.csv").write_text(
        "scenario,stage,block,uid,value\n1,1,1,7,100\n2,1,1,7,20\n"
    )
    vpath = tmp_path / "vad.json"
    vpath.write_text(json.dumps(_vad()))
    rpath = tmp_path / "rules.json"
    rpath.write_text(json.dumps({"w1998": {"demand": {"*": 2.0}}}))
    rc = vs.main(
        [str(vpath), str(out), "--bus", "b7", "-o", str(tmp_path / "o"),
         "--write-only", "--manifest", str(_manifest(tmp_path)),
         "--climate-rules", str(rpath)]
    )  # fmt: skip
    assert rc == 0
    sto = json.loads((tmp_path / "o" / "joint_k2_stochastic.json").read_text())
    names = [s["name"] for s in sto["simulation"]["scenario_array"]]
    assert names == ["t1_w1998", "t2_w1999"]
