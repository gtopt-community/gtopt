# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Move PLP centrals and batteries to the bar of their physical site.

The CEN PLP central-to-bar audit found centrals whose
PLP bar is in another area than their real connection point, and
``plpcenbat.dat`` data defects.  This module corrects them on the parsed
PLP data, before any writer runs, so the generator, the battery and its
charge side all land on the corrected bar.  Three steps, each with a
WARNING per change:

``--fix-battery-bus cnfce|cenbat``
    ``plpcenbat.dat`` gives a battery bar (``BatBar``) and ``plpcnfce.dat``
    another (``Barra`` of the BAT central).  ``cnfce`` (clean default)
    takes the ``plpcnfce.dat`` bar where they differ; ``cenbat`` keeps the
    ``plpcenbat.dat`` bar (PLP, ``--legacy-profile cen``).
``--fix-battery-charge on|off``
    Two batteries whose charge centrals are crossed (``BAT_A`` charges from
    ``B``, ``BAT_B`` from ``A``, with plants ``A`` and ``B`` present) get
    their own plant back.  ``off`` under ``--legacy-profile cen``.
``--relocate-centrals default|none|FILE``
    The relocation table (``plp2gtopt/data/plp_bar_relocation.csv.zst``
    or a user CSV): ``central,from_bar,to_bar,reason,source,confidence``
    plus an optional ``source_format`` (rows with ``plexos`` are
    ignored).  Rows at or above ``--relocate-min-confidence`` (default
    ``high``) are applied.  A row whose central is not at ``from_bar``
    any more is stale: ignored with a warning.  A row whose central is
    already at ``to_bar`` is a no-op (idempotent).  A missing ``to_bar``
    on an applicable row is an error.  Moving a battery also moves its
    ``<battery>_LOAD`` phantom and its charge central when they sat on
    ``from_bar``; moving a plant also moves the batteries that charge from
    it and sat on ``from_bar`` (co-located storage).

