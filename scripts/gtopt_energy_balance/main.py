# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of gtopt_energy_balance."""

from __future__ import annotations

import argparse
import csv
import json
import sys
from collections import defaultdict
from collections.abc import Callable, Iterable, Mapping, Sequence
from pathlib import Path

import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_energy_balance.balance import (
    FLOW_LABELS,
    FLOW_ORDER,
    SCENARIO_EXPECTED,
    BalanceRow,
    CaseBalance,
    DetailRow,
    aggregate,
    detail_rows,
    load_planning,
    max_statdiff,
)
from gtopt_energy_balance.products import TJ_PER_KTOE, TJ_PER_TCAL, Product
from gtopt_shared.check_options import parse_args_checked

ENERGY_UNITS: dict[str, float] = {"TJ": 1.0, "Tcal": TJ_PER_TCAL, "ktoe": TJ_PER_KTOE}

LONG_FIELDS = (
    "scenario",
    "period",
    "product",
    "node",
    "iea_product",
    "bne_product",
    "flow",
    "flow_label",
    "process",
    "sector",
    "value",
    "unit",
    "energy",
    "energy_unit",
    "basis",
)


DETAIL_FIELDS = (
    "scenario",
    "period",
    "product",
    "node",
    "flow",
    "flow_label",
    "process",
    "sector",
    "element",
    "value",
    "unit",
    "energy",
    "energy_unit",
    "basis",
)


def detail_records(
    rows: Iterable[DetailRow], energy_unit: str, basis: str, lang: str = "en"
) -> list[dict[str, object]]:
    """Per-element, per-node detail rows as dictionaries."""
    div = ENERGY_UNITS[energy_unit]
    idx = 1 if lang == "es" else 0
    return [
        {
            "scenario": r.scenario,
            "period": r.period,
            "product": r.product,
            "node": r.node,
            "flow": r.flow,
            "flow_label": FLOW_LABELS.get(r.flow, (r.flow, r.flow))[idx],
            "process": r.process,
            "sector": r.sector,
            "element": r.element,
            "value": r.value,
            "unit": r.unit,
            "energy": r.energy_tj / div,
            "energy_unit": energy_unit,
            "basis": basis,
        }
        for r in rows
    ]


def _stage_period_fn(spec: str | None) -> Callable[[int], str]:
    """``"1=2027,2=2027"`` → stage → period; default ``stage<uid>``."""
    table: dict[int, str] = {}
    if spec:
        for item in spec.split(","):
            stage, _, period = item.partition("=")
            table[int(stage)] = period.strip()
    return lambda st: table.get(st, f"stage{st}")


def long_records(
    rows: Iterable[BalanceRow],
    products: Mapping[str, Product],
    energy_unit: str,
    basis: str,
    lang: str = "en",
) -> list[dict[str, object]]:
    """Rows of the long table as dictionaries (one per balance cell)."""
    div = ENERGY_UNITS[energy_unit]
    idx = 1 if lang == "es" else 0
    out: list[dict[str, object]] = []
    for r in rows:
        base, _, node = r.product.partition("@")
        p = products[base]
        out.append(
            {
                "scenario": r.scenario,
                "period": r.period,
                "product": base,
                "node": node,
                "iea_product": p.iea,
                "bne_product": p.bne,
                "flow": r.flow,
                "flow_label": FLOW_LABELS.get(r.flow, (r.flow, r.flow))[idx],
                "process": r.process,
                "sector": r.sector,
                "value": r.value,
                "unit": p.unit,
                "energy": r.energy_tj / div,
                "energy_unit": energy_unit,
                "basis": basis,
            }
        )
    return out


def energy_pivot(
    records: Iterable[Mapping[str, object]],
    scenario: int,
    period: str,
    column: str = "iea_product",
) -> tuple[list[str], list[list[object]]]:
    """Flows × products pivot in energy units for one scenario and period.

    Products sharing a statistical column (LNG and natural gas) are
    summed; a net transfer left inside a column (regasification loss)
    is moved to own use (``TOTENGY`` / ``ELNG``), as the IEA records it.
    """
    columns: list[str] = []
    by_col: dict[str, dict[tuple[str, str], float]] = defaultdict(
        lambda: defaultdict(float)
    )
    for r in records:
        if r["scenario"] != scenario or r["period"] != period:
            continue
        flow = str(r["flow"])
        if flow in ("TES", "STATDIFF") or r.get("node"):
            continue
        col = str(r[column])
        if col not in columns:
            columns.append(col)
        value = float(str(r["energy"]))
        by_col[col][(flow, "")] += value
        sub = str(r["process"] or r["sector"])
        if sub:
            by_col[col][(flow, sub)] += value
    for c in by_col.values():
        net = c.get(("TRANSFERS", ""), 0.0)
        if abs(net) > 0.0:
            c[("TOTENGY", "")] += net
            c[("TOTENGY", "ELNG")] += net
            c[("TRANSFERS", "")] = 0.0
            c.pop(("TRANSFERS", "ELNG"), None)
        supply = (
            "INDPROD",
            "IMPORTS",
            "EXPORTS",
            "BUNKERS_MARINE",
            "BUNKERS_AVIATION",
            "STCHANAT",
        )
        c[("TES", "")] = sum(c.get((f, ""), 0.0) for f in supply)
        c[("STATDIFF", "")] = c.get(("TFC", ""), 0.0) - (
            c[("TES", "")]
            + c.get(("TRANSFERS", ""), 0.0)
            + c.get(("TOTTRANF", ""), 0.0)
            + c.get(("TOTENGY", ""), 0.0)
            + c.get(("DISTLOSS", ""), 0.0)
        )
    keys = sorted(
        {k for c in by_col.values() for k in c},
        key=lambda k: (FLOW_ORDER.index(k[0]) if k[0] in FLOW_ORDER else 99, k[1]),
    )
    header = ["flow", "detail", *columns, "Total"]
    table: list[list[object]] = []
    for flow, sub in keys:
        vals = [by_col[c].get((flow, sub), 0.0) for c in columns]
        if sub and all(abs(v) < 1e-12 for v in vals):
            continue
        table.append([flow, sub, *(round(v, 6) for v in vals), round(sum(vals), 6)])
    return header, table


