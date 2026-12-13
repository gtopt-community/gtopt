# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-class statistics of two LPs and their differences."""

from __future__ import annotations

import math
from collections import Counter
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from ._classes import (
    COLUMN_CLASSES,
    DIALECTS,
    GTOPT,
    PLP,
    ROW_CLASSES,
    class_def,
    classify_key,
    classify_signature,
    element_id,
    name_key,
)
from ._lp_reader import LpModel, read_lp

COLUMN = "column"
ROW = "row"
UNKNOWN = "?"

# Integer fields of ClassStats whose difference (gtopt - plp) is reported;
# a class is a ``match`` only when all of its kind are zero.
COLUMN_DIFF_FIELDS = (
    "count",
    "elements",
    "active",
    "nnz",
    "fixed",
    "fixed_zero",
    "free",
    "boxed",
    "lower_only",
    "upper_only",
    "obj_nonzero",
)
ROW_DIFF_FIELDS = (
    "count",
    "elements",
    "nnz",
    "equal",
    "less",
    "greater",
    "ranged",
    "rhs_nonzero",
    "empty",
)
DIFF_FIELDS = tuple(dict.fromkeys(COLUMN_DIFF_FIELDS + ROW_DIFF_FIELDS))
# Coefficient ranges (objective, matrix, RHS) are compared with this
# relative tolerance; a difference is informational, not a status.
RANGE_REL_TOL = 1e-6
RANGE_FIELDS = ("obj", "coef", "rhs")


# One flat record per class and side, so that --csv / --json get one
# column per statistic: the attribute count is the data model.
@dataclass
class ClassStats:  # pylint: disable=too-many-instance-attributes
    """Counts, bounds and coefficient ranges of one class on one side.

    Column classes fill the bound and objective fields, row classes the
    sense and RHS fields; ``coef_*`` is the matrix coefficient range
    (absolute values, zeros excluded) of both.
    """

    count: int = 0
    elements: int = 0
    nnz: int = 0
    # columns
    fixed: int = 0
    fixed_zero: int = 0
    free: int = 0
    boxed: int = 0
    lower_only: int = 0
    upper_only: int = 0
    obj_nonzero: int = 0
    obj_min: float | None = None
    obj_max: float | None = None
    # rows
    equal: int = 0
    less: int = 0
    greater: int = 0
    ranged: int = 0
    empty: int = 0
    rhs_nonzero: int = 0
    rhs_min: float | None = None
    rhs_max: float | None = None
    # both
    coef_min: float | None = None
    coef_max: float | None = None
    _ids: set[str] = field(default_factory=set, repr=False, compare=False)

    @property
    def active(self) -> int:
        """Columns that are not fixed (rows: all of them)."""
        return self.count - self.fixed

    def add_column(self, lb: float, ub: float, obj: float, ident: str) -> None:
        """Account one column with bounds [lb, ub] and objective *obj*."""
        self.count += 1
        self._ids.add(ident)
        self.elements = len(self._ids)
        if lb == ub:
            self.fixed += 1
            self.fixed_zero += lb == 0.0
        elif math.isinf(lb) and math.isinf(ub):
            self.free += 1
        elif math.isinf(ub):
            self.lower_only += 1
        elif math.isinf(lb):
            self.upper_only += 1
        else:
            self.boxed += 1
        if obj:
            self.obj_nonzero += 1
            self.obj_min, self.obj_max = _widen(self.obj_min, self.obj_max, obj)

    def add_row(
        self,
        sense: str,
        rhs: float,
        n_terms: int,
        ident: str,
        rhs_upper: float | None = None,
    ) -> None:
        """Account one row of *n_terms* nonzeros.

        A ranged row (sense ``R``) counts in ``ranged`` only, and in
        ``rhs_nonzero`` when either limit is nonzero.
        """
        self.count += 1
        self._ids.add(ident)
        self.elements = len(self._ids)
        self.nnz += n_terms
        self.empty += n_terms == 0
        self.equal += sense == "E"
        self.less += sense == "L"
        self.greater += sense == "G"
        self.ranged += sense == "R"
        limits = [rhs] if rhs_upper is None else [rhs, rhs_upper]
        self.rhs_nonzero += any(limits)
        for limit in limits:
            if limit:
                self.rhs_min, self.rhs_max = _widen(self.rhs_min, self.rhs_max, limit)

    def add_coef(self, coef: float, in_column: bool) -> None:
        """Account one matrix coefficient (also a nonzero of a column)."""
        self.nnz += in_column
        if coef:
            self.coef_min, self.coef_max = _widen(self.coef_min, self.coef_max, coef)

    def as_dict(self) -> dict[str, Any]:
        """Return the public fields plus ``active``."""
        data = asdict(self)
        del data["_ids"]
        data["active"] = self.active
        return data


