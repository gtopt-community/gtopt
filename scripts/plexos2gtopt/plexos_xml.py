"""Minimal PLEXOS MasterDataSet XML reader.

A generalisation of ``cen2gtopt._plexos_xml`` (which currently extracts
only generator→fuel + generator→node maps for marginal-emission
analytics). This module exposes the full t_class / t_object /
t_collection / t_membership / t_property / t_data surface that the
converter needs, with an LRU-cached XML parse so re-querying the same
36 MB file is essentially free.

Design choices:

* Pure ``xml.etree.ElementTree`` — no external dep. The XML is large
  but flat, so SAX-style streaming is unnecessary; a single
  ``ET.parse`` followed by ``findall`` per table costs ~1 s and
  ~250 MB peak.
* Numeric IDs auto-discovered. The 96-class CEN PCP schema reshuffles
  ``class_id`` values between PLEXOS releases, so we look up classes
  by *name* (``Generator``, ``Node``, ``Fuel``, ``Line``, …) and let
  the user override on the rare conflict.
* The :class:`PlexosDb` view returned is a thin, immutable wrapper —
  no caching of derived projections at this layer; downstream parsers
  build whatever indexes they need.
"""

from __future__ import annotations

import logging
import xml.etree.ElementTree as ET
from dataclasses import dataclass, field
from collections.abc import Iterable, Sequence
from datetime import datetime, time, timedelta
from functools import lru_cache
from pathlib import Path
from gtopt_shared import safe_xml


logger = logging.getLogger(__name__)


#: PLEXOS MasterDataSet XML namespace.
NS = "{http://tempuri.org/MasterDataSet.xsd}"

#: ``--plexos-row-resolution`` choices; the first is the default.
#:
#: * ``plexos``: PLEXOS data-row semantics (see :meth:`PlexosDb.resolve_rows`):
#:   Scenario tags gate rows, active-Scenario rows replace the base,
#:   date windows and bands are respected, Data File / Variable tags never
#:   deactivate a row.
#: * ``legacy``: the pre-fix picks (lowest ``data_id`` for static
#:   properties, tag-blind constraint coefficients, any tag outside the
#:   active Scenarios read as an inactive Scenario).
ROW_RESOLUTION_MODES: tuple[str, ...] = ("plexos", "legacy")

#: PLEXOS infinity sentinel magnitude (``|v| >= 1e20`` = unset / unbounded).
_SENTINEL = 1.0e20

#: At most this many object names are listed per kind in the summary.
_NOTE_EXAMPLES = 8


@dataclass(frozen=True)
class RowResolution:
    """Outcome of :meth:`PlexosDb.resolve_rows` for one property group."""

    #: The row PLEXOS applies (``None``: no row applies -> property default).
    winner: PlexosDataRow | None
    #: Rows of the top precedence (several = a tie; sorted by ``data_id``,
    #: the winner first).
    candidates: tuple[PlexosDataRow, ...] = ()
    #: True when no row applied at ``when`` and an expired / undated row was
    #: taken instead (only with ``expired_fallback=True``).
    fallback: bool = False


@dataclass
class PlexosObject:
    """One ``t_object`` row."""

    object_id: int
    class_id: int
    name: str
    #: Optional PLEXOS category id (``t_object.category_id``) — links to a
    #: ``t_category`` row carrying a human-readable category name (e.g.
    #: ``"Solar Farms"``, ``"Wind Farms"``, ``"Hydro Gen Group A"``,
    #: ``"Thermal Gen S. Zone"``).  Used by the converter to classify
    #: generators into the canonical primary-energy taxonomy when the
    #: name suffix alone is insufficient (e.g. CEN hydro names like
    #: ``ABANICO`` / ``ALFALFAL`` carry no fuel suffix).  ``None`` when
    #: the bundle XML omits the field (older PLEXOS schemas).
    category_id: int | None = None


@dataclass
class PlexosCollection:
    """One ``t_collection`` row — relation definition."""

    collection_id: int
    parent_class_id: int
    child_class_id: int
    name: str


@dataclass
class PlexosMembership:
    """One ``t_membership`` row — concrete (parent_obj → child_obj) edge."""

    membership_id: int
    collection_id: int
    parent_object_id: int
    child_object_id: int


@dataclass
class PlexosProperty:
    """One ``t_property`` row — dynamic property definition."""

    property_id: int
    collection_id: int
    name: str


@dataclass
class PlexosDataRow:
    """One ``t_data`` row — numeric property value.

    ``date_from`` / ``date_to`` mirror the optional PLEXOS ``t_date_from`` /
    ``t_date_to`` rows keyed by ``data_id``.  A row carrying a date window
    is a *dated override* that applies only while the simulation timestamp
    falls inside ``[date_from, date_to]``; rows with no window are the
    permanent base value.  See :func:`PlexosDb.horizon_start` and the
    constraint RHS selection in ``parsers.build_user_constraints``.
    """

    data_id: int
    membership_id: int
    property_id: int
    value: float
    period_id: int | None = None
    date_from: datetime | None = None
    date_to: datetime | None = None
    #: Optional PLEXOS timeslice tag (``<t_text class_id=76>`` companion
    #: record), e.g. ``"H16-20"`` (every day hours 16-20), ``"H1-8,H20-24"``
    #: (split shift), or ``"W2-6,H8-21"`` (weekday hours 8-21).  Independent
    #: of ``date_from``/``date_to``: dates scope a value to specific calendar
    #: days; a timeslice scopes it to a recurring hour-of-day / day-of-week
    #: pattern that fires inside whatever date window the row carries (or all
    #: dates, when undated).  See :func:`_parse_timeslice_map` for the source
    #: table and the constraint RHS overlay path in
    #: :func:`parsers.extract_user_constraints`.
    timeslice: str | None = None
    #: PLEXOS band index (``t_band.band_id``; 1 when the row has no
    #: ``t_band`` companion).  Multi-band properties (``Load Point`` /
    #: ``Heat Rate Incr`` piecewise curves, bid bands) ship one row per
    #: band.
    band: int = 1


