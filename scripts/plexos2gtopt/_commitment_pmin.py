# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--commitment-pmin-table``: machine minimums for inertia / SSCC units.

PLEXOS gives many units that provide inertia or reserve (SSCC) no ``Min
Stable Level``; their commitment would then be "trivial"
(:mod:`plexos2gtopt._trivial_commitments`) and the unit declared always
available.  For such a unit being synchronised IS the decision that earns
the inertia / reserve, so it needs its machine minimum: a central is ON
with at least one machine at its technical minimum.

The table (CSV, columns ``generator, pmin_mw, source, note``; built from
Infotécnica machine data by :mod:`plexos2gtopt.infotecnica_pmin`) sets
``Commitment.pmin`` (scalar, MW) of the emitted commitment of a generator

* whose technology is selected (``--commitment-pmin-technologies``,
  default ``hydro,thermal``, :data:`DEFAULT_TECHNOLOGIES`; ``all`` also
  fills solar / wind / geothermal from 11.1.7), and
* that provides inertia or SSCC: it has an ``InertiaProvision`` or a
  ``ReserveProvision``, or a user constraint reads its commitment status
  (the inertia rows), and
* whose PLEXOS data give no Min Stable Level (no ``pmin`` emitted).

A ``pmin_mw`` of 0 leaves the commitment untouched (the unit has no
minimum and is declared available).  A forced-ON PLEXOS pin
(``fixed_status`` or ``must_run``) on a block whose ``pmax`` is below the
new minimum is released (``u`` left free there).  A small machine minimum (below ``small_pmin_mw``,
``--uc-small-pmin-mw``, default 2 MW) is not filled: the unit stays as
the PCP has it, with commitment minimum 0, and is declared available.
The exception never touches a unit with a PLEXOS Min Stable Level.
Every fill and every skipped small minimum is logged.
"""

from __future__ import annotations

import csv
import logging
import re
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.resources import package_data_path

from ._trivial_commitments import (
    as_tb,
    gens_by_key,
    referenced_commitment_names,
    stage_block_counts,
    strings_in,
)

logger = logging.getLogger(__name__)

#: ``--uc-small-pmin-mw`` default [MW]: a machine minimum below it is
#: treated as 0 (unit declared available).
DEFAULT_SMALL_PMIN_MW = 2.0

#: CSV columns of the table.
TABLE_COLUMNS: tuple[str, ...] = ("generator", "pmin_mw", "source", "note")

#: Commitment fields emitted after ``pmin`` by ``build_commitment_array``
#: (the fill keeps that order).
_AFTER_PMIN: tuple[str, ...] = (
    "fixed_status",
    "must_run",
    "initial_power",
    "max_starts",
    "min_starts",
    "starts_scope",
    "type",
    "description",
)


@dataclass(frozen=True)
class PminEntry:
    """One row of the table."""

    pmin_mw: float
    source: str = ""
    note: str = ""


@dataclass
class PminFillReport:
    """Outcome of :func:`apply_commitment_pmin_table`."""

    #: commitment name -> (pmin MW, source).
    filled: dict[str, tuple[float, str]] = field(default_factory=dict)
    #: Table generators with pmin 0 (stay without a minimum).
    zero: list[str] = field(default_factory=list)
    #: Table generators not used: name -> reason.
    unused: dict[str, str] = field(default_factory=dict)
    #: Forced-ON blocks released (pmax below the new minimum).
    released_on_blocks: int = 0
    #: Small units not filled (largest pmax <= the threshold): generator
    #: name -> (largest pmax, table pmin) [MW].
    small: dict[str, tuple[float, float]] = field(default_factory=dict)


#: ``--commitment-pmin-technologies`` default: only hydro and thermal units
#: get a filled minimum.  The technology comes from ``Generator.type``
#: (PLEXOS category, fuel attachment and name,
#: ``parsers.primary_energy_of_generator``), not the name suffix only:
#: ``thermal[:*]`` → ``thermal``, ``renewable:<x>`` → ``<x>`` (``hydro``,
#: ``solar``, ``wind``, ``geothermal``, …).  Other units have a minimum
#: only when PLEXOS declares a Min Stable Level.
DEFAULT_TECHNOLOGIES: frozenset[str] = frozenset({"hydro", "thermal"})


def generator_technology(gen: Mapping[str, Any] | None) -> str:
    """Technology key of *gen* (see :data:`DEFAULT_TECHNOLOGIES`)."""
    gtype = str((gen or {}).get("type") or "")
    family, _, sub = gtype.partition(":")
    if family == "thermal":
        return "thermal"
    return sub or family or "unknown"


def parse_technologies(text: str | None) -> frozenset[str] | None:
    """``"hydro,thermal"`` → set; ``"all"`` → ``None`` (no restriction)."""
    if text is None:
        return DEFAULT_TECHNOLOGIES
    items = {t.strip().lower() for t in str(text).split(",") if t.strip()}
    if "all" in items:
        return None
    if not items:
        raise ValueError("--commitment-pmin-technologies: empty list")
    return frozenset(items)


def fill_eligible(
    gen: Mapping[str, Any] | None,
    technologies: frozenset[str] | None = DEFAULT_TECHNOLOGIES,
) -> bool:
    """True when *gen*'s technology may get a filled minimum (``None`` =
    every technology)."""
    if technologies is None:
        return True
    return gen is not None and generator_technology(gen) in technologies


#: Columns of the documented-minimum CSV (one row per unit).
DOCUMENTED_COLUMNS: tuple[str, ...] = ("unit", "pmin_mw", "source", "url")

#: ``--commitment-pmin-documented`` default: the shipped CSV of minimums
#: documented and accepted by the CEN (MT reports, acceptance letters).
DEFAULT_DOCUMENTED = package_data_path(
    "plexos2gtopt", "data", "commitment_pmin_documented.csv"
)

_UNIT_SUFFIX_RX = re.compile(r"[ _]U\d+$")


def documented_generator(unit: str) -> str:
    """PLEXOS generator of a documented *unit* (``"LAJA_I U2"`` →
    ``"LAJA_I"``; a bare generator name is returned as is)."""
    return _UNIT_SUFFIX_RX.sub("", unit.strip())


def read_documented_pmin(path: Path) -> dict[str, PminEntry]:
    """Documented minimums per generator (CSV :data:`DOCUMENTED_COLUMNS`).

    The units of one generator (``<GEN> U<n>``) combine as a central: the
    smallest positive minimum (one machine at its minimum), 0 when every
    unit documents 0.

    Raises:
        ValueError: a missing column or a non-numeric / negative ``pmin_mw``.
    """
    per_gen: dict[str, list[tuple[str, float, str, str]]] = {}
    with path.open(newline="", encoding="utf-8") as fh:
        reader = csv.DictReader(fh)
        missing = {"unit", "pmin_mw"} - set(reader.fieldnames or [])
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        for row in reader:
            unit = (row.get("unit") or "").strip()
            if not unit:
                continue
            value = _pmin_value(path, unit, row.get("pmin_mw"))
            per_gen.setdefault(documented_generator(unit), []).append(
                (
                    unit,
                    value,
                    (row.get("source") or "").strip(),
                    (row.get("url") or "").strip(),
                )
            )
    out: dict[str, PminEntry] = {}
    for gen, units in per_gen.items():
        positive = [u for u in units if u[1] > 0.0]
        best = min(positive, key=lambda u: u[1]) if positive else units[0]
        value = best[1] if positive else 0.0
        out[gen] = PminEntry(
            value,
            f"documented: {best[2]} ({best[0]}); {best[3]}".strip("; "),
            "units: " + ", ".join(f"{u[0]} {u[1]:g}" for u in units),
        )
    return out


def _pmin_value(path: Path, name: str, raw: str | None) -> float:
    try:
        value = float(raw or "")
    except ValueError as exc:
        raise ValueError(f"{path}: {name}: pmin_mw {raw!r} is not a number") from exc
    if value < 0.0:
        raise ValueError(f"{path}: {name}: pmin_mw {value} < 0")
    return value


def with_documented(
    table: Mapping[str, PminEntry], documented: Mapping[str, PminEntry]
) -> dict[str, PminEntry]:
    """*table* with the *documented* minimums on top (priority 1)."""
    return {**table, **documented}


def read_commitment_pmin_table(path: Path) -> dict[str, PminEntry]:
    """Read the CSV table (see :data:`TABLE_COLUMNS`).

    Raises:
        ValueError: a missing column or a non-numeric / negative ``pmin_mw``.
    """
    out: dict[str, PminEntry] = {}
    with path.open(newline="", encoding="utf-8") as fh:
        reader = csv.DictReader(fh)
        missing = {"generator", "pmin_mw"} - set(reader.fieldnames or [])
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        for row in reader:
            name = (row.get("generator") or "").strip()
            if not name:
                continue
            value = _pmin_value(path, f"generator {name}", row.get("pmin_mw"))
            out[name] = PminEntry(
                value,
                (row.get("source") or "").strip(),
                (row.get("note") or "").strip(),
            )
    return out


def inertia_sscc_providers(system: Mapping[str, Any]) -> set[str]:
    """Generator names that provide inertia or SSCC (see the module doc)."""
    by_key = gens_by_key(system.get("generator_array", []) or [])

    def _name(ref: Any) -> str:
        gen = by_key.get(str(ref))
        return str(gen.get("name")) if gen is not None else str(ref)

    out = {
        _name(p.get("generator"))
        for arr in ("inertia_provision_array", "reserve_provision_array")
        for p in system.get(arr, []) or []
        if p.get("generator") is not None
    }
    refs = referenced_commitment_names(
        strings_in(system.get("user_constraint_array", []) or [])
    )
    out.update(
        _name(c.get("generator"))
        for c in system.get("commitment_array", []) or []
        if str(c.get("name")) in refs
    )
    return out


def _with_pmin(entry: Mapping[str, Any], pmin: float) -> dict[str, Any]:
    out: dict[str, Any] = {}
    placed = False
    for k, v in entry.items():
        if not placed and k in _AFTER_PMIN:
            out["pmin"] = pmin
            placed = True
        out[k] = v
    if not placed:
        out["pmin"] = pmin
    return out


def _release_on_pins(
    entry: dict[str, Any], pmax: list[list[float]] | None, pmin: float
) -> int:
    """Free the forced-ON blocks of *entry* whose ``pmax`` is below *pmin*.

    ``must_run`` (ON in every block) becomes the equivalent
    ``fixed_status`` table when some block is released."""
    if pmax is None:
        return 0
    forced = bool(entry.get("must_run")) and "fixed_status" not in entry
    fixed = [[1.0] * len(r) for r in pmax] if forced else entry.get("fixed_status")
    if not isinstance(fixed, list) or not all(isinstance(r, list) for r in fixed):
        return 0
    if [len(r) for r in fixed] != [len(r) for r in pmax]:
        return 0
    table = [
        [
            -1.0 if (float(v) == 1.0 and top < pmin) else float(v)
            for v, top in zip(row, tops, strict=True)
        ]
        for row, tops in zip(fixed, pmax, strict=True)
    ]
    released = sum(
        1
        for row, new in zip(fixed, table, strict=True)
        for v, n in zip(row, new, strict=True)
        if float(v) != n
    )
    if not released:
        return 0
    if forced:
        items = [
            ("fixed_status", table) if k == "must_run" else (k, v)
            for k, v in entry.items()
        ]
        entry.clear()
        entry.update(items)
    else:
        entry["fixed_status"] = table
    return released


def peak_pmax(gen: Mapping[str, Any] | None, stage_blocks: Sequence[int]) -> float:
    """Largest emitted ``pmax`` of *gen* (``inf`` when unknown)."""
    pmax = as_tb((gen or {}).get("pmax"), stage_blocks) if gen is not None else None
    if pmax is None:
        return float("inf")
    return max((v for r in pmax for v in r), default=0.0)


def apply_commitment_pmin_table(
    planning: dict[str, Any],
    table: Mapping[str, PminEntry],
    *,
    small_pmin_mw: float = DEFAULT_SMALL_PMIN_MW,
    technologies: frozenset[str] | None = DEFAULT_TECHNOLOGIES,
) -> PminFillReport:
    """Fill ``Commitment.pmin`` from *table* (in place); see the module doc.

    A machine minimum below *small_pmin_mw* (0 disables it) is not
    filled: the unit stays as the PCP has it (commitment minimum 0, so
    ``--uc-trivial drop`` declares it available)."""
    report = PminFillReport()
    system = planning.get("system", {}) or {}
    commitments = system.get("commitment_array", []) or []
    if not table or not commitments:
        return report
    providers = inertia_sscc_providers(system)
    by_key = gens_by_key(system.get("generator_array", []) or [])
    stage_blocks = stage_block_counts(planning)
    seen: set[str] = set()
    for i, c in enumerate(commitments):
        gen = by_key.get(str(c.get("generator")))
        gname = str(gen.get("name")) if gen is not None else str(c.get("generator"))
        entry = table.get(gname)
        if entry is None:
            continue
        seen.add(gname)
        if "pmin" in c:
            report.unused[gname] = "PLEXOS Min Stable Level kept"
            continue
        if gname not in providers:
            report.unused[gname] = "provides no inertia / SSCC"
            continue
        if not fill_eligible(gen, technologies):
            report.unused[gname] = (
                f"technology {(gen or {}).get('type') or 'unknown'} is not "
                f"filled (--commitment-pmin-technologies "
                f"{','.join(sorted(technologies or ()))})"
            )
            continue
        if entry.pmin_mw <= 0.0:
            report.zero.append(gname)
            continue
        if entry.pmin_mw < small_pmin_mw:
            report.small[gname] = (peak_pmax(gen, stage_blocks), entry.pmin_mw)
            continue
        new = _with_pmin(c, entry.pmin_mw)
        report.released_on_blocks += _release_on_pins(
            new, as_tb((gen or {}).get("pmax"), stage_blocks), entry.pmin_mw
        )
        commitments[i] = new
        report.filled[str(c.get("name"))] = (entry.pmin_mw, entry.source)
        logger.info(
            "commitment %s: pmin = %.4g MW from %s%s (no PLEXOS Min Stable "
            "Level; the unit provides inertia / SSCC)",
            c.get("name"),
            entry.pmin_mw,
            entry.source or "--commitment-pmin-table",
            f" ({entry.note})" if entry.note else "",
        )
    for gname in sorted(set(table) - seen):
        report.unused[gname] = "no commitment in the case"
    logger.info(
        "--commitment-pmin-table: %d commitment pmin(s) filled, %d unit(s) "
        "with machine minimum 0 (declared available), %d table row(s) "
        "unused, %d forced-ON block(s) released (pmax below the minimum)",
        len(report.filled),
        len(report.zero),
        len(report.unused),
        report.released_on_blocks,
    )
    if report.small:
        logger.info(
            "--commitment-pmin-table: %d unit(s) with a small machine minimum "
            "not filled (< --uc-small-pmin-mw %.4g MW; left as the PCP has "
            "them, commitment minimum 0, declared available): %s",
            len(report.small),
            small_pmin_mw,
            ", ".join(
                f"{g} (pmax {p:.4g}, machine min {m:.4g})"
                for g, (p, m) in sorted(report.small.items())
            ),
        )
    for gname, why in sorted(report.unused.items()):
        logger.info("--commitment-pmin-table: %s not used: %s", gname, why)
    return report


__all__ = [
    "DEFAULT_TECHNOLOGIES",
    "DEFAULT_DOCUMENTED",
    "DEFAULT_SMALL_PMIN_MW",
    "DOCUMENTED_COLUMNS",
    "PminEntry",
    "PminFillReport",
    "TABLE_COLUMNS",
    "apply_commitment_pmin_table",
    "documented_generator",
    "fill_eligible",
    "generator_technology",
    "parse_technologies",
    "inertia_sscc_providers",
    "peak_pmax",
    "read_commitment_pmin_table",
    "read_documented_pmin",
    "with_documented",
]
