# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI for gtopt_check_system -- system-definition input check.

Audits a gtopt case (planning JSON + its input tables, whatever
converter wrote it) against the CEN Infotécnica reference and other
independent sources.

Usage
-----
::

    gtopt_check_system all case.json --network NET_DIR -o report/
    gtopt_check_system lines case.json --network NET_DIR --peer other.json
    gtopt_check_system units case.json --network NET_DIR --infotec-cache CACHE
    gtopt_check_system location case.json --network NET_DIR --substations API_DIR
    gtopt_check_system topology case.json

Exit codes
----------
0  -- the check ran (differences are findings, not failures)
1  -- an input could not be read
2  -- ``--fail-on`` was given and a row reached that verdict
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import sys
from pathlib import Path
from typing import Any

from gtopt_check_system._case import SystemCase, load_case
from gtopt_check_system._deviation import (
    FIELDS,
    calibrate,
    deviations,
    opt_names,
    thresholds_from_args,
    warning_summary,
    warnings,
)
from gtopt_check_system._report import write_csv, write_report
from gtopt_check_system._verdict import CASE_WRONG, INFOTEC_SUSPECT, UNRESOLVED
from gtopt_shared.check_options import parse_args_checked

logger = logging.getLogger("gtopt_check_system")

AUDITS = ("location", "lines", "units", "topology")


def _parser() -> argparse.ArgumentParser:
    ap = argparse.ArgumentParser(
        prog="gtopt_check_system",
        description="Audit a gtopt system definition (buses, lines, units, batteries) "
        "against CEN Infotécnica and other sources.",
    )
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in (*AUDITS, "all"):
        p = sub.add_parser(
            name, help=f"{name} audit" if name != "all" else "every audit"
        )
        p.add_argument("case", type=Path, help="gtopt planning JSON")
        p.add_argument(
            "-o", "--output", type=Path, default=None, help="report directory"
        )
        p.add_argument("--network", type=Path, help="infotec2gtopt build directory")
        p.add_argument(
            "--infotec-cache", type=Path, help="infotec2gtopt Infotécnica cache"
        )
        p.add_argument(
            "--substations",
            type=Path,
            help="Infotécnica API dir with subestaciones.json + subestaciones/",
        )
        p.add_argument(
            "--centrals", type=Path, help="Infotécnica centrales/extended list (JSON)"
        )
        p.add_argument(
            "--turbines", type=Path, help="dir of hydro turbine sheets u<id>.json"
        )
        p.add_argument(
            "--cne", type=Path, help="CNE declaración en construcción workbook (.xlsx)"
        )
        p.add_argument(
            "--verified", type=Path, help="verified connections CSV (location)"
        )
        p.add_argument(
            "--anchors", type=Path, help="manual bar anchors CSV (default: packaged)"
        )
        p.add_argument(
            "--peer",
            type=Path,
            help="another gtopt case of the same system (independent source)",
        )
        p.add_argument(
            "--results",
            action="append",
            default=[],
            metavar="DIR[=LABEL]",
            help="existing run output dir (congestion, energy shares); repeatable",
        )
        p.add_argument(
            "--x-tol",
            type=float,
            default=0.35,
            help="line reactance tolerance (relative, log-symmetric) (default: %(default)s)",
        )
        p.add_argument(
            "--r-tol",
            type=float,
            default=0.40,
            help="line resistance tolerance (relative, log-symmetric) (default: %(default)s)",
        )
        p.add_argument(
            "--cap-tol",
            type=float,
            default=0.10,
            help="line capacity (tmax) tolerance (relative) (default: %(default)s)",
        )
        p.add_argument(
            "--pmax-tol",
            type=float,
            default=0.10,
            help="unit pmax tolerance below the reference (relative) (default: %(default)s)",
        )
        p.add_argument(
            "--pmax-over-tol",
            type=float,
            default=0.03,
            help="tolerance of a pmax above the gross maximum (default 0.03)",
        )
        p.add_argument(
            "--pmin-tol",
            type=float,
            default=0.20,
            help="unit pmin tolerance (relative) (default: %(default)s)",
        )
        p.add_argument(
            "--pf-tol",
            type=float,
            default=0.15,
            help="unit production-factor tolerance (relative) (default: %(default)s)",
        )
        p.add_argument(
            "--bat-tol",
            type=float,
            default=0.10,
            help="battery pmax_discharge / emax tolerance (relative) (default: %(default)s)",
        )
        p.add_argument(
            "--gate-km",
            type=float,
            default=150.0,
            help="location: geographic gate [km] of the expected bar (default: %(default)s)",
        )
        p.add_argument(
            "--neighbour-km",
            type=float,
            default=60.0,
            help="location: bars closer than this [km] are neighbours (default: %(default)s)",
        )
        p.add_argument(
            "--fail-on",
            choices=("none", CASE_WRONG, "any"),
            default="none",
            help="exit 2 when a row reaches this verdict (any = any difference)",
        )
        for f in FIELDS:
            for dest, flag, default in opt_names(f):
                p.add_argument(
                    flag,
                    dest=dest,
                    type=float,
                    default=default,
                    help=f"warning threshold, {f.help} [{'p.u.' if 'rel' in dest else f.unit}]",
                )
        p.add_argument(
            "-v",
            "--verbose",
            action="store_true",
            help="log INFO messages (default: warnings only)",
        )
    cal = sub.add_parser(
        "calibrate",
        help="quantile tables of the deviations of earlier reports and the "
        "suggested warning thresholds",
    )
    cal.add_argument(
        "reports", type=Path, nargs="+", help="report dirs (deviations.csv)"
    )
    cal.add_argument("--by-class", action="store_true", help="per class rows too")
    return ap