@dataclass
class PlexosDb:
    """In-memory view of a parsed ``DBSEN_PRGDIARIO.xml``.

    Tables are stored as plain lists; the helpers below build the
    typical indexes lazily so simple "iterate every object" code
    stays cheap.
    """

    path: Path
    classes_by_id: dict[int, str] = field(default_factory=dict)
    classes_by_name: dict[str, int] = field(default_factory=dict)
    objects: list[PlexosObject] = field(default_factory=list)
    #: ``t_category.category_id → category_name`` lookup — populated
    #: from ``t_category`` rows.  Combined with
    #: :attr:`PlexosObject.category_id` to classify generators into the
    #: canonical primary-energy taxonomy (see
    #: :func:`plexos2gtopt.parsers.primary_energy_of_generator`).
    categories_by_id: dict[int, str] = field(default_factory=dict)
    collections: list[PlexosCollection] = field(default_factory=list)
    memberships: list[PlexosMembership] = field(default_factory=list)
    properties: list[PlexosProperty] = field(default_factory=list)
    data_rows: list[PlexosDataRow] = field(default_factory=list)
    #: ``t_tag`` index — ``{data_id -> [scenario_object_id, …]}``.  PLEXOS
    #: uses ``t_tag`` to mark a data row as scenario-conditional: the row
    #: is active only when one of its tagged objects (typically a Scenario)
    #: is enabled in the Model being run.  Untagged rows are the default.
    #: Critical for resolving dual-row ``Include in ST Schedule`` values
    #: (one untagged ``0``, one Scenario-tagged ``-1``): the ``-1`` wins
    #: only when its Scenario is in the Model's ``Scenarios`` collection.
    tag_for_data: dict[int, list[int]] = field(default_factory=dict)
    #: Simulation horizon start (Horizon "Date From" attribute, OLE-serial
    #: decoded).  ``None`` when the bundle carries no Horizon date.  Used to
    #: resolve dated property overrides (see :class:`PlexosDataRow`).
    horizon_start: datetime | None = None
    #: ``Transmission`` class attributes (``{name -> value}``, first
    #: Transmission object), e.g. ``Constraint Voltage Threshold`` [kV]:
    #: PLEXOS enforces an EL=1 line only at or above that voltage.
    transmission_attrs: dict[str, float] = field(default_factory=dict)
    #: ``t_band`` index — ``{data_id -> band_id}``.  Rows without a band
    #: entry are band 1.  Multi-band properties (e.g. DSP bid quantities)
    #: carry one ``t_data`` row per band.
    band_for_data: dict[int, int] = field(default_factory=dict)
    #: Non-timeslice ``t_text`` companions — ``{data_id -> text}``.  Holds
    #: the ``Data File.Filename`` paths (``Traces\\solar\\X.csv``) and the
    #: month-pattern text of ``Timeslice.Include`` rows (``M4-10``).
    text_for_data: dict[int, str] = field(default_factory=dict)
    #: Data-row resolution mode, one of :data:`ROW_RESOLUTION_MODES`
    #: (``--plexos-row-resolution``).
    row_resolution: str = ROW_RESOLUTION_MODES[0]

    # ----- precomputed lookup indexes ---------------------------------------
    #
    # ``data_index[(membership_id, property_id)] -> list[PlexosDataRow]``
    # is built lazily on first call to :meth:`data_for` so the cost of
    # the dict materialisation is paid only when extractors actually
    # need t_data. On the CEN PCP daily bundle (~72k rows) the index
    # takes ~50 ms to build and dwarfs the per-extractor lookup cost
    # we save (Reactance × 317 lines, SOC × 41 batteries, …).
    _data_index: dict[tuple[int, int], list[PlexosDataRow]] | None = field(
        default=None, init=False, repr=False
    )
    # ``sys_membership[(child_class_id, child_object_id)] -> membership_id``
    # for the System→Class collection — same lazy-build pattern.
    _sys_mem_index: dict[tuple[int, int], int] | None = field(
        default=None, init=False, repr=False
    )
    # ``property_index[(collection_id, name)] -> property_id``.
    _prop_index: dict[tuple[int, str], int] | None = field(
        default=None, init=False, repr=False
    )
    # Active Scenario ids of the run Model (cached ``active_scenario_ids()``).
    _active_scenarios: set[int] | None = field(default=None, init=False, repr=False)
    # ``object_id -> class name`` for the tag classification.
    _obj_class_name: dict[int, str] | None = field(default=None, init=False, repr=False)
    _obj_name: dict[int, str] | None = field(default=None, init=False, repr=False)
    # Resolution notes for :meth:`log_row_resolution_summary`:
    # ``{kind -> {label, ...}}``.
    _notes: dict[str, set[str]] = field(default_factory=dict, init=False, repr=False)

    # ----- basic accessors ---------------------------------------------------

    def class_id(self, name: str) -> int | None:
        """Return the class_id for ``name`` (case-sensitive); ``None`` if absent."""
        return self.classes_by_name.get(name)

    def objects_of_class(self, name: str) -> list[PlexosObject]:
        """Return all objects whose class name matches ``name``."""
        cid = self.class_id(name)
        if cid is None:
            return []
        return [o for o in self.objects if o.class_id == cid]

    def collection_for(
        self, parent_class: str, child_class: str
    ) -> PlexosCollection | None:
        """Look up a collection by (parent_class_name, child_class_name).

        When several collections match (PLEXOS allows multiple
        Generator→Fuel collections — primary fuels vs start fuels —
        in particular), the lowest collection_id wins to match
        ``cen2gtopt._plexos_xml`` behaviour. Callers needing a specific
        collection should pass the explicit ``collection_id`` instead,
        or use :meth:`collection_for_named` with the collection's PLEXOS
        name (``"Node From"`` vs ``"Node To"``, etc.).
        """
        pcid = self.class_id(parent_class)
        ccid = self.class_id(child_class)
        if pcid is None or ccid is None:
            return None
        matches = [
            c
            for c in self.collections
            if c.parent_class_id == pcid and c.child_class_id == ccid
        ]
        return min(matches, key=lambda c: c.collection_id) if matches else None

    def collection_for_named(
        self, parent_class: str, child_class: str, name: str
    ) -> PlexosCollection | None:
        """Look up a collection by (parent_class, child_class, name).

        PLEXOS distinguishes "Node From" vs "Node To", "Head Storage"
        vs "Tail Storage", "Fuels" vs "Start Fuels" only by the
        collection's ``name``. Use this helper when the directional or
        semantic distinction matters.  Names that changed between PLEXOS
        versions fall back to their older spelling
        (:data:`._plexos_versions.COLLECTION_ALIASES`).
        """
        # pylint: disable=import-outside-toplevel
        from ._plexos_versions import COLLECTION_ALIASES

        pcid = self.class_id(parent_class)
        ccid = self.class_id(child_class)
        if pcid is None or ccid is None:
            return None
        for candidate in (
            name,
            *COLLECTION_ALIASES.get((parent_class, child_class, name), ()),
        ):
            for c in self.collections:
                if (
                    c.parent_class_id == pcid
                    and c.child_class_id == ccid
                    and c.name == candidate
                ):
                    return c
        return None

    def memberships_of(self, collection_id: int) -> list[PlexosMembership]:
        """Return all memberships in the given collection."""
        return [m for m in self.memberships if m.collection_id == collection_id]

    def parent_to_children(self, collection_id: int) -> dict[int, list[int]]:
        """Index memberships as ``{parent_object_id -> [child_object_id, …]}``.

        Child order preserves the order of appearance in ``t_membership``,
        which matters when a directional collection (e.g. ``Node From``)
        is implicitly single-valued but stored as a list.
        """
        out: dict[int, list[int]] = {}
        for m in self.memberships:
            if m.collection_id == collection_id:
                out.setdefault(m.parent_object_id, []).append(m.child_object_id)
        return out

    def object_by_id(self) -> dict[int, PlexosObject]:
        """Return an ``{object_id -> PlexosObject}`` lookup index."""
        return {o.object_id: o for o in self.objects}

    def property_by_name(self, collection_id: int, name: str) -> int | None:
        """Return ``property_id`` for ``(collection_id, name)`` or ``None``."""
        if self._prop_index is None:
            idx: dict[tuple[int, str], int] = {}
            for p in self.properties:
                idx.setdefault((p.collection_id, p.name), p.property_id)
            self._prop_index = idx
        return self._prop_index.get((collection_id, name))

    def data_for(self, membership_id: int, property_id: int) -> list[PlexosDataRow]:
        """All ``t_data`` rows for ``(membership_id, property_id)``.

        Multi-band properties (heat-rate breakpoints, piecewise loss
        curves) ship several rows per (membership, property). Single-
        valued properties return at most one row.
        """
        if self._data_index is None:
            idx: dict[tuple[int, int], list[PlexosDataRow]] = {}
            for d in self.data_rows:
                idx.setdefault((d.membership_id, d.property_id), []).append(d)
            self._data_index = idx
        return self._data_index.get((membership_id, property_id), [])

    def band_values(
        self, child_class: str, child_object_id: int, property_name: str
    ) -> list[tuple[int, float]]:
        """``[(band, value), ...]`` of a System-collection property, by band.

        One value per band, each band resolved with :meth:`resolve_rows`
        at the horizon start (``legacy``: lowest ``data_id`` when a band
        repeats); empty when the property is undefined for the object.
        """
        coll = self.collection_for("System", child_class)
        if coll is None:
            return []
        prop_id = self.property_by_name(coll.collection_id, property_name)
        mid = self.system_membership_id(child_class, child_object_id)
        if prop_id is None or mid is None:
            return []
        rows = self.data_for(mid, prop_id)
        if self.row_resolution == "legacy":
            by_band: dict[int, PlexosDataRow] = {}
            for row in rows:
                cur = by_band.get(row.band)
                if cur is None or row.data_id < cur.data_id:
                    by_band[row.band] = row
            return [(b, by_band[b].value) for b in sorted(by_band)]
        out: list[tuple[int, float]] = []
        for band in sorted({r.band for r in rows}):
            res = self.resolve_rows(rows, when=self.horizon_start, band=band)
            if res.winner is not None:
                self._note_ties(res, child_class, child_object_id, property_name)
                out.append((band, res.winner.value))
        return out

    def active_scenario_ids(self, model_name: str | None = None) -> set[int]:
        """Return the set of Scenario ``object_id``s enabled by a Model.

        Args:
            model_name: Name of the Model object (PLEXOS ``Model`` class)
                whose Scenarios collection defines the active scenario
                set.  If ``None`` and the bundle contains exactly one
                Model, that one is used.  If multiple Models exist and
                ``None`` is passed, prefer the canonical CEN PRGdia name
                ``"PRGdia_Full_Definitivo"``; fall back to the first.

        Returns:
            Set of Scenario object_ids that are members of the Model's
            ``Scenarios`` collection.  Empty if no Model is found, the
            Model has no Scenarios collection, or no Scenario class
            exists.

        Used by :func:`parsers.extract_user_constraints` to decide whether
        a Scenario-tagged ``Include in ST Schedule = -1`` row overrides
        the untagged ``0`` default, matching PLEXOS run semantics.
        """
        models = self.objects_of_class("Model")
        if not models:
            return set()
        if model_name is None:
            chosen = next(
                (m for m in models if m.name == "PRGdia_Full_Definitivo"),
                models[0],
            )
        else:
            match = next((m for m in models if m.name == model_name), None)
            if match is None:
                return set()
            chosen = match
        scn_class_id = self.class_id("Scenario")
        if scn_class_id is None:
            return set()
        # Restrict to memberships whose child is a Scenario object —
        # the Model also memberships Horizon / Performance / Report /
        # Stochastic / MT-Schedule / etc., none of which carry tags on
        # data rows.
        scenario_oids = {
            o.object_id for o in self.objects if o.class_id == scn_class_id
        }
        return {
            m.child_object_id
            for m in self.memberships
            if m.parent_object_id == chosen.object_id
            and m.child_object_id in scenario_oids
        }

    def system_membership_id(
        self, child_class: str, child_object_id: int
    ) -> int | None:
        """Return the System→``child_class`` membership_id for ``child_object_id``.

        PLEXOS stores static (non-topology) properties of an object on
        its membership in the auto-generated ``System → <Class>``
        collection (e.g. ``Lines``, ``Generators``, ``Batteries``).
        This helper resolves the membership_id in one shot, so the
        caller can chain into :meth:`data_for`.
        """
        if self._sys_mem_index is None:
            idx: dict[tuple[int, int], int] = {}
            sys_id = self.class_id("System")
            if sys_id is not None:
                sys_collections = {
                    c.collection_id: c.child_class_id
                    for c in self.collections
                    if c.parent_class_id == sys_id
                }
                for m in self.memberships:
                    child_cid = sys_collections.get(m.collection_id)
                    if child_cid is not None:
                        idx[(child_cid, m.child_object_id)] = m.membership_id
            self._sys_mem_index = idx
        cid = self.class_id(child_class)
        if cid is None:
            return None
        return self._sys_mem_index.get((cid, child_object_id))

    def static_property(
        self,
        child_class: str,
        child_object_id: int,
        property_name: str,
        *,
        default: float = 0.0,
        keep_sentinel: bool = False,
    ) -> float:
        """Convenience: look up a single-valued System-collection property.

        Returns ``default`` when the property is undefined for this
        object (the System collection ships the class-wide default,
        which we treat as "no override").  The row is chosen by
        :meth:`resolve_rows` at the horizon start, band 1 (``legacy``: the
        lowest ``data_id`` of every row, tags / dates / bands ignored).

        PLEXOS ``±1E+30`` sentinel handling: a magnitude ≥ 1e20 means
        "unbounded / unset" in PLEXOS (the value ``1.0E+30`` is hard-
        coded as the infinity sentinel across virtually every PLEXOS
        property — Max Flow, Min Rating, Max Response, Initial Hours
        Down, Water Value, Offer Quantity, Offer Price, etc.).  Audit
        of DATOS20260422 found 11,542 such rows across 14 distinct
        properties.  Returning a literal 1e+30 would land on the LP
        as a hard bound after equilibration scaling and trip CPLEX
        presolve infeasibility.  Treat as the caller-provided
        ``default`` instead — the caller can then apply property-
        specific semantics (e.g. ``Max Flow`` → no thermal cap).

        Pass ``keep_sentinel=True`` when the caller WANTS to see the
        sentinel verbatim so it can apply a property-specific rule
        (e.g. ``Water Value 1e+30`` → never-drain reservoir).
        """
        coll = self.collection_for("System", child_class)
        if coll is None:
            return default
        prop_id = self.property_by_name(coll.collection_id, property_name)
        if prop_id is None:
            return default
        mid = self.system_membership_id(child_class, child_object_id)
        if mid is None:
            return default
        rows = self.data_for(mid, prop_id)
        if not rows:
            return default
        res = self.resolve_rows(rows, when=self.horizon_start, band=1)
        if res.winner is None:
            self._note(
                "no row applies (inactive Scenario / out-of-window) -> default",
                child_class,
                child_object_id,
                property_name,
            )
            return default
        self._note_ties(res, child_class, child_object_id, property_name)
        raw = res.winner.value
        # PLEXOS infinity sentinel: |v| ≥ 1e20 means "unset / unbounded".
        if not keep_sentinel and abs(raw) >= _SENTINEL:
            self._note(
                "+-1e30 sentinel -> caller default",
                child_class,
                child_object_id,
                property_name,
            )
            return default
        return raw

    def static_property_profile(  # pylint: disable=too-many-arguments
        self,
        child_class: str,
        child_object_id: int,
        property_name: str,
        n_hours: int,
        *,
        default: float = 0.0,
    ) -> tuple[float, ...]:
        """Hourly values of a System-collection property over the horizon.

        Resolves the rows with :meth:`resolve_rows` at the start of each
        hour from :attr:`horizon_start`, so a dated override covering only
        part of the horizon (a ``Max Cycles Day`` raised from day 2, a
        maintenance ``Capacity``) shows up on the hours it covers.
        ``+-1e30`` and "no row" hours read ``default``.  Returns ``()``
        when the value is constant over the horizon (use
        :meth:`static_property`), in ``legacy`` mode, or without a horizon
        start.
        """
        if (
            self.row_resolution == "legacy"
            or self.horizon_start is None
            or n_hours <= 0
        ):
            return ()
        coll = self.collection_for("System", child_class)
        prop_id = (
            self.property_by_name(coll.collection_id, property_name)
            if coll is not None
            else None
        )
        mid = self.system_membership_id(child_class, child_object_id)
        if prop_id is None or mid is None:
            return ()
        rows = self.data_for(mid, prop_id)
        if not any(r.date_from is not None or r.date_to is not None for r in rows):
            return ()
        out: list[float] = []
        for h in range(n_hours):
            res = self.resolve_rows(
                rows, when=self.horizon_start + timedelta(hours=h), band=1
            )
            v = res.winner.value if res.winner is not None else default
            out.append(default if abs(v) >= _SENTINEL else v)
        if all(v == out[0] for v in out):
            return ()
        return tuple(out)

    # ----- data-row resolution ----------------------------------------------

    @property
    def active_scenarios(self) -> set[int]:
        """Scenario ids of the run Model (cached :meth:`active_scenario_ids`)."""
        if self._active_scenarios is None:
            self._active_scenarios = self.active_scenario_ids()
        return self._active_scenarios

    def _class_of_object(self, object_id: int) -> str:
        if self._obj_class_name is None:
            self._obj_class_name = {
                o.object_id: self.classes_by_id.get(o.class_id, "")
                for o in self.objects
            }
        return self._obj_class_name.get(object_id, "")

    def _is_source_tag(self, object_id: int) -> bool:
        """True for a tag object of a known non-``Scenario`` class.

        A tag whose object is not in ``t_object`` (class unknown) is read
        as a Scenario -- the conservative, pre-fix reading.
        """
        cls = self._class_of_object(object_id)
        return bool(cls) and cls != "Scenario"

    def scenario_tags(self, data_id: int) -> list[int]:
        """Tags of ``data_id`` that are ``Scenario`` objects (or unknown)."""
        return [
            t for t in self.tag_for_data.get(data_id, []) if not self._is_source_tag(t)
        ]

    def source_tags(self, data_id: int) -> list[int]:
        """Non-Scenario tags of ``data_id`` (``Data File`` / ``Variable`` ...).

        They say where the value comes from; they never deactivate a row.
        """
        return [t for t in self.tag_for_data.get(data_id, []) if self._is_source_tag(t)]

    def row_tier(
        self, row: PlexosDataRow, active_scenarios: Iterable[int] | None = None
    ) -> int:
        """Scenario tier of ``row``: 0 active-Scenario, 1 base, 2 inactive.

        ``plexos``: only ``Scenario`` tags count -- a row with no Scenario
        tag is a base row (tier 1) whatever its ``Data File`` / ``Variable``
        tags; a row tagged only with Scenarios outside the Model does not
        exist (tier 2).  ``legacy``: every tag counts as a Scenario (a
        ``Data File``-tagged row is tier 2), the pre-fix classification.
        """
        active = (
            self.active_scenarios if active_scenarios is None else set(active_scenarios)
        )
        if self.row_resolution == "legacy":
            tags = self.tag_for_data.get(row.data_id, [])
        else:
            tags = self.scenario_tags(row.data_id)
        if not tags:
            return 1
        return 0 if any(t in active for t in tags) else 2

    @staticmethod
    def window_end(date_to: datetime | None) -> datetime | None:
        """Exclusive end of a PLEXOS date window ending at ``date_to``.

        A ``date_to`` at midnight covers that whole day, so the window
        ends at the next midnight; a ``date_to`` with a time of day ends
        it at that instant.  ``None`` (open-ended) stays ``None``.
        """
        if date_to is None or date_to.time() != time(0, 0):
            return date_to
        return date_to + timedelta(days=1)

    @staticmethod
    def row_in_window(row: PlexosDataRow, when: datetime) -> bool:
        """True when ``when`` lies inside the row's ``[date_from, date_to]``.

        A ``date_to`` at midnight covers that whole day (PLEXOS dates are
        day-granular unless they carry a time; same rule as
        :mod:`.plexos_model`).
        """
        if row.date_from is not None and when < row.date_from:
            return False
        dt = row.date_to
        if dt is None or when <= dt:
            return True
        return dt.time() == time(0, 0) and when.date() <= dt.date()

    def resolve_rows(  # pylint: disable=too-many-arguments
        self,
        rows: Sequence[PlexosDataRow],
        *,
        when: datetime | None,
        band: int | None = None,
        expired_fallback: bool = False,
        active_scenarios: Iterable[int] | None = None,
    ) -> RowResolution:
        """The row PLEXOS applies among ``rows`` (one membership/property).

        ``plexos`` mode:

        1. ``band`` (when given) keeps only that band's rows;
        2. rows tagged only with Scenarios outside the Model do not exist
           (:meth:`row_tier`); ``Data File`` / ``Variable`` tags never
           deactivate a row;
        3. only rows whose date window holds ``when`` apply
           (:meth:`row_in_window`; without ``when``, the undated rows, else
           all);
        4. precedence: a row tagged with an ACTIVE Scenario replaces the
           base rows (timeslice rows excepted: they hold only part of the
           day), then a dated row beats an undated one, then the latest
           ``date_from`` wins; ties -> lowest ``data_id`` (all tied rows
           are returned in :attr:`RowResolution.candidates`).

        ``expired_fallback=True`` keeps the converter's RHS / coefficient
        convention: when no row applies at ``when``, take the undated rows,
        else every live-scenario row, and flag
        :attr:`RowResolution.fallback`.

        ``legacy`` mode: the lowest ``data_id`` of ``rows`` (the pre-fix
        :meth:`static_property` pick).
        """
        if not rows:
            return RowResolution(winner=None)
        if self.row_resolution == "legacy":
            low = min(rows, key=lambda r: r.data_id)
            return RowResolution(winner=low, candidates=(low,))
        pool = [
            r
            for r in rows
            if (band is None or r.band == band)
            and self.row_tier(r, active_scenarios) < 2
        ]
        fallback = False
        if when is None:
            live = [r for r in pool if r.date_from is None and r.date_to is None]
            live = live or pool
        else:
            live = [r for r in pool if self.row_in_window(r, when)]
            if not live and expired_fallback and pool:
                live = [
                    r for r in pool if r.date_from is None and r.date_to is None
                ] or pool
                fallback = True
        if not live:
            return RowResolution(winner=None)

        def _key(r: PlexosDataRow) -> tuple[bool, bool, datetime]:
            dated = r.date_from is not None or r.date_to is not None
            return (
                self.row_tier(r, active_scenarios) == 0 and not r.timeslice,
                dated,
                r.date_from or datetime.min,
            )

        top = max(_key(r) for r in live)
        cands = tuple(
            sorted((r for r in live if _key(r) == top), key=lambda r: r.data_id)
        )
        return RowResolution(winner=cands[0], candidates=cands, fallback=fallback)

    # ----- resolution notes -------------------------------------------------

    def _label(self, child_class: str, child_object_id: int, prop: str) -> str:
        if self._obj_name is None:
            self._obj_name = {o.object_id: o.name for o in self.objects}
        name = self._obj_name.get(child_object_id, str(child_object_id))
        return f"{child_class}.{name}.{prop}"

    def _note(
        self, kind: str, child_class: str, child_object_id: int, prop: str
    ) -> None:
        self.note_resolution(kind, self._label(child_class, child_object_id, prop))

    def _note_ties(
        self,
        res: RowResolution,
        child_class: str,
        child_object_id: int,
        prop: str,
    ) -> None:
        if len({r.value for r in res.candidates}) > 1:
            self._note(
                "several live rows tie (lowest data_id taken)",
                child_class,
                child_object_id,
                prop,
            )

    def note_resolution(self, kind: str, label: str) -> None:
        """Record one resolution event for :meth:`log_row_resolution_summary`."""
        self._notes.setdefault(kind, set()).add(label)

    def log_row_resolution_summary(self) -> None:
        """One WARNING per kind of data-row fallback / tie seen so far."""
        for kind in sorted(self._notes):
            labels = sorted(self._notes[kind])
            logger.warning(
                "PLEXOS row resolution (%s): %s: %d case(s): %s%s",
                self.row_resolution,
                kind,
                len(labels),
                ", ".join(labels[:_NOTE_EXAMPLES]),
                " ..." if len(labels) > _NOTE_EXAMPLES else "",
            )


