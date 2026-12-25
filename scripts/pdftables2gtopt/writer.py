# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the ``lng_trailer_pgds33`` case directory."""

from __future__ import annotations

import json
from pathlib import Path

from pdftables2gtopt.model import CASE_NAME, build_case
from pdftables2gtopt.tables import Tables


def write_case(t: Tables, cases_dir: Path) -> Path:
    """Write ``<cases_dir>/lng_trailer_pgds33/lng_trailer_pgds33.json``."""
    case_dir = cases_dir / CASE_NAME
    case_dir.mkdir(parents=True, exist_ok=True)
    out = case_dir / f"{CASE_NAME}.json"
    case = build_case(t)
    out.write_text(json.dumps(case, indent=1) + "\n", encoding="utf-8")
    return out
