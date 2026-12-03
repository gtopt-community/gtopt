# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""NREL test-system datasets ``nrel2gtopt`` converts, selected by ``--case``.

Each :class:`NrelCase` holds the per-dataset defaults of the CLI: where
the source CSVs are cached, the pinned upstream ref, the default output
name and the length of the source year.  Only datasets whose conversion
is validated (unit tests + the ``integration_test/cases/<name>_reference``
headline checks) are listed; adding one means a new entry here and, when
its CSV layout differs from ``118-Bus/``, a reader next to
:mod:`nrel2gtopt._data`.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path

from nrel2gtopt._converter import YEAR_HOURS
from nrel2gtopt._data import DEFAULT_CACHE_DIR, DEFAULT_REF


@dataclass(frozen=True)
class NrelCase:
    """CLI defaults of one NREL dataset."""

    name: str
    title: str
    description: str
    default_cache_dir: Path
    default_ref: str
    default_output: Path
    year_hours: int


CASES: dict[str, NrelCase] = {
    "nrel118": NrelCase(
        name="nrel118",
        title="NREL-118",
        description=(
            "NREL-118 (Pena, Martinez-Anido, Hodge 2018): 118 buses / 186 "
            "lines, 2024 hourly load and renewable profiles from "
            "NREL-Sienna PowerSystemsTestData 118-Bus/"
        ),
        default_cache_dir=DEFAULT_CACHE_DIR,
        default_ref=DEFAULT_REF,
        default_output=Path("nrel118.json"),
        year_hours=YEAR_HOURS,
    ),
}

DEFAULT_CASE = "nrel118"


def get_case(name: str) -> NrelCase:
    """The :class:`NrelCase` called *name*; :class:`ValueError` if unknown."""
    try:
        return CASES[name]
    except KeyError:
        known = ", ".join(sorted(CASES))
        raise ValueError(f"unknown NREL case {name!r} (known: {known})") from None
