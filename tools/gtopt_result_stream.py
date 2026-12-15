# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Layout-agnostic access to gtopt result streams for the ``tools/`` scripts.

The ``tools/`` checkers read a few result streams of a solved case
(``Generator/generation_sol``, ``Bus/balance_dual``, ...).  gtopt writes a
stream in several layouts (``output_partition = per_scene`` (default) /
``per_phase``, Parquet or CSV shards, plain or compressed, or a single
flat file), so the checkers never hard-code paths such as
``<field>_s0_p0.csv``: they go through
:mod:`gtopt_shared.output_reader`, wrapped here.

``gtopt_shared`` is imported from THIS checkout (``<checkout>/scripts``),
never from an unrelated installed copy.
"""

from __future__ import annotations

import math
import sys
from pathlib import Path

import pandas as pd

_SCRIPTS = Path(__file__).resolve().parent.parent / "scripts"
if (_SCRIPTS / "gtopt_shared").is_dir() and str(_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(_SCRIPTS))

from gtopt_shared import output_reader  # pylint: disable=wrong-import-position


def has_stream(out_dir: str | Path, stem: str) -> bool:
    """True when stream @p stem (``"<Class>/<field>"``) exists in any layout."""
    return output_reader.find_stream(out_dir, stem) is not None


def read_stream(out_dir: str | Path, stem: str, **filters: int) -> pd.DataFrame | None:
    """Stream @p stem as a long DataFrame (``scenario, stage, block, uid,
    value, phase, scene``), ``None`` when absent.  @p filters: ``scene``,
    ``phase``, ``stage``, ``block``, ``uid`` key filters."""
    return output_reader.read_stream_pandas(out_dir, stem, **filters)


def _require(out_dir: str | Path, stem: str, **filters: int) -> pd.DataFrame:
    df = read_stream(out_dir, stem, **filters)
    if df is None:
        raise FileNotFoundError(f"{stem} not found under {out_dir}")
    return df


def _num(value: object) -> float:
    """A cell value as float; an explicit null reads as 0 (gtopt omits or
    nulls zero cells)."""
    num = float(value)  # type: ignore[arg-type]
    return 0.0 if math.isnan(num) else num


def uid_values(out_dir: str | Path, stem: str, **filters: int) -> dict[int, float]:
    """``{uid: value}`` of a single-block long stream (later rows win).

    Raises :class:`FileNotFoundError` when the stream is absent."""
    df = _require(out_dir, stem, **filters)
    return {int(u): _num(v) for u, v in zip(df["uid"], df["value"], strict=True)}


def block_uid_values(
    out_dir: str | Path, stem: str, **filters: int
) -> dict[tuple[int, int], float]:
    """``{(block, uid): value}`` of a long stream; ``{}`` when absent."""
    df = read_stream(out_dir, stem, **filters)
    if df is None:
        return {}
    return {
        (int(b), int(u)): _num(v)
        for b, u, v in zip(df["block"], df["uid"], df["value"], strict=True)
    }
