# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Helpers to build a synthetic ``--base pcp`` case and read phase 0."""

from __future__ import annotations

import json
from datetime import date
from pathlib import Path
from typing import Any

import pandas as pd

from gtopt_daily.builder import BuildOptions, build_case
from gtopt_daily.tests.synth import write_base, write_pcp

#: Programme day of :func:`write_inputs`.
DAY = date(2026, 2, 10)


def edit_json(path: Path, change: Any) -> None:
    """Apply *change* to the JSON document at *path*."""
    data = json.loads(path.read_text(encoding="utf-8"))
    change(data)
    path.write_text(json.dumps(data), encoding="utf-8")


def write_inputs(tmp_path: Path) -> tuple[Path, Path]:
    """The ``base`` and ``pcp`` directories of the synthetic day."""
    write_base(tmp_path / "base")
    write_pcp(tmp_path / "pcp", DAY)
    return tmp_path / "base", tmp_path / "pcp"


def build_pcp_base(
    tmp_path: Path, **kw: Any
) -> tuple[dict[str, Any], dict[str, Any], Path]:
    """Build ``out``: the report, the case and its directory."""
    out = tmp_path / "out"
    opts = BuildOptions(**{"base": "pcp", **kw})
    rep = build_case(tmp_path / "base", out, DAY, tmp_path / "pcp", opts)
    case = json.loads((out / rep["case_json"]).read_text(encoding="utf-8"))
    return rep, case, out


def phase0_values(
    case: dict[str, Any], out: Path, cls: str, field: str, name: str
) -> list:
    """Phase-0 values of ``cls.field`` of *name*, in block order."""
    arr = {"Demand": "demand_array", "Generator": "generator_array"}[cls]
    uid = next(e["uid"] for e in case["system"][arr] if e["name"] == name)
    df = pd.read_parquet(out / cls / f"{field}.parquet")
    n = case["simulation"]["phase_array"][0]["count_stage"]
    df = df[(df["uid"] == uid) & (df["stage"] <= n)].sort_values("block")
    return df["value"].tolist()