# ---------------------------------------------------------------------------
# Low-level parsing helpers
# ---------------------------------------------------------------------------


def _findtext_int(elem: ET.Element, tag: str) -> int | None:
    raw = elem.findtext(f"{NS}{tag}")
    if raw is None:
        return None
    try:
        return int(raw)
    except ValueError:
        return None


def _findtext_float(elem: ET.Element, tag: str) -> float | None:
    raw = elem.findtext(f"{NS}{tag}")
    if raw is None or raw == "":
        return None
    try:
        return float(raw)
    except ValueError:
        return None


def _parse_classes(root: ET.Element) -> tuple[dict[int, str], dict[str, int]]:
    by_id: dict[int, str] = {}
    by_name: dict[str, int] = {}
    for elem in root.findall(f"{NS}t_class"):
        cid = _findtext_int(elem, "class_id")
        name = elem.findtext(f"{NS}name")
        if cid is None or name is None:
            continue
        by_id[cid] = name
        # First wins on duplicate names (PLEXOS occasionally ships
        # disabled aliases with the same name).
        by_name.setdefault(name, cid)
    return by_id, by_name


def _parse_objects(root: ET.Element) -> list[PlexosObject]:
    out: list[PlexosObject] = []
    for elem in root.findall(f"{NS}t_object"):
        oid = _findtext_int(elem, "object_id")
        cid = _findtext_int(elem, "class_id")
        name = elem.findtext(f"{NS}name")
        if oid is None or cid is None or name is None:
            continue
        cat_id = _findtext_int(elem, "category_id")
        out.append(
            PlexosObject(
                object_id=oid,
                class_id=cid,
                name=name,
                category_id=cat_id,
            )
        )
    return out


