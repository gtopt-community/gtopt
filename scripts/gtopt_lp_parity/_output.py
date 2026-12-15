# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Render a :class:`ParityReport` as text, Markdown, CSV and JSON."""

from __future__ import annotations

import csv
import io
import json
from dataclasses import fields
from pathlib import Path

from gtopt_shared.atomic_write import write_bytes_atomic, write_text_atomic

from ._classes import DIALECTS
from ._parity import (
    COLUMN,
    DIFF_FIELDS,
    ROW,
    ClassParity,
    ClassStats,
    ParityReport,
    SideSummary,
)

Table = tuple[list[str], list[list[str]]]

_STAT_FIELDS = [f.name for f in fields(ClassStats) if not f.name.startswith("_")]
_STAT_FIELDS.append("active")
CSV_FIELDS = (
    ["kind", "class", "status", "forbidden"]
    + [f"{side}_{name}" for name in _STAT_FIELDS for side in DIALECTS]
    + [f"diff_{name}" for name in DIFF_FIELDS]
    + ["range_diffs", "note"]
)


def _num(stats: ClassStats | None, name: str) -> str:
    return "-" if stats is None else str(getattr(stats, name))


def _delta(cls: ClassParity, name: str) -> str:
    diff = cls.diff()
    return f"{diff[name]:+d}" if diff else "-"


def _range(stats: ClassStats | None, prefix: str) -> str:
    if stats is None:
        return "-"
    low = getattr(stats, f"{prefix}_min")
    high = getattr(stats, f"{prefix}_max")
    if low is None:
        return "-"
    return f"{low:.3g}..{high:.3g}"


def _ranges(cls: ClassParity) -> str:
    """Which ranges differ (obj, coef, rhs); ``=`` none, ``-`` one side."""
    if cls.plp is None or cls.gtopt is None:
        return "-"
    return ",".join(cls.range_diffs()) or "="


def _bounds(stats: ClassStats | None) -> str:
    if stats is None:
        return "-"
    parts = (
        stats.fixed,
        stats.fixed_zero,
        stats.free,
        stats.boxed,
        stats.lower_only,
        stats.upper_only,
    )
    return "/".join(str(part) for part in parts)


def _senses(stats: ClassStats | None) -> str:
    if stats is None:
        return "-"
    return f"{stats.equal}/{stats.less}/{stats.greater}/{stats.ranged}"


def column_count_table(report: ParityReport) -> Table:
    """Counts of every column class on both sides."""
    head = ["class", "PLP n", "gtopt n", "dn", "PLP elem", "gtopt elem"]
    head += ["PLP active", "gtopt active", "dactive", "PLP nnz", "gtopt nnz", "status"]
    body = [
        [
            cls.name,
            _num(cls.plp, "count"),
            _num(cls.gtopt, "count"),
            _delta(cls, "count"),
            _num(cls.plp, "elements"),
            _num(cls.gtopt, "elements"),
            _num(cls.plp, "active"),
            _num(cls.gtopt, "active"),
            _delta(cls, "active"),
            _num(cls.plp, "nnz"),
            _num(cls.gtopt, "nnz"),
            cls.status,
        ]
        for cls in report.of_kind(COLUMN)
    ]
    return head, body


def column_bound_table(report: ParityReport) -> Table:
    """Bound kinds and coefficient ranges of every column class."""
    head = ["class", "PLP bounds", "gtopt bounds", "PLP obj n", "gtopt obj n"]
    head += ["PLP |obj|", "gtopt |obj|", "PLP |coef|", "gtopt |coef|", "ranges"]
    body = [
        [
            cls.name,
            _bounds(cls.plp),
            _bounds(cls.gtopt),
            _num(cls.plp, "obj_nonzero"),
            _num(cls.gtopt, "obj_nonzero"),
            _range(cls.plp, "obj"),
            _range(cls.gtopt, "obj"),
            _range(cls.plp, "coef"),
            _range(cls.gtopt, "coef"),
            _ranges(cls),
        ]
        for cls in report.of_kind(COLUMN)
    ]
    return head, body


def row_table(report: ParityReport) -> Table:
    """Counts, senses and ranges of every row class on both sides."""
    head = ["class", "PLP n", "gtopt n", "dn", "PLP nnz", "gtopt nnz", "dnnz"]
    head += ["PLP E/L/G/R", "gtopt E/L/G/R", "PLP rhs n", "gtopt rhs n"]
    head += ["PLP empty", "gtopt empty"]
    head += ["PLP |coef|", "gtopt |coef|", "ranges", "status"]
    body = [
        [
            cls.name,
            _num(cls.plp, "count"),
            _num(cls.gtopt, "count"),
            _delta(cls, "count"),
            _num(cls.plp, "nnz"),
            _num(cls.gtopt, "nnz"),
            _delta(cls, "nnz"),
            _senses(cls.plp),
            _senses(cls.gtopt),
            _num(cls.plp, "rhs_nonzero"),
            _num(cls.gtopt, "rhs_nonzero"),
            _num(cls.plp, "empty"),
            _num(cls.gtopt, "empty"),
            _range(cls.plp, "coef"),
            _range(cls.gtopt, "coef"),
            _ranges(cls),
            cls.status,
        ]
        for cls in report.of_kind(ROW)
    ]
    return head, body


def _format_table(table: Table, markdown: bool) -> list[str]:
    head, body = table
    widths = [max(len(row[i]) for row in [head, *body]) for i in range(len(head))]

    def line(cells: list[str]) -> str:
        padded = [
            cell.ljust(widths[i]) if i == 0 else cell.rjust(widths[i])
            for i, cell in enumerate(cells)
        ]
        return "| " + " | ".join(padded) + " |" if markdown else "  ".join(padded)

    if markdown:
        rule = ["-" * widths[0]] + ["-" * (width - 1) + ":" for width in widths[1:]]
        return [line(head), "| " + " | ".join(rule) + " |", *map(line, body)]
    return [line(head), "  ".join("-" * width for width in widths), *map(line, body)]


