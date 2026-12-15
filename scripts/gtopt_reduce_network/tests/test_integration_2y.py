# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end schedule-aggregation test on the external gtopt_case_2y case.

The 2-year PLP-derived case carries the three Line schedules that
real-world cases ship today, in long layout: ``active.parquet``
(per-stage line maintenance), ``tmax_ab.parquet`` / ``tmax_ba.parquet``
(per-(stage, block) capacity derating).  This test
exercises the full pipeline:

  1. Load the case via the reducer.
  2. Reduce to ~40 corridors with ``--reduced-tag red40``.
  3. Assert the three new ``Line/<field>_red40.parquet`` files exist
     with the expected number of corridor uid columns.
  4. Assert basic physics invariants:
       - active_red40 ∈ {0, 1}, no NaN
       - tmax_ab_red40 ≥ 0
       - corridor sum >= max(original line in corridor) when active
  5. Assert every reduced line's JSON entry now points at the new stems.
  6. Round-trip: load the reduced JSON back and verify the field strings.
"""

from __future__ import annotations

import math
import shutil
from collections.abc import Iterator
from pathlib import Path

import pandas as pd
import pyarrow.parquet as pq
import pytest

from gtopt_reduce_network import load_case
from gtopt_reduce_network._local_simplify import MergeNode
from gtopt_reduce_network._reduce import ReduceConfig, reduce_case
from gtopt_shared.dataframe import to_wide_layout
from gtopt_shared.testing.external_cases import (
    external_case_path,
    missing_case_reason,
)


def _wide(df: pd.DataFrame) -> pd.DataFrame:
    """Reducer outputs are long on disk; the checks read them wide."""
    wide = to_wide_layout(df)
    assert wide is not None
    return wide


_CASE_REL = "chile/medium_long_term/gtopt_case_2y"
_CASE_NAME = "gtopt_case_2y"


@pytest.fixture
def case_2y_dir(tmp_path: Path) -> Path:
    """Private copy of the external ``gtopt_case_2y`` case.

    The case lives in the external case repository (``GTOPT_CASES_DIR``,
    see ``tools/get_cases.sh``).  The reducer writes new parquet files
    next to the originals, so each test works on its own copy.
    """
    src = external_case_path(_CASE_REL)
    if src is None or not (src / f"{_CASE_NAME}.json").is_file():
        pytest.skip(missing_case_reason(_CASE_REL))
    dst = tmp_path / _CASE_NAME
    shutil.copytree(src, dst)
    return dst


@pytest.fixture
def unique_tag(request: pytest.FixtureRequest, case_2y_dir: Path) -> Iterator[str]:
    """Give each test its own ``reduced_tag`` so parallel pytest workers
    don't trample each other's parquet outputs.  Cleans up after."""
    tag = f"red40_{request.node.name.replace('test_', '')[:24]}"
    line_dir = case_2y_dir / "Line"
    pattern = f"*_{tag}.parquet"
    for p in line_dir.glob(pattern):
        p.unlink()
    yield tag
    for p in line_dir.glob(pattern):
        p.unlink()


def test_reduce_2y_emits_three_parquets(case_2y_dir: Path, unique_tag) -> None:
    """Reduce → 3 _{unique_tag} parquets exist with correct shape."""
    case = load_case(case_2y_dir / f"{_CASE_NAME}.json")
    cfg = ReduceConfig(
        target_buses=40,
        reduced_tag=unique_tag,
        parquet_case_dir=str(case_2y_dir),
        transport_only=True,
        loss_mode="off",
    )
    result = reduce_case(case, cfg)
    n_corridors = len(result.case.array("line_array"))

    line_dir = case_2y_dir / "Line"
    # Expected temporal shape, derived from the case's own long inputs so the
    # test survives fixture regeneration (active = 1 row/stage, tmax = 1
    # row/(stage, block)).
    n_stages = pq.read_table(line_dir / "active.parquet").to_pandas()["stage"].nunique()
    n_ticks = (
        pq.read_table(line_dir / "tmax_ab.parquet")
        .to_pandas()[["stage", "block"]]
        .drop_duplicates()
        .shape[0]
    )
    for field in ("active", "tmax_ab", "tmax_ba"):
        p = line_dir / f"{field}_{unique_tag}.parquet"
        assert p.exists(), f"missing {p}"
        df = to_wide_layout(pq.read_table(p).to_pandas())
        assert df is not None
        uid_cols = [c for c in df.columns if c.startswith("uid:")]
        assert len(uid_cols) == n_corridors, (
            f"{field}: expected {n_corridors} corridor cols, got {len(uid_cols)}"
        )
        # Shape sanity: active has one row per stage; tmax_ab one per (stage, block).
        if field == "active":
            assert len(df) == n_stages, f"active rows must equal stages ({n_stages})"
            assert (df[uid_cols] >= 0).all().all()
            assert (df[uid_cols] <= 1).all().all()
        else:
            assert len(df) == n_ticks, (
                f"tmax rows must equal stage-block ticks ({n_ticks})"
            )
            assert (df[uid_cols] >= 0).all().all(), "tmax_ab must be non-negative"
        assert not df.isna().any().any(), f"{field} has NaN"


def test_reduce_2y_rewrites_json_to_new_stems(case_2y_dir: Path, unique_tag) -> None:
    case = load_case(case_2y_dir / f"{_CASE_NAME}.json")
    cfg = ReduceConfig(
        target_buses=40,
        reduced_tag=unique_tag,
        parquet_case_dir=str(case_2y_dir),
        transport_only=True,
        loss_mode="off",
    )
    result = reduce_case(case, cfg)
    for ln in result.case.array("line_array"):
        assert ln["active"] == f"active_{unique_tag}"
        assert ln["tmax_ab"] == f"tmax_ab_{unique_tag}"
        assert ln["tmax_ba"] == f"tmax_ba_{unique_tag}"


def test_reduce_2y_invariants(case_2y_dir: Path, unique_tag) -> None:
    """Every corridor's tmax at the first (stage, block) tick equals an
    independent fold of its originals: series members (local-simplify
    synthetic lines) take the minimum, parallel ones the sum over the
    active members, each in the direction it runs along the corridor."""
    case = load_case(case_2y_dir / f"{_CASE_NAME}.json")
    lines = {int(ln["uid"]): ln for ln in case.array("line_array")}
    cfg = ReduceConfig(
        target_buses=40,
        reduced_tag=unique_tag,
        parquet_case_dir=str(case_2y_dir),
        transport_only=True,
        loss_mode="off",
    )
    result = reduce_case(case, cfg)
    # the reduction must exercise merged (synthetic) members
    assert any(
        u in result.merge_trees for eq in result.aggregated_lines for u in eq.absorbed
    )

    line_dir = case_2y_dir / "Line"
    act_df = pq.read_table(line_dir / "active.parquet").to_pandas()
    tmax = {
        f: pq.read_table(line_dir / f"{f}.parquet").to_pandas()
        for f in ("tmax_ab", "tmax_ba")
    }
    stage, block = (int(v) for v in tmax["tmax_ab"][["stage", "block"]].iloc[0])

    def active(uid: int) -> bool:
        rows = act_df[(act_df["uid"] == uid) & (act_df["stage"] == stage)]
        if len(rows):
            return bool(rows["value"].iloc[0])
        value = lines[uid].get("active", 1)
        assert not isinstance(value, str), f"uid {uid}: active stem without data"
        return bool(value)

    def cap(uid: int, field: str) -> float:
        df = tmax[field]
        rows = df[(df["uid"] == uid) & (df["stage"] == stage) & (df["block"] == block)]
        if len(rows):
            return float(rows["value"].iloc[0])
        value = lines[uid].get(field)
        assert not isinstance(value, str), f"uid {uid}: {field} stem without data"
        return math.inf if value is None else float(value)

    def fold(node: MergeNode) -> tuple[bool, float, float]:
        if node.kind == "line":
            return active(node.uid), cap(node.uid, "tmax_ab"), cap(node.uid, "tmax_ba")
        parts = []
        for child, forward in node.children:
            on, ab, ba = fold(child)
            parts.append((on, ab, ba) if forward else (on, ba, ab))
        if node.kind == "series":
            return (
                all(p[0] for p in parts),
                min(p[1] for p in parts),
                min(p[2] for p in parts),
            )
        return (
            any(p[0] for p in parts),
            sum(p[1] for p in parts if p[0]),
            sum(p[2] for p in parts if p[0]),
        )

    red = {
        f: _wide(pq.read_table(line_dir / f"{f}_{unique_tag}.parquet").to_pandas())
        for f in ("tmax_ab", "tmax_ba")
    }
    checked = 0
    for eq in result.aggregated_lines:
        forward = eq.absorbed_forward or [True] * len(eq.absorbed)
        members = [
            (
                result.merge_trees.get(u)
                or MergeNode(kind="line", uid=u, a_uid=0, b_uid=0),
                fwd,
            )
            for u, fwd in zip(eq.absorbed, forward)
        ]
        _, exp_ab, exp_ba = fold(
            MergeNode(
                kind="parallel", uid=eq.uid, a_uid=0, b_uid=0, children=tuple(members)
            )
        )
        for field, expected in (("tmax_ab", exp_ab), ("tmax_ba", exp_ba)):
            df = red[field]
            col = f"uid:{eq.uid}"
            if not math.isfinite(expected):
                assert col not in df.columns
                continue
            row = df[(df["stage"] == stage) & (df["block"] == block)]
            assert float(row[col].iloc[0]) == pytest.approx(expected, rel=1e-9), (
                f"corridor {eq.uid} {field} at (stage {stage}, block {block})"
            )
            checked += 1
    assert checked > 0


def test_reduce_2y_re_run_does_not_re_aggregate(case_2y_dir: Path, unique_tag) -> None:
    """Re-running with the same tag overwrites without re-reading its own
    output parquets (sanity: no exponential growth, no recursive uid:N
    columns referencing the reduced uids)."""
    case = load_case(case_2y_dir / f"{_CASE_NAME}.json")
    cfg = ReduceConfig(
        target_buses=40,
        reduced_tag=unique_tag,
        parquet_case_dir=str(case_2y_dir),
        transport_only=True,
        loss_mode="off",
    )
    reduce_case(case, cfg)
    # Run a second time — must produce identical-shape outputs.
    case2 = load_case(case_2y_dir / f"{_CASE_NAME}.json")
    reduce_case(case2, cfg)
    line_dir = case_2y_dir / "Line"
    for field in ("active", "tmax_ab", "tmax_ba"):
        p = line_dir / f"{field}_{unique_tag}.parquet"
        df = to_wide_layout(pq.read_table(p).to_pandas())
        assert df is not None
        uid_cols = [c for c in df.columns if c.startswith("uid:")]
        # Equivalent line uids start at 100_001 + N; never collide with
        # the original uid range (≤ 330 for this case).
        for col in uid_cols:
            uid = int(col[4:])
            assert uid > 1000, f"reduced corridor uid {uid} too small"