def _widen(
    low: float | None, high: float | None, value: float
) -> tuple[float | None, float | None]:
    """Widen [low, high] with |value|; a non-finite value is not a range end."""
    mag = abs(value)
    if not math.isfinite(mag):
        return low, high
    return (
        mag if low is None else min(low, mag),
        mag if high is None else max(high, mag),
    )


# The totals of one LP file plus every non-LP section it may carry.
@dataclass
class SideSummary:  # pylint: disable=too-many-instance-attributes
    """Totals of one LP and what could not be classified."""

    dialect: str
    path: str = ""
    name: str = ""
    columns: int = 0
    rows: int = 0
    nnz: int = 0
    generals: int = 0
    binaries: int = 0
    semis: int = 0
    sos_sets: int = 0
    indicators: int = 0
    pwl_terms: int = 0
    quadratic: bool = False
    unclassified_columns: dict[str, int] = field(default_factory=dict)
    unclassified_rows: dict[str, int] = field(default_factory=dict)

    @property
    def n_unclassified_columns(self) -> int:
        """Number of columns without a class."""
        return sum(self.unclassified_columns.values())

    @property
    def n_unclassified_rows(self) -> int:
        """Number of rows without a class."""
        return sum(self.unclassified_rows.values())

    @property
    def classified_columns_pct(self) -> float:
        """Share of the columns with a class, in percent."""
        return _pct(self.columns - self.n_unclassified_columns, self.columns)

    @property
    def classified_rows_pct(self) -> float:
        """Share of the rows with a class, in percent."""
        return _pct(self.rows - self.n_unclassified_rows, self.rows)

    def integrality(self) -> dict[str, int]:
        """Return the non-LP content: section name -> number of entries."""
        found = {
            "general (integer)": self.generals,
            "binary": self.binaries,
            "semi-continuous": self.semis,
            "SOS": self.sos_sets,
            "indicator": self.indicators,
            "PWL": self.pwl_terms,
            "quadratic objective": int(self.quadratic),
        }
        return {key: value for key, value in found.items() if value}

    def as_dict(self) -> dict[str, Any]:
        """Return the fields plus the derived shares."""
        data = asdict(self)
        data["classified_columns_pct"] = self.classified_columns_pct
        data["classified_rows_pct"] = self.classified_rows_pct
        return data


def _pct(part: int, total: int) -> float:
    return 100.0 * part / total if total else 100.0