def _summary_table(report: ParityReport) -> Table:
    head = ["", "PLP", "gtopt"]
    sides = (report.plp, report.gtopt)

    def cells(label: str, getter: str, fmt: str = "{}") -> list[str]:
        return [label, *(fmt.format(getattr(side, getter)) for side in sides)]

    body = [
        cells("problem", "name"),
        cells("dialect", "dialect"),
        cells("columns", "columns"),
        cells("rows", "rows"),
        cells("nonzeros", "nnz"),
        cells("unclassified columns", "n_unclassified_columns"),
        cells("unclassified rows", "n_unclassified_rows"),
        cells("classified columns [%]", "classified_columns_pct", "{:.2f}"),
        cells("classified rows [%]", "classified_rows_pct", "{:.2f}"),
    ]
    return head, body


def _unclassified(summary: SideSummary, limit: int) -> list[str]:
    lines: list[str] = []
    for what, table in (
        ("columns", summary.unclassified_columns),
        ("rows", summary.unclassified_rows),
    ):
        for key, count in list(table.items())[:limit]:
            lines.append(f"{summary.dialect} {what}: {count} x {key or '(empty)'}")
        if len(table) > limit:
            rest = sum(list(table.values())[limit:])
            lines.append(
                f"{summary.dialect} {what}: {rest} more in"
                f" {len(table) - limit} other signatures (see --json)"
            )
    return lines


def render(report: ParityReport, *, markdown: bool = False, limit: int = 20) -> str:
    """Return the report as plain text, or as Markdown."""
    out: list[str] = []

    def section(title: str, lines: list[str]) -> None:
        if markdown:
            out.extend([f"## {title}", "", *lines, ""])
        else:
            out.extend([title, "=" * len(title), *lines, ""])

    def bullets(lines: list[str]) -> list[str]:
        return [f"- {line}" for line in lines] if lines else ["none"]

    if markdown:
        out.extend(["# LP parity report", ""])
        out.extend([f"- PLP: `{report.plp.path}`", f"- gtopt: `{report.gtopt.path}`"])
        out.append("")
    else:
        out.extend([f"PLP:   {report.plp.path}", f"gtopt: {report.gtopt.path}", ""])
    section("Summary", _format_table(_summary_table(report), markdown))
    legend = (
        "d* = gtopt - PLP; elem = distinct element ids; active = not fixed;"
        " match = equal counts, bound kinds and senses"
    )
    section(
        "Columns by class",
        [*_format_table(column_count_table(report), markdown), "", legend],
    )
    legend = (
        "bounds = fixed/fixed at 0/free/boxed/lower only/upper only;"
        " ranges = which |min|..|max| differ (= none)"
    )
    section(
        "Column bounds and coefficient ranges",
        [*_format_table(column_bound_table(report), markdown), "", legend],
    )
    legend = (
        "E/L/G/R = rows with =, <=, >=, ranged; rhs n = nonzero RHS; empty = no column"
    )
    section("Rows by class", [*_format_table(row_table(report), markdown), "", legend])
    unmapped = [
        f"{cls.status.replace('_only', ' only')}: {cls.kind} class {cls.name}"
        f" ({_num(cls.plp or cls.gtopt, 'count')})"
        + (f" -- {cls.note}" if cls.note else "")
        for cls in report.unmapped()
    ]
    section("Classes on one side only", bullets(unmapped))
    unknown = _unclassified(report.plp, limit) + _unclassified(report.gtopt, limit)
    section("Unclassified names", bullets(unknown))
    notes = [
        f"{cls.kind} {cls.name}: {cls.note}"
        for cls in report.classes
        if cls.note and not cls.status.endswith("_only")
    ]
    section("Notes", bullets(notes))
    section("Issues", bullets(report.issues))
    return "\n".join(out).rstrip() + "\n"


def csv_rows(report: ParityReport) -> list[dict[str, object]]:
    """Return one flat mapping per class (the rows of ``--csv``)."""
    rows: list[dict[str, object]] = []
    for cls in report.classes:
        row: dict[str, object] = {
            "kind": cls.kind,
            "class": cls.name,
            "status": cls.status,
            "forbidden": cls.forbidden,
            "note": cls.note,
        }
        for side in DIALECTS:
            stats = cls.side(side)
            for name in _STAT_FIELDS:
                value = None if stats is None else getattr(stats, name)
                row[f"{side}_{name}"] = "" if value is None else value
        diff = cls.diff()
        for name in DIFF_FIELDS:
            row[f"diff_{name}"] = diff.get(name, "")
        row["range_diffs"] = " ".join(cls.range_diffs())
        rows.append(row)
    return rows


def write_csv(report: ParityReport, path: str | Path) -> None:
    """Write the per-class table to *path* as CSV."""
    buffer = io.StringIO(newline="")
    writer = csv.DictWriter(buffer, fieldnames=CSV_FIELDS)
    writer.writeheader()
    writer.writerows(csv_rows(report))
    write_bytes_atomic(path, buffer.getvalue().encode("utf-8"))


def write_json(report: ParityReport, path: str | Path) -> None:
    """Write the whole report to *path* as JSON."""
    text = json.dumps(report.as_dict(), indent=2, allow_nan=False)
    write_text_atomic(path, text + "\n")


def write_markdown(report: ParityReport, path: str | Path) -> None:
    """Write the report to *path* as GitHub-flavoured Markdown."""
    write_text_atomic(path, render(report, markdown=True))
