# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Report files: one CSV per audit, correction tables and ``summary.md``."""

from __future__ import annotations

import csv
import json
from collections import Counter, defaultdict
from pathlib import Path
from typing import Any, Iterable

from gtopt_check_system._verdict import CASE_WRONG, INFOTEC_SUSPECT

RELOCATION_COLUMNS = (
    "central",
    "from_bar",
    "to_bar",
    "reason",
    "source",
    "confidence",
    "source_format",
)
CORRECTION_COLUMNS = (
    "element_class", "element", "uid", "field", "from_value", "to_value", "unit",
    "reason", "source", "confidence", "source_format",
)  # fmt: skip


def write_csv(
    path: Path, rows: list[dict[str, Any]], columns: Iterable[str] | None = None
) -> None:
    """Rows to CSV (columns: the given ones, else every key in order)."""
    cols = (
        list(columns)
        if columns is not None
        else list(dict.fromkeys(k for r in rows for k in r))
    )
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow({k: r.get(k, "") for k in cols})


def classes(rows: list[dict[str, Any]], key: str = "class") -> Counter[str]:
    """Count of every class token (``DIFF_X;DIFF_CAP`` counts in both)."""
    c: Counter[str] = Counter()
    for r in rows:
        for tok in str(r.get(key) or "").split(";"):
            if tok:
                c[tok] += 1
    return c


def suspects(rows: Iterable[dict[str, Any]], kind: str) -> list[dict[str, Any]]:
    """``infotecnica_suspect`` rows (candidates to report to the CEN)."""
    out = []
    for r in rows:
        if r.get("verdict") == INFOTEC_SUSPECT:
            out.append(
                {
                    "audit": kind,
                    "element": r.get("line") or r.get("element"),
                    "class": r.get("class", ""),
                    "flags": r.get("flags", ""),
                    "sources_for_case": r.get("sources_for_case", ""),
                    "reference": r.get("ref_elements")
                    or r.get("infotec_central")
                    or r.get("infotec_bess")
                    or "",
                    "notes": r.get("notes", ""),
                }
            )
    return out


def _table(header: list[str], body: list[list[Any]]) -> list[str]:
    out = [
        "| " + " | ".join(header) + " |",
        "|" + "|".join("---" for _ in header) + "|",
    ]
    out += ["| " + " | ".join(str(x) for x in row) + " |" for row in body]
    return out


def _mw(rows: list[dict[str, Any]], key: str) -> dict[str, float]:
    acc: dict[str, float] = defaultdict(float)
    for r in rows:
        try:
            mw = float(r.get("pmax") or 0)
        except (TypeError, ValueError):
            mw = 0.0
        for tok in str(r.get(key) or "").split(";"):
            if tok:
                acc[tok] += mw
    return acc


def summary_md(
    case_name: str,
    source_format: str,
    results: dict[str, list[dict[str, Any]]],
    extra: list[str] | None = None,
) -> str:
    """The markdown summary of one run."""
    out = [f"# gtopt_check_system: {case_name} ({source_format})", ""]
    for kind, rows in results.items():
        if not rows:
            continue
        out += [f"## {kind}", ""]
        cnt = classes(rows)
        mw = _mw(rows, "class") if kind != "lines" else {}
        body = [
            [k, n] + ([round(mw.get(k, 0.0))] if mw else [])
            for k, n in sorted(cnt.items())
        ]
        out += _table(["class", "n"] + (["MW"] if mw else []), body) + [""]
        ver = Counter(r.get("verdict") or "-" for r in rows if r.get("verdict"))
        if ver:
            out += _table(
                ["verdict", "n"], [[k, n] for k, n in sorted(ver.items())]
            ) + [""]
    if extra:
        out += extra
    return "\n".join(out) + "\n"


def write_report(
    out_dir: Path,
    case_name: str,
    source_format: str,
    results: dict[str, list[dict[str, Any]]],
    corrections: list[dict[str, Any]],
    relocations: list[dict[str, Any]],
    extra_md: list[str] | None = None,
    extra_json: dict[str, Any] | None = None,
) -> dict[str, Any]:
    """Write every file; returns the JSON summary."""
    out_dir.mkdir(parents=True, exist_ok=True)
    for kind, rows in results.items():
        write_csv(out_dir / f"{kind}.csv", rows)
    write_csv(out_dir / "corrections_parameters.csv", corrections, CORRECTION_COLUMNS)
    write_csv(out_dir / "corrections_relocation.csv", relocations, RELOCATION_COLUMNS)
    sus = [s for kind, rows in results.items() for s in suspects(rows, kind)]
    write_csv(
        out_dir / "infotecnica_suspect.csv",
        sus,
        (
            "audit",
            "element",
            "class",
            "flags",
            "sources_for_case",
            "reference",
            "notes",
        ),
    )
    (out_dir / "summary.md").write_text(
        summary_md(case_name, source_format, results, extra_md), encoding="utf-8"
    )
    data = {
        "case": case_name,
        "source_format": source_format,
        "classes": {k: dict(classes(v)) for k, v in results.items()},
        "verdicts": {
            k: dict(Counter(r.get("verdict") for r in v if r.get("verdict")))
            for k, v in results.items()
        },
        "corrections": len(corrections),
        "relocations": len(relocations),
        "infotecnica_suspect": len(sus),
        "case_wrong": sum(
            1 for v in results.values() for r in v if r.get("verdict") == CASE_WRONG
        ),
        **(extra_json or {}),
    }
    (out_dir / "report.json").write_text(json.dumps(data, indent=1), encoding="utf-8")
    return data
