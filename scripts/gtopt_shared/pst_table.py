# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Controllable phase-shifting transformers (PST) for the converters.

PLP and PLEXOS model a phase-shifting transformer as a fixed reactance;
gtopt can optimise its angle (``Line.phase_shift_mode = "controllable"``
with ``phase_shift_min_deg`` / ``phase_shift_max_deg``).  The lines to mark
and their angle ranges come from

* a small cited CSV table: the bundled ``plp2gtopt/data/cl_pst.csv``
  (Chilean SEN: S/E Cerro Navia 220 kV) or a user file with the columns
  ``name, phase_shift_min_deg, phase_shift_max_deg[, reactance][, source]``
  (``--controllable-pst off|on|CSV``), and
* inline declarations ``--pst NAME:MIN:MAX`` (repeatable), which add a
  line or override the table row of the same name.

``reactance`` (the converter's own units, Ohm for PLP) is optional: blank
keeps the source's X.

Shared by ``plp2gtopt`` and ``plexos2gtopt``.
"""

from __future__ import annotations

import csv
import logging
import math
from collections.abc import Iterable, Mapping
from pathlib import Path
from typing import Any, NamedTuple

from gtopt_shared.resources import package_data_file

_LOG = logging.getLogger(__name__)

#: ``--controllable-pst on``: the bundled Chilean table.
BUILTIN_PST_TABLE = "on"
#: Accepted spellings of the bundled table (``builtin`` kept as an alias).
_BUILTIN_SPECS = frozenset({BUILTIN_PST_TABLE, "builtin"})


class PstRange(NamedTuple):
    """Angle range [deg] and optional reactance override of a PST."""

    min_deg: float
    max_deg: float
    reactance: float | None = None


def builtin_pst_table_path() -> Path:
    """Path of the bundled ``plp2gtopt/data/cl_pst.csv``."""
    return package_data_file(
        "plp2gtopt", "data", "cl_pst.csv", purpose="--controllable-pst table"
    )


def _check_range(where: str, name: str, lo: float, hi: float) -> None:
    if not (math.isfinite(lo) and math.isfinite(hi)) or lo > hi:
        raise ValueError(
            f"{where}: line '{name}': need finite "
            f"phase_shift_min_deg <= phase_shift_max_deg (got {lo}, {hi})"
        )


def load_pst_table(spec: str) -> dict[str, PstRange]:
    """Read a PST table into ``{line_name: PstRange}``.

    ``spec`` is :data:`BUILTIN_PST_TABLE` (or ``builtin``) or a CSV path.
    Raises ``ValueError`` on a missing column, a non-finite angle,
    ``min > max``, a non-positive reactance or a duplicate line name.
    """
    path = builtin_pst_table_path() if spec in _BUILTIN_SPECS else Path(spec)
    table: dict[str, PstRange] = {}
    with path.open(newline="", encoding="utf-8") as fh:
        reader = csv.DictReader(fh)
        need = {"name", "phase_shift_min_deg", "phase_shift_max_deg"}
        missing = need - set(reader.fieldnames or [])
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        for row in reader:
            name = (row["name"] or "").strip()
            if not name:
                continue
            try:
                lo = float(row["phase_shift_min_deg"])
                hi = float(row["phase_shift_max_deg"])
            except ValueError as exc:
                raise ValueError(f"{path}: line '{name}': {exc}") from exc
            _check_range(str(path), name, lo, hi)
            reactance = _reactance(str(path), name, row.get("reactance"))
            if name in table:
                raise ValueError(f"{path}: duplicate line '{name}'")
            table[name] = PstRange(lo, hi, reactance)
    return table


def _reactance(where: str, name: str, text: str | None) -> float | None:
    """The optional ``reactance`` cell: blank → ``None`` (the source's X)."""
    text = (text or "").strip()
    if not text:
        return None
    try:
        value = float(text)
    except ValueError as exc:
        raise ValueError(f"{where}: line '{name}': {exc}") from exc
    if not (math.isfinite(value) and value > 0.0):
        raise ValueError(
            f"{where}: line '{name}': reactance must be finite and > 0 (got {value})"
        )
    return value


def parse_pst_spec(spec: str) -> tuple[str, PstRange]:
    """Parse one ``--pst NAME:MIN:MAX`` declaration.

    The line name may itself contain ``:``: the LAST two fields are the
    angles.  Raises ``ValueError`` on a malformed spec, a non-finite angle
    or ``MIN > MAX``.
    """
    parts = spec.rsplit(":", 2)
    if len(parts) != 3 or not parts[0].strip():
        raise ValueError(f"--pst '{spec}': expected NAME:MIN_DEG:MAX_DEG")
    name = parts[0].strip()
    try:
        lo = float(parts[1])
        hi = float(parts[2])
    except ValueError as exc:
        raise ValueError(f"--pst '{spec}': {exc}") from exc
    _check_range("--pst", name, lo, hi)
    return name, PstRange(lo, hi)


def pst_spec_type(spec: str) -> str:
    """``argparse`` type of ``--pst``: validates, returns the text."""
    import argparse  # pylint: disable=import-outside-toplevel

    try:
        parse_pst_spec(spec)
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc
    return spec


def build_pst_table(
    table_spec: str | None, pst_specs: Iterable[str] | None
) -> dict[str, PstRange]:
    """The PST table of a conversion: ``--controllable-pst`` + ``--pst``.

    ``table_spec`` ``None`` / ``"off"`` starts empty; ``--pst`` entries
    add lines or replace the table row of the same name (a declared range
    keeps the table's reactance override, if any).
    """
    table: dict[str, PstRange] = (
        load_pst_table(table_spec) if table_spec and table_spec != "off" else {}
    )
    for spec in pst_specs or ():
        name, rng = parse_pst_spec(spec)
        old = table.get(name)
        table[name] = PstRange(
            rng.min_deg, rng.max_deg, old.reactance if old is not None else None
        )
    return table


def apply_pst_to_lines(
    lines: list[dict[str, Any]],
    table: Mapping[str, PstRange],
    *,
    origin: str = "--pst",
) -> list[str]:
    """Mark the ``table`` lines of a ``line_array`` as controllable PSTs.

    Each matching line gets ``type = "transformer"``,
    ``phase_shift_mode = "controllable"`` and the angle range; a table
    reactance replaces the line's.  A line without reactance (a DC link,
    no KVL row) is left unchanged with a warning.  Names of the table that
    match no line are logged at INFO (the bundled table is national; most
    cases do not hold its lines).  Returns the names applied.
    """
    applied: list[str] = []
    by_name = {ln.get("name"): ln for ln in lines}
    for name, rng in table.items():
        line = by_name.get(name)
        if line is None:
            _LOG.info("%s: line '%s' not in this case; left unchanged", origin, name)
            continue
        if rng.reactance is not None:
            line["reactance"] = rng.reactance
        if "reactance" not in line:
            _LOG.warning(
                "%s: line '%s' has no reactance (no KVL row): the angle "
                "has no effect; left unchanged",
                origin,
                name,
            )
            continue
        line["type"] = "transformer"
        line["phase_shift_mode"] = "controllable"
        line["phase_shift_min_deg"] = rng.min_deg
        line["phase_shift_max_deg"] = rng.max_deg
        line.pop("phase_shift_deg", None)
        applied.append(name)
    return applied


__all__ = [
    "BUILTIN_PST_TABLE",
    "PstRange",
    "apply_pst_to_lines",
    "build_pst_table",
    "builtin_pst_table_path",
    "load_pst_table",
    "parse_pst_spec",
    "pst_spec_type",
]
