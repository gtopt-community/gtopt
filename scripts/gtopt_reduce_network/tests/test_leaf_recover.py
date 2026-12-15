# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Leaf recovery from a (synthetic) reduced solution, against closed forms."""

from __future__ import annotations

import json
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from gtopt_reduce_network import main as cli
from gtopt_reduce_network._leaf_elimination import (
    LeafConfig,
    eliminate_leaves,
    reactive_ratio,
)
from gtopt_reduce_network._leaf_losses import LossModel
from gtopt_reduce_network._leaf_recover import (
    load_mapping,
    recover_leaves,
    save_mapping,
    save_recovery,
)
from gtopt_reduce_network.tests.leaf_cases import as_case, feeder

from gtopt_shared.dataframe import write_parquet

R90 = reactive_ratio(0.9)
R95 = reactive_ratio(0.95)
#: kr, kx of L1..L5 at 10 kV (2r/V^2, 2x/V^2)
K = {
    1: (0.01, 0.02),
    2: (0.02, 0.04),
    3: (0.02, 0.02),
    4: (0.01, 0.01),
    5: (0.01, 0.01),
}


def _write(out: Path, stem: str, values: dict[int, list[float]]) -> None:
    rows = [
        {"scenario": 1, "stage": 1, "block": b + 1, "uid": uid, "value": v}
        for uid, series in values.items()
        for b, v in enumerate(series)
    ]
    path = out / f"{stem}.parquet"
    path.parent.mkdir(parents=True, exist_ok=True)
    write_parquet(pd.DataFrame(rows), path)


def _solution(out: Path, loads: dict[int, list[float]], pv: list[float]) -> None:
    _write(out, "Generator/generation_sol", {1: [9.0, 9.0], 2: pv})
    _write(out, "Demand/load_sol", loads)
    _write(out, "Bus/vsq_sol", {1: [1.0, 1.0]})


def _closed_form(d: dict[int, np.ndarray], pv: np.ndarray) -> dict[str, np.ndarray]:
    """LinDistFlow voltages of the full feeder (lossless)."""
    pb, qb = d[1], R90 * d[1]
    pc, qc = d[2] - pv, R95 * d[2] - R95 * pv
    pf, qf = d[4], R90 * d[4]
    pe, qe = d[3] + pf, qf
    pm, qm = pb + pc + pe, qb + qc + qe
    w = {"m": 1.0 - K[1][0] * pm - K[1][1] * qm}
    w["b"] = w["m"] - K[2][0] * pb - K[2][1] * qb
    w["c"] = w["m"] - K[3][0] * pc - K[3][1] * qc
    w["e"] = w["m"] - K[4][0] * pe - K[4][1] * qe
    w["f"] = w["e"] - K[5][0] * pf - K[5][1] * qf
    w["p3"] = -pc  # L3 runs c -> m
    w["pm"] = pm
    return w


def test_recovery_matches_closed_form(tmp_path: Path) -> None:
    res = eliminate_leaves(
        as_case(tmp_path, feeder("voltage")), LeafConfig("keep_lossy")
    )
    mapping = res.mapping("keep_lossy")
    loads = {1: [0.8, 1.1], 2: [0.3, 0.3], 3: [0.5, 0.6], 4: [0.4, 0.4]}
    pv = [0.3, 1.35]
    out = tmp_path / "out"
    _solution(out, loads, pv)
    rec = recover_leaves(mapping, out)
    cf = _closed_form({k: np.array(v) for k, v in loads.items()}, np.array(pv))
    names = {2: "m", 3: "b", 4: "c", 5: "e", 6: "f"}
    for uid, name in names.items():
        got = rec.buses[rec.buses["uid"] == uid].sort_values("block")["vsq"].to_numpy()
        assert got == pytest.approx(cf[name], abs=1e-12), name
    l3 = rec.lines[rec.lines["uid"] == 3].sort_values("block")
    assert l3["p_mw"].to_numpy() == pytest.approx(cf["p3"])
    l1 = rec.lines[rec.lines["uid"] == 1].sort_values("block")
    assert l1["p_mw"].to_numpy() == pytest.approx(cf["pm"])
    assert (rec.lines["loss_true_mw"] == 0.0).all()
    cert = rec.certificate
    assert cert["max_abs_error_mw"] == 0.0 and cert["error_pct_of_losses"] == 0.0
    paths = save_recovery(rec, tmp_path / "rec")
    assert json.loads(paths["certificate"].read_text(encoding="utf-8"))["branches"] == 5
    assert pd.read_parquet(paths["buses"]).shape[0] == 10


