# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: one solve written ``per_phase`` and ``per_scene`` reads back
identically through :mod:`gtopt_shared.output_reader`.

The tiny hydro case (:func:`tiny_planning`) is grown to 2 scenes (one
scenario each) x 2 phases (one stage each) and solved by the compiled
gtopt (HiGHS, monolithic) four times: Parquet / CSV x both layouts.  Every
stream must hold the same rows, key columns and values in both layouts,
and the default (no ``output_partition``) must be ``per_scene``.
"""

from __future__ import annotations

import json
from pathlib import Path

import pyarrow as pa
import pytest

from gtopt_shared import output_reader as orr
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost
from gtopt_shared.testing.tiny_cases import tiny_planning

_NEEDS_GTOPT = pytest.mark.skipif(
    gtopt_binary() is None, reason="compiled gtopt not available (set GTOPT_BIN)"
)

_KEYS = ["scene", "phase", "scenario", "stage", "block", "uid"]


def _write_case(directory: Path) -> Path:
    planning = tiny_planning()
    sim = planning["simulation"]
    sim["scene_array"] = [
        {"uid": 1, "first_scenario": 0, "count_scenario": 1},
        {"uid": 2, "first_scenario": 1, "count_scenario": 1},
    ]
    sim["phase_array"] = [
        {"uid": 1, "first_stage": 0, "count_stage": 1},
        {"uid": 2, "first_stage": 1, "count_stage": 1},
    ]
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / "tiny_2x2.json"
    path.write_text(json.dumps(planning, indent=2) + "\n", encoding="utf-8")
    return path


def _solve(case: Path, out: Path, sets: tuple[str, ...]) -> Path:
    gtopt = gtopt_binary()
    assert gtopt is not None
    solve_cost(
        gtopt,
        case,
        out,
        method="monolithic",
        sets=("solver_options.deterministic_parallel=true", *sets),
    )
    return out


def _streams(out: Path) -> dict[str, pa.Table]:
    res = orr.open_results(out)
    tables: dict[str, pa.Table] = {}
    for stream in res.streams():
        table = res.read(stream)
        if table is None or "uid" not in table.column_names:
            continue
        keys = [k for k in _KEYS if k in table.column_names]
        tables[stream] = table.sort_by([(k, "ascending") for k in keys])
    return tables


@_NEEDS_GTOPT
@pytest.mark.parametrize("fmt", ["parquet", "csv"])
def test_per_phase_and_per_scene_read_back_identically(
    tmp_path: Path, fmt: str
) -> None:
    case = _write_case(tmp_path / "case")
    old = _solve(
        case,
        tmp_path / "per_phase",
        (f"output_format={fmt}", "output_partition=per_phase"),
    )
    new = _solve(
        case,
        tmp_path / "per_scene",
        (f"output_format={fmt}", "output_partition=per_scene"),
    )
    assert orr.open_results(old).layout == "per_phase"
    assert orr.open_results(new).layout == "per_scene"

    a = _streams(old)
    b = _streams(new)
    assert a, "no result streams were written"
    assert sorted(a) == sorted(b)
    for stream, ta in a.items():
        tb = b[stream]
        assert ta.num_rows == tb.num_rows, stream
        keys = [k for k in _KEYS if k in ta.column_names]
        assert ta.select(keys).equals(tb.select(keys)), stream
        assert {int(v) for v in ta.column("scene").to_pylist()} <= {1, 2}
        va = ta.column("value").cast(pa.float64()).to_pylist()
        vb = tb.column("value").cast(pa.float64()).to_pylist()
        assert va == pytest.approx(vb, rel=1e-9, abs=1e-12), stream
    # Multi-scene x multi-phase: both phases of both scenes are present.
    bal = b.get("Bus/balance_dual")
    assert bal is not None
    cells = set(
        zip(
            bal.column("scene").to_pylist(),
            bal.column("phase").to_pylist(),
            strict=True,
        )
    )
    assert cells == {(1, 1), (1, 2), (2, 1), (2, 2)}


@_NEEDS_GTOPT
def test_default_partition_is_per_scene(tmp_path: Path) -> None:
    case = _write_case(tmp_path / "case")
    out = _solve(case, tmp_path / "default", ())
    assert orr.open_results(out).layout == "per_scene"
    assert not list(out.rglob("phase=*"))


@_NEEDS_GTOPT
@pytest.mark.parametrize("fmt", ["parquet", "csv"])
def test_rerun_in_the_other_layout_reads_back(tmp_path: Path, fmt: str) -> None:
    """: per_phase, then per_scene into the SAME directory.
    The second run removes the first run's per_phase leaves of every stream
    it writes, so the reader sees one layout (no MixedLayoutError) and the
    rows of the per_scene run only.
    """
    case = _write_case(tmp_path / "case")
    out = tmp_path / "out"
    _solve(case, out, (f"output_format={fmt}", "output_partition=per_phase"))
    _solve(case, out, (f"output_format={fmt}", "output_partition=per_scene"))
    assert orr.open_results(out).layout == "per_scene"
    assert not list(out.rglob("phase=*"))
    assert not [p for p in out.rglob("*_p[0-9]*.csv*") if "_s" in p.name]
    ref = _solve(
        case,
        tmp_path / "ref",
        (f"output_format={fmt}", "output_partition=per_scene"),
    )
    a = _streams(out)
    b = _streams(ref)
    assert sorted(a) == sorted(b)
    for stream, ta in a.items():
        assert ta.num_rows == b[stream].num_rows, stream