def write_csv(
    path: Path, header: Sequence[str], rows: Iterable[Sequence[object]]
) -> None:
    """Write a CSV with the standard library writer."""
    with path.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(header)
        writer.writerows(rows)


def write_long(
    out_dir: Path,
    records: list[dict[str, object]],
    stem: str = "energy_balance",
    fields: Sequence[str] = LONG_FIELDS,
) -> None:
    """Long table as CSV and Parquet."""
    write_csv(
        out_dir / f"{stem}.csv",
        fields,
        ([r[f] for f in fields] for r in records),
    )
    table = pa.Table.from_pylist(records)
    pq.write_table(table, out_dir / f"{stem}.parquet")


def build_parser() -> argparse.ArgumentParser:
    """Argument parser."""
    p = argparse.ArgumentParser(
        prog="gtopt_energy_balance",
        description="Energy balance (IRES / IEA / BNE layout) of a gtopt run.",
    )
    p.add_argument("planning", type=Path, help="planning JSON of the case")
    p.add_argument(
        "-o",
        "--output-dir",
        type=Path,
        default=None,
        help="gtopt output directory (default <case dir>/output)",
    )
    p.add_argument(
        "-r",
        "--report-dir",
        type=Path,
        default=None,
        help="where to write the report (default <output>/energy_balance)",
    )
    p.add_argument(
        "--mapping",
        type=Path,
        default=None,
        help=(
            "JSON overrides {'<array>:<name>': {flow, sector, process, "
            "product}}; a refinery supply also takes efficiency, "
            "crude_flow and crude_product"
        ),
    )
    p.add_argument(
        "--basis",
        choices=("ncv", "gcv"),
        default="ncv",
        help="heating values: ncv = IPCC net (IEA), gcv = BNE gross",
    )
    p.add_argument(
        "--energy-unit",
        choices=tuple(ENERGY_UNITS),
        default="TJ",
        help="unit of the reported energy (default: %(default)s)",
    )
    p.add_argument(
        "--columns",
        choices=("iea", "bne", "gtopt"),
        default="iea",
        help="pivot columns: IEA product, BNE energético or the gtopt product",
    )
    p.add_argument(
        "--lang",
        choices=("en", "es"),
        default="en",
        help="language of the flow labels (default: %(default)s)",
    )
    p.add_argument(
        "--stage-periods",
        default=None,
        help="map stages to periods, e.g. '1=2027,2=2027'",
    )
    p.add_argument(
        "--tol",
        type=float,
        default=1e-6,
        help="max relative |statistical difference| before exit code 1",
    )
    p.add_argument(
        "--by-node",
        action="store_true",
        help=(
            "also write energy_balance_by_node.{csv,parquet}: one balance "
            "per bus, fuel node and heat node (column 'node')"
        ),
    )
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    planning = load_planning(args.planning)
    out_dir = args.output_dir or args.planning.parent / "output"
    report_dir = args.report_dir or out_dir / "energy_balance"
    report_dir.mkdir(parents=True, exist_ok=True)
    mapping = (
        json.loads(args.mapping.read_text(encoding="utf-8")) if args.mapping else None
    )
    case = CaseBalance(planning, out_dir, mapping)
    entries = case.build()
    rows = aggregate(
        entries,
        case.products,
        case.probability,
        _stage_period_fn(args.stage_periods),
        args.basis,
    )
    records = long_records(rows, case.products, args.energy_unit, args.basis, args.lang)
    write_long(report_dir, records)
    column = {"iea": "iea_product", "bne": "bne_product", "gtopt": "product"}[
        args.columns
    ]
    periods = sorted({(int(str(r["scenario"])), str(r["period"])) for r in records})
    for sc, per in periods:
        header, table = energy_pivot(records, sc, per, column)
        tag = "expected" if sc == SCENARIO_EXPECTED else f"s{sc}"
        write_csv(report_dir / f"energy_balance_{tag}_{per}.csv", header, table)
    worst = max_statdiff(rows)
    write_long(
        report_dir,
        detail_records(
            detail_rows(
                entries,
                case.products,
                case.probability,
                _stage_period_fn(args.stage_periods),
                args.basis,
            ),
            args.energy_unit,
            args.basis,
            args.lang,
        ),
        "energy_balance_detail",
        DETAIL_FIELDS,
    )
    if args.by_node:
        node_rows = aggregate(
            entries,
            case.products,
            case.probability,
            _stage_period_fn(args.stage_periods),
            args.basis,
            by_node=True,
        )
        write_long(
            report_dir,
            long_records(
                node_rows, case.products, args.energy_unit, args.basis, args.lang
            ),
            "energy_balance_by_node",
        )
    for w in case.warnings:
        print(f"warning: {w}", file=sys.stderr)
    print(
        f"{len(entries)} entries, {len(periods)} (scenario, period) "
        f"tables in {report_dir}; max relative |STATDIFF| = {worst:.3g}"
    )
    return 0 if worst <= args.tol else 1
