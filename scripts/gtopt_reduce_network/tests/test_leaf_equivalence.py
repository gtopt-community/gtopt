# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Equivalence certificate of the leaf elimination: full vs reduced solve.

Needs a gtopt with ``bus.vsq`` / ``generator.qgen`` in user constraints
(the pampl-bus-vsq-qgen work) and HiGHS; skipped unless
``GTOPT_BIN`` is set.

* lossless feeder (exact): the reduced case gives the same objective,
  the same voltages at the surviving junctions, and the recovered leaf
  voltages and branch flows equal the full solve's, with a binding leaf
  rating (``rating``) and a binding leaf voltage floor (``voltage``);
* lossy feeder under ``booked_expected``: the objective difference is
  bounded by the loss certificate (error energy x the highest marginal
  value of energy in the case, the curtailment cost).
"""

from __future__ import annotations

import csv
import os
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.output_reader import open_results

from gtopt_reduce_network._io import save_case
from gtopt_reduce_network._leaf_elimination import LeafConfig, eliminate_leaves
from gtopt_reduce_network._leaf_recover import recover_leaves
from gtopt_reduce_network.tests.leaf_cases import as_case, feeder, write_case

pytestmark = pytest.mark.integration

_FAIL_COST = 1000.0  # demand_fail_cost of the feeder [USD/MWh]


@pytest.fixture(name="gtopt_bin", scope="module")
def fixture_gtopt_bin() -> str:
    path = os.environ.get("GTOPT_BIN")
    if not path or not Path(path).exists():
        pytest.skip("GTOPT_BIN not set: leaf equivalence solves skipped")
    return path


def _solve(gtopt_bin: str, case_path: Path, out: Path) -> float:
    subprocess.run(
        [
            gtopt_bin,
            str(case_path),
            "--solver",
            "highs",
            "--set",
            f"output_directory={out}",
            # float64 results: the certificates compare at 1e-7, below
            # the default float32 output grid (one ulp ~1.2e-7 at 1 p.u.)
            "--set",
            "output_precision=full",
        ],
        check=True,
        timeout=300,
    )
    with (out / "solution.csv").open(encoding="utf-8", newline="") as f:
        return sum(float(r["obj_value"]) for r in csv.DictReader(f))


def _stream(out: Path, stem: str) -> dict[tuple[int, int], float]:
    """``(uid, block) -> value`` of @p stem; read it with ``.get(key, 0.0)``:
    the long output format drops exact zeros."""
    df = open_results(out).read_pandas(stem)
    assert df is not None, stem
    return {
        (int(u), int(b)): float(v)
        for u, b, v in zip(df["uid"], df["block"], df["value"], strict=True)
    }


def _run(tmp_path: Path, gtopt_bin: str, data: dict[str, Any], cfg: LeafConfig) -> Any:
    full_path = write_case(tmp_path / "full.json", data)
    obj_full = _solve(gtopt_bin, full_path, tmp_path / "out_full")
    res = eliminate_leaves(as_case(tmp_path, data, "src.json"), cfg)
    red_path = tmp_path / "reduced.json"
    save_case(res.case, red_path)
    obj_red = _solve(gtopt_bin, red_path, tmp_path / "out_red")
    rec = recover_leaves(res.mapping(cfg.loss_policy), tmp_path / "out_red")
    return res, rec, obj_full, obj_red


@pytest.mark.parametrize(
    ("variant", "max_rounds"),
    [("rating", 1), ("voltage", 1), ("voltage", None), ("base", None)],
)
def test_lossless_equivalence(
    tmp_path: Path, gtopt_bin: str, variant: str, max_rounds: int | None
) -> None:
    cfg = LeafConfig("keep_lossy", max_rounds=max_rounds)
    res, rec, obj_full, obj_red = _run(tmp_path, gtopt_bin, feeder(variant), cfg)
    assert obj_red == pytest.approx(obj_full, rel=1e-7, abs=1e-6)
    vsq_full = _stream(tmp_path / "out_full", "Bus/vsq_sol")
    vsq_red = _stream(tmp_path / "out_red", "Bus/vsq_sol")
    gone = {leaf.bus_uid for leaf in res.leaves}
    for (uid, block), value in vsq_red.items():  # surviving junctions
        assert uid not in gone
        assert value == pytest.approx(vsq_full.get((uid, block), 0.0), abs=1e-7)
    for row in rec.buses.itertuples():  # recovered leaves
        assert row.vsq == pytest.approx(
            vsq_full.get((row.uid, row.block), 0.0), abs=1e-7
        )
    flow_full = _stream(tmp_path / "out_full", "Line/flow_sol")
    for row in rec.lines.itertuples():
        assert row.p_mw == pytest.approx(
            flow_full.get((row.uid, row.block), 0.0), abs=1e-7
        )
    kinds = {
        r["kind"] for leaf in res.leaves for r in leaf.rows if r["status"] == "kept"
    }
    if variant == "rating":
        assert "flow_ab" in kinds
    if variant == "voltage":
        assert "vmin" in kinds


@pytest.mark.parametrize("variant", ["base", "voltage"])
def test_lossy_booked_expected_certificate(
    tmp_path: Path, gtopt_bin: str, variant: str
) -> None:
    cfg = LeafConfig("booked_expected")
    res, rec, obj_full, obj_red = _run(
        tmp_path, gtopt_bin, feeder(variant, lossy=True), cfg
    )
    assert res.loss_demands
    cert = rec.certificate
    # the loss the FULL model booked on each eliminated branch
    loss_full = _stream(tmp_path / "out_full", "Line/loss_sol")
    dur = {1: 1.0, 2: 2.0}
    model_gap = sum(
        abs(row.loss_booked_mw - loss_full.get((row.uid, row.block), 0.0))
        * dur[row.block]
        for row in rec.lines.itertuples()
    )
    bound = _FAIL_COST * max(cert["total_abs_error_mwh"], model_gap) + 1e-6
    assert abs(obj_red - obj_full) <= bound
    if variant == "base":
        # loads served, PV used: the leaves flow at their expected values,
        # so the booked losses are the full model's (sending-end flows)
        assert cert["max_abs_error_mw"] == pytest.approx(0.0, abs=1e-6)
        assert model_gap == pytest.approx(0.0, abs=1e-6)
        flow_full = _stream(tmp_path / "out_full", "Line/flow_sol")
        for row in rec.lines.itertuples():
            assert row.p_mw == pytest.approx(
                flow_full.get((row.uid, row.block), 0.0), abs=1e-6
            )
        assert obj_red == pytest.approx(obj_full, rel=1e-7, abs=1e-6)