def _parse_categories(root: ET.Element) -> dict[int, str]:
    """Build the ``t_category.category_id → category_name`` lookup.

    Used by :func:`plexos2gtopt.parsers.extract_generators` to classify
    generators into the canonical primary-energy taxonomy (solar / wind
    / hydro / thermal-by-fuel-family) — CEN PCP categories include
    ``"Solar Farms"``, ``"Wind Farms"``, ``"Hydro Gen Group A/B/C"``,
    and several thermal-zone variants.
    """
    out: dict[int, str] = {}
    for elem in root.findall(f"{NS}t_category"):
        cid = _findtext_int(elem, "category_id")
        name = elem.findtext(f"{NS}name") or ""
        if cid is not None:
            out[cid] = name
    return out


def _parse_collections(root: ET.Element) -> list[PlexosCollection]:
    out: list[PlexosCollection] = []
    for elem in root.findall(f"{NS}t_collection"):
        cid = _findtext_int(elem, "collection_id")
        pcid = _findtext_int(elem, "parent_class_id")
        ccid = _findtext_int(elem, "child_class_id")
        name = elem.findtext(f"{NS}name") or ""
        if cid is None or pcid is None or ccid is None:
            continue
        out.append(
            PlexosCollection(
                collection_id=cid,
                parent_class_id=pcid,
                child_class_id=ccid,
                name=name,
            )
        )
    return out