@dataclass
class ClassParity:
    """One parity class: both sides (``None`` = absent) and the diffs."""

    kind: str
    name: str
    plp: ClassStats | None = None
    gtopt: ClassStats | None = None
    note: str = ""
    forbidden: bool = False

    @property
    def status(self) -> str:
        """``match``, ``differs``, ``plp_only`` or ``gtopt_only``.

        ``match``: every count of :meth:`diff` is equal (columns: count,
        elements, active, nonzeros and each bound kind; rows: count,
        elements, nonzeros, senses, nonzero RHS, empty rows).
        """
        if self.plp is None:
            return "gtopt_only"
        if self.gtopt is None:
            return "plp_only"
        return "differs" if any(self.diff().values()) else "match"

    def diff(self) -> dict[str, int]:
        """Return gtopt - plp of the count fields (classes on both sides)."""
        if self.plp is None or self.gtopt is None:
            return {}
        names = COLUMN_DIFF_FIELDS if self.kind == COLUMN else ROW_DIFF_FIELDS
        return {
            name: getattr(self.gtopt, name) - getattr(self.plp, name) for name in names
        }

    def range_diffs(self) -> list[str]:
        """Return the ranges that differ: of ``obj``, ``coef``, ``rhs``.

        The min or max absolute value differs by more than
        ``RANGE_REL_TOL`` (relative), or only one side has the range.
        Informational: PLP and gtopt scale the objective differently.
        """
        if self.plp is None or self.gtopt is None:
            return []
        found = []
        for prefix in RANGE_FIELDS:
            for end in ("min", "max"):
                left = getattr(self.plp, f"{prefix}_{end}")
                right = getattr(self.gtopt, f"{prefix}_{end}")
                same = left == right or (
                    left is not None
                    and right is not None
                    and math.isclose(left, right, rel_tol=RANGE_REL_TOL)
                )
                if not same and prefix not in found:
                    found.append(prefix)
        return found

    def side(self, which: str) -> ClassStats | None:
        """Return the stats of side ``"plp"`` or ``"gtopt"``."""
        return self.plp if which == PLP else self.gtopt

    def as_dict(self) -> dict[str, Any]:
        """Return a JSON-ready mapping."""
        return {
            "kind": self.kind,
            "class": self.name,
            "status": self.status,
            "note": self.note,
            "forbidden": self.forbidden,
            "plp": self.plp.as_dict() if self.plp else None,
            "gtopt": self.gtopt.as_dict() if self.gtopt else None,
            "diff": self.diff(),
            "range_diffs": self.range_diffs(),
        }


@dataclass
class ParityReport:
    """The comparison of a PLP phase LP (left) and a gtopt one (right)."""

    plp: SideSummary
    gtopt: SideSummary
    classes: list[ClassParity] = field(default_factory=list)
    issues: list[str] = field(default_factory=list)

    @property
    def ok(self) -> bool:
        """``True`` when no issue was found (see ``--strict``)."""
        return not self.issues

    def of_kind(self, kind: str) -> list[ClassParity]:
        """Return the classes of *kind* (``"column"`` or ``"row"``)."""
        return [cls for cls in self.classes if cls.kind == kind]

    def unmapped(self) -> list[ClassParity]:
        """Return the classes present on one side only."""
        return [cls for cls in self.classes if cls.status.endswith("_only")]

    def get(self, kind: str, name: str) -> ClassParity | None:
        """Return class *name* of *kind*, ``None`` when absent."""
        for cls in self.classes:
            if cls.kind == kind and cls.name == name:
                return cls
        return None

    def as_dict(self) -> dict[str, Any]:
        """Return a JSON-ready mapping."""
        return {
            "ok": self.ok,
            "issues": list(self.issues),
            "plp": self.plp.as_dict(),
            "gtopt": self.gtopt.as_dict(),
            "classes": [cls.as_dict() for cls in self.classes],
        }


@dataclass
class _Side:
    """Classification result of one LP."""

    summary: SideSummary
    stats: dict[tuple[str, str], ClassStats] = field(default_factory=dict)

    def stat(self, kind: str, name: str) -> ClassStats:
        return self.stats.setdefault((kind, name), ClassStats())


