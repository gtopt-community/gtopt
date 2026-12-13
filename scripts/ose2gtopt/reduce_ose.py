# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Reduce the converted network the way OSE2000's own reduction is set up.

``ose2gtopt convert --reduce-network ose`` rebuilds OSE2000's reduced
network from the reduction configuration in the published base.  The
reduction outputs themselves (``Sal\\<case>\\sisrdc\\…``) are not
published.

Kept bars:

* a bar of a zone that the case's ``SisEleRdc`` table marks for the
  reduction (``SisRdcFOpe`` = T) is kept when the zone is not reduced
  (``SisRdcFAct`` = F) and merged when it is (``SisRdcFAct`` = T);
* a bar of any other zone is kept when it is flagged for the reduced
  network (``BarFRdc`` = T) or is a national-transmission bar
  (``BarTip`` = ``TxT``);
* every bar of ``--keep-bars`` (for example the bars with published
  prices) is kept too.

For PNCP 2024-1 the rule keeps 887 bars; 872 of them are among the 915
bars that CNE publishes prices for.

A merged bar follows its ``BarRdcAso`` chain to the first kept bar.
When the chain ends without one, it joins the kept bar nearest in series
reactance.  The equivalent lines, element moves and schedules are those
of :func:`ose2gtopt.reduction.finish_reduction`.
"""

from __future__ import annotations

import csv
import json
import logging
from collections import Counter
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import asdict, dataclass, field
from pathlib import Path
from typing import Any

from gtopt_reduce_network import BusmapRow, LinemapRow, save_busmap, save_linemap
from ose2gtopt.builder import CaseBuild
from ose2gtopt.equivalents import drop_inactive_lines, nearest_groups, network_edges
from ose2gtopt.reader import flag, fold, get
from ose2gtopt.reduction import (
    EquivalentOptions,
    finish_reduction,
    limited_line_buses,
)

__all__ = [
    "OseReductionReport",
    "keep_rule",
    "read_keep_bars",
    "reduce_like_ose",
    "write_ose_reduction",
]

logger = logging.getLogger(__name__)

#: national-transmission bar type (``BarTip``)
_TXT = "txt"


@dataclass
class OseReductionReport:
    """What ``--reduce-network ose`` kept and merged."""

    buses_full: int
    lines_full: int
    buses: int
    lines: int
    kept_by: dict[str, int]
    merged_by: dict[str, int]
    keep_bars_unknown: list[str]
    lossless_unlimited_equivalents: int
    equivalents: dict[str, Any] = field(default_factory=dict)
    busmap: list[BusmapRow] = field(default_factory=list, repr=False)
    linemap: list[LinemapRow] = field(default_factory=list, repr=False)

    def as_dict(self) -> dict[str, Any]:
        out = asdict(self)
        del out["busmap"], out["linemap"]
        return out


def zone_flags(rows: Iterable[Mapping[str, str]]) -> dict[str, bool]:
    """Zone -> reduced (``SisRdcFAct``), for zones with ``SisRdcFOpe`` = T."""
    out: dict[str, bool] = {}
    for row in rows:
        if fold("SisRdcFOpe") not in row:
            continue
        if flag(row.get(fold("SisRdcFOpe")), False):
            out[fold(get(row, "SisNomEle"))] = flag(row.get(fold("SisRdcFAct")), False)
    return out


def keep_rule(row: Mapping[str, str], zones: Mapping[str, bool]) -> str | None:
    """Why the bar of ``row`` is kept (``None``: merged)."""
    zone = fold(get(row, "BarSis"))
    if zone in zones:
        return None if zones[zone] else "zone"
    if flag(row.get(fold("BarFRdc")), False):
        return "BarFRdc"
    if fold(get(row, "BarTip")) == _TXT:
        return "TxT"
    return None


def read_keep_bars(path: str | Path) -> list[str]:
    """Bar names of a CSV with a ``bar`` column (else its first column)."""
    with Path(path).open(encoding="utf-8", newline="") as fh:
        reader = csv.reader(fh)
        header = next(reader, [])
        names = [h.strip().casefold() for h in header]
        col = names.index("bar") if "bar" in names else 0
        rows = [r[col].strip() for r in reader if len(r) > col and r[col].strip()]
    if "bar" not in names and header and header[0].strip():
        rows.insert(0, header[0].strip())
    return rows


def reduce_like_ose(
    build: CaseBuild,
    bar_rows: Iterable[Mapping[str, str]],
    system_rows: Iterable[Mapping[str, str]],
    *,
    keep_bars: Iterable[str] = (),
    options: EquivalentOptions | None = None,
) -> OseReductionReport:
    """Reduce ``build`` in place with OSE2000's reduction configuration."""
    system = build.planning["system"]
    lines_full = len(system.get("line_array", []))
    inactive = drop_inactive_lines(build)
    buses = [str(b["name"]) for b in system["bus_array"]]
    bus_of = {fold(b): b for b in buses}
    rows = {fold(get(r, "BarNom")): r for r in bar_rows if get(r, "BarNom")}
    zones = zone_flags(system_rows)

    kept_by: dict[str, str] = {}
    for key, bus in bus_of.items():
        row = rows.get(key)
        why = "no_row" if row is None else keep_rule(row, zones)
        if why is not None:
            kept_by[bus] = why
    unknown: list[str] = []
    for name in keep_bars:
        listed = bus_of.get(fold(name))
        if listed is None:
            unknown.append(name)
        else:
            kept_by.setdefault(listed, "keep_bars")
    if not kept_by:
        raise ValueError(
            "--reduce-network ose: no bar is kept (no reduction configuration: "
            "SisEleRdc zone flags, BarFRdc, BarTip, or --keep-bars)"
        )

    edges = network_edges(build)
    group, merged_by = _ose_groups(buses, edges, kept_by, rows, bus_of)
    options = options or EquivalentOptions()
    limited = None
    if options.keep_limited:
        added, limited = limited_line_buses(
            build,
            group,
            options.keep_limited,
            threshold=options.limited_threshold,
            margin=options.limited_margin,
        )
        if added:
            kept_by.update(dict.fromkeys(added, "limited_line"))
            group, merged_by = _ose_groups(buses, edges, kept_by, rows, bus_of)
    net, extra = finish_reduction(build, group, options, inactive=inactive)
    if limited is not None:
        extra["limited_lines"] = asdict(limited)
    report = OseReductionReport(
        buses_full=net.buses_full,
        lines_full=lines_full,
        buses=len(net.reps),
        lines=len(net.lines),
        kept_by=dict(sorted(Counter(kept_by.values()).items())),
        merged_by=dict(sorted(merged_by.items())),
        keep_bars_unknown=unknown,
        lossless_unlimited_equivalents=net.lossless,
        equivalents=extra,
        busmap=net.busmap,
        linemap=net.linemap,
    )
    msgs = [
        f"--reduce-network ose: {report.buses_full} -> {report.buses} buses, "
        f"{report.lines_full} -> {report.lines} lines; kept by "
        + ", ".join(f"{k}={v}" for k, v in report.kept_by.items())
        + "; merged by "
        + ", ".join(f"{k}={v}" for k, v in report.merged_by.items())
    ]
    if unknown:
        msgs.append(
            f"--reduce-network ose: {len(unknown)} --keep-bars bar(s) not in the "
            "case: " + ", ".join(unknown)
        )
    for msg in msgs:
        logger.warning("%s", msg)
    build.issues.extend(msgs)
    return report


