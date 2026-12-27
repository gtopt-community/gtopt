# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Planning values as gtopt uses them: schedules, input tables, loss mode.

One resolver for every check:

* :class:`CaseFields` gives the value of a scheduled field (``gcost``,
  ``pmin``, ``tmax_ab``, ``emax``, ``resistance``, ...) for any set of
  ``(scenario, stage, block, uid)`` rows, whatever form the planning uses:
  a number, an inline list (per stage, stage x block, or scenario x stage
  x block), or the name of an input table.  A value that cannot be
  resolved is NaN (unknown), never 0 and never "no limit", and the tables
  that were not found are listed in :attr:`CaseFields.missing`.
* :func:`line_loss_mode` gives the loss mode of a line with the same
  precedence as gtopt: ``lossless`` and ``line_losses_override`` can make
  the global setting win over the setting of the line.
"""

from __future__ import annotations

import logging
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.csv_dialect import CsvDialectError, csv_settings_from_options
from gtopt_shared.field_sched import (
    build_table_path,
    find_table_file,
    read_table_file,
)

from . import _sealed
from ._store import TIME_COLUMNS

log = logging.getLogger(__name__)

#: gtopt's default loss mode.
DEFAULT_LOSS_MODE = "adaptive"
NO_LOSS = "none"


# ── numbers ──────────────────────────────────────────────────────────


def number(value: object) -> float | None:
    """*value* as a float, or ``None`` when it is not a plain number."""
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return None
    return float(value)


def is_schedule(value: object) -> bool:
    """True for an inline list or the name of an input table."""
    return isinstance(value, (list, str))


# ── options ──────────────────────────────────────────────────────────


def model_options(planning: Mapping[str, Any]) -> dict[str, Any]:
    """``options.model_options`` (empty when absent)."""
    options = planning.get("options", {}) or {}
    return options.get("model_options", {}) or {}


def global_loss_mode(mopts: Mapping[str, Any]) -> str:
    """Loss mode of the model options alone."""
    if mopts.get("lossless") or mopts.get("use_line_losses") is False:
        return NO_LOSS
    return str(mopts.get("line_losses_mode") or DEFAULT_LOSS_MODE)


def global_mode_wins(mopts: Mapping[str, Any]) -> bool:
    """True when the global loss setting beats the setting of a line."""
    if mopts.get("lossless"):
        return True
    is_set = (
        mopts.get("use_line_losses") is not None
        or mopts.get("line_losses_mode") is not None
    )
    return bool(mopts.get("line_losses_override")) and is_set


def line_loss_mode(line: Mapping[str, Any], mopts: Mapping[str, Any]) -> str:
    """Loss mode *line* is solved with (gtopt's ``resolve_mode``, without
    the adaptive step: ``adaptive`` is returned as such)."""
    mode = global_loss_mode(mopts)
    if global_mode_wins(mopts):
        return mode
    use = line.get("use_line_losses")
    if use is False:
        return NO_LOSS
    if line.get("line_losses_mode"):
        return str(line["line_losses_mode"])
    if use:
        return mode if mode != NO_LOSS else DEFAULT_LOSS_MODE
    return mode


# ── scheduled fields ─────────────────────────────────────────────────


def input_roots(
    planning: Mapping[str, Any], case_dirs: Iterable[Path]
) -> tuple[Path, ...]:
    """Directories that may hold the ``<Class>/<name>`` input tables:
    ``options.input_directory`` as written, relative to each of
    *case_dirs*, then the case dirs themselves (a case that was moved)."""
    options = planning.get("options", {}) or {}
    raw = Path(str(options.get("input_directory") or "."))
    dirs = list(case_dirs)
    out = [raw] if raw.is_absolute() else [d / raw for d in dirs]
    out += dirs
    return tuple(dict.fromkeys(out))


class CaseFields:
    """Values of the scheduled fields of one planning (module doc)."""

    def __init__(
        self, planning: Mapping[str, Any], case_dirs: Iterable[Path] = ()
    ) -> None:
        self.planning = planning
        self.roots = input_roots(planning, case_dirs)
        options = planning.get("options", {}) or {}
        self._format = str(options.get("input_format") or "parquet")
        self._csv = csv_settings_from_options(options)
        self._tables: dict[tuple[str, str], pd.DataFrame | None] = {}
        self._largest: dict[tuple[str, str], dict[int, float]] = {}
        #: ``Class/table`` names that were not found or not readable.
        self.missing: set[str] = set()
        sim = planning.get("simulation", {}) or {}
        self._scen = _positions(sim.get("scenario_array"))
        stages = sim.get("stage_array") or []
        self._stage = _positions(stages)
        self._block = _positions(sim.get("block_array"))
        self._first = np.array(
            [int(s.get("first_block") or 0) for s in stages] or [0], dtype=np.int64
        )

    def at(
        self, class_name: str, values: Mapping[int, Any], rows: pd.DataFrame
    ) -> np.ndarray:
        """Value for each row of *rows* (columns ``scenario``, ``stage``,
        ``block``, ``uid``) of the field whose raw planning value per uid
        is *values*.  NaN where the value is absent or unknown."""
        uids = rows["uid"].to_numpy()
        plain = {u: num for u, v in values.items() if (num := number(v)) is not None}
        out = rows["uid"].map(plain).to_numpy(dtype=np.float64, na_value=np.nan)
        out = np.array(out)
        names: dict[str, list[int]] = {}
        for uid in np.unique(uids):
            raw = values.get(int(uid))
            if isinstance(raw, list):
                mask = uids == uid
                out[mask] = self._inline(raw, rows[mask])
            elif isinstance(raw, str):
                names.setdefault(raw, []).append(int(uid))
        for name, members in names.items():
            table = self._table(class_name, name)
            if table is None:
                continue
            mask = np.isin(uids, members)
            keys = [c for c in table.columns if c != "value"]
            out[mask] = (
                rows.loc[mask, keys]
                .merge(table, on=keys, how="left")["value"]
                .to_numpy(dtype=np.float64)
            )
        return out

    def largest(self, class_name: str, uid: int, value: Any) -> float | None:
        """Largest value a field takes over the horizon (``None`` when it
        is absent or unknown)."""
        num = number(value)
        if num is not None:
            return num
        leaves: list[float] = []
        if isinstance(value, list):
            leaves = _leaves(value)
        elif isinstance(value, str):
            return self._table_max(class_name, value).get(uid)
        return max(leaves) if leaves else None

    def _table_max(self, class_name: str, name: str) -> dict[int, float]:
        """Largest value per uid of an input table (computed once)."""
        key = (class_name, name)
        if key not in self._largest:
            table = self._table(class_name, name)
            self._largest[key] = (
                {}
                if table is None
                else table.groupby("uid")["value"].max().dropna().to_dict()
            )
        return self._largest[key]

    def _inline(self, value: list[Any], rows: pd.DataFrame) -> np.ndarray:
        """Inline list: 1 level = per stage, 2 = stage x block of the
        stage, 3 = scenario x stage x block (as the C++ schedules)."""
        stage = _index(rows["stage"], self._stage)
        block = (
            _index(rows["block"], self._block)
            - self._first[np.clip(stage, 0, self._first.size - 1)]
        )
        scen = _index(rows["scenario"], self._scen)
        depth = _depth(value)
        path = {1: (stage,), 2: (stage, block), 3: (scen, stage, block)}.get(depth)
        out = np.full(len(rows), np.nan)
        if path is None:
            return out
        array = _padded(value, depth)
        inside = np.ones(len(rows), dtype=bool)
        for pos, size in zip(path, array.shape):
            inside &= (pos >= 0) & (pos < size)
        out[inside] = array[tuple(pos[inside] for pos in path)]
        return out

    def _table(self, class_name: str, name: str) -> pd.DataFrame | None:
        key = (class_name, name)
        if key not in self._tables:
            self._tables[key] = self._load(class_name, name)
        return self._tables[key]

    def _load(self, class_name: str, name: str) -> pd.DataFrame | None:
        for root in self.roots:
            path = find_table_file(
                build_table_path(root, class_name, name), self._format
            )
            if path is None:
                continue
            try:
                return _uid_table(read_table_file(path, self._csv))
            except (CsvDialectError, OSError, ValueError, KeyError) as exc:
                log.warning("cannot read %s: %s", path, exc)
                break
        self.missing.add(build_table_path("", class_name, name))
        return None


def _positions(rows: list[dict[str, Any]] | None) -> dict[int, int]:
    return {int(r.get("uid", i + 1)): i for i, r in enumerate(rows or [])}


def _index(column: pd.Series, positions: dict[int, int]) -> np.ndarray:
    """Position of every uid of *column* (uid - 1 without a time array)."""
    if not positions:
        return column.to_numpy(np.int64) - 1
    return column.map(positions).fillna(-1).to_numpy(np.int64)


def _depth(value: Any) -> int:
    depth = 0
    while isinstance(value, list) and value:
        depth += 1
        value = value[0]
    return depth


def _padded(value: list[Any], depth: int) -> np.ndarray:
    """Nested list as a *depth*-dimensional array, NaN where it is short
    or holds no number."""
    if depth == 1:
        nums = [number(v) for v in value]
        return np.array([np.nan if v is None else v for v in nums])
    parts = [_padded(v if isinstance(v, list) else [], depth - 1) for v in value]
    shape = tuple(max(p.shape[k] for p in parts) for k in range(depth - 1))
    out = np.full((len(parts), *shape), np.nan)
    for i, part in enumerate(parts):
        where: tuple[Any, ...] = (i,) + tuple(slice(n) for n in part.shape)
        out[where] = part
    return out


def _leaves(value: Any) -> list[float]:
    if isinstance(value, list):
        return [x for item in value for x in _leaves(item)]
    num = number(value)
    return [] if num is None else [num]


def _uid_table(frame: pd.DataFrame) -> pd.DataFrame:
    """Input table as ``[scenario,] [stage,] [block,] uid, value``."""
    tcols = [c for c in TIME_COLUMNS if c in frame.columns]
    if "uid" not in frame.columns or "value" not in frame.columns:
        ucols = [c for c in frame.columns if str(c).startswith("uid:")]
        frame = frame.melt(
            id_vars=tcols, value_vars=ucols, var_name="uid", value_name="value"
        )
        frame["uid"] = frame["uid"].str.slice(4)
    keys = [*tcols, "uid"]
    out = frame[[*keys, "value"]].dropna(subset=keys)
    out = out.astype({**{k: "int64" for k in keys}, "value": "float64"})
    return out.drop_duplicates(subset=keys, keep="last")


def fields_of(planning: Mapping[str, Any], results_dir: Path) -> CaseFields:
    """The :class:`CaseFields` of *planning*: the one of the running
    analysis, else a new one that looks for the tables next to
    *results_dir*."""
    store = _sealed.current().store
    shared = getattr(store, "fields", None)
    if isinstance(shared, CaseFields) and shared.planning is planning:
        return shared
    return CaseFields(planning, (results_dir, results_dir.parent))
