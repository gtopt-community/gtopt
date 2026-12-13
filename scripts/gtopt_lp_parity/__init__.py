# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_lp_parity -- class-by-class parity of a PLP and a gtopt phase LP.

``compare(plp_path, gtopt_path)`` reads two CPLEX-LP-format files,
assigns every column and row to a model class (:mod:`._classes`) and
returns a :class:`ParityReport`: per class the counts, bound kinds and
coefficient ranges of both sides and their differences, the classes
present on one side only, the names without a class, and the issues
(integer / binary / SOS / semi-continuous content, commitment elements).
See ``docs/scripts/gtopt_lp_parity.md``.
"""

from ._classes import (
    COLUMN_CLASSES,
    GTOPT,
    PLP,
    ROW_CLASSES,
    ROW_RULES,
    ClassDef,
    RowRule,
)
from ._lp_reader import Column, LpFormatError, LpModel, Row, parse_lp_text, read_lp
from ._output import render, write_csv, write_json, write_markdown
from ._parity import (
    ClassParity,
    ClassStats,
    ParityReport,
    SideSummary,
    classify_model,
    compare,
    compare_models,
)
from .main import main

__all__ = [
    "COLUMN_CLASSES",
    "GTOPT",
    "PLP",
    "ROW_CLASSES",
    "ROW_RULES",
    "ClassDef",
    "ClassParity",
    "ClassStats",
    "Column",
    "LpFormatError",
    "LpModel",
    "ParityReport",
    "Row",
    "RowRule",
    "SideSummary",
    "classify_model",
    "compare",
    "compare_models",
    "main",
    "parse_lp_text",
    "read_lp",
    "render",
    "write_csv",
    "write_json",
    "write_markdown",
]