def _ose_groups(
    buses: Sequence[str],
    edges: Sequence[tuple[str, str, float]],
    kept_by: Mapping[str, str],
    rows: Mapping[str, Mapping[str, str]],
    bus_of: Mapping[str, str],
) -> tuple[dict[str, str], Counter[str]]:
    """Bus -> kept bus (BarRdcAso chain, else nearest) and the merge counts."""
    nearest = nearest_groups(buses, edges, list(kept_by))
    group: dict[str, str] = {}
    merged_by: Counter[str] = Counter()
    for bus in buses:
        if bus in kept_by:
            group[bus] = bus
            continue
        target = _chain_target(fold(bus), rows, bus_of, kept_by)
        if target is not None:
            group[bus] = target
            merged_by["BarRdcAso"] += 1
        else:
            group[bus] = nearest[bus]
            merged_by["nearest" if nearest[bus] in kept_by else "island"] += 1
    return group, merged_by


def _chain_target(
    key: str,
    rows: Mapping[str, Mapping[str, str]],
    bus_of: Mapping[str, str],
    kept: Mapping[str, str],
) -> str | None:
    """The first kept bar along the ``BarRdcAso`` chain of ``key``."""
    seen = {key}
    while True:
        row = rows.get(key)
        nxt = fold(get(row, "BarRdcAso")) if row is not None else ""
        if not nxt or nxt == "*" or nxt in seen:
            return None
        bus = bus_of.get(nxt)
        if bus is not None and bus in kept:
            return bus
        seen.add(nxt)
        key = nxt


def write_ose_reduction(report: OseReductionReport, out_dir: str | Path) -> None:
    """``reduce_ose_report.json`` + ``busmap.csv`` / ``linemap.csv``."""
    out = Path(out_dir)
    out.mkdir(parents=True, exist_ok=True)
    (out / "reduce_ose_report.json").write_text(
        json.dumps(report.as_dict(), indent=2, ensure_ascii=False) + "\n",
        encoding="utf-8",
    )
    save_busmap(report.busmap, out / "busmap.csv")
    save_linemap(report.linemap, out / "linemap.csv")