def _calibrate(a: argparse.Namespace) -> int:
    devs: list[dict[str, Any]] = []
    for d in a.reports:
        with (d / "deviations.csv").open(encoding="utf-8") as fh:
            devs += list(csv.DictReader(fh))
    md, sugg = calibrate(devs)
    print("\n".join(r for r in md if a.by_class or "| all |" in r or r.startswith("|-")
                    or r.startswith("| field")))  # fmt: skip
    print("\nsuggested (rel over, rel under, abs):")
    for k, v in sugg.items():
        print(f"  {k}: {v}")
    return 0


def _load_inputs(a: argparse.Namespace) -> dict[str, Any]:
    # pylint: disable=import-outside-toplevel
    from gtopt_check_system._cne import CneIndex, read_cne
    from gtopt_check_system._geo import read_centrals, read_substations
    from gtopt_check_system._reference import load_reference, read_turbines
    from gtopt_check_system._results import merge_congestion, merge_energy, read_run
    from gtopt_check_system.location import Geo, read_verified

    if a.network is None:
        raise ValueError("--network (an infotec2gtopt build directory) is required")
    ref = load_reference(a.network, a.infotec_cache)
    if a.turbines:
        read_turbines(ref, a.turbines)
    geo = Geo(
        substations=read_substations(a.substations) if a.substations else {},
        centrals=read_centrals(a.centrals) if a.centrals else {},
        verified=read_verified(a.verified) if a.verified else {},
    )
    runs = []
    for spec in a.results:
        d, _, label = spec.partition("=")
        runs.append(read_run(d, label=label))
    return {
        "ref": ref,
        "geo": geo,
        "cne": CneIndex(read_cne(a.cne)) if a.cne else None,
        "peer": load_case(a.peer) if a.peer else None,
        "congestion": merge_congestion(runs),
        "energy": merge_energy(runs),
        "anchors": a.anchors,
    }


