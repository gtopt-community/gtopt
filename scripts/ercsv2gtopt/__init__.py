# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""ercsv2gtopt -- semicolon-CSV energy-and-reserve datasets → gtopt.

Reads the bus / gen / branch / demand / simulation tables of IEEE
DataPort 10.21227/79ag-as92 (M. Rodrigues, "Data for Multistage Day-Ahead
Scheduling of Energy and Reserves", CC BY 4.0; a 3-bus system and an
IEEE 300-bus derivative) and writes the deterministic day-ahead joint
energy and reserve dispatch as a gtopt case.

Use as a module::

    python -m ercsv2gtopt "Dataset - 3bus system" -o out/
"""

from ercsv2gtopt._case import (
    DEFAULT_RESERVE,
    CaseOptions,
    build_case,
    load_mw,
    parse_requirement,
    write_case,
)
from ercsv2gtopt._reader import ErDataset, read_dataset
from ercsv2gtopt._reference import reference_rows, write_reference

__all__ = [
    "DEFAULT_RESERVE",
    "CaseOptions",
    "ErDataset",
    "build_case",
    "load_mw",
    "parse_requirement",
    "read_dataset",
    "reference_rows",
    "write_case",
    "write_reference",
]
