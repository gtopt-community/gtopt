# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End to end: a case written through :func:`write_planning` with
``--compress-csv auto`` (tables >= 4 KiB as ``.csv.zst``) solves to the
same solution as with ``never`` (plain ``.csv``).

This is the path of every converter that writes its planning through
:func:`gtopt_shared.json_planning.write_planning` (pp2gtopt, sddp2gtopt,
plexos2gtopt, psse2gtopt, nrel2gtopt, rtsgmlc2gtopt, sienna2gtopt,
cucdata2gtopt, gasnet2gtopt, opendss2gtopt, leap2gtopt).  The compiled
gtopt (HiGHS) reads the ``.csv.zst`` table where the JSON names ``lmax``.
"""

from __future__ import annotations

from pathlib import Path

import pyarrow as pa
import pytest

from gtopt_shared import output_reader as orr
from gtopt_shared.committed_csv import MIN_ZST_BYTES
from gtopt_shared.csv_io import write_csv
from gtopt_shared.json_planning import write_planning
from gtopt_shared.testing.roundtrip import gtopt_binary, solve_cost

_NEEDS_GTOPT = pytest.mark.skipif(
    gtopt_binary() is None, reason="compiled gtopt not available (set GTOPT_BIN)"
)

_BLOCKS = 336


def _planning() -> dict:
    return {
        "options": {
            "method": "monolithic",
            "input_directory": ".",
            "input_format": "csv",
            "output_format": "csv",
            "model_options": {"demand_fail_cost": 1000.0, "use_single_bus": True},
        },
        "simulation": {
            "block_array": [{"uid": b + 1, "duration": 1.0} for b in range(_BLOCKS)],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": _BLOCKS}],
            "scenario_array": [{"uid": 1, "probability_factor": 1.0}],
        },
        "system": {
            "name": "zst_e2e",
            "bus_array": [{"uid": 1, "name": "b1"}],
            "generator_array": [
                {"uid": 1, "name": "cheap", "bus": 1, "gcost": 10.0, "pmax": "pmax"},
                {"uid": 2, "name": "dear", "bus": 1, "gcost": 50.0, "pmax": 300.0},
            ],
            "demand_array": [{"uid": 1, "name": "d1", "bus": 1, "lmax": "lmax"}],
        },
    }


def _table(uid: int, values: list[float]) -> list[list[float]]:
    return [[1, 1, b + 1, uid, v] for b, v in enumerate(values)]


def _write_case(directory: Path, mode: str) -> Path:
    """Tables as a converter writes them (plain CSV), then write_planning."""
    inp = directory  # input_directory "." (solve_cost sets it too)
    (inp / "Demand").mkdir(parents=True)
    (inp / "Generator").mkdir(parents=True)
    headers = ["scenario", "stage", "block", "uid", "value"]
    lmax = [100.25 + 37.5 * ((b * 7) % 11) for b in range(_BLOCKS)]
    pmax = [150.75 + 23.25 * ((b * 5) % 13) for b in range(_BLOCKS)]
    write_csv(_table(1, lmax), inp / "Demand" / "lmax.csv", headers=headers)
    write_csv(_table(1, pmax), inp / "Generator" / "pmax.csv", headers=headers)
    assert (inp / "Demand" / "lmax.csv").stat().st_size >= MIN_ZST_BYTES
    return write_planning(_planning(), directory / "zst_e2e.json", compress_csv=mode)


def _streams(out: Path) -> dict[str, pa.Table]:
    res = orr.open_results(out)
    keys = ["scenario", "stage", "block", "uid"]
    tables = {}
    for stream in res.streams():
        table = res.read(stream)
        if table is None or "uid" not in table.column_names:
            continue
        sort = [(k, "ascending") for k in keys if k in table.column_names]
        tables[stream] = table.sort_by(sort)
    return tables


@_NEEDS_GTOPT
def test_auto_and_never_solve_identically(tmp_path: Path) -> None:
    gtopt = gtopt_binary()
    assert gtopt is not None
    auto = _write_case(tmp_path / "auto", "auto")
    never = _write_case(tmp_path / "never", "never")
    assert (tmp_path / "auto/Demand/lmax.csv.zst").exists()
    assert not (tmp_path / "auto/Demand/lmax.csv").exists()
    assert (tmp_path / "never/Demand/lmax.csv").exists()

    cost_auto = solve_cost(gtopt, auto, tmp_path / "out_auto")
    cost_never = solve_cost(gtopt, never, tmp_path / "out_never")
    assert cost_auto == pytest.approx(cost_never, rel=1e-12)
    # the schedules bind: the cheap unit follows its pmax, unserved load 0
    assert cost_auto > 0.0

    s_auto = _streams(tmp_path / "out_auto")
    s_never = _streams(tmp_path / "out_never")
    assert s_auto.keys() == s_never.keys()
    assert "Generator/generation_sol" in s_auto
    for name, table in s_auto.items():
        assert table.equals(s_never[name]), name
