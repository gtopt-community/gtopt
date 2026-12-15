# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The tools/ and cases/ readers of gtopt result streams accept every
output layout: ``output_partition = per_scene`` (the default) and
``per_phase``, CSV shards and Parquet, and a single flat file."""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path
from types import ModuleType

import pyarrow.csv as pacsv
import pytest

_TOOLS = Path(__file__).resolve().parent
sys.path.insert(0, str(_TOOLS))

# pylint: disable=wrong-import-position
import gtopt_result_stream as grs
import validate_solution as vs
from gtopt_shared.testing.output_partitions import LAYOUTS, long_table, write_stream

_FORMATS = ("csv", "parquet")
_CASES = _TOOLS.parent / "cases"


def _load(path: Path) -> ModuleType:
    spec = importlib.util.spec_from_file_location(f"_case_{path.stem}", path)
    assert spec is not None and spec.loader is not None
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def _two_blocks(out: Path, stem: str, layout: str, fmt: str) -> None:
    """Scene 0 / phase 0 cell: block 1 = {uid 1: 10, uid 2: 20}, block 2 =
    {uid 1: 11} (uid 2 omitted = 0, as gtopt writes zero cells)."""
    table = long_table([(1, 1, 1, 1, 10.0), (1, 1, 1, 2, 20.0), (1, 1, 2, 1, 11.0)])
    write_stream(out, stem, {(0, 0): table}, layout=layout, fmt=fmt)


@pytest.mark.parametrize("fmt", _FORMATS)
@pytest.mark.parametrize("layout", LAYOUTS)
def test_result_stream_helpers(tmp_path: Path, layout: str, fmt: str) -> None:
    _two_blocks(tmp_path, "Bus/balance_dual", layout, fmt)
    assert grs.has_stream(tmp_path, "Bus/balance_dual")
    assert not grs.has_stream(tmp_path, "Bus/nope")
    assert grs.uid_values(tmp_path, "Bus/balance_dual", block=1) == {
        1: pytest.approx(10.0),
        2: pytest.approx(20.0),
    }
    assert grs.block_uid_values(tmp_path, "Bus/balance_dual") == {
        (1, 1): pytest.approx(10.0),
        (1, 2): pytest.approx(20.0),
        (2, 1): pytest.approx(11.0),
    }
    assert not grs.block_uid_values(tmp_path, "Bus/nope")
    with pytest.raises(FileNotFoundError, match="Bus/nope"):
        grs.uid_values(tmp_path, "Bus/nope")


def test_result_stream_flat_file_and_null_value(tmp_path: Path) -> None:
    (tmp_path / "Line").mkdir()
    (tmp_path / "Line" / "flow_sol.csv").write_text(
        "scenario,stage,block,uid,value\n1,1,1,1,\n1,1,1,2,3.5\n", encoding="utf-8"
    )
    assert grs.uid_values(tmp_path, "Line/flow_sol") == {1: 0.0, 2: 3.5}


@pytest.mark.parametrize("layout", LAYOUTS)
def test_compare_lmp_reads_block_one(tmp_path: Path, layout: str) -> None:
    mod = _load(_CASES / "ac_lmp_ieee300" / "compare_lmp.py")
    _two_blocks(tmp_path, "Bus/balance_dual", layout, "csv")
    assert mod.read_gtopt(tmp_path) == {
        1: pytest.approx(10.0),
        2: pytest.approx(20.0),
    }
    with pytest.raises(FileNotFoundError):
        mod.read_gtopt(tmp_path / "missing")


@pytest.mark.parametrize("fmt", _FORMATS)
@pytest.mark.parametrize("layout", LAYOUTS)
def test_tolls_read(tmp_path: Path, layout: str, fmt: str) -> None:
    mod = _load(_CASES / "line_limit_tolls" / "tolls.py")
    _two_blocks(tmp_path, "Line/flow_sol", layout, fmt)
    assert mod._read(tmp_path, "Line/flow_sol") == {  # pylint: disable=protected-access
        (1, 1): pytest.approx(10.0),
        (1, 2): pytest.approx(20.0),
        (2, 1): pytest.approx(11.0),
    }
    assert not mod._read(tmp_path, "Line/flow_cost")  # pylint: disable=protected-access


@pytest.mark.parametrize("layout", LAYOUTS)
def test_validate_solution_finds_golden_cell(tmp_path: Path, layout: str) -> None:
    """A per-(scene, phase) golden name ``<field>_s0_p0.csv`` is satisfied
    by either layout's file (the per_scene shard ``<field>_s0.csv``)."""
    out = tmp_path / "out"
    _two_blocks(out, "Generator/generation_sol", layout, "csv")
    expected = tmp_path / "expected" / "Generator"
    expected.mkdir(parents=True)
    pacsv.write_csv(
        long_table([(1, 1, 1, 1, 10.0)]), expected / "generation_sol_s0_p0.csv"
    )
    vs._validate_expected_files(out, tmp_path / "expected")  # pylint: disable=protected-access
    shard = (
        "generation_sol_s0.csv" if layout == "per_scene" else "generation_sol_s0_p0.csv"
    )
    assert vs._actual_file(  # pylint: disable=protected-access
        out / "Generator" / "generation_sol_s0_p0.csv"
    ) == (out / "Generator" / shard)


def test_validate_solution_missing_golden_file(tmp_path: Path) -> None:
    (tmp_path / "out").mkdir()
    expected = tmp_path / "expected" / "Generator"
    expected.mkdir(parents=True)
    (expected / "generation_sol_s0_p0.csv").write_text("uid,value\n", encoding="utf-8")
    with pytest.raises(SystemExit):
        vs._validate_expected_files(  # pylint: disable=protected-access
            tmp_path / "out", tmp_path / "expected"
        )
    plain = tmp_path / "out" / "x.csv"
    assert vs._actual_file(plain) == plain  # pylint: disable=protected-access
