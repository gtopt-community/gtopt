# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CCUC PDF system-data tables (IEEE DataPort ``10.21227/1pp0-9032``) → gtopt."""

from ccucpdf2gtopt._case import CaseOptions, build_case, write_case
from ccucpdf2gtopt._reader import CcucData, DatasetError, parse_pdf_text, read_pdf

__all__ = [
    "CaseOptions",
    "CcucData",
    "DatasetError",
    "build_case",
    "parse_pdf_text",
    "read_pdf",
    "write_case",
]
