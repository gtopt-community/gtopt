# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The shared reader: one read per stream, same results both ways."""

from __future__ import annotations

import json
from pathlib import Path

import pandas as pd
import pyarrow as pa
import pyarrow.compute as pc
import pytest

from gtopt_check_output import _checks, _reader, _sealed, _store
from gtopt_check_output._seepage_floor import _long_frame
from gtopt_check_output.tests import sealed_helpers as sh
from gtopt_check_output.tests.test_parallel_equivalence import _multi_partition_run


def _rounded(value):
    """Floats to 12 significant digits (the sums run in another order)."""
    if isinstance(value, float):
        return float(f"{value:.12g}")
    if isinstance(value, dict):
        return {k: _rounded(v) for k, v in value.items()}
    if isinstance(value, (list, tuple)):
        return [_rounded(v) for v in value]
    return value


def test_whole_and_partition_reads_agree(tmp_path: Path, monkeypatch) -> None:
    res = _multi_partition_run(tmp_path / "res")
    plan = json.loads((res / "planning.json").read_text(encoding="utf-8"))
    whole = _checks.run_all_checks(res, plan, negative_lmp_impacts=True)
    monkeypatch.setattr(_store, "MAX_CELLS", 0)
    parts = _checks.run_all_checks(res, plan, negative_lmp_impacts=True)
    assert [(f.check, f.severity, f.message) for f in whole.findings] == [
        (f.check, f.severity, f.message) for f in parts.findings
    ]
    keys = ("negative_duals", "loss_thermal_cost_exposure", "battery_simultaneity")
    for key in keys:
        assert _rounded(whole.indicators[key]) == _rounded(parts.indicators[key])


def test_each_stream_is_opened_once(tmp_path: Path, monkeypatch) -> None:
    res = _multi_partition_run(tmp_path / "res", n_scenes=3)
    plan = json.loads((res / "planning.json").read_text(encoding="utf-8"))
    opened: list[str] = []
    direct = _reader.open_dataset_direct

    def spy(directory: Path, stem: str):
        opened.append(stem)
        return direct(directory, stem)

    monkeypatch.setattr(_checks, "open_dataset_direct", spy)
    _checks.run_all_checks(res, plan, negative_lmp_impacts=True, workers=3)
    # An absent stream is looked for once by the size test and once by the
    # first check; a stream that exists is opened exactly once.
    present = [s for s in opened if (res / f"{s}.parquet").exists()]
    assert "Bus/balance_dual" in present
    assert len(present) == len(set(present))
    # The store is gone after the run.
    assert _sealed.current().store is None


def test_old_layout_without_scenario_is_not_merged(tmp_path: Path) -> None:
    for scene in (1, 2):
        part = tmp_path / "Bus/balance_dual.parquet" / f"scene={scene}"
        part.mkdir(parents=True)
        pd.DataFrame({"block": [1], "uid": [1], "value": [-float(scene)]}).to_parquet(
            part / "part.parquet", index=False
        )
    store = _store.StreamStore(tmp_path, _reader.open_dataset_direct)
    assert store.whole() is False
    assert not isinstance(store.open("Bus/balance_dual"), _store.MemStream)


def test_canonical_frame_layouts() -> None:
    wide = pa.table({"block": [1, 2], "uid:3": [1.0, None], "uid:4": [2.0, 5.0]})
    frame = _store.canonical_frame(wide)
    assert frame is not None
    assert frame.to_dict("list") == {
        "scenario": [1] * 4,
        "stage": [1] * 4,
        "block": [1, 2, 1, 2],
        "uid": [3, 3, 4, 4],
        "value": [1.0, 0.0, 2.0, 5.0],
    }
    long = pa.table({"block": [1, 1, 2], "uid": [3, 3, None], "value": [1.0, 7.0, 9.0]})
    frame = _store.canonical_frame(long)
    assert frame is not None
    assert frame[["block", "uid", "value"]].to_numpy().tolist() == [[1, 3, 7.0]]
    assert _store.canonical_frame(pa.table({"block": [1]})) is None


def test_time_key_round_trip() -> None:
    frame = pd.DataFrame({"scenario": [2, 2], "stage": [3, 4], "block": [70000, 5]})
    keys = _store.time_key(frame)
    assert len(set(keys)) == 2
    assert _store.block_of_key(keys).tolist() == [70000, 5]


@pytest.mark.parametrize("columns", [None, ["uid", "value"], ["value"]])
def test_sealed_dataset_filters_like_arrow(columns) -> None:
    table = pa.table({"uid": [1, 2, 1], "value": [1.0, 2.0, 3.0]})
    data = _sealed.MemDataset([("a", table, {"scene": 1})])
    got = data.to_table(columns=columns, filter=pc.field("uid").isin([1]))
    assert got["value"].to_pylist() == [1.0, 3.0]
    assert got.column_names == (columns or ["uid", "value", "scene"])
    assert data.count_rows() == 3
    assert _long_frame(data, {2})["value"].tolist() == [2.0]


def test_sealed_records_reach_every_step(tmp_path: Path) -> None:
    res = sh.write_run(tmp_path / "res")
    (res / "x").mkdir()
    ctx = _sealed.SealedContext(results_dir=res)

    def opener(_directory: Path, stem: str) -> None:
        _sealed.current().note_unavailable(stem, "sealed", ["f"])
        _sealed.current().note_decrypted("other")

    ctx.store = _store.StreamStore(res, opener)
    with _sealed.using(ctx):
        for step in ("one", "two"):
            with ctx.in_step(step):
                assert _reader.open_dataset(res, "Line/flow_cost") is None
    assert ctx.unavailable["Line/flow_cost"].steps == {"one", "two"}
    assert set(ctx.decrypted) == {"one", "two"}
    assert ctx.without_key().store is None
