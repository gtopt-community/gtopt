# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Hydro network tables shared by plp2gtopt and plexos2gtopt.

The geographic research behind these tables is packaged
once, in ``gtopt_shared/data/hydro_network/`` (written by
``tools/package_hydro_tables.py``), and read by both converters:

``water_travel_times.csv``
    travel times per water link (see :mod:`gtopt_shared.water_travel`).
``regulation_ponds.csv``
    regulation ponds per plant (``Turbine.regulation_*``).
``own_inflow_ratio.csv``
    river-only monthly share of a PLP own-inflow series (``monthly_ratio``).
``topology_override.csv``
    the series chains PLP leaves unconnected (``series`` / ``insert`` rows
    with the subtract-or-route decision).
``plexos_hydro_map.csv``
    PLEXOS object <-> PLP central <-> table key (plexos2gtopt only, see
    :mod:`plexos2gtopt._hydro_network`).
``no_spill_by_design.csv``
    ``system, reservoir, reason, source``: reservoirs modelled WITHOUT a
    spill route on purpose (CEN: ELTORO = Lago Laja).  Both converters
    stamp ``Reservoir.no_spill_reason`` from it and keep the reservoir
    drain-less; ``gtopt-net hydro-check`` then reports it as info.

This module holds the converter-independent part: table paths and
loaders, the pond volume rules, the one-storage-per-junction guard and the
total-vs-incremental statistics of the subtract-or-route rule.  Each
converter keeps only the code that depends on its own element layout.
"""

from __future__ import annotations

import csv
from dataclasses import dataclass
from pathlib import Path
from typing import Any, cast

import numpy as np

from gtopt_shared.committed_csv import open_csv_text

DATA_DIR: Path = Path(__file__).resolve().parent / "data" / "hydro_network"
DEFAULT_TRAVEL_TIME_TABLE: Path = DATA_DIR / "water_travel_times.csv"
DEFAULT_REGULATION_PONDS_TABLE: Path = DATA_DIR / "regulation_ponds.csv"
DEFAULT_TOPOLOGY_OVERRIDE_TABLE: Path = DATA_DIR / "topology_override.csv"
#: ``plant, month (1-12), ratio``: river-only share of a PLP own-inflow
#: series (``own_inflow = monthly_ratio`` insert rows).
#: ``plant, month (1-12), ratio``: river-only share of a PLP own-inflow
#: series (``own_inflow = monthly_ratio`` insert rows).
DEFAULT_OWN_INFLOW_RATIO_TABLE: Path = DATA_DIR / "own_inflow_ratio.csv"
#: PLEXOS object <-> PLP central <-> table key (plexos2gtopt).
DEFAULT_PLEXOS_HYDRO_MAP: Path = DATA_DIR / "plexos_hydro_map.csv"
#: ``system, reservoir, reason, source``: reservoirs without a spill route
#: by design (``Reservoir.no_spill_reason``).
DEFAULT_NO_SPILL_BY_DESIGN_TABLE: Path = DATA_DIR / "no_spill_by_design.csv"
#: Share of periods with D >= U above which a downstream series is total.
DEFAULT_SUBTRACT_MIN_SHARE: float = 0.95
_OFF = frozenset({"none", "off", "no", "false", "0", ""})
REGULATION_CYCLES = ("daily", "weekly", "stage")


def resolve_table(value: Any, default: Path) -> tuple[Path | None, bool]:
    """Map a table option to ``(path or None, explicit)``.

    ``None`` -> the packaged ``default`` (not explicit); ``"none"`` /
    ``False`` -> disabled; ``"default"`` -> the packaged table; anything
    else -> that path (explicit).
    """
    if value is None:
        return default, False
    if value is False:
        return None, False
    text = str(value).strip()
    if text.lower() in _OFF:
        return None, False
    if text.lower() == "default":
        return default, False
    return Path(text), True


#: Pond classes of the research table: a documented volume, a volume the
#: CEN meters show (``measured``, applied like ``documented``), the default
#: assumption, documented evidence that the plant has no flexibility
#: (``b1_evidence``), no pond of its own (``no_pond``) or pond evidence
#: that is not applied (``candidate``: kept for review, no default hours).


#: Pond classes of the research table: a documented volume, a volume the
#: CEN meters show (``measured``, applied like ``documented``), the default
#: assumption, documented evidence that the plant has no flexibility
#: (``b1_evidence``), no pond of its own (``no_pond``) or pond evidence
#: that is not applied (``candidate``: kept for review, no default hours).
POND_CLASSES = (
    "documented",
    "measured",
    "assumed",
    "b1_evidence",
    "no_pond",
    "candidate",
)
#: Plants the default-hours rule applies to: ``named`` = rows of class
#: ``assumed`` (own named reservoir / estanque), ``all`` = every serie /
#: pasada without a documented pond (the earlier behaviour).
#: Plants the default-hours rule applies to: ``named`` = rows of class
#: ``assumed`` (own named reservoir / estanque), ``all`` = every serie /
#: pasada without a documented pond (the earlier behaviour).
REGULATION_DEFAULT_SCOPES = ("named", "all")
#: ``--regulation-ponds``: ``off`` (default: data fields only, the LP is
#: the master one) or ``cyclic`` (``model_options.regulation_ponds =
#: cyclic`` and every flow-driven pond pasada converted to a junction
#: plant so the pond has an intake).
#: ``--regulation-ponds``: ``off`` (default: data fields only, the LP is
#: the master one) or ``cyclic`` (``model_options.regulation_ponds =
#: cyclic`` and every flow-driven pond pasada converted to a junction
#: plant so the pond has an intake).
REGULATION_PONDS_MODES = ("off", "cyclic")
#: Default regulation [h at Qmax] assumed when nothing is documented.
#: Default regulation [h at Qmax] assumed when nothing is documented.
DEFAULT_REGULATION_HOURS: float = 4.0
#: hours × m³/s -> hm³.
#: hours × m³/s -> hm³.
_H_M3S_TO_HM3 = 3600.0 / 1.0e6


@dataclass(frozen=True)
class PondEntry:
    """One row of the regulation-ponds table.

    ``volume`` is None for a row that only carries a class (e.g.
    ``b1_evidence``: no pond, the default assumption must not apply) or
    only the usable volume that caps the default.
    """

    volume: float | None
    vmin: float | None = None
    cycle: str | None = None
    energy: float | None = None
    pond_class: str | None = None
    usable: float | None = None
    note: str | None = None
    real_pf: float | None = None

    @property
    def no_flexibility(self) -> bool:
        """Documented evidence of no regulation: keep the plant at 0."""
        return self.pond_class in ("b1_evidence", "no_pond", "candidate")

    @property
    def applied_volume(self) -> float | None:
        """The pond volume to write (None for a ``candidate`` row)."""
        return None if self.pond_class == "candidate" else self.volume

    def source(self, base: str) -> str:
        """``regulation_source``: ``base`` plus the row's note, if any."""
        return f"{base}; {self.note}" if self.note else base

    def fields(self, scale: float = 1.0) -> dict[str, Any]:
        """Turbine field values (only for a row with a volume).

        ``scale`` converts the physical hm³ into the turbine's flow unit
        (``real_pf / production_factor`` for a PLP pasada, whose flows are
        MW-equivalent; 1 for a physical turbine).
        """
        out: dict[str, Any] = {"regulation_volume": cast(float, self.volume) * scale}
        if self.vmin is not None:
            out["regulation_vmin"] = self.vmin * scale
        if self.cycle is not None:
            out["regulation_cycle"] = self.cycle
        if self.energy is not None:
            out["regulation_energy"] = self.energy
        out["regulation_source"] = self.source(self.pond_class or "documented")
        return out


