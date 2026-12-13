# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Water travel-time table: fill the travel-time fields of a planning.

PLP has no travel times and the CEN PLEXOS PCP bundles set every Waterway
``Traversal Time`` to 0 h, so converted cases carry no delay.  This module
reads an optional CSV of travel times (e.g. a table of geographic
estimates) and writes them onto
the matching elements.  gtopt delays water on every link that carries it
downstream (C++ ``WaterTravelRoute``), so only fields are filled — no
element is created or rewired:

========== ============================== ===================================
``link``   element named in ``element``   fields written
========== ============================== ===================================
waterway   Waterway (exact name)          ``travel_time`` ...
turbined   plant (Turbine name)           built-in turbine: ``Turbine``
                                          ``travel_time`` ...; turbine on a
                                          waterway: that waterway's fields
spill      plant (Reservoir / central)    reservoir with ``spill_junction``:
                                          ``spill_travel_time`` ...; else the
                                          plant's ``<name>_ver_*`` waterway
filtration plant                          the ``filt_<name>_*`` waterway(s):
                                          travel fields CLEARED, never set
flow_right FlowRight (exact name)         ``travel_time`` ...
========== ============================== ===================================

Seepage (filtration) has no travel lag, ever (owner rule): it is a
function of the reservoir volume, with no dispatch timing.  A seepage
waterway -- named ``filt_*`` / ``FILT_*`` or referenced by a
``reservoir_seepage_array`` entry -- never receives ``travel_*`` fields:
a delayed row that targets one (``filtration`` or ``waterway`` link) only
clears them and logs a warning.

CSV columns (header required, read with :mod:`csv`):

``element``
    Element / plant name (required).
``link``
    One of the kinds above (default ``waterway``).
``travel_time_h``
    Travel time [h] (required; empty rows are skipped, ``0`` removes a
    delay).
``travel_mode``
    ``lag`` (default), ``buffer`` or ``none``.
``travel_buffers``
    Number of linear-reservoir buffers (``buffer`` mode).
``initial_transit_flow_m3s``
    Steady flow released before the horizon start [m³/s].

