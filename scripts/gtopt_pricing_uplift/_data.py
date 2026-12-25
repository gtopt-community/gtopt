# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read the planning + solved outputs the uplift metrics need."""

from __future__ import annotations

import csv
import logging
from dataclasses import dataclass, field
from functools import cache
from pathlib import Path
from typing import Any, Mapping

import pandas as pd

from gtopt_check_output._reader import dataset_layout, open_dataset
from gtopt_shared.case_files import load_case_planning
from gtopt_shared.field_sched import (
    build_table_path,
    find_table_file,
    read_table_file,
    planning_input_root,
)

log = logging.getLogger(__name__)

#: (scenario, stage, block, uid) -> value
SeriesMap = dict[tuple[int, int, int, int], float]

_KEY = ["scenario", "stage", "block", "uid"]


@dataclass(frozen=True)
class Period:
    """One chronological block of one scenario."""

    scenario: int
    stage: int
    block: int
    duration: float
    stage_index: int
    block_index: int  #: position of the block inside its stage
    #: position of the scenario in ``scenario_array`` (3-D schedules)
    scenario_index: int = 0


@dataclass
class Case:
    """Planning-side description of the solved case."""

    planning: dict[str, Any]
    input_dir: Path
    #: scenario uid -> normalised probability weight
    scenario_weight: dict[int, float] = field(default_factory=dict)
    #: scenario uid -> chronological periods
    periods: dict[int, list[Period]] = field(default_factory=dict)
    bus_uid: dict[str, int] = field(default_factory=dict)
    bus_name: dict[int, str] = field(default_factory=dict)


def _uid_of(ref: Any, by_name: Mapping[str, int]) -> int | None:
    """Resolve an element reference (uid or name) to a uid."""
    if isinstance(ref, bool):
        return None
    if isinstance(ref, (int, float)):
        return int(ref)
    if isinstance(ref, str):
        if ref in by_name:
            return by_name[ref]
        if ref.lstrip("-").isdigit():
            return int(ref)
    return None


def name_index(items: list[dict[str, Any]]) -> dict[str, int]:
    """``name -> uid`` of a planning element array."""
    return {
        str(it["name"]): int(it["uid"])
        for it in items
        if "name" in it and isinstance(it.get("uid"), (int, float))
    }


def resolve_ref(ref: Any, items: list[dict[str, Any]]) -> int | None:
    """Resolve a uid-or-name reference against an element array."""
    return _uid_of(ref, name_index(items))


def scenario_weights(planning: Mapping[str, Any]) -> dict[int, float]:
    """``{scenario uid: probability}``, normalised to add up to 1."""
    scenarios = (planning.get("simulation") or {}).get("scenario_array") or [{"uid": 1}]
    probs = [float(sc.get("probability_factor", 1.0)) for sc in scenarios]
    total = sum(probs)
    return {
        int(sc.get("uid", 1)): prob / total if total > 0 else 1.0
        for sc, prob in zip(scenarios, probs, strict=True)
    }


def load_case(planning_path: Path, case_dir: Path | None = None) -> Case:
    """Load the planning JSON and derive the chronological period list."""
    planning = load_case_planning(planning_path)
    base = case_dir if case_dir is not None else planning_path.parent
    case = Case(planning=planning, input_dir=planning_input_root(planning, base))

    sim = planning.get("simulation", {}) or {}
    blocks = sim.get("block_array", []) or []
    stages = sim.get("stage_array", []) or []
    if not stages:
        stages = [{"uid": 1, "first_block": 0, "count_block": len(blocks)}]
    scenarios = sim.get("scenario_array", []) or [{"uid": 1}]

    chrono: list[tuple[int, int, float, int, int]] = []
    for s_idx, st in enumerate(stages):
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", len(blocks) - first))
        for b_idx, blk in enumerate(blocks[first : first + count]):
            chrono.append(
                (
                    int(st.get("uid", s_idx + 1)),
                    int(blk.get("uid", first + b_idx + 1)),
                    float(blk.get("duration", 1.0)),
                    s_idx,
                    b_idx,
                )
            )

    case.scenario_weight = scenario_weights(planning)
    for sc_idx, sc in enumerate(scenarios):
        suid = int(sc.get("uid", 1))
        case.periods[suid] = [
            Period(suid, stage, block, dur, s_idx, b_idx, sc_idx)
            for stage, block, dur, s_idx, b_idx in chrono
        ]

    buses = planning.get("system", {}).get("bus_array", []) or []
    case.bus_uid = name_index(buses)
    case.bus_name = {int(b["uid"]): str(b.get("name", b["uid"])) for b in buses}
    return case


