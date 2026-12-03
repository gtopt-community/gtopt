# -*- coding: utf-8 -*-

"""Opt-in repairs of ``plpcnfli.dat`` line data before it is written.

PLP and gtopt build the same DC (B-θ) network: ``genpdang.f`` uses
``X / V²`` with ``X`` in Ω and ``V`` the line's ``Tension`` in kV, and
plp2gtopt writes ``X``, ``V`` and the ratings unchanged.  When a PLP base
carries a wrong impedance or rating, the full-network (Kirchhoff) LP
inherits it, and a single bad parallel element can choke a whole load
pocket through loop flows.  The transport model never sees it.

This module offers two repairs.  Both are off by default, so the
converter output stays byte-identical unless one is asked for:

* :func:`apply_line_overrides` (``--line-override``): explicit, per-line
  replacement of ``tmax`` / ``tmax_ab`` / ``tmax_ba`` / ``x`` / ``r`` /
  ``voltage``, inline or from a CSV file.  Use it when a better source
  (a newer PLP base, the CEN Infotécnica) gives the right value.
* :func:`repair_transformer_ratings` (``--trafo-rating-repair raise``):
  raises the rating of a transformer whose short-circuit impedance on its
  own rating, ``x_pu = X / V² · S`` (S = max(tmax_ab, tmax_ba) in MVA),
  is far below the range power transformers are built to (IEC 60076-5
  minimum short-circuit impedances: 4 % up to 0.63 MVA, 10–12.5 % at
  100 MVA and above).  Such a low ``x_pu`` means the rating is
  understated for the impedance (often an equivalent of several
  paralleled units carrying the rating of one).  The rating is raised to
  ``x_pu_target / (X / V²)``, never lowered, and the reactance is kept,
  so the loop-flow split of the network does not change.
"""

from __future__ import annotations

import argparse
import csv
import logging
from dataclasses import dataclass
from pathlib import Path
from typing import Any, Iterable, Mapping, MutableMapping

logger = logging.getLogger(__name__)

#: Fields a ``--line-override`` may set; ``tmax`` sets both directions.
OVERRIDE_FIELDS = ("tmax", "tmax_ab", "tmax_ba", "x", "r", "voltage")

#: ``--trafo-rating-repair`` modes.
TRAFO_REPAIR_MODES = ("off", "raise")

#: Default lower bound of a transformer's ``x_pu`` on its own rating.
DEFAULT_TRAFO_XPU_MIN = 0.05
#: Default ``x_pu`` a flagged transformer's rating is raised to meet.
DEFAULT_TRAFO_XPU_TARGET = 0.10
#: Ratings at or above this (MW) are PLP "unbounded" placeholders (9999).
UNBOUNDED_RATING = 9000.0


@dataclass(frozen=True)
class TrafoRepair:
    """One transformer whose rating ``--trafo-rating-repair`` raised."""

    name: str
    xpu: float
    old_tmax: float
    new_tmax: float


def _parse_value(field: str, text: str, where: str) -> float:
    if field not in OVERRIDE_FIELDS:
        raise ValueError(
            f"{where}: unknown line-override field {field!r} "
            f"(expected one of {', '.join(OVERRIDE_FIELDS)})"
        )
    try:
        value = float(text)
    except ValueError as exc:
        raise ValueError(f"{where}: invalid number {text!r} for {field}") from exc
    if value < 0.0 or (field in ("x", "voltage") and value == 0.0):
        raise ValueError(f"{where}: {field} must be positive, got {value:g}")
    return value


def _parse_inline(spec: str) -> dict[str, dict[str, float]]:
    """``NAME:field=value[,field=value...]`` -> ``{NAME: {field: value}}``."""
    if ":" not in spec:
        raise ValueError(
            f"invalid --line-override {spec!r}: expected a CSV file or "
            "NAME:field=value[,field=value...]"
        )
    name, _, body = spec.rpartition(":")
    name = name.strip()
    if not name:
        raise ValueError(f"invalid --line-override {spec!r}: empty line name")
    fields: dict[str, float] = {}
    for token in body.split(","):
        token = token.strip()
        if not token:
            continue
        key, sep, val = token.partition("=")
        if not sep:
            raise ValueError(
                f"invalid --line-override token {token!r}: expected field=value"
            )
        fields[key.strip()] = _parse_value(key.strip(), val.strip(), spec)
    if not fields:
        raise ValueError(f"invalid --line-override {spec!r}: no field given")
    return {name: fields}


def _parse_csv(path: Path) -> dict[str, dict[str, float]]:
    """CSV with a ``name`` column plus any of :data:`OVERRIDE_FIELDS`.

    Empty cells keep the PLP value; ``#`` lines are comments.
    """
    out: dict[str, dict[str, float]] = {}
    with path.open(encoding="utf-8", newline="") as fh:
        rows = csv.DictReader(line for line in fh if not line.lstrip().startswith("#"))
        if rows.fieldnames is None or "name" not in rows.fieldnames:
            raise ValueError(f"{path}: line-override CSV needs a 'name' column")
        for num, row in enumerate(rows, start=2):
            name = (row.get("name") or "").strip()
            if not name:
                continue
            fields = {
                key: _parse_value(key, (text or "").strip(), f"{path}:{num}")
                for key, text in row.items()
                if key != "name" and key is not None and (text or "").strip()
            }
            if fields:
                out.setdefault(name, {}).update(fields)
    return out


def parse_line_overrides(specs: Iterable[str]) -> dict[str, dict[str, float]]:
    """Merge ``--line-override`` values (CSV paths or inline specs).

    Later specs win field by field.
    """
    merged: dict[str, dict[str, float]] = {}
    for spec in specs:
        path = Path(spec)
        parsed = _parse_csv(path) if path.is_file() else _parse_inline(spec)
        for name, fields in parsed.items():
            merged.setdefault(name, {}).update(fields)
    return merged