The summary (centrals relocated, MW, per reason) goes to the log and to
``<output_dir>/plp_bar_relocation_report.json``.  With every step off
nothing is touched and no report is written: the conversion is
byte-identical to PLP's bars.
"""

from __future__ import annotations

import csv
import json
import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Mapping

from gtopt_shared.compressed_open import compressed_open, find_compressed_path
from gtopt_shared.resources import package_data_path

_logger = logging.getLogger(__name__)

#: Shipped relocation table (zstd-compressed CSV; ``compressed_open``
#: finds ``plp_bar_relocation.csv.zst`` from this name).
DEFAULT_RELOCATION_TABLE: Path = package_data_path(
    "plp2gtopt", "data", "plp_bar_relocation.csv"
)

REPORT_NAME = "plp_bar_relocation_report.json"

#: Confidence levels, most to least certain.
CONFIDENCE_LEVELS: tuple[str, ...] = ("high", "medium", "low")

FIX_BATTERY_BUS_MODES: tuple[str, ...] = ("cnfce", "cenbat")
FIX_BATTERY_CHARGE_MODES: tuple[str, ...] = ("on", "off")

REQUIRED_COLUMNS: tuple[str, ...] = (
    "central",
    "from_bar",
    "to_bar",
    "reason",
    "source",
    "confidence",
)

_OFF = frozenset({"none", "off", "false", "no", ""})


class RelocationError(ValueError):
    """A relocation table that cannot be applied (bad row, missing bar)."""


@dataclass(frozen=True)
class RelocationRow:
    """One row of the relocation table."""

    central: str
    from_bar: str
    to_bar: str
    reason: str
    source: str
    confidence: str

    def label(self) -> str:
        """``central: from_bar -> to_bar``."""
        return f"{self.central}: {self.from_bar} -> {self.to_bar}"


@dataclass
class RelocationReport:
    """What the three steps did."""

    table: str | None = None
    min_confidence: str = "high"
    fix_battery_bus: str = "cenbat"
    fix_battery_charge: str = "off"
    moves: list[dict[str, Any]] = field(default_factory=list)
    charge_swaps: list[dict[str, Any]] = field(default_factory=list)
    already_applied: list[str] = field(default_factory=list)
    stale: list[dict[str, Any]] = field(default_factory=list)
    not_in_case: list[str] = field(default_factory=list)
    below_confidence: list[str] = field(default_factory=list)

    def summary(self) -> dict[str, dict[str, float]]:
        """Primary moves (not the co-moved followers) per reason."""
        out: dict[str, dict[str, float]] = {}
        for move in self.moves:
            if move.get("follows"):
                continue
            entry = out.setdefault(move["reason"], {"count": 0, "mw": 0.0})
            entry["count"] += 1
            entry["mw"] += float(move["mw"])
        return out

    def to_dict(self) -> dict[str, Any]:
        """JSON form of the report."""
        return {
            "table": self.table,
            "min_confidence": self.min_confidence,
            "fix_battery_bus": self.fix_battery_bus,
            "fix_battery_charge": self.fix_battery_charge,
            "summary": self.summary(),
            "moves": self.moves,
            "charge_swaps": self.charge_swaps,
            "already_applied": self.already_applied,
            "stale": self.stale,
            "not_in_case": self.not_in_case,
            "below_confidence": self.below_confidence,
        }


def resolve_relocation_table(spec: Any) -> Path | None:
    """``default`` -> the shipped table, ``none`` -> ``None``, else a path."""
    if spec is None:
        return DEFAULT_RELOCATION_TABLE
    text = str(spec).strip()
    if text.lower() in _OFF:
        return None
    if text.lower() == "default":
        return DEFAULT_RELOCATION_TABLE
    return Path(text)


def load_relocation_table(path: str | Path) -> list[RelocationRow]:
    """Read and validate a relocation table (plain or compressed CSV).

    Rows with ``source_format`` other than ``plp`` (or empty) belong to
    another converter and are dropped.
    """
    path = Path(path)
    found = find_compressed_path(path)
    if found is None:
        raise RelocationError(f"relocation table {path} not found")
    with compressed_open(found, encoding="utf-8", errors="strict") as fh:
        reader = csv.DictReader(fh)
        header = reader.fieldnames or []
        missing = [c for c in REQUIRED_COLUMNS if c not in header]
        if missing:
            raise RelocationError(
                f"relocation table {path}: missing column(s) {', '.join(missing)}"
            )
        rows: list[RelocationRow] = []
        seen: set[str] = set()
        for lineno, raw in enumerate(reader, start=2):
            fmt = (raw.get("source_format") or "").strip().lower()
            if fmt not in ("", "plp"):
                continue
            values = {c: (raw.get(c) or "").strip() for c in REQUIRED_COLUMNS}
            if not values["central"] or not values["to_bar"]:
                raise RelocationError(
                    f"relocation table {path}:{lineno}: empty central or to_bar"
                )
            conf = values["confidence"].lower()
            if conf not in CONFIDENCE_LEVELS:
                raise RelocationError(
                    f"relocation table {path}:{lineno}: confidence "
                    f"'{values['confidence']}' not in {', '.join(CONFIDENCE_LEVELS)}"
                )
            if values["central"] in seen:
                raise RelocationError(
                    f"relocation table {path}:{lineno}: central "
                    f"'{values['central']}' listed twice"
                )
            seen.add(values["central"])
            values["confidence"] = conf
            rows.append(RelocationRow(**values))
    return rows


class _Case:
    """Name / bar lookups over the parsed PLP data."""

    def __init__(self, parsed_data: Mapping[str, Any]) -> None:
        bus_parser = parsed_data.get("bus_parser")
        buses = list(getattr(bus_parser, "buses", None) or [])
        self.bar_number = {str(b["name"]): int(b["number"]) for b in buses}
        self.bar_name = {int(b["number"]): str(b["name"]) for b in buses}
        central_parser = parsed_data.get("central_parser")
        self.centrals: dict[str, dict[str, Any]] = {
            str(c["name"]): c for c in getattr(central_parser, "centrals", None) or []
        }
        battery_parser = parsed_data.get("battery_parser")
        self.cenbat: dict[str, dict[str, Any]] = {
            str(b["name"]): b for b in getattr(battery_parser, "batteries", None) or []
        }

    def name(self, number: Any) -> str:
        """Bar name of a bar number (``#N`` when unknown)."""
        try:
            return self.bar_name.get(int(number), f"#{number}")
        except (TypeError, ValueError):
            return f"#{number}"

    def is_battery(self, name: str) -> bool:
        """A BAT central or a plpcenbat battery."""
        central = self.centrals.get(name)
        return name in self.cenbat or (
            central is not None and central.get("type") == "bateria"
        )

    def bar_of(self, name: str) -> int | None:
        """The bar the converter emits ``name`` on (plpcenbat wins)."""
        if name in self.cenbat:
            return int(self.cenbat[name]["bus"])
        central = self.centrals.get(name)
        if central is None:
            return None
        return int(central.get("bus", 0))

    def charge_plants(self, battery: str) -> list[str]:
        """The battery's real charge centrals (no self, no ``_LOAD``)."""
        item = self.cenbat.get(battery)
        if item is None:
            return []
        return [
            str(inj["name"])
            for inj in item.get("injections", [])
            if inj["name"] not in (battery, f"{battery}_LOAD")
            and inj["name"] in self.centrals
        ]

    def mw(self, name: str) -> float:
        """plpcnfce PotMax of the central (0 when absent)."""
        central = self.centrals.get(name)
        return float(central.get("pmax", 0.0) or 0.0) if central else 0.0


def _move(
    case: _Case,
    name: str,
    to_bus: int,
    reason: str,
    report: RelocationReport,
    *,
    follows: str | None = None,
    extra: dict[str, Any] | None = None,
) -> None:
    """Set the bar of ``name`` (central and plpcenbat item) and record it."""
    from_bus = case.bar_of(name)
    if name in case.cenbat:
        case.cenbat[name]["bus"] = to_bus
    central = case.centrals.get(name)
    if central is not None:
        central["bus"] = to_bus
    move = {
        "central": name,
        "kind": "battery" if case.is_battery(name) else "central",
        "from_bar": case.name(from_bus),
        "to_bar": case.name(to_bus),
        "mw": case.mw(name),
        "reason": reason,
    }
    if follows:
        move["follows"] = follows
    if extra:
        move.update(extra)
    report.moves.append(move)
    _logger.warning(
        "plp bar relocation (%s): %s %s moved %s -> %s (%.1f MW)%s",
        reason,
        move["kind"],
        name,
        move["from_bar"],
        move["to_bar"],
        move["mw"],
        f", with {follows}" if follows else "",
    )


def _move_with_followers(
    case: _Case,
    name: str,
    from_bus: int,
    to_bus: int,
    reason: str,
    report: RelocationReport,
    extra: dict[str, Any] | None = None,
) -> None:
    """Move ``name`` and its co-located load / charge side on ``from_bus``."""
    _move(case, name, to_bus, reason, report, extra=extra)
    followers: list[str] = []
    if case.is_battery(name):
        followers.append(f"{name}_LOAD")
        followers.extend(case.charge_plants(name))
    else:
        followers.extend(bat for bat in case.cenbat if name in case.charge_plants(bat))
    for other in followers:
        if other != name and case.bar_of(other) == from_bus:
            _move(case, other, to_bus, reason, report, follows=name)


def _fix_battery_bus(case: _Case, report: RelocationReport) -> None:
    """plpcenbat BatBar != plpcnfce Barra: take the plpcnfce bar."""
    for name, item in case.cenbat.items():
        central = case.centrals.get(name)
        if central is None:
            continue
        cnfce_bus = int(central.get("bus", 0))
        cenbat_bus = int(item["bus"])
        if cnfce_bus <= 0 or cnfce_bus == cenbat_bus:
            continue
        _move_with_followers(
            case,
            name,
            cenbat_bus,
            cnfce_bus,
            "battery_bus_defect",
            report,
            extra={"source": "plpcnfce.dat Barra (--fix-battery-bus cnfce)"},
        )


def _plant_of(battery: str) -> str:
    """``BAT_<plant>`` -> ``<plant>``."""
    return battery[4:] if battery.startswith("BAT_") else ""


def _fix_battery_charge(case: _Case, report: RelocationReport) -> None:
    """Swap the crossed charge centrals of two batteries."""
    done: set[str] = set()
    for name, item in case.cenbat.items():
        own = _plant_of(name)
        injections = item.get("injections") or []
        if name in done or not own or own not in case.centrals or not injections:
            continue
        other_plant = str(injections[0]["name"])
        other = f"BAT_{other_plant}"
        if other_plant == own or other not in case.cenbat or other in done:
            continue
        other_inj = case.cenbat[other].get("injections") or []
        if not other_inj or other_inj[0]["name"] != own:
            continue
        injections[0]["name"] = own
        other_inj[0]["name"] = other_plant
        done.update((name, other))
        for bat, plant, was in ((name, own, other_plant), (other, other_plant, own)):
            report.charge_swaps.append(
                {"battery": bat, "charge_from": plant, "was": was}
            )
            _logger.warning(
                "plp bar relocation (battery_charge_cross): battery %s now "
                "charges from %s (plpcenbat had %s)",
                bat,
                plant,
                was,
            )


def _apply_table(
    case: _Case,
    rows: list[RelocationRow],
    min_confidence: str,
    report: RelocationReport,
) -> None:
    """Apply the table rows at or above ``min_confidence``."""
    rank = CONFIDENCE_LEVELS.index(min_confidence)
    for row in rows:
        if CONFIDENCE_LEVELS.index(row.confidence) > rank:
            report.below_confidence.append(row.label())
            continue
        current = case.bar_of(row.central)
        if current is None:
            report.not_in_case.append(row.label())
            _logger.debug("plp bar relocation: %s not in this case", row.central)
            continue
        current_name = case.name(current)
        if current_name == row.to_bar:
            report.already_applied.append(row.label())
            continue
        if current_name != row.from_bar:
            report.stale.append({"row": row.label(), "plp_bar": current_name})
            _logger.warning(
                "plp bar relocation: stale row %s ignored: the PLP bar of %s is %s",
                row.label(),
                row.central,
                current_name,
            )
            continue
        to_bus = case.bar_number.get(row.to_bar)
        if to_bus is None:
            raise RelocationError(
                f"relocation row {row.label()}: target bar '{row.to_bar}' "
                "does not exist in plpbar.dat"
            )
        _move_with_followers(
            case,
            row.central,
            current,
            to_bus,
            row.reason,
            report,
            extra={"confidence": row.confidence, "source": row.source},
        )


def relocation_enabled(options: Mapping[str, Any]) -> bool:
    """True when any of the three steps would run."""
    return (
        resolve_relocation_table(options.get("relocate_centrals", "none")) is not None
        or options.get("fix_battery_bus", "cenbat") == "cnfce"
        or options.get("fix_battery_charge", "off") == "on"
    )


def apply_central_relocation(
    parsed_data: Mapping[str, Any], options: Mapping[str, Any]
) -> dict[str, Any] | None:
    """Run the three steps on ``parsed_data`` in place.

    Returns the report dict (also written to
    ``<output_dir>/plp_bar_relocation_report.json``), or ``None`` when
    every step is off (nothing touched, nothing written).
    """
    if not relocation_enabled(options):
        return None
    fix_bus = str(options.get("fix_battery_bus", "cenbat"))
    fix_charge = str(options.get("fix_battery_charge", "off"))
    min_conf = str(options.get("relocate_min_confidence", "high") or "high")
    if fix_bus not in FIX_BATTERY_BUS_MODES:
        raise RelocationError(f"fix_battery_bus '{fix_bus}' not in cnfce, cenbat")
    if fix_charge not in FIX_BATTERY_CHARGE_MODES:
        raise RelocationError(f"fix_battery_charge '{fix_charge}' not in on, off")
    if min_conf not in CONFIDENCE_LEVELS:
        raise RelocationError(
            f"relocate_min_confidence '{min_conf}' not in "
            f"{', '.join(CONFIDENCE_LEVELS)}"
        )
    table = resolve_relocation_table(options.get("relocate_centrals", "none"))
    report = RelocationReport(
        table=str(table) if table is not None else None,
        min_confidence=min_conf,
        fix_battery_bus=fix_bus,
        fix_battery_charge=fix_charge,
    )
    case = _Case(parsed_data)
    if fix_bus == "cnfce":
        _fix_battery_bus(case, report)
    if fix_charge == "on":
        _fix_battery_charge(case, report)
    if table is not None:
        _apply_table(case, load_relocation_table(table), min_conf, report)

    summary = report.summary()
    total_n = sum(int(v["count"]) for v in summary.values())
    total_mw = sum(v["mw"] for v in summary.values())
    _logger.info(
        "plp bar relocation: %d central(s) relocated, %.1f MW%s; %d charge "
        "swap(s), %d stale row(s), %d below %s confidence",
        total_n,
        total_mw,
        "".join(
            f"; {reason}: {int(v['count'])} / {v['mw']:.1f} MW"
            for reason, v in sorted(summary.items())
        ),
        len(report.charge_swaps),
        len(report.stale),
        len(report.below_confidence),
        min_conf,
    )
    result = report.to_dict()
    out_dir = options.get("output_dir")
    if out_dir is not None:
        target = Path(out_dir) / REPORT_NAME
        target.parent.mkdir(parents=True, exist_ok=True)
        with open(target, "w", encoding="utf-8") as fh:
            json.dump(result, fh, indent=2)
            fh.write("\n")
    return result