def _opt_float(value: str | None) -> float | None:
    if value is None or not value.strip():
        return None
    return float(value)


def load_regulation_ponds(path: str | Path) -> dict[str, PondEntry]:
    """Read the ponds CSV keyed by plant (turbine) name.

    Required columns: ``plant``, ``regulation_volume_hm3``.  Optional:
    ``regulation_vmin_hm3``, ``regulation_cycle``, ``regulation_energy_mwh``,
    ``regulation_class`` (one of ``POND_CLASSES``),
    ``usable_volume_hm3`` (caps the default assumption),
    ``regulation_note`` (appended to ``regulation_source``) and
    ``real_production_factor`` (MW/(m³/s): converts a pasada's volume).  Rows with
    neither a volume, a class, a usable volume nor a note are skipped.  Raise
    ``ValueError`` on a malformed row.
    """
    table: dict[str, PondEntry] = {}
    with open_csv_text(path) as fh:
        reader = csv.DictReader(fh)
        missing = {"plant", "regulation_volume_hm3"} - set(reader.fieldnames or ())
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        for lineno, row in enumerate(reader, start=2):
            name = (row.get("plant") or "").strip()
            volume = _opt_float(row.get("regulation_volume_hm3"))
            pond_class = (row.get("regulation_class") or "").strip() or None
            usable = _opt_float(row.get("usable_volume_hm3"))
            note = (row.get("regulation_note") or "").strip() or None
            if not name or (
                volume is None and pond_class is None and usable is None and not note
            ):
                continue
            vmin = _opt_float(row.get("regulation_vmin_hm3"))
            cycle = (row.get("regulation_cycle") or "").strip() or None
            energy = _opt_float(row.get("regulation_energy_mwh"))
            real_pf = _opt_float(row.get("real_production_factor"))
            checks = (
                volume is not None and volume <= 0.0,
                vmin is not None and not 0.0 <= vmin < (volume or 0.0),
                cycle is not None and cycle not in REGULATION_CYCLES,
                energy is not None and energy < 0.0,
                pond_class is not None and pond_class not in POND_CLASSES,
                usable is not None and usable < 0.0,
                real_pf is not None and real_pf <= 0.0,
            )
            if any(checks):
                raise ValueError(
                    f"{path}:{lineno}: bad pond row for {name!r}: "
                    f"volume={volume}, vmin={vmin}, cycle={cycle!r}, "
                    f"energy={energy}, class={pond_class!r}, usable={usable}"
                )
            table[name] = PondEntry(
                volume, vmin, cycle, energy, pond_class, usable, note, real_pf
            )
    return table