def _parse_memberships(root: ET.Element) -> list[PlexosMembership]:
    out: list[PlexosMembership] = []
    for elem in root.findall(f"{NS}t_membership"):
        mid = _findtext_int(elem, "membership_id")
        cid = _findtext_int(elem, "collection_id")
        po = _findtext_int(elem, "parent_object_id")
        co = _findtext_int(elem, "child_object_id")
        if mid is None or cid is None or po is None or co is None:
            continue
        out.append(
            PlexosMembership(
                membership_id=mid,
                collection_id=cid,
                parent_object_id=po,
                child_object_id=co,
            )
        )
    return out


def _parse_properties(root: ET.Element) -> list[PlexosProperty]:
    out: list[PlexosProperty] = []
    for elem in root.findall(f"{NS}t_property"):
        pid = _findtext_int(elem, "property_id")
        cid = _findtext_int(elem, "collection_id")
        name = elem.findtext(f"{NS}name") or ""
        if pid is None or cid is None:
            continue
        out.append(PlexosProperty(property_id=pid, collection_id=cid, name=name))
    return out


def _parse_date_map(root: ET.Element, table: str) -> dict[int, datetime]:
    """Index ``t_date_from`` / ``t_date_to`` as ``{data_id -> datetime}``."""
    out: dict[int, datetime] = {}
    for elem in root.findall(f"{NS}{table}"):
        did = _findtext_int(elem, "data_id")
        raw = elem.findtext(f"{NS}date")
        if did is None or raw is None:
            continue
        try:
            out[did] = datetime.fromisoformat(raw)
        except ValueError:
            continue
    return out


