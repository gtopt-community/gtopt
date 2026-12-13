# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Controllable phase-shifting transformers for ``--controllable-pst``.

The implementation is shared with ``plexos2gtopt``: see
:mod:`gtopt_shared.pst_table` (bundled table ``plp2gtopt/data/cl_pst.csv``,
``--pst NAME:MIN:MAX`` declarations).  This module keeps the historical
import path.
"""

from __future__ import annotations

from gtopt_shared.pst_table import (
    BUILTIN_PST_TABLE,
    PstRange,
    build_pst_table,
    builtin_pst_table_path,
    load_pst_table,
    parse_pst_spec,
)

__all__ = [
    "BUILTIN_PST_TABLE",
    "PstRange",
    "build_pst_table",
    "builtin_pst_table_path",
    "load_pst_table",
    "parse_pst_spec",
]