def load_real_production_factors(path: str | Path) -> dict[str, float]:
    """``{plant: real production factor [MW/(m³/s)]}`` of a ponds CSV.

    Reads the optional ``real_production_factor`` column (blank -> absent).
    """
    out: dict[str, float] = {}
    with open_csv_text(path) as fh:
        for row in csv.DictReader(fh):
            name = (row.get("plant") or "").strip()
            value = _opt_float(row.get("real_production_factor"))
            if name and value is not None and value > 0.0:
                out[name] = value
    return out


def load_no_spill_by_design(
    system: str, path: str | Path | None = None
) -> dict[str, str]:
    """``{RESERVOIR (upper case): reason}`` of one system's no-spill rows.

    Reads ``no_spill_by_design.csv`` (default: the packaged table): the
    reservoirs of @p system (``cen``, ...; case-insensitive) that are
    modelled without any spill route on purpose.  The reason becomes
    ``Reservoir.no_spill_reason``.  A row without a reason is an error:
    the flag exists to document why.
    """
    want = system.strip().lower()
    out: dict[str, str] = {}
    table = Path(path) if path is not None else DEFAULT_NO_SPILL_BY_DESIGN_TABLE
    with open_csv_text(table) as fh:
        for row in csv.DictReader(fh):
            if (row.get("system") or "").strip().lower() != want:
                continue
            name = (row.get("reservoir") or "").strip().upper()
            reason = (row.get("reason") or "").strip()
            if not name:
                continue
            if not reason:
                raise ValueError(f"{table}: reservoir {name} has no reason")
            out[name] = reason
    return out