def _parse_horizon_start(root: ET.Element) -> datetime | None:
    """Decode the Horizon ``Date From`` attribute (OLE serial) to a datetime.

    PLEXOS stores the horizon start as an OLE Automation date serial
    (days since 1899-12-30) on the Horizon object's ``Date From``
    attribute.  The CEN PRGdia daily bundles carry exactly one Horizon
    with a single date, so the first match is authoritative.
    """
    horizon_cids = {
        _findtext_int(c, "class_id")
        for c in root.findall(f"{NS}t_class")
        if (c.findtext(f"{NS}name") or "") == "Horizon"
    }
    horizon_oids = {
        _findtext_int(o, "object_id")
        for o in root.findall(f"{NS}t_object")
        if _findtext_int(o, "class_id") in horizon_cids
    }
    date_from_aids = {
        _findtext_int(a, "attribute_id")
        for a in root.findall(f"{NS}t_attribute")
        if (a.findtext(f"{NS}name") or "") == "Date From"
    }
    for ad in root.findall(f"{NS}t_attribute_data"):
        if (
            _findtext_int(ad, "object_id") in horizon_oids
            and _findtext_int(ad, "attribute_id") in date_from_aids
        ):
            serial = _findtext_float(ad, "value")
            if serial is not None:
                return datetime(1899, 12, 30) + timedelta(days=serial)
    return None


