# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Mapping report of a ``pf2gtopt`` conversion (CSV + Markdown).

Files written next to the planning JSON:

* ``pf2gtopt_report.md`` -- summary: per-class counts (converted /
  merged / skipped and why), node-breaker collapse statistics,
  approximations, dynamic-model coverage and the unmapped DSL models;
* ``pf2gtopt_classes.csv`` -- one row per (class, outcome, reason);
* ``pf2gtopt_skipped.csv`` -- every element not converted, with reason;
* ``pf2gtopt_bus_map.csv`` -- PowerFactory terminal -> gtopt bus (the
  node-breaker collapse map);
* ``pf2gtopt_element_map.csv`` -- PowerFactory element -> gtopt array
  and uid.

All tables are written with :mod:`csv`.
"""

from __future__ import annotations

import csv
from collections import Counter
from collections.abc import Iterable, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from .dgs_reader import DgsFile
from .dynamics import DynamicResult
from .gtopt_writer import UidMaps
from .network import (
    CONTAINER_CLASSES,
    DYNAMIC_CLASSES,
    IGNORED_PREFIXES,
    Network,
)

REPORT_MD = "pf2gtopt_report.md"
CLASSES_CSV = "pf2gtopt_classes.csv"
SKIPPED_CSV = "pf2gtopt_skipped.csv"
BUS_MAP_CSV = "pf2gtopt_bus_map.csv"
ELEMENT_MAP_CSV = "pf2gtopt_element_map.csv"
STAB_REPAIRS_CSV = "pf2gtopt_stab_repairs.csv"


@dataclass
class ClassRow:
    """One line of the per-class table."""

    pf_class: str
    outcome: str  # converted | merged | skipped | container | ignored | dynamic
    reason: str
    count: int


def _write_csv(
    path: Path, header: Sequence[str], rows: Iterable[Sequence[Any]]
) -> None:
    with path.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.writer(fh)
        writer.writerow(header)
        writer.writerows(rows)


def class_rows(dgs: DgsFile, net: Network) -> list[ClassRow]:
    """Per-class outcome table."""
    rows: list[ClassRow] = []
    skipped: Counter[tuple[str, str]] = Counter(
        (s.pf_class, s.reason) for s in net.skipped
    )
    for cls in sorted(dgs.classes):
        total = len(dgs.classes[cls])
        if cls in DYNAMIC_CLASSES:
            rows.append(
                ClassRow(cls, "dynamic", "see the dynamic-model section", total)
            )
            continue
        if cls in CONTAINER_CLASSES:
            rows.append(
                ClassRow(cls, "container", "topology / bookkeeping only", total)
            )
            continue
        if cls.startswith(IGNORED_PREFIXES):
            reason = (
                "type data (used through typ_id)"
                if cls.startswith("Typ")
                else "DSL block definition (dynamic section)"
                if cls.startswith("Blk")
                else "graphics (diagram side-car)"
            )
            rows.append(ClassRow(cls, "ignored", reason, total))
            continue
        if net.converted.get(cls):
            rows.append(ClassRow(cls, "converted", "", net.converted[cls]))
        if net.merged.get(cls):
            rows.append(ClassRow(cls, "merged", "into Bus.shunt_q", net.merged[cls]))
        for (scls, reason), count in sorted(skipped.items()):
            if scls == cls:
                rows.append(ClassRow(cls, "skipped", reason, count))
    return rows


def write_reports(
    out_dir: Path,
    dgs: DgsFile,
    net: Network,
    maps: UidMaps,
    dyn: DynamicResult | None,
    *,
    case_name: str,
    source: str,
    repairs: list[dict[str, Any]] | None = None,
) -> dict[str, Path]:
    """Write every report file into ``out_dir``; returns their paths."""
    out_dir.mkdir(parents=True, exist_ok=True)
    paths = {
        "report": out_dir / REPORT_MD,
        "classes": out_dir / CLASSES_CSV,
        "skipped": out_dir / SKIPPED_CSV,
        "bus_map": out_dir / BUS_MAP_CSV,
        "element_map": out_dir / ELEMENT_MAP_CSV,
    }
    rows = class_rows(dgs, net)
    _write_csv(
        paths["classes"],
        ("pf_class", "outcome", "reason", "count"),
        ((r.pf_class, r.outcome, r.reason, r.count) for r in rows),
    )
    _write_csv(
        paths["skipped"],
        ("pf_class", "pf_id", "name", "reason"),
        ((s.pf_class, s.pf_id, s.name, s.reason) for s in net.skipped),
    )
    _write_csv(paths["bus_map"], _BUS_MAP_HEADER, _bus_map_rows(dgs, net, maps))
    _write_csv(
        paths["element_map"],
        ("pf_class", "pf_id", "gtopt_array", "uid", "gtopt_name"),
        _element_rows(maps),
    )
    if repairs is not None:
        paths["stab_repairs"] = out_dir / STAB_REPAIRS_CSV
        _write_csv(
            paths["stab_repairs"],
            ("element", "uid", "name", "kind", "detail"),
            (
                (
                    r["element"],
                    r.get("uid", ""),
                    r.get("name", ""),
                    r["kind"],
                    r.get("detail", ""),
                )
                for r in repairs
            ),
        )
    text = render_markdown(dgs, net, rows, dyn, case_name=case_name, source=source)
    network_repairs = [r for r in repairs or [] if r["kind"] != "suspect_unit"]
    if network_repairs:
        text += "\n".join(_repair_lines(network_repairs)) + "\n"
    paths["report"].write_text(text, encoding="utf-8")
    return paths


def _repair_lines(repairs: list[dict[str, Any]]) -> list[str]:
    """Report section of the stability network repairs (never silent)."""
    kinds = Counter((r["kind"], r["element"]) for r in repairs)
    lines = [
        "## Stability network repairs (`<name>.net.json`)",
        "",
        "Every repair is also in the side-car `network_repair_array` and, "
        f"one line per element, in `{STAB_REPAIRS_CSV}`.",
        "",
    ]
    lines += _md_table(
        ("repair", "element", "count"),
        ((k, e, n) for (k, e), n in sorted(kinds.items())),
    )
    detailed = [r for r in repairs if r["kind"] != "outside_island"]
    if detailed:
        lines += ["", "### Repaired elements", ""]
        lines += _md_table(
            ("element", "uid", "name", "repair", "detail"),
            (
                (
                    r["element"],
                    r.get("uid", ""),
                    r.get("name", ""),
                    r["kind"],
                    r.get("detail", ""),
                )
                for r in detailed
            ),
        )
    lines.append("")
    return lines


_BUS_MAP_HEADER = (
    "pf_terminal_id",
    "terminal",
    "substation",
    "bus_uid",
    "bus_name",
    "kv",
    "zone",
    "area",
    "grid",
    "energized",
)


def _bus_map_rows(dgs: DgsFile, net: Network, maps: UidMaps) -> list[tuple[Any, ...]]:
    rows: list[tuple[Any, ...]] = []
    for bus in net.buses.values():
        uid = maps.bus.get(bus.key, "")
        name = maps.names.get(("bus", bus.uid), bus.name)
        for tid in bus.terminals:
            term = dgs.get(tid)
            rows.append(
                (
                    tid,
                    term.name if term is not None else "",
                    bus.substation,
                    uid,
                    name,
                    bus.kv,
                    bus.zone,
                    bus.area,
                    bus.grid,
                    int(bus.energized),
                )
            )
    return rows


def _element_rows(maps: UidMaps) -> list[tuple[Any, ...]]:
    rows: list[tuple[Any, ...]] = []
    for (cls, pf_id), uids in maps.line.items():
        rows.extend(
            (cls, pf_id, "line_array", uid, maps.names.get(("line", uid), ""))
            for uid in uids
        )
    for (cls, pf_id), uid in maps.generator.items():
        rows.append(
            (cls, pf_id, "generator_array", uid, maps.names.get(("generator", uid), ""))
        )
    for (cls, pf_id), uid in maps.demand.items():
        rows.append(
            (cls, pf_id, "demand_array", uid, maps.names.get(("demand", uid), ""))
        )
    return rows


def _md_table(header: Sequence[str], rows: Iterable[Sequence[Any]]) -> list[str]:
    def cell(value: Any) -> str:
        return str(value).replace("|", "\\|")

    out = [
        "| " + " | ".join(header) + " |",
        "|" + "|".join("---" for _ in header) + "|",
    ]
    out.extend("| " + " | ".join(cell(v) for v in row) + " |" for row in rows)
    return out


def render_markdown(
    dgs: DgsFile,
    net: Network,
    rows: list[ClassRow],
    dyn: DynamicResult | None,
    *,
    case_name: str,
    source: str,
) -> str:
    """The Markdown report text."""
    topo = net.topology
    lines = [
        f"# pf2gtopt mapping report: {case_name}",
        "",
        f"- Source: `{source}`",
        f"- DGS version {dgs.version or '?'}, encoding {dgs.encoding}, "
        f"PowerFactory {dgs.banner.get('PowerFactory', '?')}, "
        f"project {dgs.banner.get('Project', '?')}",
        f"- Frequency {net.frequency_hz:g} Hz",
        "",
        "## Network",
        "",
        f"- Buses: {len(net.buses)} "
        f"({sum(1 for b in net.buses.values() if b.synthetic)} synthetic 3-winding star points)",
        f"- Lines (incl. transformers and series elements): {len(net.branches)}",
        f"- Units: {len(net.units)}, loads: {len(net.loads)}",
        f"- Load: {sum(ld.p for ld in net.loads):,.1f} MW; unit Pmax: "
        f"{sum(u.pmax for u in net.units if u.kind != 'xnet'):,.1f} MW "
        f"(+ {sum(1 for u in net.units if u.kind == 'xnet')} external grid(s)); "
        f"load-flow dispatch: {sum(u.p0 for u in net.units):,.1f} MW",
        "",
        "## Node-breaker collapse",
        "",
        f"- Terminals: {dgs.counts().get('ElmTerm', 0)} "
        f"({len(topo.dropped_terminals)} out of service or DC)",
        f"- Couplers (ElmCoup): {topo.couplers_total}, closed and merged: {topo.couplers_closed}",
        f"- Open element cubicles (StaSwitch off): {topo.open_cubicles}; "
        f"cubicles without terminal/element: {topo.dangling_cubicles}",
        f"- Terminal groups (buses before energisation): {len(topo.members)}",
        f"- De-energised buses: {net.dead_buses} ({net.dead_load_mw:,.1f} MW of load)",
        "",
        "## Element classes",
        "",
    ]
    lines += _md_table(
        ("class", "outcome", "count", "reason"),
        ((r.pf_class, r.outcome, r.count, r.reason) for r in rows),
    )
    if net.approximations:
        lines += ["", "## Approximations", ""]
        lines += _md_table(
            ("approximation", "count"), sorted(net.approximations.items())
        )
    if dyn is not None:
        lines += [
            "",
            "## Dynamic models (`*.dyn.json`)",
            "",
            f"- Synchronous machines: {dyn.machines} "
            f"(left out, no TypSym or incomplete data: {dyn.machines_skipped}; "
            f"with fallback machine data: {dyn.fallback_machines})",
            "- Controllers mapped: "
            + ", ".join(f"{k} {v}" for k, v in dyn.controllers_mapped.items()),
        ]
        if dyn.unmodeled is not None:
            u = dyn.unmodeled
            lines.append(
                f"- Generators without a machine model: {u.count}, "
                f"{u.mw:.1f} of {u.total_mw:.1f} MW ({u.share:.1%}), "
                f"simulated as `{u.policy}`"
            )
            if u.warning():
                lines.append(f"- **Warning:** {u.warning()}")
        lines.append("")
        if dyn.suspect_units:
            lines += [
                "### Suspect machine data (`suspect_unit`)",
                "",
                "Flagged, never changed unless `--fix-suspect-units`; also in "
                f"the provenance notes and `{STAB_REPAIRS_CSV}`.",
                "",
            ]
            lines += _md_table(
                ("generator uid", "name", "detail"),
                ((r["uid"], r["name"], r["detail"]) for r in dyn.suspect_units),
            )
            lines.append("")
        if dyn.unmapped:
            lines += ["### Unmapped models (`unmapped_array`)", ""]
            lines += _md_table(
                ("block", "frame", "count", "units", "reason"),
                (
                    (
                        e["block"],
                        e["frame"],
                        e["count"],
                        ", ".join(e["units"][:5])
                        + (" ..." if len(e["units"]) > 5 else ""),
                        e["reason"],
                    )
                    for e in dyn.unmapped
                ),
            )
    lines.append("")
    return "\n".join(lines)