def pond_junctions(system: dict[str, Any]) -> dict[Any, Any]:
    """``{junction: reservoir name}`` of the junctions that already carry a
    Reservoir (embalse or promoted pond).

    Raise ``ValueError`` when two Reservoirs share one junction (two
    ``--ror-as-reservoirs`` promotions, or a promotion on an embalse).
    """
    out: dict[Any, Any] = {}
    for rsv in system.get("reservoir_array", []):
        junction = rsv.get("junction")
        if junction in out:
            raise ValueError(
                f"reservoirs {out[junction]!r} and {rsv.get('name')!r} share "
                f"the junction {junction!r}: an embalse or pond is duplicated"
            )
        out[junction] = rsv.get("name")
    return out


def turbine_intake(tur: dict[str, Any], ww_intake: dict[Any, Any]) -> Any:
    intake = tur.get("junction_a")
    if intake is None and tur.get("waterway") is not None:
        intake = ww_intake.get(tur["waterway"])
    return intake


def assumed_regulation_volume(
    pmax_mw: float, production_factor: float, hours: float, usable: float | None
) -> float:
    """Default pond [hm³]: ``hours × Qmax × 0.0036``, capped by ``usable``.

    ``Qmax = pmax / production_factor`` in the turbine's flow unit (physical
    m³/s, or MW-equivalent for a pasada with the PLP ``Rendi = 1``
    placeholder, consistent with its inflow).
    """
    volume = hours * (pmax_mw / production_factor) * _H_M3S_TO_HM3
    return min(volume, usable) if usable is not None else volume


def regulation_volume_of(hours: float, qmax: float) -> float:
    """Pond [hm³] of ``hours`` at ``qmax``: ``hours·Qmax·0.0036``."""
    return hours * qmax * _H_M3S_TO_HM3


def regulation_hours(volume_hm3: float, qmax: float) -> float:
    """Hours of full-turbine discharge a pond holds: ``V / (Qmax·0.0036)``."""
    return volume_hm3 / (qmax * _H_M3S_TO_HM3)


# -- topology override rows --------------------------------------------------

TRUE_WORDS = frozenset({"1", "true", "t", "yes", "y", "on"})
OVERRIDE_KINDS = ("series", "insert", "review")
#: m³/s during one hour -> hm³.
OWN_INFLOW_MODES = ("zero", "keep", "subtract_canal", "monthly_ratio")


@dataclass(frozen=True)
class OverrideRow:
    """One row of the topology-override table."""

    kind: str
    plant: str
    downstream: str = ""
    waterway: str = ""
    canal_from: str = ""
    canal_to: str = ""
    subtract_inflow: bool = False
    #: insert rows: ``zero`` (P's own inflow is canal water already),
    #: ``keep`` (P's PLP series is its own river; the canal comes on top) or
    #: ``subtract_canal`` (P's series = its generation / pf, which already
    #: holds the canal water: own = max(0, own - min(canal, Qmax)); only
    #: when the canal flow is a fixed series, else the row is skipped and
    #: the PLP status quo kept) or ``monthly_ratio`` (P's series ×
    #: the river-only ratio of its month, ``own_inflow_ratio.csv``).
    own_inflow: str = "zero"
    apply: bool = True
    plant_pf: float | None = None
    downstream_pf: float | None = None
    verdict: str = ""
    note: str = ""

    def label(self) -> str:
        """Short ``kind:plant->target`` label."""
        target = self.downstream or self.waterway or self.canal_to
        return f"{self.kind}:{self.plant}->{target}"


def _opt_pf(value: str | None) -> float | None:
    text = (value or "").strip()
    if not text:
        return None
    pf = float(text)
    return pf if pf > 0.0 else None