def run_audits(
    a: argparse.Namespace, case: SystemCase
) -> tuple[dict[str, list[dict[str, Any]]], dict[str, Any]]:
    """Run the requested audits; returns (rows per audit, extras)."""
    # pylint: disable=import-outside-toplevel
    from gtopt_check_system.lines import LineOptions, audit_lines, line_corrections
    from gtopt_check_system.location import (
        LocationAudit,
        LocationOptions,
        relocation_table,
    )
    from gtopt_check_system.topology import run_topology, topology_summary
    from gtopt_check_system.units import (
        UnitOptions,
        audit_units,
        aux_summary,
        unit_corrections,
    )

    todo = AUDITS if a.cmd == "all" else (a.cmd,)
    results: dict[str, list[dict[str, Any]]] = {}
    extra: dict[str, Any] = {"corrections": [], "relocations": [], "md": [], "json": {}}
    if any(t != "topology" for t in todo):
        inp = _load_inputs(a)
        if inp["anchors"]:
            from gtopt_check_system._reference import read_anchor_table

            inp["ref"].manual_anchors = read_anchor_table(inp["anchors"])
        if "lines" in todo:
            rows = audit_lines(
                case,
                inp["ref"],
                LineOptions(a.x_tol, a.r_tol, a.cap_tol),
                inp["peer"],
                inp["congestion"],
            )
            results["lines"] = rows
            extra["corrections"] += line_corrections(rows, case)
        if "units" in todo:
            rows = audit_units(
                case,
                inp["ref"],
                UnitOptions(
                    a.pmax_tol,
                    a.pmin_tol,
                    a.pf_tol,
                    a.bat_tol,
                    pmax_over_tol=a.pmax_over_tol,
                ),
                inp["peer"],
                inp["cne"],
                inp["energy"],
            )
            results["units"] = rows
            extra["corrections"] += unit_corrections(rows, case)
            extra["md"] += aux_summary(rows)
        if "location" in todo:
            loc = LocationAudit(
                case,
                inp["ref"],
                inp["geo"],
                inp["cne"],
                inp["peer"],
                inp["congestion"],
                LocationOptions(gate_km=a.gate_km, neighbour_km=a.neighbour_km),
            )
            rows = loc.run()
            results["location"] = rows
            extra["relocations"] = relocation_table(rows, case)
    if "topology" in todo:
        topo = run_topology(case.path)
        extra["md"] += topology_summary(topo)
        extra["json"]["topology_electrical_fatal"] = topo["electrical_fatal"]
        extra["json"]["topology_hydro"] = (topo["hydro"] or {}).get("severity")
        extra["topology"] = topo
    return results, extra


def main(argv: list[str] | None = None) -> int:
    a = parse_args_checked(_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if getattr(a, "verbose", False) else logging.WARNING,
        format="%(levelname)s %(message)s",
    )
    if a.cmd == "calibrate":
        try:
            return _calibrate(a)
        except (OSError, KeyError) as exc:
            print(f"Error: {exc}", file=sys.stderr)
            return 1
    try:
        case = load_case(a.case)
        results, extra = run_audits(a, case)
    except (OSError, ValueError, KeyError, json.JSONDecodeError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    out = a.output or Path(f"gtopt_check_system_{case.name}")
    devs = deviations(results)
    warns = warnings(devs, thresholds_from_args(a))
    extra["md"] += warning_summary(warns, devs)
    extra["json"]["warnings"] = {
        lvl: sum(1 for w in warns if w["level"] == lvl) for lvl in ("WARNING", "INFO")
    }
    extra["tables"] = {"deviations": devs, "warnings": warns}
    data = write_report(
        out,
        case.name,
        case.source_format,
        results,
        extra["corrections"],
        extra["relocations"],
        extra["md"],
        extra["json"],
    )
    dcols = ["audit", "element", "field", "class_key", "case_value", "ref_value",
             "dev_rel", "dev_abs", "unit", "direction", "row_class", "verdict",
             "benign"]  # fmt: skip
    write_csv(out / "deviations.csv", extra["tables"]["deviations"], dcols)
    write_csv(out / "warnings.csv", extra["tables"]["warnings"], ["level", *dcols])
    if "topology" in extra:
        (out / "topology.json").write_text(
            json.dumps(extra["topology"], indent=1, default=str), encoding="utf-8"
        )
    print(json.dumps(data, indent=1))
    verdicts = [r.get("verdict") for rows in results.values() for r in rows]
    if a.fail_on == CASE_WRONG and CASE_WRONG in verdicts:
        return 2
    if a.fail_on == "any" and any(
        v in (CASE_WRONG, INFOTEC_SUSPECT, UNRESOLVED) for v in verdicts
    ):
        return 2
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
