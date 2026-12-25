# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Packaged hydro data tables applied on every plp2gtopt conversion.

PLP has no water travel times and no regulation ponds for serie / pasada
plants.  plp2gtopt reads the geographic tables packaged in
``gtopt_shared/data/hydro_network/`` (shared with plexos2gtopt, see
:mod:`gtopt_shared.hydro_network`; generated from an internal analysis by
``tools/package_hydro_tables.py``) and fills the matching fields of every
converted case:

``water_travel_times.csv``
    ``Waterway`` / ``Turbine`` / ``Reservoir`` / ``FlowRight`` travel-time
    fields (see :mod:`gtopt_shared.water_travel`).
``regulation_ponds.csv``
    ``Turbine.regulation_volume`` [hm³], ``regulation_vmin`` [hm³],
    ``regulation_cycle``, ``regulation_energy`` [MWh] and
    ``regulation_source``.  Serie / pasada plants without a documented
    pond get the owner rule ``H × Qmax × 0.0036`` hm³ (``H`` =
    ``--regulation-default-hours``, default 4; marked ``assumed_<H>h``)
    unless the table documents no flexibility (``b1_evidence``).

Both are **data only**: gtopt applies the travel times only with
``model_options.use_water_travel_time = true`` (off by default: the
travel times are unvalidated, own calculations only) and builds a pond
only with ``model_options.regulation_ponds = cyclic``; with the default
options the LP is unchanged.  Each table option takes ``None`` (the
packaged table), ``"none"`` (disabled) or a CSV path (overrides the
packaged table; its unmatched rows warn, the packaged table's only log
at debug because small cases lack most plants).
"""

from __future__ import annotations

import logging
from collections.abc import Collection
from typing import Any

from gtopt_shared.hydro_network import (
    DATA_DIR,
    DEFAULT_OWN_INFLOW_RATIO_TABLE,
    DEFAULT_REGULATION_HOURS,
    DEFAULT_REGULATION_PONDS_TABLE,
    DEFAULT_TOPOLOGY_OVERRIDE_TABLE,
    DEFAULT_TRAVEL_TIME_TABLE,
    POND_CLASSES,
    REGULATION_CYCLES,
    REGULATION_DEFAULT_SCOPES,
    REGULATION_PONDS_MODES,
    PondEntry,
    assumed_regulation_volume,
    load_real_production_factors,
    load_regulation_ponds,
    regulation_hours,
    regulation_volume_of,
    resolve_table,
)
from gtopt_shared.hydro_network import (
    pond_junctions as _pond_junctions,
)
from gtopt_shared.hydro_network import (
    turbine_intake as _turbine_intake,
)
from gtopt_shared.water_travel import apply_travel_time_table, load_travel_time_table

_logger = logging.getLogger(__name__)

__all__ = [
    "DATA_DIR",
    "DEFAULT_OWN_INFLOW_RATIO_TABLE",
    "DEFAULT_REGULATION_HOURS",
    "DEFAULT_REGULATION_PONDS_TABLE",
    "DEFAULT_TOPOLOGY_OVERRIDE_TABLE",
    "DEFAULT_TRAVEL_TIME_TABLE",
    "POND_CLASSES",
    "REGULATION_CYCLES",
    "REGULATION_DEFAULT_SCOPES",
    "REGULATION_PONDS_MODES",
    "PondEntry",
    "apply_hydro_tables",
    "apply_regulation_ponds",
    "assumed_regulation_volume",
    "load_real_production_factors",
    "load_regulation_ponds",
    "pond_plants",
    "regulation_hours",
    "regulation_volume_of",
    "resolve_table",
]


def apply_regulation_ponds(  # pylint: disable=too-many-locals,too-many-branches
    planning: dict[str, Any],
    table: dict[str, PondEntry],
    unmatched_level: int = logging.DEBUG,
    central_parser: Any = None,
    default_hours: float = 0.0,
    strict: bool = False,
    promoted: Collection[str] = (),
    default_scope: str = "named",
) -> dict[str, list[str]]:
    """Write the ``regulation_*`` fields on the hydro turbines.

    * A table row with a volume: ``regulation_volume`` (+ its other
      fields), ``regulation_source`` = its class (default ``documented``)
      plus its ``regulation_note``.  The table holds physical hm³; on a
      PLP pasada (MW-equivalent flows) the volume and vmin are scaled by
      ``real_production_factor / production_factor`` (a pasada without a
      real factor is skipped with a warning).
    * When ``default_hours > 0``, the plants of ``default_scope``:
      ``named`` (default, owner scope) = the table rows of class
      ``assumed`` (own named reservoir / estanque, no documented volume);
      ``all`` = every PLP serie / pasada turbine with ``pmax > 0`` without
      a documented pond.  They get the owner rule ``regulation_hours = H``
      (``V = H × Qmax × 0.0036`` hm³, capped by the row's
      ``usable_volume_hm3``, the hours then re-derived); daily cycle,
      ``regulation_source = "assumed_<H>h"`` (plus the row's note, e.g. a
      condition) -- except a ``b1_evidence`` / ``no_pond`` row (documented:
      no flexibility, stays at 0).  A turbine with a scalar
      ``capacity`` gets only the hours (gtopt derives the volume from it)
      or only the capped volume; one without gets both, consistent
      (gtopt needs the volume and has no capacity to check against).
    Guards (a pond or an embalse is never duplicated), ``ValueError``:

    * a table row (with a volume, class or usable volume) names a PLP
      embalse (already a state Reservoir);
    * a pond's intake junction already holds a Reservoir -- except the one
      deliberate case: the plant itself was promoted by
      ``--ror-as-reservoirs`` (``promoted``); the promotion wins and no
      ``regulation_*`` is written (info log);
    * two ponds resolve to the same intake junction;
    * two Reservoirs share a junction;
    * with ``strict`` (an explicit ``--regulation-ponds-table``), a row
      names a plant absent from plpcnfce.  The packaged table applies to
      every case (small cases lack most plants): absent plants only log at
      ``unmatched_level``.

    ``Qmax = pmax / production_factor`` (PLP pmax, the turbine's factor, so
    in the turbine's flow unit); volume and hours always agree.

    Returns ``{"documented": [...], "assumed": [...]}`` (turbine names).
    """
    system = planning.get("system", {})
    turbines = {t.get("name"): t for t in system.get("turbine_array", [])}
    ww_intake: dict[Any, Any] = {}
    for ww in system.get("waterway_array", []):
        ww_intake[ww.get("uid")] = ww.get("junction_a")
        ww_intake[ww.get("name")] = ww.get("junction_a")
    stored = _pond_junctions(system)
    promoted_set = set(promoted)
    pond_intake: dict[Any, str] = {}

    def stacked(name: str, tur: dict[str, Any]) -> bool:
        """True for the deliberate skip (own ror promotion); error on any
        other Reservoir at the intake."""
        intake = _turbine_intake(tur, ww_intake)
        if intake is None or intake not in stored:
            return False
        if name in promoted_set and stored[intake] == name:
            _logger.info(
                "regulation ponds: %s is a --ror-as-reservoirs pond (the "
                "promotion wins); regulation_* not written",
                name,
            )
            return True
        raise ValueError(
            f"regulation ponds: turbine {name!r} would get a pond, but its "
            f"intake junction {intake!r} already holds the Reservoir "
            f"{stored[intake]!r}: a pond or embalse would be duplicated"
        )

    def claim(name: str, tur: dict[str, Any]) -> None:
        intake = _turbine_intake(tur, ww_intake)
        if intake is None:
            return
        if intake in pond_intake:
            raise ValueError(
                f"regulation ponds: turbines {pond_intake[intake]!r} and "
                f"{name!r} resolve to the same intake junction {intake!r}: "
                "the pond would be counted twice"
            )
        pond_intake[intake] = name

    pmax_of = {
        c.get("name"): float(c.get("pmax", 0.0) or 0.0)
        for c in getattr(central_parser, "centrals", None) or []
    }
    type_of = {
        c.get("name"): c.get("type")
        for c in getattr(central_parser, "centrals", None) or []
    }

    def volume_scale(name: str, entry: PondEntry, tur: dict[str, Any]) -> float | None:
        """hm³ -> turbine flow unit: ``real_pf / production_factor`` for a
        PLP pasada (MW-equivalent flows; 1 once ``--topology-override``
        made it physical), 1 otherwise; None when a pasada has no real pf."""
        if type_of.get(name) != "pasada" or (
            tur.get("flow") is None and tur.get("junction_a") is not None
        ):
            # serie plant, or a pasada already in junction form (physical
            # m³/s: --topology-override / --regulation-ponds cyclic)
            return 1.0
        pf = tur.get("production_factor")
        if entry.real_pf is None or not isinstance(pf, (int, float)) or pf <= 0.0:
            _logger.warning(
                "regulation ponds: pasada %s has no real production factor; "
                "its physical pond volume cannot be converted, not written",
                name,
            )
            return None
        return entry.real_pf / float(pf)

    def qmax(name: str, tur: dict[str, Any]) -> float | None:
        """Qmax = PLP pmax / Turbine.production_factor (turbine flow unit)."""
        pmax = pmax_of.get(name, 0.0)
        pf = tur.get("production_factor")
        if pmax <= 0.0 or not isinstance(pf, (int, float)) or pf <= 0.0:
            return None
        return pmax / float(pf)

    centrals = getattr(central_parser, "centrals", None) or []
    if centrals:
        embalses = sorted(n for n in table if type_of.get(n) == "embalse")
        if embalses:
            raise ValueError(
                f"regulation ponds: row(s) {embalses} name PLP embalse(s), "
                "already state Reservoirs: a pond would duplicate them"
            )
        if strict:
            absent = sorted(n for n in table if n not in type_of)
            if absent:
                raise ValueError(
                    f"regulation ponds: row(s) {absent} name no PLP central "
                    "(plpcnfce) of this case"
                )

    documented: list[str] = []
    for name, entry in table.items():
        if entry.applied_volume is None:
            continue
        tur = turbines.get(name)
        if tur is None:
            _logger.log(unmatched_level, "regulation ponds: no turbine %s", name)
            continue
        if stacked(name, tur):
            continue
        scale = volume_scale(name, entry, tur)
        if scale is None:
            continue
        claim(name, tur)
        tur.update(entry.fields(scale))
        documented.append(name)

    assumed: list[str] = []
    if default_hours > 0.0:
        source = f"assumed_{default_hours:g}h"
        for central in centrals:
            name = central.get("name")
            row = table.get(name)
            if central.get("type") not in ("serie", "pasada") or (
                row is not None and (row.volume is not None or row.no_flexibility)
            ):
                continue
            if default_scope == "named" and (
                row is None or row.pond_class != "assumed"
            ):
                continue
            tur = turbines.get(name)
            if tur is None:
                continue
            q = qmax(name, tur)
            if q is None or stacked(name, tur):
                continue
            usable = row.usable if row else None
            volume = assumed_regulation_volume(
                q * float(tur["production_factor"]),
                float(tur["production_factor"]),
                default_hours,
                usable,
            )
            if volume <= 0.0:
                continue
            claim(name, tur)
            # gtopt derives the volume from the hours and the turbine's
            # scalar ``capacity`` [m³/s] and rejects a volume that disagrees
            # with it.  With a capacity: one primary input only (the hours,
            # or the capped volume).  Without one (the usual PLP turbine)
            # gtopt cannot derive the volume, so write it next to the hours
            # (Qmax = pmax / production_factor), which gtopt then accepts.
            capped = usable is not None and volume < regulation_volume_of(
                default_hours, q
            )
            has_capacity = isinstance(tur.get("capacity"), (int, float))
            primary: dict[str, Any] = {}
            if capped or not has_capacity:
                primary["regulation_volume"] = volume
            if not (capped and has_capacity):
                primary["regulation_hours"] = regulation_hours(volume, q)
            tur.update(
                {
                    **primary,
                    "regulation_cycle": "daily",
                    "regulation_source": row.source(source) if row else source,
                }
            )
            assumed.append(name)

    _logger.info(
        "regulation ponds: %d documented, %d assumed (%g h at Qmax) turbine(s)",
        len(documented),
        len(assumed),
        default_hours,
    )
    return {"documented": documented, "assumed": assumed}


def pond_plants(
    table: dict[str, PondEntry],
    central_parser: Any,
    default_hours: float,
    default_scope: str,
) -> list[str]:
    """Plants ``apply_regulation_ponds`` would give a pond: rows with an
    applied volume, plus the default-hours plants of the scope."""
    centrals = getattr(central_parser, "centrals", None) or []
    names = [n for n, e in table.items() if e.applied_volume is not None]
    if default_hours > 0.0:
        for central in centrals:
            name = central.get("name")
            row = table.get(name)
            if central.get("type") not in ("serie", "pasada") or (
                row is not None and (row.volume is not None or row.no_flexibility)
            ):
                continue
            if default_scope == "named" and (
                row is None or row.pond_class != "assumed"
            ):
                continue
            if float(central.get("pmax", 0.0) or 0.0) > 0.0:
                names.append(str(name))
    return names


def _convert_pond_plants(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    planning: dict[str, Any],
    table: dict[str, PondEntry],
    options: dict[str, Any],
    central_parser: Any,
    hours: float,
    scope: str,
    promoted: Collection[str],
) -> list[dict[str, Any]]:
    """``regulation_ponds = cyclic``: junction form for the pond pasadas."""
    from .topology_override import convert_pond_pasadas

    names = [
        n
        for n in pond_plants(table, central_parser, hours, scope)
        if n not in set(promoted)
    ]
    real_pf = {n: e.real_pf for n, e in table.items() if e.real_pf is not None}
    conversions = convert_pond_pasadas(
        planning, names, options, central_parser, real_pf
    )
    _logger.info(
        "regulation_ponds = cyclic: %d pond pasada(s) converted to junction "
        "plants (%s)",
        len(conversions),
        ", ".join(c["plant"] for c in conversions) or "none",
    )
    return conversions


def apply_hydro_tables(
    planning: dict[str, Any],
    options: dict[str, Any],
    central_parser: Any = None,
) -> dict[str, Any]:
    """Topology override (opt-in), then travel times and ponds (default on).

    The override runs first so the links it creates (``<U>_ver_override``
    spill waterways, re-routed turbines) also receive travel times.
    Returns a summary dict (also stored under ``planning["_hydro_tables"]``,
    stripped before the JSON is written).
    """
    summary: dict[str, Any] = {}

    topo_path, _ = resolve_table(
        options.get("topology_override") or "none", DEFAULT_TOPOLOGY_OVERRIDE_TABLE
    )
    if topo_path is not None:
        from .topology_override import apply_topology_override

        summary["topology_override"] = apply_topology_override(
            planning, topo_path, options, central_parser
        )

    # Never two Reservoirs (embalse / promotion) on one junction, whatever
    # tables are on.
    _pond_junctions(planning.get("system", {}))

    tt_path, tt_explicit = resolve_table(
        options.get("travel_time_table"), DEFAULT_TRAVEL_TIME_TABLE
    )
    if tt_path is not None:
        # Rows of links that exist only after --topology-override apply
        # only with it.
        table = load_travel_time_table(tt_path, include_proposed=topo_path is not None)
        unmatched = apply_travel_time_table(
            planning,
            table,
            unmatched_level=logging.WARNING if tt_explicit else logging.DEBUG,
        )
        summary["travel_times"] = {
            "table": str(tt_path),
            "rows": len(table),
            "applied": len(table) - len(unmatched),
        }
        _logger.info(
            "travel-time table %s: %d of %d row(s) matched",
            tt_path.name,
            len(table) - len(unmatched),
            len(table),
        )

    pond_path, pond_explicit = resolve_table(
        options.get("regulation_ponds_table"), DEFAULT_REGULATION_PONDS_TABLE
    )
    if pond_path is not None:
        ponds = load_regulation_ponds(pond_path)
        raw_hours = options.get("regulation_default_hours")
        hours = DEFAULT_REGULATION_HOURS if raw_hours is None else float(raw_hours)
        scope = str(options.get("regulation_default_scope") or "named")
        if scope not in REGULATION_DEFAULT_SCOPES:
            raise ValueError(
                f"regulation_default_scope {scope!r}: expected one of "
                f"{REGULATION_DEFAULT_SCOPES}"
            )
        mode = str(options.get("regulation_ponds") or "off").lower()
        if mode not in REGULATION_PONDS_MODES:
            raise ValueError(
                f"regulation_ponds {mode!r}: expected one of {REGULATION_PONDS_MODES}"
            )
        promoted = options.get("_ror_spec_resolved") or {}
        if mode == "cyclic":
            summary["pond_conversions"] = _convert_pond_plants(
                planning, ponds, options, central_parser, hours, scope, promoted
            )
            model = planning.setdefault("options", {}).setdefault("model_options", {})
            model["regulation_ponds"] = "cyclic"
        written = apply_regulation_ponds(
            planning,
            ponds,
            unmatched_level=logging.WARNING if pond_explicit else logging.DEBUG,
            central_parser=central_parser,
            default_hours=hours,
            strict=pond_explicit,
            promoted=promoted,
            default_scope=scope,
        )
        summary["regulation_ponds"] = {
            "table": str(pond_path),
            "rows": len(ponds),
            "documented": len(written["documented"]),
            "assumed": len(written["assumed"]),
            "default_hours": hours,
        }
    planning["_hydro_tables"] = summary
    return summary