def line_override_type(spec: str) -> str:
    """argparse ``type=`` hook: validate one ``--line-override`` value."""
    try:
        parse_line_overrides([spec])
    except (ValueError, OSError) as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc
    return spec


def apply_line_overrides(
    lines: Iterable[MutableMapping[str, Any]],
    overrides: Mapping[str, Mapping[str, float]],
) -> list[str]:
    """Apply ``overrides`` to the parsed PLP lines in place.

    Returns the names of the lines changed.  A name that matches no line
    raises ``ValueError`` (a typo must not silently keep the bad value).
    """
    by_name = {str(line["name"]): line for line in lines}
    missing = sorted(set(overrides) - set(by_name))
    if missing:
        raise ValueError(
            "--line-override names no plpcnfli.dat line: " + ", ".join(missing)
        )
    changed: list[str] = []
    for name, fields in overrides.items():
        line = by_name[name]
        before = {k: line.get(k) for k in ("tmax_ab", "tmax_ba", "x", "r", "voltage")}
        for key, value in fields.items():
            if key == "tmax":
                line["tmax_ab"] = value
                line["tmax_ba"] = value
            else:
                line[key] = value
        after = {k: line.get(k) for k in before}
        logger.info("line override %s: %s -> %s", name, before, after)
        changed.append(name)
    return changed


def _bus_kv(buses: Mapping[int, Mapping[str, Any]], number: Any) -> float | None:
    bus = buses.get(int(number))
    kv = bus.get("voltage") if bus else None
    return float(kv) if isinstance(kv, (int, float)) and kv > 1.0 else None


def is_transformer(
    line: Mapping[str, Any], buses: Mapping[int, Mapping[str, Any]]
) -> bool:
    """True when the line joins buses of different voltage (> 5 % apart)."""
    va = _bus_kv(buses, line.get("bus_a", -1))
    vb = _bus_kv(buses, line.get("bus_b", -1))
    return bool(va and vb and abs(va - vb) > 0.05 * max(va, vb))


def transformer_xpu(line: Mapping[str, Any]) -> float | None:
    """Short-circuit impedance on the element's own rating, ``X/V² · S``.

    ``None`` when the rating is absent / a placeholder or X or V is not
    positive (HVDC links, candidate lines with zero rating).
    """
    if line.get("hvdc", False):
        return None
    x = float(line.get("x", 0.0) or 0.0)
    v = float(line.get("voltage", 0.0) or 0.0)
    s = max(float(line.get("tmax_ab", 0.0)), float(line.get("tmax_ba", 0.0)))
    if x <= 0.0 or v <= 0.0 or s <= 0.0 or s >= UNBOUNDED_RATING:
        return None
    return x / (v * v) * s


def repair_transformer_ratings(
    lines: Iterable[MutableMapping[str, Any]],
    buses: Mapping[int, Mapping[str, Any]],
    *,
    xpu_min: float = DEFAULT_TRAFO_XPU_MIN,
    xpu_target: float = DEFAULT_TRAFO_XPU_TARGET,
) -> list[TrafoRepair]:
    """Raise understated transformer ratings in place (see module doc).

    ``buses`` maps a PLP bus number to its record (``voltage`` in kV).
    """
    if not 0.0 < xpu_min <= xpu_target:
        raise ValueError(
            f"need 0 < trafo xpu_min ({xpu_min:g}) <= xpu_target ({xpu_target:g})"
        )
    repairs: list[TrafoRepair] = []
    for line in lines:
        if not is_transformer(line, buses):
            continue
        xpu = transformer_xpu(line)
        if xpu is None or xpu >= xpu_min:
            continue
        x_eff = float(line["x"]) / float(line["voltage"]) ** 2
        new_tmax = xpu_target / x_eff
        old_tmax = max(float(line["tmax_ab"]), float(line["tmax_ba"]))
        for key in ("tmax_ab", "tmax_ba"):
            line[key] = max(float(line[key]), new_tmax)
        repairs.append(TrafoRepair(str(line["name"]), xpu, old_tmax, new_tmax))
        logger.warning(
            "trafo rating repair: %s x_pu=%.3f on %.1f MW < %.3f; "
            "rating raised to %.1f MW (x_pu %.3f)",
            line["name"],
            xpu,
            old_tmax,
            xpu_min,
            new_tmax,
            xpu_target,
        )
    return repairs


def apply_line_repairs(
    lines: Iterable[MutableMapping[str, Any]],
    buses: Iterable[Mapping[str, Any]],
    options: Mapping[str, Any],
) -> dict[str, Any]:
    """Run the repairs ``options`` asks for; returns a summary dict.

    Order: explicit overrides first (authoritative), then the automatic
    transformer repair (which skips nothing an override already fixed:
    a corrected element simply no longer falls below ``xpu_min``).
    """
    line_list = list(lines)
    summary: dict[str, Any] = {"overridden": [], "trafo_raised": []}
    overrides = options.get("line_overrides")
    if overrides:
        summary["overridden"] = apply_line_overrides(line_list, overrides)
    if options.get("trafo_rating_repair", "off") == "raise":
        bus_map = {int(b["number"]): b for b in buses}
        summary["trafo_raised"] = repair_transformer_ratings(
            line_list,
            bus_map,
            xpu_min=float(options.get("trafo_xpu_min", DEFAULT_TRAFO_XPU_MIN)),
            xpu_target=float(options.get("trafo_xpu_target", DEFAULT_TRAFO_XPU_TARGET)),
        )
    return summary
