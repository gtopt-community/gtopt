# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI tests of ``gtopt-net hydro-check`` / ``hydro-reduce`` / ``hydro-recover``."""

from __future__ import annotations

import json
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_reduce_network.main import main
from gtopt_reduce_network.tests.hydro_cases import (
    chain_system,
    junctions,
    planning,
    waterway,
)


def _write(tmp_path: Path, plan: dict[str, Any], name: str = "case.json") -> Path:
    path = tmp_path / name
    path.write_text(json.dumps(plan), encoding="utf-8")
    return path


def _run(argv: list[str]) -> int:
    with pytest.raises(SystemExit) as exc:
        main(argv)
    return int(exc.value.code or 0)


def _dirty() -> dict[str, Any]:
    return planning(
        junction_array=junctions("R", "X", drains=("X",)),
        reservoir_array=[{"uid": 1, "name": "R", "junction": "R"}],
        waterway_array=[
            waterway(1, "R_gen_1_2", "R", "X", fmin=-1.0),
            waterway(2, "bad", "R", "nope"),
        ],
    )


def test_hydro_check_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    path = _write(tmp_path, _dirty())
    report = tmp_path / "r.json"
    assert (
        _run(["hydro-check", str(path), "--json", str(report), "--show", "info"]) == 0
    )
    out = capsys.readouterr()
    summary = json.loads(out.out)
    assert summary["severity"]["error"] == 1
    assert "[warning] free_exits/dump" in out.err
    data = json.loads(report.read_text(encoding="utf-8"))
    assert data["reduction_preview"]["exact_actions"] == {"pass_through": 1}
    assert _run(["hydro-check", str(path), "--fail-on", "error"]) == 1
    assert _run(["hydro-check", str(path), "--fail-on", "warning"]) == 1
    assert (
        _run(
            [
                "hydro-check",
                str(path),
                "--fail-on",
                "warning",
                "--show",
                "none",
                "--no-schedules",
                *[f"--skip={c}" for c in ("free_exits", "dangling", "direction")],
                "--skip=reservoir_spill",
            ]
        )
        == 0
    )


def test_hydro_reduce_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    path = _write(tmp_path, planning(**chain_system()))
    assert _run(["hydro-reduce", str(path)]) == 1  # nothing to do
    out = tmp_path / "red.json"
    assert (
        _run(
            [
                "hydro-reduce",
                str(path),
                "-o",
                str(out),
                "--pass-through",
                "--ror-series",
                "--protect-junction",
                "J3",
            ]
        )
        == 0
    )
    red = json.loads(out.read_text(encoding="utf-8"))
    names = sorted(j["name"] for j in red["system"]["junction_array"])
    assert names == ["J3", "J4", "R"]
    mapping = out.with_suffix(".hydromap.json")
    assert json.loads(mapping.read_text(encoding="utf-8"))["version"] == 1
    dry = tmp_path / "dry.json"
    assert (
        _run(
            [
                "hydro-reduce",
                str(_write(tmp_path, _dirty(), "dirty.json")),
                "-o",
                str(dry),
                "--fix-direction",
                "--dry-run",
            ]
        )
        == 0
    )
    assert not dry.exists()
    assert dry.with_suffix(".hydromap.json").exists()
    assert (
        _run(["hydro-reduce", str(path), "--cut-arc", "ghost"]) == 1
    )  # ValueError -> exit 1


def test_hydro_recover_cli(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    plan = planning(**chain_system())
    plan["system"]["junction_array"][-1].pop("drain_cost")
    path = _write(tmp_path, plan)
    red = tmp_path / "red.json"
    _run(["hydro-reduce", str(path), "-o", str(red), "--pass-through", "--ror-series"])
    capsys.readouterr()
    outdir = tmp_path / "out"
    for cls, stem, uids in (
        ("Turbine", "flow_sol", (1,)),
        ("Generator", "generation_sol", (1, 2, 3)),
    ):
        (outdir / cls).mkdir(parents=True)
        rate = {1: 2.0, 2: 1.5, 3: 0.5}
        pd.DataFrame(
            [
                {
                    "scenario": 1,
                    "stage": 1,
                    "block": 1,
                    "uid": u,
                    "value": 10.0 * (rate[u] if cls == "Generator" else 1.0),
                }
                for u in uids
            ]
        ).to_parquet(outdir / cls / f"{stem}.parquet")
    rec_dir = tmp_path / "rec"
    assert (
        _run(
            [
                "hydro-recover",
                str(outdir),
                "--mapping",
                str(red.with_suffix(".hydromap.json")),
                "-o",
                str(rec_dir),
            ]
        )
        == 0
    )
    cert = json.loads(capsys.readouterr().err)
    assert cert["coupling_max_residual_mw"] == pytest.approx(0.0)
    assert (rec_dir / "hydro_recovered.parquet").exists()
