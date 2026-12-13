"""Scenario and Data File resolution of PLEXOS Constraint RHS-period rows.

A PLEXOS ``Constraint`` ``RHS Day`` / ``RHS Week`` / ``RHS Month`` /
``RHS Year`` / ``RHS Hour`` / ``RHS Custom`` row may carry ``t_tag``
companions of two kinds:

* a **Scenario** tag: the row applies only when the Scenario is in the
  Model being run (``PRGdia_Full_Definitivo`` on CEN PCP).  A row tagged
  only with inactive Scenarios does not exist for that run;
* a **Data File** tag: the value is read from the Data File (a CEN
  long-format CSV ``NAME,YEAR,MONTH,DAY,PERIOD,Value``) at the row's
  object (``NAME`` = the constraint name), not from the static ``t_data``
  value (a placeholder, typically ``0``).  When the file has no row for
  the object, PLEXOS has no value and does not formulate that RHS:
  the constraint is absent from the solution.

CEN PCP ``Diesel_*`` (``RHS Day = 0``, tags ``Diesel_stock`` +
``Escenario_Desactivador``): only ``Diesel_DiegodeAlmagro`` /
``_ElSalvador`` / ``_Huasco`` are formulated (no inactive Scenario tag,
one CSV row each, 10 -> 10 000 / day after the summary-unit x1000 of a
daily fuel budget); ``Diesel_Kelar`` / ``_Atacama`` / ``_Tocopillal`` /
... are not.  Reading the placeholder ``0`` instead emitted
``offtake <= 0``, which switched off the Kelar diesel modes and made the
north-inertia requirement of the PCP day case infeasible.

``mode="legacy"`` keeps the rows unchanged (pre-fix behaviour,
``--plexos-rhs-period-resolution legacy``).
"""

from __future__ import annotations

import dataclasses
import logging
from dataclasses import dataclass, field
from datetime import date
from pathlib import PureWindowsPath

from ._timeslice_pattern import (
    PatternError,
    calendar_for,
    is_pattern_file,
    read_pattern_csv,
)
from .plexos_csv import read_long_stepped
from .plexos_loader import PlexosBundle
from .plexos_xml import PlexosDataRow, PlexosDb

logger = logging.getLogger(__name__)

#: ``--plexos-rhs-period-resolution`` choices; the first is the default.
RHS_PERIOD_RESOLUTION_MODES: tuple[str, ...] = ("plexos", "legacy")


@dataclass
class RhsPeriodResolution:
    """Outcome of :meth:`RhsPeriodResolver.resolve` for one property."""

    #: Rows that apply to the run (scenario-filtered; a Data-File row
    #: carries the file value at the horizon start).
    rows: list[PlexosDataRow]
    #: Hourly Data File series over the horizon (``None`` when no kept
    #: row reads a Data File).
    hourly: list[float] | None = None
    #: The property had rows but none applies: PLEXOS does not formulate it.
    unformulated: bool = False


