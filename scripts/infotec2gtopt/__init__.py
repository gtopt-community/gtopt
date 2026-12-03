# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""infotec2gtopt -- Chilean SEN AC network from the CEN Infotécnica API.

Opt-in converter: fetches (cached, polite) the public Infotécnica REST
API, rebuilds the bus-branch topology, writes a gtopt planning JSON with
the AC fields gtopt has (per-unit-ready R/X, taps, phase shifts, shunts,
reactive limits) plus an ``ac_extras.json`` sidecar for the data gtopt
has no field for, and builds AC operating points from a gtopt dispatch.
The data belong to the CEN; nothing fetched is stored in this repository.
"""

from __future__ import annotations

__all__ = ["main"]


def main() -> int:
    """Console-script entry point."""
    from infotec2gtopt.cli import main as _main  # noqa: PLC0415

    return _main()