def _parse_class_attributes(root: ET.Element, class_name: str) -> dict[str, float]:
    """``{attribute name -> value}`` of the first object of ``class_name``."""
    cids = {
        _findtext_int(c, "class_id")
        for c in root.findall(f"{NS}t_class")
        if (c.findtext(f"{NS}name") or "") == class_name
    }
    oids = sorted(
        oid
        for o in root.findall(f"{NS}t_object")
        if _findtext_int(o, "class_id") in cids
        and (oid := _findtext_int(o, "object_id")) is not None
    )
    if not oids:
        return {}
    names = {
        _findtext_int(a, "attribute_id"): a.findtext(f"{NS}name") or ""
        for a in root.findall(f"{NS}t_attribute")
    }
    out: dict[str, float] = {}
    for ad in root.findall(f"{NS}t_attribute_data"):
        if _findtext_int(ad, "object_id") != oids[0]:
            continue
        value = _findtext_float(ad, "value")
        name = names.get(_findtext_int(ad, "attribute_id"), "")
        if value is not None and name:
            out[name] = value
    return out


#: PLEXOS class_id for the ``Timeslice`` class — the home of the recurring
#: hour-of-day / day-of-week pattern tags that scope individual ``t_data``
#: rows (separate from the dated ``t_date_from``/``t_date_to`` mechanism).
#: Verified against ``DBSEN_PRGDIARIO.xml`` (CEN PCP 2026-04-22): the
#: ``H16-20``, ``H1-8``, ``W2-6,H8-21`` tags on ``Campiche_starting`` /
#: ``Commit_*`` / ``IL_*`` UCs all carry ``class_id=76``.
_TIMESLICE_CLASS_ID = 76


def _parse_timeslice_map(root: ET.Element) -> dict[int, str]:
    """Index ``<t_text class_id=76>`` companions as ``{data_id -> tag}``.

    Each entry in the returned map is the recurring hour-of-day pattern
    (or weekday-and-hour pattern) attached to a single ``t_data`` row.
    See :class:`PlexosDataRow.timeslice` for the grammar and
    :func:`parsers._expand_timeslice` for the per-block expansion.
    """
    out: dict[int, str] = {}
    for elem in root.findall(f"{NS}t_text"):
        cid = _findtext_int(elem, "class_id")
        if cid != _TIMESLICE_CLASS_ID:
            continue
        did = _findtext_int(elem, "data_id")
        raw = elem.findtext(f"{NS}value")
        if did is None or raw is None:
            continue
        tag = raw.strip()
        if tag:
            out[did] = tag
    return out


def _parse_tags(root: ET.Element) -> dict[int, list[int]]:
    """Index ``t_tag`` as ``{data_id -> [tagged object_ids, …]}``.

    PLEXOS uses ``t_tag`` to mark a ``t_data`` row as conditional on a
    Scenario (or other tag object).  An untagged row is the unconditional
    default; a tagged row is only active when one of its tagged objects
    is enabled in the active Model.  Typical use: dual-row property
    overrides where the default value is one number and the
    scenario-conditional override is another (e.g. ``Include in ST
    Schedule = 0`` by default, ``= -1`` when ``CSFUp_ON`` is active).
    """
    out: dict[int, list[int]] = {}
    for elem in root.findall(f"{NS}t_tag"):
        did = _findtext_int(elem, "data_id")
        oid = _findtext_int(elem, "object_id")
        if did is None or oid is None:
            continue
        out.setdefault(did, []).append(oid)
    return out


def _parse_band_map(root: ET.Element) -> dict[int, int]:
    """Index ``t_band`` as ``{data_id -> band_id}``."""
    out: dict[int, int] = {}
    for elem in root.findall(f"{NS}t_band"):
        did = _findtext_int(elem, "data_id")
        band = _findtext_int(elem, "band_id")
        if did is not None and band is not None:
            out[did] = band
    return out


def _parse_texts(root: ET.Element) -> dict[int, str]:
    """Index every ``t_text`` row as ``{data_id -> value}``.

    Unlike :func:`_parse_timeslice_map` this keeps all text classes:
    ``Data File`` filenames and ``Timeslice`` month patterns included.
    """
    out: dict[int, str] = {}
    for elem in root.findall(f"{NS}t_text"):
        did = _findtext_int(elem, "data_id")
        raw = elem.findtext(f"{NS}value")
        if did is not None and raw is not None and raw.strip():
            out[did] = raw.strip()
    return out


#: Hydro storage volume units PLEXOS may report (``t_unit.value``), in
#: m³.  plexos2gtopt models water volumes in **CMD** (cumec-day =
#: 86 400 m³, the PLEXOS "Volume" hydro model of the CEN PCP bundles),
#: so a database in another volume unit (the "Level" model's
#: ``1000 m³``, e.g. the CEN long-term planning DB) is rescaled to CMD
#: at load.  Energy-model storages (GWh) are not water volumes and are
#: left alone.
_VOLUME_UNIT_M3: dict[str, float] = {
    "cmd": 86_400.0,
    "m³": 1.0,
    "m3": 1.0,
    "1000 m³": 1_000.0,
    "1000 m3": 1_000.0,
    "km³": 1.0e9,
    "hm³": 1.0e6,
    "hm3": 1.0e6,
    "mm³": 1.0e6,
}