def test_booked_expected_certificate(tmp_path: Path) -> None:
    res = eliminate_leaves(
        as_case(tmp_path, feeder(lossy=True)), LeafConfig("booked_expected")
    )
    mapping = res.mapping("booked_expected")
    leaf = {x["bus_name"]: x for x in mapping["leaves"]}
    booked = {
        int(x["loss"]["demand_uid"]): x["loss"]["booked"] for x in mapping["leaves"]
    }
    # at the expected flows the true loss equals the booked one
    loads = {1: [1.0, 2.0], 2: [0.3, 0.3], 3: [0.5, 0.6], 4: [0.4, 0.4], **booked}
    out = tmp_path / "out"
    _solution(out, loads, [0.3, 1.35])
    cert = recover_leaves(mapping, out).certificate
    assert cert["max_abs_error_mw"] == pytest.approx(0.0, abs=1e-12)
    assert cert["total_true_loss_mwh"] > 0.0
    # curtail d1 in block 2: b's branch flow drops, the booked loss stays
    loads[1] = [1.0, 1.4]
    out2 = tmp_path / "out2"
    _solution(out2, loads, [0.3, 1.35])
    rec = recover_leaves(mapping, out2)
    model = LossModel.from_dict(leaf["b"]["loss"]["model"])
    err_b = abs(model.branch_loss(2.0) - model.branch_loss(1.4))
    l2 = rec.lines[rec.lines["uid"] == 2].sort_values("block")
    assert l2["loss_true_mw"].to_numpy() == pytest.approx(
        [model.branch_loss(1.0), model.branch_loss(1.4)]
    )
    # L2 (m -> b) feeds b: the recovered flow is the sending-end flow
    assert l2["p_mw"].to_numpy() == pytest.approx(
        [model.sending_flow(1.0), model.sending_flow(1.4)]
    )
    assert (l2["p_mw"].to_numpy() > [1.0, 1.4]).all()
    assert rec.certificate["max_abs_error_mw"] >= err_b - 1e-12
    assert rec.certificate["total_abs_error_mwh"] > 0.0
    assert rec.certificate["error_pct_of_losses"] > 0.0


def test_drop_policy_certificate_counts_the_dropped_losses(tmp_path: Path) -> None:
    data = feeder(lossy=True)
    data["system"]["line_array"][4]["loss_pwl_layout"] = "midpoint"
    res = eliminate_leaves(as_case(tmp_path, data), LeafConfig("drop"))
    out = tmp_path / "out"
    _solution(
        out, {1: [1.0, 2.0], 2: [0.3, 0.3], 3: [0.5, 0.6], 4: [0.4, 0.4]}, [0.3, 1.35]
    )
    cert = recover_leaves(res.mapping("drop"), out).certificate
    assert cert["model_change"] is True
    assert cert["unmodelled_branches"] == 1  # L5: midpoint layout
    assert cert["total_booked_loss_mwh"] == 0.0
    assert cert["error_pct_of_losses"] == pytest.approx(100.0)


def test_mapping_io_and_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    res = eliminate_leaves(as_case(tmp_path, feeder()), LeafConfig("keep_lossy"))
    path = tmp_path / "m.leafmap.json"
    save_mapping(res.mapping("keep_lossy"), path)
    assert load_mapping(path)["loss_policy"] == "keep_lossy"
    bad = tmp_path / "bad.json"
    bad.write_text("{}", encoding="utf-8")
    with pytest.raises(ValueError, match="not a gtopt leaf-elimination mapping"):
        load_mapping(bad)
    out = tmp_path / "out"
    _solution(
        out, {1: [1.0, 2.0], 2: [0.3, 0.3], 3: [0.5, 0.6], 4: [0.4, 0.4]}, [0.3, 1.35]
    )
    with pytest.raises(SystemExit) as exc:
        cli.main(
            [
                "recover-leaves",
                str(out),
                "--mapping",
                str(path),
                "-o",
                str(tmp_path / "rec"),
            ]
        )
    assert exc.value.code == 0
    assert (tmp_path / "rec" / "leaf_line.parquet").exists()
    assert '"branches": 5' in capsys.readouterr().err
    empty = tmp_path / "empty"
    empty.mkdir()
    with pytest.raises(ValueError, match="no generation"):
        recover_leaves(res.mapping("keep_lossy"), empty)


def test_recovery_without_leaves(tmp_path: Path) -> None:
    res = eliminate_leaves(
        as_case(tmp_path, feeder()), LeafConfig("keep_lossy", max_rounds=0)
    )
    out = tmp_path / "out"
    _solution(out, {1: [1.0, 2.0]}, [0.3, 1.35])
    rec = recover_leaves(res.mapping("keep_lossy"), out)
    assert rec.lines.empty and rec.certificate["branches"] == 0