Other columns (basin, length, topology, relevance, sources, ...) are
ignored, so the estimate table itself can be passed directly.
"""

from __future__ import annotations

import csv
import logging
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.committed_csv import open_csv_text

_logger = logging.getLogger(__name__)

_MODES = ("none", "lag", "buffer")
LINK_KINDS = ("waterway", "turbined", "spill", "filtration", "flow_right")
_FIELDS = ("travel_time", "travel_mode", "travel_buffers", "initial_transit_flow")


@dataclass(frozen=True)
class TravelTimeEntry:
    """One row of the travel-time table."""

    travel_time: float
    travel_mode: str = "lag"
    travel_buffers: int | None = None
    initial_transit_flow: float | None = None

    @property
    def delayed(self) -> bool:
        """True when the row asks for a delay."""
        return self.travel_time > 0.0 and self.travel_mode != "none"

    def values(self) -> dict[str, Any]:
        """Travel-time field values (unprefixed names)."""
        out: dict[str, Any] = {
            "travel_time": self.travel_time,
            "travel_mode": self.travel_mode,
        }
        if self.travel_buffers is not None:
            out["travel_buffers"] = self.travel_buffers
        if self.initial_transit_flow is not None:
            out["initial_transit_flow"] = self.initial_transit_flow
        return out


def _opt_float(value: str | None) -> float | None:
    if value is None or not value.strip():
        return None
    return float(value)


def load_travel_time_table(
    path: str | Path,
    include_proposed: bool = True,
) -> dict[tuple[str, str], TravelTimeEntry]:
    """Read the CSV table, keyed by (link kind, element name).

    Rows whose optional ``topology`` column is ``proposed_fix`` describe a
    link that exists only after a topology override; they are skipped
    when ``include_proposed`` is False.  Raise ``ValueError`` on a
    malformed row.
    """
    table: dict[tuple[str, str], TravelTimeEntry] = {}
    with open_csv_text(path) as fh:
        reader = csv.DictReader(fh)
        fields = set(reader.fieldnames or ())
        missing = {"element", "travel_time_h"} - fields
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        for lineno, row in enumerate(reader, start=2):
            name = (row.get("element") or "").strip()
            tau = _opt_float(row.get("travel_time_h"))
            if not name or tau is None:
                continue
            if (
                not include_proposed
                and (row.get("topology") or "").strip() == "proposed_fix"
            ):
                continue
            mode = (row.get("travel_mode") or "").strip() or "lag"
            link = (row.get("link") or "").strip() or "waterway"
            if tau < 0.0 or mode not in _MODES or link not in LINK_KINDS:
                raise ValueError(
                    f"{path}:{lineno}: bad travel_time_h={tau}, "
                    f"travel_mode={mode!r} or link={link!r} for {name!r}"
                )
            nbuf = _opt_float(row.get("travel_buffers"))
            table[(link, name)] = TravelTimeEntry(
                travel_time=tau,
                travel_mode=mode,
                travel_buffers=int(nbuf) if nbuf is not None else None,
                initial_transit_flow=_opt_float(row.get("initial_transit_flow_m3s")),
            )
    return table


def _set_fields(elem: dict[str, Any], entry: TravelTimeEntry, prefix: str = "") -> None:
    for key in _FIELDS:
        elem.pop(prefix + key, None)
    if entry.delayed:
        elem.update({prefix + k: v for k, v in entry.values().items()})


def is_seepage_name(name: Any) -> bool:
    """True for a seepage (filtration) waterway name: ``filt_*`` / ``FILT_*``."""
    return str(name or "").lower().startswith("filt_")


#: Entry applied to a seepage waterway: clears every travel field.
_NO_DELAY = TravelTimeEntry(travel_time=0.0, travel_mode="none")


class _Index:
    """Name lookups of the hydro elements of one planning."""

    def __init__(self, system: dict[str, Any]) -> None:
        self.waterways: list[dict[str, Any]] = system.get("waterway_array", [])
        self.ww_by_name = {w.get("name"): w for w in self.waterways}
        self.turbines = {t.get("name"): t for t in system.get("turbine_array", [])}
        self.reservoirs = {r.get("name"): r for r in system.get("reservoir_array", [])}
        self.rights = {f.get("name"): f for f in system.get("flow_right_array", [])}
        seep_refs = {
            s.get("waterway") for s in system.get("reservoir_seepage_array", []) or []
        }
        #: ``id()`` of the seepage waterways (never delayed).
        self.seepage_ids = {
            id(w)
            for w in self.waterways
            if is_seepage_name(w.get("name"))
            or w.get("name") in seep_refs
            or w.get("uid") in seep_refs
        }

    def waterway_ref(self, ref: Any) -> dict[str, Any] | None:
        """Waterway referenced by uid or name."""
        for w in self.waterways:
            if ref in (w.get("uid"), w.get("name")):
                return w
        return None

    def prefixed(self, prefix: str) -> list[dict[str, Any]]:
        """Waterways whose name starts with ``prefix``."""
        return [w for w in self.waterways if str(w.get("name", "")).startswith(prefix)]


def _targets(idx: _Index, link: str, name: str) -> list[tuple[dict[str, Any], str]]:
    """(element, field prefix) pairs a row applies to; empty if none."""
    if link == "waterway":
        ww = idx.ww_by_name.get(name)
        return [(ww, "")] if ww is not None else []
    if link == "flow_right":
        fr = idx.rights.get(name)
        return [(fr, "")] if fr is not None else []
    if link == "turbined":
        tur = idx.turbines.get(name)
        if tur is None:
            return []
        if tur.get("junction_a") is not None:
            return [(tur, "")] if tur.get("junction_b") is not None else []
        ww = idx.waterway_ref(tur.get("waterway"))
        return [(ww, "")] if ww is not None else []
    if link == "spill":
        rsv = idx.reservoirs.get(name)
        if rsv is not None and rsv.get("spill_junction") is not None:
            return [(rsv, "spill_")]
        return [(w, "") for w in idx.prefixed(f"{name}_ver_")]
    # filtration
    return [(w, "") for w in idx.prefixed(f"filt_{name}_")]


def apply_travel_time_table(
    planning: dict[str, Any],
    table: dict[tuple[str, str], TravelTimeEntry],
    unmatched_level: int = logging.WARNING,
) -> list[str]:
    """Fill the travel-time fields of ``planning`` in place.

    Returns ``"<link>:<element>"`` for the rows that matched no delayable
    link (logged once each at ``unmatched_level``): unknown names, a
    run-to-sea turbine or a spill / filtration without a downstream link.
    A user-given table warns; a packaged default table (which names
    plants a small case lacks) logs at debug.
    """
    idx = _Index(planning.get("system", {}))
    unmatched: list[str] = []
    for (link, name), entry in table.items():
        targets = _targets(idx, link, name)
        if not targets:
            unmatched.append(f"{link}:{name}")
            continue
        for elem, prefix in targets:
            if not prefix and id(elem) in idx.seepage_ids:
                if entry.delayed:
                    _logger.warning(
                        "travel-time table: %s:%s asks %.3g h on seepage "
                        "waterway %s; seepage has no travel lag, ignored",
                        link,
                        name,
                        entry.travel_time,
                        elem.get("name"),
                    )
                _set_fields(elem, _NO_DELAY)
                continue
            _set_fields(elem, entry, prefix)
    for key in unmatched:
        _logger.log(unmatched_level, "travel-time table: no delayable link for %s", key)
    return unmatched
