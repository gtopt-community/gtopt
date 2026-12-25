# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read the medium-term base case (a ``plp2gtopt`` output directory).

The base supplies the topology, the hydro model and every schedule of
the consistent daily case.  What the layout needs from it is its hourly
grid: for every base hour h, the base block and stage it belongs to and
the block's position inside its stage.  ``plp2gtopt`` writes that grid as
``simulation.block_hour_map`` (``year, month, day, hour, block``, with
``hour`` = 1..24 for the hour *ending* at that time).
"""

from __future__ import annotations

import json
from dataclasses import dataclass
from datetime import datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import pyarrow.parquet as pq
from gtopt_shared.agreement_files import AgreementFile, agreement_files
from gtopt_shared.case_files import merge_system_files
from gtopt_shared.json_input import load_json
from gtopt_shared.json_input import json_files_in, logical_json_path


@dataclass
class BaseCase:
    """A loaded base case plus its hourly index arrays."""

    directory: Path
    json_path: Path
    data: dict[str, Any]
    origin: datetime
    #: 0-based index into ``simulation.block_array`` per base hour.
    hour_block: np.ndarray
    #: 0-based index into ``simulation.stage_array`` per base hour.
    hour_stage: np.ndarray
    #: 0-based position of the hour's block inside its stage.
    hour_position: np.ndarray
    #: The irrigation agreements the base keeps in their own files.
    agreements: tuple[AgreementFile, ...] = ()

    @property
    def simulation(self) -> dict[str, Any]:
        """The ``simulation`` section."""
        sim: dict[str, Any] = self.data["simulation"]
        return sim

    @property
    def system(self) -> dict[str, Any]:
        """The ``system`` section."""
        sys_: dict[str, Any] = self.data["system"]
        return sys_

    @property
    def input_directory(self) -> Path:
        """Directory the case's schedule files resolve against."""
        rel = self.data.get("options", {}).get("input_directory", ".")
        return (self.directory / rel).resolve()

    @property
    def end(self) -> datetime:
        """Exclusive end of the base horizon."""
        return self.origin + timedelta(hours=len(self.hour_block))

    def stage_uids(self) -> list[int]:
        """Stage uids in stage order."""
        return [int(s["uid"]) for s in self.simulation["stage_array"]]

    def block_uids(self) -> list[int]:
        """Block uids in block order."""
        return [int(b["uid"]) for b in self.simulation["block_array"]]


def find_case_json(directory: Path) -> Path:
    """The single case JSON of a converter output directory."""
    cands = [
        p
        for p in json_files_in(directory)
        if not logical_json_path(p).name.endswith(
            ("_state.json", ".provenance.json", "_report.json")
        )
    ]
    cases = []
    for p in cands:
        try:
            head = load_json(p)
        except (OSError, json.JSONDecodeError):
            continue
        if isinstance(head, dict) and "simulation" in head and "system" in head:
            cases.append(p)
    if len(cases) != 1:
        raise FileNotFoundError(
            f"{directory}: expected exactly one gtopt case JSON, found "
            f"{[p.name for p in cases]}"
        )
    return cases[0]


def block_stage_index(simulation: dict[str, Any]) -> tuple[np.ndarray, np.ndarray]:
    """Per block (block order): owning stage index and position in it."""
    blocks = simulation["block_array"]
    stage_of = np.full(len(blocks), -1, dtype=np.int64)
    pos_of = np.full(len(blocks), -1, dtype=np.int64)
    for s_idx, st in enumerate(simulation["stage_array"]):
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", len(blocks) - first))
        for k in range(count):
            stage_of[first + k] = s_idx
            pos_of[first + k] = k
    if (stage_of < 0).any():
        missing = int((stage_of < 0).sum())
        raise ValueError(f"{missing} blocks belong to no stage")
    return stage_of, pos_of


def hourly_index(
    rows: dict[str, np.ndarray], block_uids: list[int]
) -> tuple[datetime, np.ndarray]:
    """Origin and per-hour block index from a block-hour map table.

    Rows must cover a contiguous hourly range; ``hour`` is 1..24 (hour
    ending) and is converted to the hour start.
    """
    years, months, days, hours = (
        rows[k].astype(int) for k in ("year", "month", "day", "hour")
    )
    stamps = [
        datetime(int(y), int(m), int(d)) + timedelta(hours=int(h) - 1)
        for y, m, d, h in zip(years, months, days, hours, strict=True)
    ]
    order = np.argsort(np.array(stamps, dtype="datetime64[h]"), kind="stable")
    stamps = [stamps[i] for i in order]
    blocks = rows["block"].astype(int)[order]
    origin = stamps[0]
    for k, st in enumerate(stamps):
        if st != origin + timedelta(hours=k):
            raise ValueError(
                f"block_hour_map is not contiguous at {st:%Y-%m-%d %H:00} "
                f"(expected {origin + timedelta(hours=k):%Y-%m-%d %H:00})"
            )
    uid_pos = {u: i for i, u in enumerate(block_uids)}
    try:
        idx = np.array([uid_pos[int(b)] for b in blocks], dtype=np.int64)
    except KeyError as exc:
        raise ValueError(f"block_hour_map references unknown block {exc}") from None
    return origin, idx


def load_base(directory: Path | str) -> BaseCase:
    """Load a ``plp2gtopt`` output directory."""
    d = Path(directory)
    json_path = find_case_json(d)
    # the whole base case: its system_files fragments merged, so a daily
    # case built in another directory is complete and self-contained
    main = load_json(json_path)
    data = merge_system_files(main, json_path)
    sim = data["simulation"]
    bhm = sim.get("block_hour_map")
    if not isinstance(bhm, str):
        # ValueError: a bad input file is a usage error (main exits 2).
        raise ValueError(  # noqa: TRY004
            f"{json_path}: simulation.block_hour_map (a file name) is required "
            "to place the base stages on the calendar"
        )
    in_dir = (d / data.get("options", {}).get("input_directory", ".")).resolve()
    path = in_dir / bhm
    if path.suffix != ".parquet":
        path = path.with_suffix(".parquet")
    table = pq.read_table(path)
    rows = {c: table.column(c).to_numpy() for c in table.column_names}
    block_uids = [int(b["uid"]) for b in sim["block_array"]]
    origin, hour_block = hourly_index(rows, block_uids)
    stage_of, pos_of = block_stage_index(sim)
    return BaseCase(
        directory=d,
        json_path=json_path,
        data=data,
        origin=origin,
        hour_block=hour_block,
        hour_stage=stage_of[hour_block],
        hour_position=pos_of[hour_block],
        agreements=agreement_files(main, json_path),
    )