@dataclass
class RhsPeriodResolver:  # pylint: disable=too-many-instance-attributes
    """Resolve Scenario / Data File tags of Constraint RHS-period rows."""

    db: PlexosDb
    bundle: PlexosBundle | None
    active_scenarios: set[int]
    start: date | None
    n_hours: int
    mode: str = "plexos"
    _scenario_oids: set[int] = field(default_factory=set, init=False)
    _data_files: dict[int, str] = field(default_factory=dict, init=False)
    _cache: dict[str, dict[str, list[float]]] = field(default_factory=dict, init=False)

    def __post_init__(self) -> None:
        if self.mode not in RHS_PERIOD_RESOLUTION_MODES:
            raise ValueError(
                f"rhs_period_resolution must be one of "
                f"{RHS_PERIOD_RESOLUTION_MODES}, got {self.mode!r}"
            )
        scn_cid = self.db.class_id("Scenario")
        df_cid = self.db.class_id("Data File")
        self._scenario_oids = {
            o.object_id for o in self.db.objects if o.class_id == scn_cid
        }
        df_oids = {o.object_id for o in self.db.objects if o.class_id == df_cid}
        if not df_oids:
            return
        mem_child = {
            m.membership_id: m.child_object_id
            for m in self.db.memberships
            if m.child_object_id in df_oids
        }
        for d in self.db.data_rows:
            oid = mem_child.get(d.membership_id)
            text = self.db.text_for_data.get(d.data_id)
            if oid is not None and text:
                self._data_files.setdefault(oid, text)

    def _series(self, filename: str) -> dict[str, list[float]] | None:
        """Hourly series of a bundle CSV Data File (``None``: not in bundle)."""
        base = PureWindowsPath(filename).name
        if base in self._cache:
            return self._cache[base]
        if self.bundle is None or not self.bundle.has(base):
            return None
        series = read_long_stepped(
            self.bundle.csv(base), start=self.start, n_hours=self.n_hours
        )
        if not series:
            series = self._pattern_series(base)
        self._cache[base] = series
        return series

    def _pattern_series(self, base: str) -> dict[str, list[float]]:
        """Timeslice-pattern Data File (``Res_Requirement.csv``) as hourly
        series (:func:`_timeslice_pattern.read_pattern_csv`, day types from
        the date-aligned timeslice files).  Empty for any other layout."""
        assert self.bundle is not None  # noqa: S101 - checked by the caller
        path = self.bundle.csv(base)
        if not is_pattern_file(path):
            return {}
        if self.start is None:
            raise PatternError(
                f"{base}: a timeslice-pattern Data File needs the horizon start"
            )
        return read_pattern_csv(
            path,
            start=self.start,
            n_hours=self.n_hours,
            calendar=calendar_for(self.bundle, self.db),
        )

    def reads_data_file(self, row: PlexosDataRow) -> bool:
        """True when ``row`` carries a ``Data File`` tag (its value is
        read from the file, the static ``t_data`` value is a placeholder)."""
        return any(
            t in self._data_files for t in self.db.tag_for_data.get(row.data_id, [])
        )

    def resolve(
        self, rows: list[PlexosDataRow], constr_name: str, label: str
    ) -> RhsPeriodResolution:
        """Apply the PLEXOS Scenario / Data File semantics to ``rows``."""
        if self.mode == "legacy" or not rows:
            return RhsPeriodResolution(rows=rows)
        kept: list[PlexosDataRow] = []
        hourly: list[float] | None = None
        for row in rows:
            tags = self.db.tag_for_data.get(row.data_id, [])
            scen = [t for t in tags if t in self._scenario_oids]
            if scen and not any(t in self.active_scenarios for t in scen):
                logger.info(
                    "constraint %s: %s row %d tagged only with inactive "
                    "scenario(s); not applied",
                    constr_name,
                    label,
                    row.data_id,
                )
                continue
            files = [self._data_files[t] for t in tags if t in self._data_files]
            if not files:
                kept.append(row)
                continue
            series = self._series(files[0])
            if not series:
                # Absent, or neither a long ``NAME,YEAR,MONTH,DAY,PERIOD``
                # file nor a ``NAME,PATTERN,VALUE`` one: never read
                # "no row" into an unparsed file.
                logger.warning(
                    "constraint %s: %s Data File %s not in the bundle or not "
                    "a long-format CSV; using the static value %s",
                    constr_name,
                    label,
                    files[0],
                    row.value,
                )
                kept.append(row)
                continue
            values = series.get(constr_name)
            if not values:
                logger.warning(
                    "constraint %s: %s Data File %s has no row for the "
                    "object; that RHS is not formulated (as PLEXOS)",
                    constr_name,
                    label,
                    files[0],
                )
                continue
            kept.append(dataclasses.replace(row, value=values[0]))
            if hourly is None:
                hourly = list(values)
        return RhsPeriodResolution(rows=kept, hourly=hourly, unformulated=not kept)


__all__ = [
    "RHS_PERIOD_RESOLUTION_MODES",
    "RhsPeriodResolution",
    "RhsPeriodResolver",
]
