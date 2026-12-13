# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""DIgSILENT PowerFactory (DGS export) to gtopt conversion tool.

PowerFactory projects (``.pfd``) are encrypted, so the input is the DGS
ASCII export (versions 5.0 / 6.0 / 7.0).  The converter writes:

* a single-snapshot gtopt planning (static network: buses, lines,
  2/3-winding transformers, generators, loads, shunts, external grids;
  node-breaker topology collapsed through closed couplers);
* a ``*.dyn.json`` side-car with synchronous machines and standard
  IEEE / PSS(R)E controllers keyed by gtopt uid (for gtopt-stability);
* ``pf2gtopt_*`` mapping reports (CSV + Markdown).

Clean-room implementation; the DGS layout was studied in VeraGrid's
``dgs_parser`` (MPL-2.0) and pandapower's PowerFactory converter
(BSD-3-Clause), no code copied (see ``docs/scripts/pf2gtopt.md``).
"""

from __future__ import annotations

__version__ = "0.1.0"

from .dgs_reader import DgsFile, parse_dgs_text, read_dgs
from .network import ConvertOptions, extract_network
from .pf2gtopt import convert_pf_case, resolve_dgs_file, validate_pf_case

__all__ = [
    "ConvertOptions",
    "DgsFile",
    "convert_pf_case",
    "extract_network",
    "parse_dgs_text",
    "read_dgs",
    "resolve_dgs_file",
    "validate_pf_case",
]
