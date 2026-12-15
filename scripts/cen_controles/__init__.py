# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""cen_controles -- census of SEN generating-unit controllers (AVR/GOV/PSS).

Builds, unit by unit, the census of the excitation (AVR), speed-governor
and power-system-stabiliser models of the Chilean SEN generating units
from the public CEN Infotécnica API: the technical sheets
(``generadores`` / turbine sheets, sections 12-15 of the NTSyCS technical
annex) name the block-diagram annexes, the annexes (PDF) carry the
validated PowerFactory models.  The tool fetches (cached, polite),
classifies every unit's models into PSS/E-standard families, merges a
hand review, writes a per-unit census (CSV + Parquet) and matches the
units to the machines of a CEN DGS export.

The data belong to the CEN: everything fetched stays in a local data
directory, never in this repository.
"""

from __future__ import annotations

__all__ = ["main"]


def main() -> int:
    """Console-script entry point."""
    from cen_controles.cli import main as _main  # noqa: PLC0415

    return _main()