def load_series(results_dir: Path, stem: str) -> SeriesMap | None:
    """Load an output stream as ``{(scenario, stage, block, uid): value}``.

    Accepts the long and the wide (``uid:N``) layouts, parquet or CSV
    shards.  Returns ``None`` when the stream is absent.  Entries the
    writer elided (zeros) are simply missing — callers default to 0.
    """
    dataset = open_dataset(results_dir, stem)
    if dataset is None:
        return None
    names = set(dataset.schema.names)
    id_cols = [c for c in ("scenario", "stage", "block") if c in names]
    if dataset_layout(dataset) == "long":
        df = dataset.to_table(columns=id_cols + ["uid", "value"]).to_pandas()
    else:
        uid_cols = [n for n in dataset.schema.names if n.startswith("uid:")]
        df = dataset.to_table(columns=id_cols + uid_cols).to_pandas()
        df = df.melt(
            id_vars=id_cols, value_vars=uid_cols, var_name="uid", value_name="value"
        )
        df["uid"] = df["uid"].str.split(":").str[1].astype("int64")
    for col in ("scenario", "stage", "block"):
        if col not in df.columns:
            df[col] = 1
    df = df.dropna(subset=["value"])
    out: SeriesMap = {}
    for row in df[_KEY + ["value"]].itertuples(index=False):
        out[(int(row[0]), int(row[1]), int(row[2]), int(row[3]))] = float(row[4])
    return out


def scene_scenarios(case: Case) -> dict[int, list[int]]:
    """``{scene uid: scenario uids}`` of the planning's ``scene_array``.

    Empty when the case has at most one scene: every scenario then shares
    one LP, and with it one capacity.
    """
    sim = case.planning.get("simulation", {}) or {}
    scenes = sim.get("scene_array") or []
    if len(scenes) < 2:
        return {}
    uids = list(case.scenario_weight)
    out: dict[int, list[int]] = {}
    for idx, scene in enumerate(scenes):
        first = int(scene.get("first_scenario", 0))
        count = int(scene.get("count_scenario", len(uids)))
        out[int(scene.get("uid", idx + 1))] = uids[first : first + count]
    return out


def scene_weights(case: Case) -> dict[int, float]:
    """``{scene uid: probability}`` (empty with at most one scene)."""
    return {
        scene: sum(case.scenario_weight[u] for u in uids)
        for scene, uids in scene_scenarios(case).items()
    }


#: (scene, stage, uid) -> value; scene ``None`` = common to all of them
StageSeries = dict[tuple[int | None, int, int], float]


def load_stage_series(results_dir: Path, stem: str, case: Case) -> StageSeries:
    """A stage-level stream (capacity) as ``{(scene, stage, uid): value}``.

    The rows carry no scenario (column 0), and every scene of an SDDP run
    builds its own capacity: only the scene of the shard / partition tells
    them apart.  With one scene the key is ``None``.
    """
    dataset = open_dataset(results_dir, stem)
    if dataset is None:
        return {}
    names = set(dataset.schema.names)
    by_scene = bool(scene_weights(case)) and "scene" in names
    id_cols = ["stage", *(["scene"] if by_scene else [])]
    if dataset_layout(dataset) == "long":
        df = dataset.to_table(columns=[*id_cols, "uid", "value"]).to_pandas()
    else:
        uid_cols = [n for n in dataset.schema.names if n.startswith("uid:")]
        df = dataset.to_table(columns=id_cols + uid_cols).to_pandas()
        df = df.melt(
            id_vars=id_cols, value_vars=uid_cols, var_name="uid", value_name="value"
        )
        df["uid"] = df["uid"].str.split(":").str[1].astype("int64")
    df = df.dropna(subset=["value"])
    scenes = df["scene"].astype("int64") if by_scene else [None] * len(df)
    return {
        (scene, int(stage), int(uid)): float(value)
        for scene, stage, uid, value in zip(
            scenes, df["stage"], df["uid"], df["value"], strict=True
        )
    }


