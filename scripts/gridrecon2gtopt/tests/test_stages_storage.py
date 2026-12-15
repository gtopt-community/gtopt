# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Chronological / per-period blocks, multi-stage cases, reservoirs and
batteries (all synthetic)."""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pandas as pd
import pyarrow.parquet as pq
import pytest

from gridrecon2gtopt.__main__ import main
from gridrecon2gtopt.blocks import (
    chronological_blocks,
    period_blocks,
    representative_blocks,
)
from gridrecon2gtopt.build import (
    StudyConfig,
    battery_array,
    build,
    externalize,
    hydro_arrays,
    write,
)
from gridrecon2gtopt.case import stage_array, stage_split
from gridrecon2gtopt.tests.test_build_cli import _write_inputs


def _hourly(n: int = 24 * 60, seed: int = 3) -> pd.DataFrame:
    rng = np.random.default_rng(seed)
    t = np.arange(n)
    return pd.DataFrame(
        {
            "demand": 0.6 + 0.2 * np.sin(t / 24 * 2 * np.pi) + 0.02 * rng.random(n),
            "wind": rng.random(n),
            "inflow": np.repeat(rng.random(n // 24 + 1) * 10, 24)[:n],
        },
        index=pd.date_range("2024-01-01", periods=n, freq="h"),
    )


# -- chronological blocks --------------------------------------------------


def test_chronological_blocks_are_consecutive_and_keep_energy() -> None:
    h = _hourly()
    bt = chronological_blocks(h, 10)
    assert len(bt) == 12  # 10 segments + peak + minimum
    assert list(bt["start"]) == sorted(bt["start"])
    assert (bt["start"] + bt["hours"]).iloc[:-1].tolist() == bt["start"].iloc[
        1:
    ].tolist()
    assert bt["hours"].sum() == len(h)
    for c in h.columns:
        assert (bt["hours"] * bt[c]).sum() == pytest.approx(h[c].sum())
    peak = bt[bt["block"].str.endswith("max_demand")].iloc[0]
    low = bt[bt["block"].str.endswith("min_demand")].iloc[0]
    assert peak["hours"] == 1.0 and peak["start"] == int(np.argmax(h["demand"]))
    assert low["hours"] == 1.0 and low["start"] == int(np.argmin(h["demand"]))
    assert peak["demand"] == pytest.approx(h["demand"].max())


def test_chronological_blocks_features_and_limits() -> None:
    h = _hourly(24 * 10)
    a = chronological_blocks(h, 5, features=["demand"])
    b = chronological_blocks(h, 5, features=["wind"])
    assert len(a) == len(b) == 7
    assert list(a["hours"]) != list(b["hours"])  # features drive the cuts
    # k = number of hours between extremes: nothing merges
    full = chronological_blocks(h, len(h) - 2)
    assert (full["hours"] == 1.0).all()
    with pytest.raises(ValueError, match="runs between"):
        chronological_blocks(h, 1)  # 3 runs around the two extremes
    # a constant column (zero spread) and repeated extremes are fine
    c = h.assign(wind=0.5)
    two = chronological_blocks(c, 3, extremes=("demand", "demand"))
    assert two["hours"].sum() == len(h)


def test_period_blocks_per_month() -> None:
    h = _hourly(24 * 60)  # January + February 2024
    for method in ("kmeans", "chrono"):
        bt = period_blocks(h.reset_index(drop=True), h.index.month, 6, method=method)
        assert list(bt["stage"].unique()) == [1, 2]
        assert bt.groupby("stage")["hours"].sum().tolist() == [744.0, 696.0]
        assert bt["block"].str.match(r"s0[12]_").all()
        assert not bt["block"].duplicated().any()
        for c in h.columns:
            assert (bt["hours"] * bt[c]).sum() == pytest.approx(h[c].sum())
        jan = h[h.index.month == 1]
        top = bt[(bt["stage"] == 1) & bt["block"].str.endswith("max_demand")]
        assert top["demand"].iloc[0] == pytest.approx(jan["demand"].max())
    chrono = period_blocks(h.reset_index(drop=True), h.index.month, 6, method="chrono")
    assert chrono.loc[chrono["stage"] == 2, "start"].min() == 744


def test_period_blocks_errors() -> None:
    h = _hourly(48).reset_index(drop=True)
    with pytest.raises(ValueError, match="unknown block method"):
        period_blocks(h, [1] * 48, 2, method="x")
    with pytest.raises(ValueError, match="one label per hour"):
        period_blocks(h, [1] * 47, 2)
    with pytest.raises(ValueError, match="consecutive"):
        period_blocks(h, [1] * 12 + [2] * 24 + [1] * 12, 2, method="chrono")
    with pytest.raises(ValueError, match="only with method"):
        period_blocks(h, [1] * 48, 2, features=["demand"])


def test_period_blocks_one_period_is_the_annual_kmeans() -> None:
    h = _hourly(24 * 20).reset_index(drop=True)
    one = period_blocks(h, [1] * len(h), 5)
    ref = representative_blocks(h, 5)
    assert list(one["block"].str.removeprefix("s01_")) == list(ref["block"])
    assert np.allclose(one["hours"], ref["hours"])


# -- stages ------------------------------------------------------------------


def test_stage_split_and_stage_array() -> None:
    assert stage_split([1.0, 2.0], None) == [[1.0, 2.0]]
    assert stage_split([1.0, 2.0, 3.0], [1, 1, 2]) == [[1.0, 2.0], [3.0]]
    with pytest.raises(ValueError, match="block values"):
        stage_split([1.0], [1, 2])
    assert stage_array(None, 4) == [
        {"uid": 1, "first_block": 0, "count_block": 4, "active": 1}
    ]
    assert stage_array([1, 1, 2, 2, 2], 5) == [
        {"uid": 1, "first_block": 0, "count_block": 2, "active": 1},
        {"uid": 2, "first_block": 2, "count_block": 3, "active": 1},
    ]
    with pytest.raises(ValueError, match="consecutive"):
        stage_array([1, 2, 1], 3)


def _staged_config(tmp_path: Path) -> StudyConfig:
    cfg_path = _write_inputs(tmp_path)
    raw = json.loads(cfg_path.read_text(encoding="utf-8"))
    pd.DataFrame(
        {
            "stage": [1, 1, 2, 2, 2],
            "block": ["a1", "a2", "b1", "b2", "b3"],
            "hours": [10.0, 14.0, 5.0, 5.0, 14.0],
            "demand": [1.0, 0.5, 0.8, 0.4, 0.6],
            "pvcf": [0.0, 0.5, 0.2, 0.0, 0.4],
            "q": [3.0, 1.0, 2.0, 0.5, 1.5],
        }
    ).to_csv(tmp_path / "blocks.csv", index=False)
    raw.pop("blocks")
    raw["blocks_csv"] = "blocks.csv"
    raw["plants"][0]["profile"] = "pvcf"
    raw["plants"][1]["profile"] = "pvcf"  # ignored: reservoir plant
    raw["hydro_reservoirs"] = [
        {
            "name": "lake",
            "plant": "hydro",
            "production_factor": 0.5,
            "emax": 2.0,
            "inflow": "q",
            "turbine_fmax": 2.0,
            "spillway_cost": 0.01,
            "near": [-72.08, -45.58],
        }
    ]
    raw["batteries"] = [
        {"name": "bess", "bus": "UP", "pmax_charge": 1.0, "emax": 4.0},
        {"name": "plan", "bus": "SE", "status": "planned", "emax": 2.0},
    ]
    cfg_path.write_text(json.dumps(raw), encoding="utf-8")
    return StudyConfig.load(cfg_path, tmp_path)


def test_build_multi_stage_with_reservoir_and_battery(tmp_path: Path) -> None:
    cfg = _staged_config(tmp_path)
    res = build(cfg)
    sim = res.planning["simulation"]
    assert [s["count_block"] for s in sim["stage_array"]] == [2, 3]
    assert [b["duration"] for b in sim["block_array"]] == [10.0, 14.0, 5.0, 5.0, 14.0]
    s = res.planning["system"]
    d = s["demand_array"][0]
    assert [len(r) for r in d["lmax"]] == [2, 3]
    prof = s["generator_profile_array"]
    assert [p["generator"] for p in prof] == ["pv"]  # reservoir plant: no profile
    assert prof[0]["profile"] == [[[0.0, 0.5], [0.2, 0.0, 0.4]]]
    rsv = s["reservoir_array"][0]
    assert rsv["use_state_variable"] is False
    assert rsv["emax"] == 2.0 and rsv["lat"] == -45.58
    assert s["flow_array"][0]["discharge"] == [[[3.0, 1.0], [2.0, 0.5, 1.5]]]
    assert s["turbine_array"][0] == {
        "uid": 1,
        "name": "t_lake",
        "junction_a": "j_lake",
        "generator": "hydro",
        "production_factor": 0.5,
        "capacity": 2.0,
    }
    bats = s["battery_array"]
    assert [b["name"] for b in bats] == ["bess"]  # planned left out
    assert bats[0]["use_state_variable"] is False and bats[0]["daily_cycle"] is False
    assert "status" not in bats[0]
    write(res, tmp_path / "case", parquet=True)
    flow = pq.read_table(tmp_path / "case/synth/Flow/discharge.parquet").to_pandas()
    assert flow["stage"].tolist() == [1, 1, 2, 2, 2]
    assert flow["block"].tolist() == [1, 2, 3, 4, 5]
    assert flow["value"].tolist() == [3.0, 1.0, 2.0, 0.5, 1.5]
    lmax = pq.read_table(tmp_path / "case/synth/Demand/lmax.parquet").to_pandas()
    assert set(lmax["stage"]) == {1, 2} and lmax["block"].max() == 5
    planning = json.loads((tmp_path / "case/synth.json").read_text(encoding="utf-8"))
    assert planning["system"]["flow_array"][0]["discharge"] == "discharge"


def test_include_planned_and_cli_overrides(tmp_path: Path) -> None:
    cfg = _staged_config(tmp_path)
    cfg.include_planned = True
    names = [b["name"] for b in build(cfg).planning["system"]["battery_array"]]
    assert names == ["bess", "plan"]
    alt = tmp_path / "one_stage.csv"
    pd.DataFrame(
        {"block": ["x", "y"], "hours": [12.0, 12.0], "demand": [1.0, 0.5],
         "pvcf": [0.1, 0.2], "q": [1.0, 1.0]}
    ).to_csv(alt, index=False)  # fmt: skip
    out = tmp_path / "cli"
    rc = main(
        [
            "build",
            "--config",
            str(tmp_path / "cfg.json"),
            "--data-root",
            str(tmp_path),
            "--blocks-csv",
            alt.name,
            "--include-planned",
            "-o",
            str(out),
        ]
    )
    assert rc == 0
    planning = json.loads((out / "synth.json").read_text(encoding="utf-8"))
    assert len(planning["simulation"]["stage_array"]) == 1
    assert len(planning["system"]["battery_array"]) == 2


def test_hydro_and_battery_errors(tmp_path: Path) -> None:
    cfg = _staged_config(tmp_path)
    bt = pd.read_csv(tmp_path / "blocks.csv")
    gens = {"hydro", "pv"}
    base = dict(cfg.hydro_reservoirs[0])
    for bad, msg in (
        ({"plant": "nope"}, "unknown plant"),
        ({"inflow": "missing"}, "needs blocks_csv"),
        ({"emin": 3.0}, "emin < emax"),
    ):
        cfg.hydro_reservoirs = [{**base, **bad}]
        with pytest.raises(ValueError, match=msg):
            hydro_arrays(cfg, bt, gens)
    cfg.hydro_reservoirs = [base]
    with pytest.raises(ValueError, match="needs blocks_csv"):
        hydro_arrays(cfg, None, gens)
    with pytest.raises(ValueError, match="negative inflow"):
        hydro_arrays(cfg, bt.assign(q=-1.0), gens)
    # state-carrying reservoir with a start volume, no turbine cap, no geo
    cfg.geo = False
    cfg.hydro_reservoirs = [
        {**base, "cyclic": False, "eini": 1.5, "turbine_fmax": None, "near": None}
    ]
    out = hydro_arrays(cfg, bt, gens)
    assert out["reservoir_array"][0]["eini"] == 1.5
    assert "use_state_variable" not in out["reservoir_array"][0]
    assert "capacity" not in out["turbine_array"][0]
    assert "lat" not in out["junction_array"][0]
    cfg.hydro_reservoirs = []
    assert hydro_arrays(cfg, bt, gens) == {}
    cfg.batteries = [{"name": "b", "bus": "UP", "status": "maybe"}]
    with pytest.raises(ValueError, match="unknown status"):
        battery_array(cfg, {"UP"})
    cfg.batteries = [{"name": "b", "bus": "X"}]
    with pytest.raises(ValueError, match="unknown bus"):
        battery_array(cfg, {"UP"})
    cfg.batteries = [{"name": "b", "bus": "UP", "cyclic": False, "eini": 1.0}]
    assert battery_array(cfg, {"UP"}) == [
        {"uid": 1, "name": "b", "bus": "UP", "eini": 1.0}
    ]


def test_externalize_checks_stage_rows(tmp_path: Path) -> None:
    planning = {
        "options": {},
        "simulation": {"stage_array": [{"uid": 1}, {"uid": 2}]},
        "system": {
            "name": "x",
            "demand_array": [{"uid": 1, "name": "d", "lmax": [[1.0, 2.0]]}],
        },
    }
    with pytest.raises(ValueError, match="1 stage rows"):
        externalize(planning, tmp_path)


def test_duplicate_block_names(tmp_path: Path) -> None:
    cfg = _staged_config(tmp_path)
    pd.DataFrame(
        {"block": ["a", "a"], "hours": [1.0, 1.0], "demand": [1.0, 1.0],
         "pvcf": [0.0, 0.0], "q": [1.0, 1.0]}
    ).to_csv(tmp_path / "blocks.csv", index=False)  # fmt: skip
    with pytest.raises(ValueError, match="duplicate block"):
        build(cfg)


# -- blocks CLI ----------------------------------------------------------------


def test_cli_blocks(tmp_path: Path) -> None:
    h = _hourly(24 * 60)
    h.index.name = "time"
    src = tmp_path / "hourly.csv"
    h.to_csv(src)
    out = tmp_path / "b.csv"
    base = ["blocks", "--hourly", str(src), "-k", "4", "-o", str(out)]
    assert main(base) == 0
    km = pd.read_csv(out)
    assert "stage" not in km.columns and len(km) == 6
    assert main([*base, "--method", "chrono", "--features", "demand", "wind"]) == 0
    cy = pd.read_csv(out)
    assert "stage" not in cy.columns and not cy["block"].str.startswith("s01_").any()
    assert cy["start"].is_monotonic_increasing
    assert main([*base, "--method", "chrono", "--period", "month"]) == 0
    cm = pd.read_csv(out)
    assert cm.groupby("stage")["hours"].sum().tolist() == [744.0, 696.0]
    assert main([*base, "--period", "month", "--columns", "demand", "wind"]) == 0
    km2 = pd.read_csv(out)
    assert set(km2.columns) == {"stage", "block", "hours", "demand", "wind"}
    with pytest.raises(SystemExit, match="only with --method chrono"):
        main([*base, "--features", "demand"])


def test_spill_om_cost_default_config_and_flag(tmp_path: Path) -> None:
    """Flag > config ``spill_om_cost`` > converter default 0.1; spillway kept."""
    cfg = _staged_config(tmp_path)
    s = build(cfg).planning
    assert s["options"]["model_options"]["spill_om_cost"] == pytest.approx(0.1)
    assert s["system"]["reservoir_array"][0]["spillway_cost"] == 0.01
    cfg.spill_om_cost = 0.0
    assert build(cfg).planning["options"]["model_options"]["spill_om_cost"] == 0.0
    raw = json.loads((tmp_path / "cfg.json").read_text(encoding="utf-8"))
    raw["spill_om_cost"] = 0.5
    (tmp_path / "cfg.json").write_text(json.dumps(raw), encoding="utf-8")
    base = ["build", "--config", str(tmp_path / "cfg.json"), "--data-root"]
    for flags, expected in (([], 0.5), (["--spill-om-cost", "0"], 0.0)):
        out = tmp_path / f"cli{len(flags)}"
        assert main([*base, str(tmp_path), "-o", str(out), *flags]) == 0
        planning = json.loads((out / "synth.json").read_text(encoding="utf-8"))
        mo = planning["options"]["model_options"]
        assert mo["spill_om_cost"] == pytest.approx(expected)
