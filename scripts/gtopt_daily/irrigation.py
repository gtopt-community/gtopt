# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Irrigation agreements (Laja, Maule) of the PLP base in a daily case.

``plp2gtopt --expand-water-rights`` writes the agreements for the PLP
stages and the PLP start date.  A daily case has other stages and starts
later, so two things have to be carried over:

* **stage sets**: a PAMPL constraint may name PLP stages
  (``for(stage in {30, 31})``, the irrigation-season rules of La
  Invernada).  :func:`remap_stage_sets` rewrites them to the new stages that
  hold most of their hours in those PLP stages.
* **ledgers**: the volume rights are accounts that PLP opens at its first
  stage.  :func:`ledger_states` reads their value at the daily start from
  the published PLP results (``plplajam.csv`` / ``plpmaule.csv`` of
  ``OPLP.zip``), where the inflows of the first month are known and every
  simulation agrees.
"""

from __future__ import annotations

import csv
import io
import re
import zipfile
from collections.abc import Collection, Iterator, Mapping, Sequence
from pathlib import Path
from typing import Any

import numpy as np

#: Laja ledger (``plplajam.csv``, hm3): gtopt right -> remaining volume.
LAJA_LEDGERS = {
    "laja_vol_der_riego": "vdrf",
    "laja_vol_der_electrico": "vdef",
    "laja_vol_der_mixto": "vdmf",
    "laja_vol_gasto_anticipado": "vgaf",
}
#: Maule ledger (``plpmaule.csv``, 1e3 hm3): gtopt right -> (column, whether
#: PLP accumulates the use, so the remaining volume is ``emax`` minus it).
MAULE_LEDGERS = {
    "maule_vol_gasto_elec_mensual": ("vmgemf", True),
    "maule_vol_gasto_elec_anual": ("vmgeaf", True),
    "maule_vol_gasto_riego_temp": ("vmgrtf", True),
    "maule_vol_compensacion_elec": ("vmdcef", False),
    "invernada_vol_econ": ("vmdeif", False),
}
_STAGE_SET = re.compile(r"stage in \{([0-9,\s]+)\}")
_STAGE_PARAM = re.compile(r"within\s+stage\s*:=")


def stage_map(base_stage_of_hour: np.ndarray, stages: Sequence[Any]) -> np.ndarray:
    """``[new stage][base stage]`` hours shared by both layouts."""
    out = np.zeros((len(stages), int(base_stage_of_hour.max()) + 1))
    for i, st in enumerate(stages):
        for block in st.blocks:
            idx, n = np.unique(base_stage_of_hour[list(block)], return_counts=True)
            out[i, idx] += n
    return out


def remap_stage_sets(
    text: str, shared: np.ndarray, base_uids: Sequence[int]
) -> tuple[str, int]:
    """*text* with every ``stage in {...}`` on the new stages; sets changed.

    A new stage belongs to a set when at least half its hours do.  A set
    without any new stage becomes ``{0}`` (no stage has that uid).  Raises
    ``ValueError`` for a stage-indexed parameter table, which would need new
    values.
    """
    if any(_STAGE_PARAM.search(ln.split("#", 1)[0]) for ln in text.splitlines()):
        raise ValueError("PAMPL parameter indexed by PLP stage: not supported")
    column = {int(u): k for k, u in enumerate(base_uids)}
    total = shared.sum(axis=1)

    def swap(m: re.Match[str]) -> str:
        cols = [column[int(x)] for x in m.group(1).split(",") if int(x) in column]
        inside = shared[:, cols].sum(axis=1) if cols else np.zeros(len(total))
        new = [i + 1 for i in np.flatnonzero(2 * inside >= total) if inside[i] > 0]
        return "stage in {" + ", ".join(str(u) for u in new or [0]) + "}"

    return _STAGE_SET.subn(swap, text)


def remap_table_stages(tables: Sequence[dict[str, Any]], shared: np.ndarray) -> int:
    """Move the ``per_stage`` lists of operation tables to the new stages.

    A new stage takes the value of the base stage it shares most hours with.
    Returns the number of lists changed.
    """
    source = shared.argmax(axis=1)
    lists = 0
    for table in tables:
        for name, values in table.get("per_stage", {}).items():
            table["per_stage"][name] = [values[int(k)] for k in source]
            lists += 1
    return lists


def _open_result(source: Path, name: str) -> Iterator[list[str]]:
    """Rows of the PLP result *name* in a directory or an ``OPLP.zip``."""
    if source.is_dir():
        with (source / name).open(encoding="latin-1", newline="") as fh:
            yield from csv.reader(fh, skipinitialspace=True)
        return
    with zipfile.ZipFile(source) as zf, zf.open(name) as raw:
        yield from csv.reader(
            io.TextIOWrapper(raw, encoding="latin-1"), skipinitialspace=True
        )


def _stage_ends(
    source: Path, name: str, columns: Collection[str], stages: Collection[int]
) -> dict[tuple[int, str], float]:
    """Stage-end value of *columns*; raises when the simulations differ."""
    rows = _open_result(source, name)
    head = [h.strip() for h in next(rows)]
    at = {c: head.index(c) for c in columns}
    stage = head.index("Etapa")
    out: dict[tuple[int, str], float] = {}
    for row in rows:
        s = int(row[stage])
        if s not in stages:
            continue
        for c, k in at.items():
            v = float(row[k])
            if abs(out.setdefault((s, c), v) - v) > 1e-9 * max(1.0, abs(v)):
                raise ValueError(
                    f"{name}: {c} of stage {s} differs between simulations: the "
                    "daily start is after the known weeks of this PLP"
                )
    return out


def ledger_states(
    source: Path,
    rights: Sequence[Mapping[str, Any]],
    stage: int,
    fraction: float,
) -> dict[str, float]:
    """``{right: volume}`` at *fraction* of the PLP stage *stage* (1-based).

    Linear between the stage-end values of the PLP results; the start of
    the first stage is the right's own ``eini``.
    """
    ends = {stage - 1, stage}
    laja = _stage_ends(source, "plplajam.csv", set(LAJA_LEDGERS.values()), ends)
    maule = _stage_ends(
        source, "plpmaule.csv", {c for c, _ in MAULE_LEDGERS.values()}, ends
    )
    out: dict[str, float] = {}
    for right in rights:
        name = str(right["name"])
        if name in LAJA_LEDGERS:
            values = [laja.get((s, LAJA_LEDGERS[name])) for s in (stage - 1, stage)]
        elif name in MAULE_LEDGERS:
            col, spent = MAULE_LEDGERS[name]
            values = []
            for s in (stage - 1, stage):
                v = maule.get((s, col))
                if v is not None:
                    v = 1000.0 * v
                    if spent:
                        v = _first(right["emax"]) - v
                values.append(v)
        else:
            continue
        before, after = values
        if after is None:
            raise ValueError(f"no PLP stage {stage} in the results of {source}")
        if before is None:
            before = float(right.get("eini", 0.0))
        out[name] = max(0.0, before + fraction * (after - before))
    return out


def _first(value: Any) -> float:
    """First number of a scalar or nested schedule."""
    while isinstance(value, list):
        value = value[0]
    return float(value)
