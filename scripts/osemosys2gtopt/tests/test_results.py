# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tables from gtopt output: fed with the glpsol solution in gtopt layout."""

from __future__ import annotations

from pathlib import Path

import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq
import pytest

from gtopt_shared.committed_csv import read_csv_frame
from osemosys2gtopt import OsemosysData
from osemosys2gtopt._results import (
    UTOPIA_OBJECTIVE,
    UTOPIA_TABLES,
    compare_tables,
    format_report,
    gtopt_tables,
    reference_tables,
)

from .conftest import REFERENCE_DIR


#: gtopt output layouts the reader must handle: one merged CSV, CSV
#: shards per (scene, phase) (the default of a real run), zstd CSV
#: shards, and a hive-partitioned Parquet dataset.
LAYOUTS = ("csv_flat", "csv_partitioned", "csv_zst_partitioned", "parquet")


def _write(
    class_dir: Path, field: str, layout: str, rows: list[tuple[int, int, int, float]]
) -> None:
    """Write stream ``<field>`` of ``class_dir`` in gtopt layout ``layout``."""
    class_dir.mkdir(parents=True, exist_ok=True)
    df = pd.DataFrame(
        [(1, s, b, u, v) for s, b, u, v in rows],
        columns=["scenario", "stage", "block", "uid", "value"],
    )
    if layout == "csv_flat":
        df.to_csv(class_dir / f"{field}.csv", index=False)
    elif layout == "csv_partitioned":
        df.to_csv(class_dir / f"{field}_s0_p0.csv", index=False)
    elif layout == "csv_zst_partitioned":
        df.to_csv(
            class_dir / f"{field}_s0_p0.csv.zst",
            index=False,
            compression={"method": "zstd"},
        )
    else:
        part = class_dir / f"{field}.parquet" / "scene=0" / "phase=0"
        part.mkdir(parents=True)
        pq.write_table(
            pa.Table.from_pandas(df, preserve_index=False), part / "part.parquet"
        )


def _glpsol_output(out: Path, utopia: OsemosysData, layout: str) -> Path:
    """The glpsol reference solution written in a gtopt output layout."""
    techs = [str(t) for t in utopia.sets["TECHNOLOGY"]]
    slices = [str(s) for s in utopia.sets["TIMESLICE"]]
    years = utopia.years
    uid = {t: i + 1 for i, t in enumerate(techs)}
    act = read_csv_frame(REFERENCE_DIR / "RateOfActivity.csv")
    by_mode: dict[int, list[tuple[int, int, int, float]]] = {}
    for r in act.itertuples(index=False):
        stage = years.index(int(r.YEAR)) + 1
        block = (stage - 1) * len(slices) + slices.index(r.TIMESLICE) + 1
        by_mode.setdefault(int(r.MODE_OF_OPERATION), []).append(
            (stage, block, uid[r.TECHNOLOGY], float(r.VALUE))
        )
    # a <fuel>_dump sink row (uid past the technologies) is ignored
    by_mode[1].append((1, 1, len(techs) + 1, 5.0))
    cls = out / "CarrierProcess"
    _write(cls, "activity_sol", layout, by_mode[1])
    _write(cls, "activity_2_sol", layout, by_mode.get(2, []))
    with_capacity = {"E01", "E31", "RHE", "RHO", "RL1", "SRE", "TXD"}
    new = read_csv_frame(REFERENCE_DIR / "NewCapacity.csv")
    _write(
        cls,
        "expmod_sol",
        layout,
        [
            (years.index(int(r.YEAR)) + 1, 0, uid[r.TECHNOLOGY], float(r.VALUE))
            for r in new.itertuples(index=False)
            if r.TECHNOLOGY in with_capacity
        ],
    )
    cap = read_csv_frame(REFERENCE_DIR / "TotalCapacityAnnual.csv")
    _write(
        cls,
        "capainst_sol",
        layout,
        [
            (years.index(int(r.YEAR)) + 1, 0, uid[r.TECHNOLOGY], float(r.VALUE))
            for r in cap.itertuples(index=False)
            if r.TECHNOLOGY in with_capacity
        ],
    )
    pd.DataFrame(
        [{"scene": 0, "phase": 0, "status": 0, "obj_value": UTOPIA_OBJECTIVE}]
    ).to_csv(out / "solution.csv", index=False)
    return out


@pytest.fixture(scope="module")
def glpsol_as_gtopt(
    tmp_path_factory: pytest.TempPathFactory, utopia: OsemosysData
) -> Path:
    """The glpsol reference solution in gtopt's default CSV shards."""
    if not REFERENCE_DIR.exists():
        pytest.skip("no reference results")
    out = tmp_path_factory.mktemp("output")
    return _glpsol_output(out, utopia, "csv_partitioned")


@pytest.mark.parametrize("layout", LAYOUTS)
def test_every_output_layout(tmp_path: Path, utopia: OsemosysData, layout: str) -> None:
    """Flat, partitioned, compressed CSV and Parquet give the same tables."""
    if not REFERENCE_DIR.exists():
        pytest.skip("no reference results")
    out = _glpsol_output(tmp_path, utopia, layout)
    rows = compare_tables(gtopt_tables(out, utopia))
    bad = [r for r in rows if not r.ok(1e-3, 1e-4)]
    assert not bad, format_report(bad)
    activity = gtopt_tables(out, utopia)["TotalTechnologyModelPeriodActivity"]
    assert activity["E51"] == pytest.approx(
        UTOPIA_TABLES["TotalTechnologyModelPeriodActivity"]["E51"], rel=1e-3
    )


def test_tables_match_upstream(glpsol_as_gtopt: Path, utopia: OsemosysData) -> None:
    tables = gtopt_tables(glpsol_as_gtopt, utopia)
    rows = compare_tables(tables)
    bad = [r for r in rows if not r.ok(1e-3, 1e-4)]
    assert not bad, format_report(bad)
    skipped = {(r.table, r.key) for r in rows if r.note}
    assert ("NewCapacity", "IMPDSL1") in skipped
    assert ("NewCapacity", "RIV") in skipped
    assert tables["objective"] == pytest.approx(UTOPIA_OBJECTIVE)
    report = format_report(rows)
    assert "TotalTechnologyModelPeriodActivity" in report
    assert " PJ " in report


def test_reference_dir(glpsol_as_gtopt: Path, utopia: OsemosysData) -> None:
    ref = reference_tables(REFERENCE_DIR)
    assert ref["TotalTechnologyModelPeriodActivity"]["E51"] == pytest.approx(
        UTOPIA_TABLES["TotalTechnologyModelPeriodActivity"]["E51"]
    )
    rows = compare_tables(gtopt_tables(glpsol_as_gtopt, utopia), REFERENCE_DIR)
    assert rows
    assert all(r.ok(1e-3, 1e-4) for r in rows)


def test_missing_stream_is_an_error(tmp_path: Path, utopia: OsemosysData) -> None:
    """An absent stream raises; it is never read as all zeros."""
    with pytest.raises(FileNotFoundError, match="CarrierProcess/activity_sol"):
        gtopt_tables(tmp_path, utopia)  # empty output dir


def test_missing_values_fail(utopia: OsemosysData) -> None:
    tables: dict[str, object] = {}
    assert "objective" not in tables
    rows = compare_tables(tables)
    assert any(not r.ok(1e-3, 1e-4) for r in rows)
    assert "DIFF" in format_report(rows)
    assert not [
        r for r in rows if r.table == "AccumulatedNewCapacity_2010" and not r.note
    ]