_CMD_M3 = 86_400.0


def _volume_unit_factors(root: ET.Element) -> dict[int, float]:
    """``{property_id: factor}`` taking a Storage volume property to CMD.

    Covers properties measured in a volume unit (``Max Volume``,
    ``Initial Volume``, ...: value x factor) and in currency per volume
    unit (``Water Value`` ``$/1000 m³``: value / volume factor).  Units
    already in CMD get no entry.
    """
    storage_cls = {
        _findtext_int(e, "class_id")
        for e in root.findall(f"{NS}t_class")
        if (e.findtext(f"{NS}name") or "") == "Storage"
    }
    storage_coll = {
        _findtext_int(e, "collection_id")
        for e in root.findall(f"{NS}t_collection")
        if _findtext_int(e, "child_class_id") in storage_cls
    }
    labels: dict[int, str] = {}
    for elem in root.findall(f"{NS}t_unit"):
        uid = _findtext_int(elem, "unit_id")
        label = (elem.findtext(f"{NS}value") or "").strip().lower()
        if uid is not None and label:
            labels[uid] = label
    out: dict[int, float] = {}
    for elem in root.findall(f"{NS}t_property"):
        pid = _findtext_int(elem, "property_id")
        uid = _findtext_int(elem, "unit_id")
        if (
            pid is None
            or uid is None
            or uid not in labels
            or _findtext_int(elem, "collection_id") not in storage_coll
        ):
            continue
        label = labels[uid]
        per = label.startswith("$/")
        m3 = _VOLUME_UNIT_M3.get(label[2:] if per else label)
        if m3 is None or m3 == _CMD_M3:
            continue
        factor = m3 / _CMD_M3
        out[pid] = 1.0 / factor if per else factor
    return out


def _parse_data(root: ET.Element) -> list[PlexosDataRow]:
    bands = _parse_band_map(root)
    to_cmd = _volume_unit_factors(root)
    if to_cmd:
        logger.info(
            "PLEXOS hydro volumes are not in CMD: %d volume / water-value "
            "properties rescaled to CMD (cumec-day = 86400 m3) at load",
            len(to_cmd),
        )
    dfrom = _parse_date_map(root, "t_date_from")
    dto = _parse_date_map(root, "t_date_to")
    timeslice = _parse_timeslice_map(root)
    out: list[PlexosDataRow] = []
    for elem in root.findall(f"{NS}t_data"):
        did = _findtext_int(elem, "data_id")
        mid = _findtext_int(elem, "membership_id")
        pid = _findtext_int(elem, "property_id")
        val = _findtext_float(elem, "value")
        period = _findtext_int(elem, "period_id")
        if did is None or mid is None or pid is None or val is None:
            continue
        if pid in to_cmd and abs(val) < 1.0e20:  # keep +-1e30 sentinels
            val *= to_cmd[pid]
        out.append(
            PlexosDataRow(
                data_id=did,
                membership_id=mid,
                property_id=pid,
                value=val,
                period_id=period,
                date_from=dfrom.get(did),
                date_to=dto.get(did),
                timeslice=timeslice.get(did),
                band=bands.get(did, 1),
            )
        )
    return out


# ---------------------------------------------------------------------------
# Top-level loader
# ---------------------------------------------------------------------------


@lru_cache(maxsize=4)
def _load_root_cached(xml_path: str) -> ET.Element:
    """Memoised XML parse, keyed by absolute path string."""
    logger.info("parsing PLEXOS XML %s", xml_path)
    return safe_xml.parse(xml_path).getroot()


def load_xml(path: Path | str) -> PlexosDb:
    """Parse a PLEXOS ``MasterDataSet`` XML file into a :class:`PlexosDb`.

    Args:
        path: Filesystem path to ``DBSEN_PRGDIARIO.xml``.

    Returns:
        A populated :class:`PlexosDb` view.

    Raises:
        FileNotFoundError: If ``path`` does not exist.
        xml.etree.ElementTree.ParseError: If the XML is malformed.
    """
    p = Path(path)
    if not p.is_file():
        raise FileNotFoundError(f"PLEXOS XML not found: {p}")
    root = _load_root_cached(str(p.resolve()))
    classes_by_id, classes_by_name = _parse_classes(root)
    db = PlexosDb(
        path=p,
        classes_by_id=classes_by_id,
        classes_by_name=classes_by_name,
        objects=_parse_objects(root),
        categories_by_id=_parse_categories(root),
        collections=_parse_collections(root),
        memberships=_parse_memberships(root),
        properties=_parse_properties(root),
        # full ``t_data`` parse so extractors can pull static
        # properties (line reactance, battery SOC bounds, …) keyed by
        # (System-collection membership_id, property_id). ~72k rows on
        # the 36 MB PCP bundle, ~250 ms parse.
        data_rows=_parse_data(root),
        tag_for_data=_parse_tags(root),
        band_for_data=_parse_band_map(root),
        text_for_data=_parse_texts(root),
        horizon_start=_parse_horizon_start(root),
        transmission_attrs=_parse_class_attributes(root, "Transmission"),
    )
    # PLEXOS 8.x keys constraint terms Constraint -> X; re-key them as the
    # X -> Constraint layout (9+) every extractor reads.
    # pylint: disable-next=import-outside-toplevel
    from ._plexos_versions import mirror_constraint_memberships

    mirror_constraint_memberships(db)
    return db


__all__ = [
    "ROW_RESOLUTION_MODES",
    "RowResolution",
    "PlexosCollection",
    "PlexosDataRow",
    "PlexosDb",
    "PlexosMembership",
    "PlexosObject",
    "PlexosProperty",
    "load_xml",
    "NS",
]
