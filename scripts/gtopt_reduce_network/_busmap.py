# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CSV (de)serialisation for the three audit artefacts:

* ``busmap.csv`` — original_bus_uid → cluster_bus_uid
* ``linemap.csv`` — original_line_uid → equivalent_line_uid (+ rule)
* ``aggregator_table.csv`` — per-component bus rewrite with share
* ``state_map.csv`` — the cascade state map of the reduction (a reduced
  level's cuts onto the full network; see :func:`linemap_state_map_rows`)

Plus a ``reducer_config.json`` writer for reproducibility.
"""

from __future__ import annotations

import csv
import json
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Any, Iterable


@dataclass(slots=True, frozen=True)
class BusmapRow:
    original_bus_uid: int
    cluster_bus_uid: int


@dataclass(slots=True, frozen=True)
class LinemapRow:
    original_line_uid: int
    equivalent_line_uid: int | None  # None = intra-cluster, dropped
    rule: str  # "parallel-merge" | "series-merge" | "inter-cluster" | "intra-cluster"


@dataclass(slots=True, frozen=True)
class AggregatorRow:
    component_kind: str  # "generator" | "demand" | "battery" | "turbine"
    component_uid: int
    original_bus_uid: int
    cluster_bus_uid: int
    share: float


# --- Generic helpers -------------------------------------------------------


def _write_csv(path: Path, rows: Iterable[Any], fieldnames: list[str]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=fieldnames)
        writer.writeheader()
        for row in rows:
            writer.writerow(asdict(row))


def _read_csv(path: Path, factory: Any) -> list[Any]:
    with path.open("r", encoding="utf-8", newline="") as f:
        reader = csv.DictReader(f)
        return [factory(**_coerce(row, factory)) for row in reader]


def _coerce(row: dict[str, str], factory: Any) -> dict[str, Any]:
    """Coerce CSV string fields to the dataclass field types."""
    annotations = getattr(factory, "__annotations__", {})
    out: dict[str, Any] = {}
    for k, v in row.items():
        if k not in annotations:
            continue
        ann = annotations[k]
        if v == "" or v is None:
            out[k] = None
            continue
        if ann is int or ann == "int":
            out[k] = int(v)
        elif ann is float or ann == "float":
            out[k] = float(v)
        elif "int" in str(ann):
            out[k] = int(v)
        elif "float" in str(ann):
            out[k] = float(v)
        else:
            out[k] = v
    return out


# --- busmap ----------------------------------------------------------------


def save_busmap(rows: Iterable[BusmapRow], path: str | Path) -> None:
    _write_csv(Path(path), rows, ["original_bus_uid", "cluster_bus_uid"])


def load_busmap(path: str | Path) -> list[BusmapRow]:
    return _read_csv(Path(path), BusmapRow)


# --- linemap ---------------------------------------------------------------


def save_linemap(rows: Iterable[LinemapRow], path: str | Path) -> None:
    _write_csv(
        Path(path),
        rows,
        ["original_line_uid", "equivalent_line_uid", "rule"],
    )


def load_linemap(path: str | Path) -> list[LinemapRow]:
    return _read_csv(Path(path), LinemapRow)


# --- state map (cascade cut transfer) ----------------------------------------

#: Linemap rules whose equivalent line's capacity is the SUM of its members'.
SUM_RULES = frozenset({"inter-cluster", "parallel-merge"})

STATE_MAP_FIELDS = [
    "from_class",
    "from_var",
    "from_uid",
    "to_class",
    "to_var",
    "to_uid",
    "coeff",
]


def linemap_state_map_rows(rows: Iterable[LinemapRow]) -> list[dict[str, Any]]:
    """State-map rows for ``CascadeTransition.inherit_cuts_state_map_file``.

    A cut learnt on the reduced network names the equivalent line's state
    (``Line:capainst:<equivalent uid>``, ...).  In the full network that
    corridor is the sum of its member lines, so each member gets a row
    ``x_reduced[equivalent] = Σ 1.0 · x_full[member]`` for every state
    variable of the line (``*``).  The cut is then installed on the members
    with the same coefficient, which is exact when the reduced corridor is
    a relaxation of its members (summed capacity, transport flow).

    Only sum rules (inter-cluster corridors, parallel merges) are emitted: a
    series merge's capacity is the members' minimum, not their sum, so its
    coefficients stay unmapped (``skip_cut``).  Intra-cluster lines have no
    equivalent and no state in the reduced level; identity rows are not
    needed (same uid resolves directly).
    """
    out: list[dict[str, Any]] = []
    for row in rows:
        eq = row.equivalent_line_uid
        if eq is None or row.rule not in SUM_RULES:
            continue
        if eq == row.original_line_uid:
            continue
        out.append(
            {
                "from_class": "Line",
                "from_var": "*",
                "from_uid": eq,
                "to_class": "Line",
                "to_var": "*",
                "to_uid": row.original_line_uid,
                "coeff": 1.0,
            }
        )
    out.sort(key=lambda r: (r["from_uid"], r["to_uid"]))
    return out


def save_state_map(rows: Iterable[LinemapRow], path: str | Path) -> None:
    """Write :func:`linemap_state_map_rows` of *rows* as a state-map CSV."""
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("w", encoding="utf-8", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=STATE_MAP_FIELDS)
        writer.writeheader()
        for row in linemap_state_map_rows(rows):
            writer.writerow(row)


# --- aggregator_table ------------------------------------------------------


def save_aggregator(rows: Iterable[AggregatorRow], path: str | Path) -> None:
    _write_csv(
        Path(path),
        rows,
        [
            "component_kind",
            "component_uid",
            "original_bus_uid",
            "cluster_bus_uid",
            "share",
        ],
    )


def load_aggregator(path: str | Path) -> list[AggregatorRow]:
    return _read_csv(Path(path), AggregatorRow)


# --- reducer_config.json ---------------------------------------------------


def save_reducer_config(config: dict[str, Any], path: str | Path) -> None:
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    with p.open("w", encoding="utf-8") as f:
        json.dump(config, f, indent=2, sort_keys=True)
        f.write("\n")


def load_reducer_config(path: str | Path) -> dict[str, Any]:
    with Path(path).open("r", encoding="utf-8") as f:
        return json.load(f)
