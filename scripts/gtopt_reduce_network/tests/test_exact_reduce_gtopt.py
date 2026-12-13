# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Exactness of ``exact-reduce``: gtopt solves the full and the reduced
case (HiGHS) and both give the same objective (rel 1e-9), the same LMPs
at every kept bus and, through ``exact-recover``, the same flow on every
original line.

Skipped without a compiled gtopt (``GTOPT_BIN``, exported by the scripts
conftest from the in-tree build).
"""

from __future__ import annotations

import copy
import json
import os
import subprocess
import sys
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.output_reader import open_results

pytestmark = pytest.mark.integration

_REPO = Path(__file__).resolve().parents[3]
_KEYS = ["scenario", "stage", "block"]


@pytest.fixture(name="gtopt_bin", scope="module")
def fixture_gtopt_bin() -> str:
    path = os.environ.get("GTOPT_BIN", "")
    if not path or not os.access(path, os.X_OK):
        pytest.skip("no compiled gtopt (GTOPT_BIN)")
    return path


def _solve(gtopt_bin: str, case: Path, out: Path) -> float:
    proc = subprocess.run(
        [gtopt_bin, "-s", str(case), "-d", str(out), "--solver", "highs"],
        check=False,
        capture_output=True,
        text=True,
        timeout=600,
    )
    assert proc.returncode == 0, proc.stdout[-3000:] + proc.stderr[-3000:]
    sol = pd.read_csv(out / "solution.csv")
    assert (sol["status_name"] == "optimal").all()
    return float(sol["obj_value"].sum())


def _reduce(src: Path, dst: Path, *extra: str) -> dict[str, Any]:
    proc = subprocess.run(
        [
            sys.executable,
            "-m",
            "gtopt_reduce_network.main",
            "exact-reduce",
            str(src),
            "-o",
            str(dst),
            *extra,
        ],
        check=True,
        capture_output=True,
        text=True,
    )
    return json.loads(proc.stderr[proc.stderr.index("{") :])


def _recover(reduced_out: Path, mapping: Path, out: Path) -> pd.DataFrame:
    subprocess.run(
        [
            sys.executable,
            "-m",
            "gtopt_reduce_network.main",
            "exact-recover",
            str(reduced_out),
            "--mapping",
            str(mapping),
            "-o",
            str(out),
        ],
        check=True,
        capture_output=True,
    )
    return pd.read_parquet(out / "Line" / "flow_sol.parquet")


def _check_exact(
    gtopt_bin: str, full: Path, work: Path, *, check_flows: bool = True
) -> dict[str, Any]:
    reduced = work / "reduced.json"
    summary = _reduce(full, reduced)
    obj_full = _solve(gtopt_bin, full, work / "out_full")
    obj_red = _solve(gtopt_bin, reduced, work / "out_red")
    assert obj_red == pytest.approx(obj_full, rel=1e-9)

    kept = {
        int(b["uid"]) for b in json.loads(reduced.read_text())["system"]["bus_array"]
    }
    lmp_f = open_results(work / "out_full").read_pandas("Bus/balance_dual")
    lmp_r = open_results(work / "out_red").read_pandas("Bus/balance_dual")
    assert lmp_f is not None and lmp_r is not None
    merged = lmp_f[lmp_f["uid"].isin(kept)].merge(
        lmp_r, on=[*_KEYS, "uid"], suffixes=("_f", "_r")
    )
    assert len(merged) == int(lmp_f["uid"].isin(kept).sum())
    diff = (merged["value_f"] - merged["value_r"]).abs()
    assert (diff <= 1e-6 * (1.0 + merged["value_f"].abs())).all(), merged[diff > 1e-6]

    flow_f = open_results(work / "out_full").read_pandas("Line/flow_sol")
    if check_flows and flow_f is not None:  # a cascade writes no line flows
        rec = _recover(work / "out_red", work / "reduced.exactmap.json", work / "rec")
        m = flow_f.merge(rec, on=[*_KEYS, "uid"], suffixes=("_f", "_r"))
        assert len(m) == len(flow_f)
        fdiff = (m["value_f"] - m["value_r"]).abs()
        assert (fdiff <= 1e-6 * (1.0 + m["value_f"].abs())).all(), m[fdiff > 1e-6]
    summary["obj_full"] = obj_full
    summary["obj_reduced"] = obj_red
    return summary


def _copy_case(name: str, work: Path) -> Path:
    src = _REPO / "cases" / name / f"{name}.json"
    if not src.is_file():
        pytest.skip(f"missing case {src}")
    work.mkdir(parents=True, exist_ok=True)
    dst = work / f"{name}.json"
    dst.write_text(src.read_text(encoding="utf-8"), encoding="utf-8")
    return dst


@pytest.mark.parametrize(
    ("name", "buses", "lines"),
    [
        ("ieee_9b", "9 -> 4", "9 -> 4"),
        ("ieee_24b_rts", "24 -> 23", "38 -> 33"),
        ("ieee_57b", "57 -> 49", "80 -> 70"),
        ("ieee_118b", "118 -> 109", "186 -> 170"),
    ],
)
def test_exact_on_ieee_cases(
    tmp_path: Path, gtopt_bin: str, name: str, buses: str, lines: str
) -> None:
    full = _copy_case(name, tmp_path)
    summary = _check_exact(gtopt_bin, full, tmp_path)
    assert summary["buses"] == buses
    assert summary["lines"] == lines


def _expanded_ieee14(kirchhoff: bool) -> dict[str, Any]:
    """ieee_14b with every exact rule's pattern added: line 7 (b4-b5) as
    two parallel circuits of 2·x and tmax/2, line 3 (b2-b3) split by a bare
    mid bus, a bare dead-end bus off b12 and a 10 MW antenna off b13."""
    data = json.loads(
        (_REPO / "cases" / "ieee_14b" / "ieee_14b.json").read_text(encoding="utf-8")
    )
    data = copy.deepcopy(data)
    data["options"]["model_options"]["use_kirchhoff"] = kirchhoff
    system = data["system"]
    lines = system["line_array"]
    by_uid = {ln["uid"]: ln for ln in lines}
    l7 = by_uid[7]
    l3 = by_uid[3]
    lines.remove(l7)
    lines.remove(l3)
    for k, uid in enumerate((101, 102)):
        lines.append(
            {
                **l7,
                "uid": uid,
                "name": f"l4_5_c{k + 1}",
                "reactance": 2.0 * l7["reactance"],
                "tmax_ab": l7["tmax_ab"] / 2.0,
                "tmax_ba": l7["tmax_ba"] / 2.0,
            }
        )
    system["bus_array"] += [
        {"uid": 201, "name": "m23"},
        {"uid": 202, "name": "dead"},
        {"uid": 203, "name": "ant"},
    ]
    lines += [
        {
            **l3,
            "uid": 103,
            "name": "l2_m",
            "bus_b": "m23",
            "reactance": 0.6 * l3["reactance"],
        },
        {
            **l3,
            "uid": 104,
            "name": "l_m3",
            "bus_a": "m23",
            "reactance": 0.4 * l3["reactance"],
        },
        {
            "uid": 105,
            "name": "l12_dead",
            "bus_a": "b12",
            "bus_b": "dead",
            "reactance": 0.1,
            "tmax_ab": 10,
            "tmax_ba": 10,
        },
        {
            "uid": 106,
            "name": "l13_ant",
            "bus_a": "ant",
            "bus_b": "b13",
            "reactance": 0.1,
            "tmax_ab": 20,
            "tmax_ba": 20,
        },
    ]
    system["generator_array"].append(
        {
            "uid": 99,
            "name": "g_ant",
            "bus": "ant",
            "pmin": 0,
            "pmax": 10,
            "gcost": 30,
            "capacity": 10,
        }
    )
    return data


@pytest.mark.parametrize("kirchhoff", [True, False])
def test_exact_on_expanded_ieee14(
    tmp_path: Path, gtopt_bin: str, kirchhoff: bool
) -> None:
    full = tmp_path / "ieee14x.json"
    full.write_text(json.dumps(_expanded_ieee14(kirchhoff)), encoding="utf-8")
    # transport: the parallel split is not unique, so per-circuit flows
    # are one optimal split, not necessarily the full run's
    summary = _check_exact(gtopt_bin, full, tmp_path, check_flows=kirchhoff)
    assert summary["buses"] == "17 -> 14"
    assert summary["lines"] == "24 -> 20"
    rules = summary["rules"]
    assert rules["parallel-merge"] == 1
    assert rules["series-merge"] == 1
    assert rules["dead-end"] == 1
    assert rules["antenna"] == 1
    assert rules["antenna-kept"] >= 1  # g8 (80 MW) over l7_8 (50 MW)