def classify_model(model: LpModel, dialect: str) -> _Side:
    """Classify every column and row of *model*; return per-class stats."""
    if dialect not in DIALECTS:
        raise ValueError(f"unknown dialect {dialect!r} (expected one of {DIALECTS})")
    side = _Side(
        SideSummary(
            dialect=dialect,
            path=model.path,
            name=model.name,
            columns=len(model.columns),
            rows=len(model.rows),
            nnz=model.nnz,
            generals=len(model.generals),
            binaries=len(model.binaries),
            semis=len(model.semis),
            sos_sets=model.sos_sets,
            indicators=model.n_indicators,
            pwl_terms=model.pwl_terms,
            quadratic=model.quadratic,
        )
    )
    unknown_cols: Counter[str] = Counter()
    unknown_rows: Counter[str] = Counter()
    col_class: dict[str, str] = {}
    for col in model.columns.values():
        key = name_key(dialect, col.name)
        cls = classify_key(COLUMN, dialect, key)
        if cls is None:
            unknown_cols[key] += 1
            cls = UNKNOWN
        col_class[col.name] = cls
        ident = element_id(dialect, col.name)
        side.stat(COLUMN, cls).add_column(col.lb, col.ub, col.obj, ident)
    for row in model.rows:
        cls = classify_key(ROW, dialect, name_key(dialect, row.name))
        if cls is None:
            signature = frozenset(col_class[name] for name, _coef in row.terms)
            cls = classify_signature(signature)
            if cls is None:
                keys = {name_key(dialect, name) for name, _coef in row.terms}
                unknown_rows[" ".join(sorted(keys))] += 1
                cls = UNKNOWN
        stat = side.stat(ROW, cls)
        ident = element_id(dialect, row.name)
        stat.add_row(row.sense, row.rhs, len(row.terms), ident, row.rhs_upper)
        for name, coef in row.terms:
            stat.add_coef(coef, in_column=False)
            side.stat(COLUMN, col_class[name]).add_coef(coef, in_column=True)
    side.summary.unclassified_columns = dict(unknown_cols.most_common())
    side.summary.unclassified_rows = dict(unknown_rows.most_common())
    return side


def _issues(report: ParityReport, min_classified: float) -> list[str]:
    issues: list[str] = []
    for summary in (report.plp, report.gtopt):
        for section, count in summary.integrality().items():
            issues.append(
                f"{summary.dialect}: {section} section with {count} entries"
                " (a phase LP must be continuous)"
            )
        for what, pct in (
            ("columns", summary.classified_columns_pct),
            ("rows", summary.classified_rows_pct),
        ):
            if pct < min_classified:
                issues.append(
                    f"{summary.dialect}: only {pct:.2f} % of the {what} are"
                    f" classified (minimum {min_classified:g} %)"
                )
    for cls in report.classes:
        if cls.forbidden:
            for which in DIALECTS:
                stats = cls.side(which)
                if stats is not None:
                    issues.append(
                        f"{which}: {stats.count} {cls.kind}s of class"
                        f" {cls.name!r} ({cls.note})"
                    )
    return issues


def _class_order(item: tuple[str, str]) -> tuple[int, int, str]:
    """Sort key: columns first, table order, then the other names."""
    kind, name = item
    table = COLUMN_CLASSES if kind == COLUMN else ROW_CLASSES
    names = [cls.name for cls in table]
    position = names.index(name) if name in names else len(names)
    return (0 if kind == COLUMN else 1, position, name)


def compare_models(
    plp_model: LpModel,
    gtopt_model: LpModel,
    *,
    left_dialect: str = PLP,
    right_dialect: str = GTOPT,
    min_classified: float = 99.0,
) -> ParityReport:
    """Compare two parsed LPs class by class."""
    left = classify_model(plp_model, left_dialect)
    right = classify_model(gtopt_model, right_dialect)
    report = ParityReport(plp=left.summary, gtopt=right.summary)
    seen = set(left.stats) | set(right.stats)
    for kind, name in sorted(seen, key=_class_order):
        if name == UNKNOWN:
            continue
        definition = class_def(kind, name)
        report.classes.append(
            ClassParity(
                kind=kind,
                name=name,
                plp=left.stats.get((kind, name)),
                gtopt=right.stats.get((kind, name)),
                note=definition.note if definition else "",
                forbidden=bool(definition and definition.forbidden),
            )
        )
    report.issues = _issues(report, min_classified)
    return report


def compare(
    plp_path: str | Path,
    gtopt_path: str | Path,
    *,
    left_dialect: str = PLP,
    right_dialect: str = GTOPT,
    min_classified: float = 99.0,
) -> ParityReport:
    """Read a PLP and a gtopt LP file and compare them class by class.

    The dialect arguments choose the naming tables of each side, so two
    gtopt (or two PLP) dumps can be compared as well; the report keeps
    calling the first one ``plp`` (left) and the second ``gtopt`` (right).
    """
    return compare_models(
        read_lp(plp_path),
        read_lp(gtopt_path),
        left_dialect=left_dialect,
        right_dialect=right_dialect,
        min_classified=min_classified,
    )