def load_topology_override(path: str | Path) -> list[OverrideRow]:
    """Read the override CSV; raise ``ValueError`` on a malformed row."""
    rows: list[OverrideRow] = []
    with open_csv_text(path) as fh:
        reader = csv.DictReader(fh)
        missing = {"kind", "plant"} - set(reader.fieldnames or ())
        if missing:
            raise ValueError(f"{path}: missing column(s) {sorted(missing)}")
        for lineno, raw in enumerate(reader, start=2):
            row = {k: (v or "").strip() for k, v in raw.items() if k}
            kind = row.get("kind", "")
            plant = row.get("plant", "")
            if not plant and not kind:
                continue
            if kind not in OVERRIDE_KINDS or not plant:
                raise ValueError(f"{path}:{lineno}: bad kind {kind!r} / plant")
            if kind == "series" and not row.get("downstream"):
                raise ValueError(f"{path}:{lineno}: series row needs downstream")
            if kind == "insert" and not (
                row.get("waterway") or (row.get("canal_from") and row.get("canal_to"))
            ):
                raise ValueError(
                    f"{path}:{lineno}: insert row needs waterway or "
                    "canal_from + canal_to"
                )
            own = (row.get("own_inflow") or "zero").lower()
            if own not in OWN_INFLOW_MODES:
                raise ValueError(
                    f"{path}:{lineno}: own_inflow {own!r}: expected one of "
                    f"{OWN_INFLOW_MODES}"
                )
            apply_raw = row.get("apply", "")
            rows.append(
                OverrideRow(
                    kind=kind,
                    plant=plant,
                    downstream=row.get("downstream", ""),
                    waterway=row.get("waterway", ""),
                    canal_from=row.get("canal_from", ""),
                    canal_to=row.get("canal_to", ""),
                    subtract_inflow=row.get("subtract_inflow", "").lower()
                    in TRUE_WORDS,
                    own_inflow=own,
                    apply=(apply_raw.lower() in TRUE_WORDS if apply_raw else True)
                    and kind != "review",
                    plant_pf=_opt_pf(row.get("plant_pf")),
                    downstream_pf=_opt_pf(row.get("downstream_pf")),
                    verdict=row.get("verdict", ""),
                    note=row.get("note", ""),
                )
            )
    return rows


# ---------------------------------------------------------------------------
# Inflow series (Flow/discharge table + SDDP aperture files)
# ---------------------------------------------------------------------------


def series_stats(down: np.ndarray | None, up: np.ndarray) -> dict[str, float]:
    """Total-vs-incremental statistics of a downstream / upstream pair.

    ``share_d_ge_u``: share of the periods with ``D >= U`` (a period with
    ``U = 0`` counts as satisfied); ``ratio_p05`` / ``ratio_median``: D/U
    quantiles over the periods with ``U > 0``.
    """
    if down is None or len(up) == 0:
        return {"share_d_ge_u": 0.0, "ratio_p05": 0.0, "ratio_median": 0.0}
    tol = 1e-9 * np.maximum(np.abs(up), 1.0)
    share = float(np.mean(down >= up - tol))
    pos = up > 0.0
    ratio = down[pos] / up[pos]
    return {
        "share_d_ge_u": share,
        "ratio_p05": float(np.quantile(ratio, 0.05)) if ratio.size else 0.0,
        "ratio_median": float(np.median(ratio)) if ratio.size else 0.0,
    }


def load_own_inflow_ratio(path: str | Path) -> dict[str, dict[int, float]]:
    """``{plant: {month 1-12: ratio}}``; every plant needs all 12 months,
    ratios in [0, 1].  Raise ``ValueError`` on a malformed table."""
    out: dict[str, dict[int, float]] = {}
    with open_csv_text(path) as fh:
        for lineno, row in enumerate(csv.DictReader(fh), start=2):
            plant = (row.get("plant") or "").strip()
            try:
                month = int(row.get("month") or "")
                ratio = float(row.get("ratio") or "")
            except ValueError as exc:
                raise ValueError(f"{path}:{lineno}: bad month / ratio") from exc
            if not plant or not 1 <= month <= 12 or not 0.0 <= ratio <= 1.0:
                raise ValueError(
                    f"{path}:{lineno}: bad row plant={plant!r} month={month} "
                    f"ratio={ratio}"
                )
            out.setdefault(plant, {})[month] = ratio
    for plant, months in out.items():
        if len(months) != 12:
            raise ValueError(f"{path}: {plant} has {len(months)} months, not 12")
    return out