def expected_stage_values(
    series: StageSeries, weights: dict[int, float]
) -> dict[tuple[int, int], float]:
    """``{(stage, uid): Σ probability(scene) · value}`` of a stage stream."""
    out: dict[tuple[int, int], float] = {}
    for (scene, stage, uid), value in series.items():
        prob = 1.0 if scene is None else weights.get(scene, 0.0)
        out[(stage, uid)] = out.get((stage, uid), 0.0) + prob * value
    return out


@cache
def _read_table(path: Path) -> pd.DataFrame:
    df = read_table_file(path)
    if "uid" not in df.columns or "value" not in df.columns:
        uid_cols = [c for c in df.columns if str(c).startswith("uid:")]
        index_cols = [c for c in df.columns if c in ("scenario", "stage", "block")]
        df = df.melt(
            id_vars=index_cols, value_vars=uid_cols, var_name="uid", value_name="value"
        )
        df["uid"] = df["uid"].str.slice(4).astype(int)
    return df


def _is_3d(value: list[Any]) -> bool:
    """True for a ``[scenario][stage][block]`` nested list."""
    for row in value:
        if isinstance(row, list):
            for cell in row:
                return isinstance(cell, list)
        else:
            return False
    return False


def _inline_value(value: list[Any], period: Period) -> float | None:
    """Value of an inline 1-D / 2-D / 3-D schedule array at ``period``."""
    if value and _is_3d(value):
        value = value[min(period.scenario_index, len(value) - 1)]
    if not value:
        return None
    row = value[min(period.stage_index, len(value) - 1)]
    if isinstance(row, list):
        if not row:
            return None
        return float(row[min(period.block_index, len(row) - 1)])
    return float(row)


def sched_value(
    value: Any,
    period: Period,
    uid: int,
    *,
    class_name: str,
    input_dir: Path,
) -> float | None:
    """Resolve one ``FieldSched`` value at ``period`` (``None`` if unset).

    Scalars broadcast; a 1-D array is per stage, a 2-D array per
    ``[stage][block]``, a 3-D array per ``[scenario][stage][block]``
    (e.g. a scenario-indexed ``Generator.gcost``); a string names an
    input table ``<input_dir>/<Class>/<name>`` (long or wide layout,
    optional ``scenario`` column).
    """
    if value is None or isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, list):
        return _inline_value(value, period)
    if isinstance(value, str):
        path = find_table_file(build_table_path(input_dir, class_name, value))
        if path is None:
            log.warning(
                "schedule table %s/%s/%s not found", input_dir, class_name, value
            )
            return None
        df = _read_table(path)
        sel = df[df["uid"] == uid]
        for col, key in (
            ("scenario", period.scenario),
            ("stage", period.stage),
            ("block", period.block),
        ):
            if col in sel.columns and (sel[col] == key).any():
                sel = sel[sel[col] == key]
        if sel.empty:
            return None
        return float(sel["value"].iloc[0])
    return None


def read_pricing_csv(results_dir: Path) -> list[dict[str, str]]:
    """Rows of ``pricing.csv`` (empty when the run wrote none)."""
    path = results_dir / "pricing.csv"
    if not path.is_file():
        return []
    with open(path, encoding="utf-8", newline="") as fh:
        return list(csv.DictReader(fh))
