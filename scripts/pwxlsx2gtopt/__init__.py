# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""pwxlsx2gtopt -- PowerWorld record-dump workbooks → gtopt.

Reads the Bus / Line / Gen / Load / Area Records sheets and the optional
"Pout" power-flow report of a PowerWorld Simulator export (first user:
the Iberian Peninsula system of IEEE DataPort 10.21227/jmrt-dh93,
Aghahassani et al., derived from the Zhou & Bialek 2005 European model)
and writes a gtopt case, the PowerWorld base-case reference tables and,
with the GAMS data of the TSCOPF model, the gtopt-dynamics inputs of the
transient check.

Use as a module::

    python -m pwxlsx2gtopt "power system data.xlsx" -o out/
"""

from pwxlsx2gtopt._case import OPERATING_POINTS, CaseOptions, build_case, write_case
from pwxlsx2gtopt._dynamics import build_dynamics, read_dispatch
from pwxlsx2gtopt._gams import GamsData, parse_gams, read_gams
from pwxlsx2gtopt._reader import PwWorkbook, from_sheets, parse_pout, read_workbook
from pwxlsx2gtopt._reference import compare_gtopt, dc_power_flow, write_reference

__all__ = [
    "OPERATING_POINTS",
    "CaseOptions",
    "GamsData",
    "PwWorkbook",
    "build_case",
    "build_dynamics",
    "compare_gtopt",
    "dc_power_flow",
    "from_sheets",
    "parse_gams",
    "parse_pout",
    "read_dispatch",
    "read_gams",
    "read_workbook",
    "write_case",
    "write_reference",
]
