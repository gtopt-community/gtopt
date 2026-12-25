# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The PCP week a daily case starts with: its date and its first hours.

The PCP case is one chronological run of hourly blocks (a week).  Phase 0
of the daily case takes its first ``24 * phase0_days`` hours
(:func:`clip_pcp_week`), and the programme must be the one of the day
(:func:`pcp_case_date`).
"""

from __future__ import annotations

import json
import re
import shutil
from collections.abc import Mapping
from datetime import date
from pathlib import Path
from typing import Any

from gtopt_shared.case_files import load_case_planning

from gtopt_daily.base import find_case_json

#: Fuel budgets of the whole PCP horizon (one value per stage).
_WEEK_BUDGETS = ("max_offtake", "min_offtake")

_BLOCK_DOMAIN_RX = re.compile(r"for\(\s*block\s+in\s*\{([^}]*)\}\s*\)")
#: ``<= CAP, for(block in {...})`` closing an energy budget
_CAP_RX = re.compile(r"<=\s*([-+0-9.eE]+)(\s*,\s*)$")
#: One statement of a PAMPL constraint file.
PAMPL_STMT_RX = re.compile(
    r"(?P<head>^(?:inactive\s+)?constraint\s+(?P<name>[A-Za-z0-9_.\-+]+)"
    r"[^:\n]*:)(?P<body>.*?);",
    re.S | re.M,
)
#: Its hourly right-hand side.
RHS_CLAUSE_RX = re.compile(r"\brhs\s*\[([^\]]*)\]")
_DATE_RX = re.compile(r"(?<!\d)(20\d{2})[-_]?(\d{2})[-_]?(\d{2})(?!\d)")


# ── the date of the programme ────────────────────────────────────────────


def _parse_date(value: Any) -> date | None:
    """The ``YYYYMMDD`` / ``YYYY-MM-DD`` date inside *value*, if any."""
    m = _DATE_RX.search(str(value or ""))
    if m is None:
        return None
    try:
        return date(int(m[1]), int(m[2]), int(m[3]))
    except ValueError:
        return None


def pcp_case_date(pcp_dir: Path) -> date | None:
    """First day of the PCP case, ``None`` when the case does not state it.

    From the converter's provenance sidecar (``window.start``, else the
    date in the name of the source bundle, ``DATOS20260525.zip``), else
    ``simulation.start`` of the planning.
    """
    for path in sorted(Path(pcp_dir).glob("*.provenance.json")):
        data = json.loads(path.read_text(encoding="utf-8"))
        day = _parse_date((data.get("window") or {}).get("start"))
        day = day or _parse_date(data.get("source_bundle"))
        if day is not None:
            return day
    planning = load_case_planning(find_case_json(Path(pcp_dir)))
    return _parse_date(planning["simulation"].get("start"))


# ── the first hours of the week ──────────────────────────────────────────


def check_hourly_blocks(pcp: Mapping[str, Any], n_hours: int) -> None:
    """Raise unless the PCP case starts with *n_hours* one-hour blocks."""
    blocks = pcp["simulation"]["block_array"]
    if len(blocks) < n_hours or any(
        abs(float(b.get("duration", 1.0)) - 1.0) > 1e-9 for b in blocks[:n_hours]
    ):
        raise ValueError(
            f"the PCP case needs at least {n_hours} one-hour blocks "
            "(convert it with plexos2gtopt --horizon-mode hourly --horizon-days 7)"
        )


def _first_hours(value: Any, total: int, n_hours: int) -> Any:
    """*value* with every schedule of *total* hours cut to *n_hours*."""
    if isinstance(value, dict):
        return {k: _first_hours(v, total, n_hours) for k, v in value.items()}
    if not isinstance(value, list):
        return value
    if value and all(isinstance(row, list) for row in value):
        flat = [x for row in value for x in row]
        if len(flat) == total and not any(isinstance(x, (list, dict)) for x in flat):
            return [flat[:n_hours]]
    elif len(value) == total and not any(isinstance(x, (list, dict)) for x in value):
        return value[:n_hours]
    return [_first_hours(v, total, n_hours) for v in value]


def _domain_blocks(text: str) -> list[int]:
    """The block uids of a ``{1, 2, 5..8}`` domain."""
    out: list[int] = []
    for token in filter(None, re.split(r"[,\s]+", text.strip())):
        lo, _, hi = token.partition("..")
        out.extend(range(int(lo), int(hi or lo) + 1))
    return out


def clip_block_domain(expr: str, total: int, n_hours: int) -> str | None:
    """*expr* with its ``for(block in {...})`` domain cut to *n_hours*.

    A row on the last hour of the week (an end-of-horizon value) moves to
    the new last hour.  An energy budget ``... <= CAP`` over a window that
    is only partly covered keeps the covered hours with the cap prorated,
    the converter's rule for the last gas day.  ``None``: the row needs
    hours that are not simulated.
    """
    m = _BLOCK_DOMAIN_RX.search(expr)
    if m is None:
        return expr
    blocks = _domain_blocks(m[1])
    kept = [b for b in blocks if b <= n_hours]
    if len(kept) == len(blocks):
        return expr
    head = expr[: m.start()]
    if blocks == [total]:
        kept = [n_hours]
    else:
        cap = _CAP_RX.search(head)
        if not kept or cap is None:
            return None
        value = float(cap[1]) * len(kept) / len(blocks)
        head = f"{head[: cap.start()]}<= {value:.12g}{cap[2]}"
    domain = ", ".join(map(str, kept))
    return f"{head}for(block in {{{domain}}}){expr[m.end() :]}"


def clip_pampl(text: str, total: int, n_hours: int) -> tuple[str, list[str]]:
    """A PAMPL constraint file of the first *n_hours*; and the rows disabled."""
    disabled: list[str] = []

    def _rhs(m: re.Match[str]) -> str:
        vals = [x for x in re.split(r"[,\s]+", m[1].strip()) if x]
        return f"rhs [{', '.join(vals[:n_hours])}]" if len(vals) == total else m[0]

    def _one(m: re.Match[str]) -> str:
        head = RHS_CLAUSE_RX.sub(_rhs, m["head"])
        body = clip_block_domain(m["body"], total, n_hours)
        if body is None:
            if not head.startswith("inactive"):
                disabled.append(m["name"])
                head = f"inactive {head}"
            body = m["body"]
        return f"{head}{body};"

    return PAMPL_STMT_RX.sub(_one, text), disabled


def clip_pcp_week(
    pcp: dict[str, Any], pcp_dir: Path, n_hours: int, work_dir: Path
) -> tuple[Path, dict[str, Any] | None]:
    """Cut the PCP case to its first *n_hours* hours, *pcp* in place.

    The hourly schedules are cut, the fuel budgets of the week prorated and
    the constraints restricted (:func:`clip_block_domain`).  The PAMPL
    files and the provenance sidecar go to *work_dir*.  Returns the
    directory to read them from and a report (``None``: nothing to cut).
    """
    check_hourly_blocks(pcp, n_hours)
    total = len(pcp["simulation"]["block_array"])
    if total == n_hours:
        return pcp_dir, None
    pcp["simulation"]["block_array"] = pcp["simulation"]["block_array"][:n_hours]
    system = _first_hours(pcp["system"], total, n_hours)
    pcp["system"] = system
    for fuel in system.get("fuel_array", []):
        for k in _WEEK_BUDGETS:
            budget = fuel.get(k)
            while isinstance(budget, list) and len(budget) == 1:
                budget = budget[0]
            if isinstance(budget, (int, float)) and not isinstance(budget, bool):
                fuel[k] = budget * n_hours / total
    dropped: list[str] = []
    rows = []
    for row in system.get("user_constraint_array", []):
        expr = clip_block_domain(str(row.get("expression", "")), total, n_hours)
        if expr is None:
            dropped.append(str(row["name"]))
            continue
        row["expression"] = expr
        rows.append(row)
    if "user_constraint_array" in system:
        system["user_constraint_array"] = rows
    work_dir.mkdir(parents=True, exist_ok=True)
    for path in pcp_dir.glob("*.provenance.json"):
        shutil.copyfile(path, work_dir / path.name)
    for name in system.get("user_constraint_files", []) or []:
        if not (pcp_dir / name).exists():  # reported by apply_pcp_base
            continue
        text, disabled = clip_pampl(
            (pcp_dir / name).read_text(encoding="utf-8"), total, n_hours
        )
        dropped += disabled
        (work_dir / name).parent.mkdir(parents=True, exist_ok=True)
        (work_dir / name).write_text(text, encoding="utf-8")
    return work_dir, {
        "pcp_hours": total,
        "hours_used": n_hours,
        "constraints_beyond_phase0": sorted(dropped),
    }
