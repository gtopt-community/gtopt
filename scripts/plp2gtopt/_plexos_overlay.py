# -*- coding: utf-8 -*-
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Overlay heat-rate / fuel data from a plexos2gtopt JSON onto a plp2gtopt case.

Driven by ``plp2gtopt --plexos-overlay PATH``.  ``PATH`` is either the
gtopt JSON file emitted by plexos2gtopt or the directory containing it
(in which case the JSON file is auto-located).

Why this exists:

* PLP carries a single ``gcost`` per generator (marginal cost in $/MWh).
* PLEXOS carries ``heat_rate`` (scalar or piecewise), a ``Fuel`` FK with
  ``price``, plus CO₂ plumbing.

When the plp2gtopt long-term case is fed into gtopt SDDP, the per-fuel
budget / emission accounting and the dispatch-vs-fuel-burn coupling need
the PLEXOS shape.  This module merges those fields onto the PLP-derived
Generators (and synthesizes the referenced Fuel elements) without
introducing any integer / commitment primitive.

Field allowlist
---------------

Per :class:`Generator` (continuous only):

* ``heat_rate`` (scalar)
* ``heat_rate_segments`` + ``pmax_segments`` (piecewise)
* ``fuel`` (FK by name)
* ``lossfactor`` (copied when the PLEXOS case has one; plexos2gtopt
  writes it only for an applied PLEXOS auxiliary use)
* ``gcost`` (scalar VO&M-only) — replaced only when BOTH the PLP value
  and the PLEXOS value are scalars; a PLP per-stage profile is preserved.

Per :class:`Fuel`:

* ``price``, ``heat_content``
* ``emission_factors`` (CO₂ combustion / upstream rates)
* ``max_offtake`` + ``max_offtake_cost`` (continuous soft cap)
* ``min_offtake`` + ``min_offtake_cost`` (only if present in source —
  per the ``no-invented-min-offtake`` invariant: we never derive a floor
  the source does not ship).

The forbidden-key invariant from :mod:`tests.test_no_integer_variables`
is enforced defensively: any commitment / startup / min-up-down attribute
is stripped from the overlaid Generator even if it leaks through.

Conflict policy: **PLEXOS wins** for the allowlisted fields.  Unmatched
PLP-only and PLEXOS-only Generators are preserved as-is and reported.

Overlay modes (``--plexos-overlay-mode``)
-----------------------------------------

* ``full`` (default): every allowlisted field above.  The PLEXOS fuel
  prices and offtake limits are those of the PLEXOS snapshot (a CEN PCP
  bundle is one week), and a PLP per-stage ``gcost`` profile is kept
  next to the fuel price, so the fuel cost of those units is counted
  twice.  Use it for short horizons built around the PLEXOS week.
* ``emissions``: only the emission accounting is adopted — ``heat_rate``
  (or the segments), the ``fuel`` FK, and per Fuel ``heat_content`` and
  ``emission_factors``.  No fuel ``price``, no offtake limits, no
  ``gcost`` / ``lossfactor`` / ``cogen_mode``: the PLP costs and the
  dispatch of the cost-mode case are left as they are, so cost mode
  stays the PLP case and the emissions of every unit are accounted
  (and minimized under ``objective_mode = emissions``).  Use it for
  long-term (multi-year) PLP cases.
"""

from __future__ import annotations

import json
import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any
from gtopt_shared.download import user_cache_dir
from gtopt_shared.json_input import find_json_file, json_files_in, load_json

logger = logging.getLogger(__name__)


# ---------------------------------------------------------------------------
# Allowlists / forbidden lists
# ---------------------------------------------------------------------------

#: Continuous Generator fields ported from the PLEXOS overlay.
_GENERATOR_OVERLAY_FIELDS: tuple[str, ...] = (
    "heat_rate",
    "heat_rate_segments",
    "pmax_segments",
    "fuel",
    "lossfactor",
    "gcost",
)

#: Continuous Fuel fields ported from the PLEXOS overlay.
_FUEL_OVERLAY_FIELDS: tuple[str, ...] = (
    "price",
    "heat_content",
    "emission_factors",
    "max_offtake",
    "max_offtake_cost",
    "min_offtake",
    "min_offtake_cost",
)

#: Fields carried in ``emissions`` overlay mode (emission accounting
#: only; the PLP cost data stay untouched).
_GENERATOR_EMISSIONS_FIELDS: frozenset[str] = frozenset(
    {"heat_rate", "heat_rate_segments", "pmax_segments", "fuel"}
)
_FUEL_EMISSIONS_FIELDS: tuple[str, ...] = ("heat_content", "emission_factors")

#: Valid ``--plexos-overlay-mode`` values.
OVERLAY_MODES: tuple[str, ...] = ("full", "emissions")

#: Fields that MUST NEVER appear on an overlaid Generator — these
#: turn a continuous LP into a MIP (commitment / startup / UC state).
#: Mirrors ``_FORBIDDEN_NESTED_KEYS`` in
#: ``tests/test_no_integer_variables.py``.
_FORBIDDEN_FIELDS: frozenset[str] = frozenset(
    {
        "commitment",
        "integer_expmod",
        "startup_cost",
        "shutdown_cost",
        "max_starts",
        "min_starts",
        "max_starts_window",
        "min_uptime",
        "min_downtime",
        "uini",
        "initial_units",
    }
)


# ---------------------------------------------------------------------------
# Report
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class OverlayReport:
    """Summary of what the overlay touched.

    Written to ``--plexos-overlay-report`` (default
    ``<output-dir>/plexos_overlay_report.json``) so the user can audit
    which PLP generators picked up PLEXOS heat-rate / fuel data and which
    were left alone.
    """

    source_path: str
    matched: tuple[str, ...] = ()
    unmatched_plp_only: tuple[str, ...] = ()
    unmatched_plexos_only: tuple[str, ...] = ()
    fuels_added: tuple[str, ...] = ()
    fuels_reused: tuple[str, ...] = ()
    skipped_fields: dict[str, list[str]] = field(default_factory=dict)
    #: Pollutant names (Emission rows) copied from the source's
    #: ``emission_array`` into the plp planning.  Lets plp consume
    #: per-fuel ``emission_factors`` rows the overlay just transferred
    #: without needing a separate ``--emissions-file`` pass.
    emissions_carried: tuple[str, ...] = ()
    #: EmissionZone names (with cap / price / pollutant basket)
    #: copied from the source's ``emission_zone_array`` into the plp
    #: planning.  Required so gtopt's ``expand_fuel_emission_sources``
    #: doesn't short-circuit on an empty zone array.
    emission_zones_carried: tuple[str, ...] = ()
    #: ``emissions`` mode: PLP unit -> PLEXOS sibling whose heat rate and
    #: fuel it borrowed (same name stem and fuel token, no exact match).
    sibling_matched: dict[str, str] = field(default_factory=dict)
    #: ``emissions`` mode: fossil-looking PLP units left without a fuel
    #: (no exact or sibling match); they emit nothing in the LP.
    fossil_unaccounted: tuple[str, ...] = ()

    def to_dict(self) -> dict[str, Any]:
        """Return a JSON-serializable dict view of the report."""
        return {
            "source_path": self.source_path,
            "summary": {
                "matched": len(self.matched),
                "unmatched_plp_only": len(self.unmatched_plp_only),
                "unmatched_plexos_only": len(self.unmatched_plexos_only),
                "fuels_added": len(self.fuels_added),
                "fuels_reused": len(self.fuels_reused),
                "skipped_field_entries": sum(
                    len(v) for v in self.skipped_fields.values()
                ),
                "emissions_carried": len(self.emissions_carried),
                "emission_zones_carried": len(self.emission_zones_carried),
                "sibling_matched": len(self.sibling_matched),
                "fossil_unaccounted": len(self.fossil_unaccounted),
            },
            "matched": list(self.matched),
            "unmatched_plp_only": list(self.unmatched_plp_only),
            "unmatched_plexos_only": list(self.unmatched_plexos_only),
            "fuels_added": list(self.fuels_added),
            "fuels_reused": list(self.fuels_reused),
            "skipped_fields": {
                name: list(fields) for name, fields in self.skipped_fields.items()
            },
            "emissions_carried": list(self.emissions_carried),
            "emission_zones_carried": list(self.emission_zones_carried),
            "sibling_matched": dict(self.sibling_matched),
            "fossil_unaccounted": list(self.fossil_unaccounted),
        }


# ---------------------------------------------------------------------------
# Name normalization
# ---------------------------------------------------------------------------


def _normalize(name: str) -> str:
    """Normalize a generator / fuel name for cross-source matching.

    PLEXOS and PLP do not agree on capitalization, spacing, or any of
    the separators ``" "`` / ``"_"`` / ``"-"``.  Strip ALL of them and
    upper-case so e.g. ``"Ralco U1"`` (PLEXOS), ``"ralco-u1"`` (PLP),
    and ``"RALCO_U1"`` all collapse to ``"RALCOU1"``.

    Caveat: this is an aggressive normalization — two genuinely
    distinct names that differ only by separator placement (e.g.
    ``"RALCOU1"`` vs ``"RALCO_U1"``) collide.  In the CEN PCP case the
    PLEXOS-side names are per-unit (``RALCO_U1``) and PLP-side names
    are aggregate (``RALCO``), so per-unit→aggregate mapping is a
    separate problem that the report surfaces as
    ``unmatched_plexos_only``.  Users who need a richer name map should
    pre-aggregate the PLEXOS source before pointing
    ``--plexos-overlay`` at it.
    """
    out = name.strip().upper()
    for sep in (" ", "_", "-"):
        out = out.replace(sep, "")
    return out


# ---------------------------------------------------------------------------
# Path resolution
# ---------------------------------------------------------------------------


#: Cache registry of recent plexos2gtopt runs (mirror of
#: ``plexos2gtopt.plexos2gtopt.PLEXOS_RUN_REGISTRY``).  Kept in two
#: places — instead of importing from plexos2gtopt — so plp2gtopt has
#: no dependency on plexos2gtopt at all (the registry is a
#: filesystem-only contract).  If the location ever changes, update
#: BOTH constants in lockstep.
_PLEXOS_RUN_REGISTRY: Path = user_cache_dir("plexos2gtopt") / "runs.jsonl"


def _resolve_latest_run() -> Path:
    """Resolve the ``--plexos-overlay latest`` sentinel.

    Reads the LAST line of the plexos2gtopt run registry and returns
    the absolute output_file path of that run.  Each successful
    ``plexos2gtopt`` conversion appends one JSONL row to the registry
    (see ``plexos2gtopt.plexos2gtopt._record_plexos_run``).

    Raises FileNotFoundError with a self-explanatory message when:
      * the registry file does not exist (no plexos2gtopt run has
        happened on this machine yet — or all runs were under a
        different ``HOME``),
      * the registry is empty,
      * the most recent run's ``output_file`` no longer exists on
        disk (output dir deleted / scratch dir cleaned up).
    """
    if not _PLEXOS_RUN_REGISTRY.exists():
        raise FileNotFoundError(
            "--plexos-overlay latest: no plexos2gtopt run registry at "
            f"{_PLEXOS_RUN_REGISTRY}.  Run plexos2gtopt at least once "
            "first, or pass an explicit path."
        )
    # Read every valid row; we walk back from the newest to find one
    # whose output_file is still on disk.  Stale entries (pytest
    # scratch dirs, manually-deleted outputs, moved trees) are
    # silently skipped — the user wanted "latest", and the truly
    # latest valid run is the right interpretation.  Mass-stale
    # registries still produce a self-explanatory error at the end.
    rows: list[dict[str, Any]] = []
    with open(_PLEXOS_RUN_REGISTRY, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            try:
                rows.append(json.loads(line))
            except json.JSONDecodeError:
                # Skip malformed rows; the registry is append-only and
                # a partially-written line at the tail (process killed
                # mid-write) shouldn't poison the whole resolver.
                continue
    if not rows:
        raise FileNotFoundError(
            f"--plexos-overlay latest: registry {_PLEXOS_RUN_REGISTRY} "
            "exists but has no valid entries."
        )
    # Walk newest → oldest; return the first whose output_file exists.
    skipped: list[Path] = []
    for row in reversed(rows):
        out_file_str = row.get("output_file")
        if not isinstance(out_file_str, str):
            continue
        out_file = Path(out_file_str)
        if out_file.exists():
            if skipped:
                logger.info(
                    "--plexos-overlay latest: skipped %d stale registry "
                    "entr%s (output_file gone); resolved to %s",
                    len(skipped),
                    "y" if len(skipped) == 1 else "ies",
                    out_file,
                )
            return out_file
        skipped.append(out_file)
    # Every registry entry has a dead output_file.
    raise FileNotFoundError(
        f"--plexos-overlay latest: every entry in {_PLEXOS_RUN_REGISTRY} "
        f"({len(rows)} rows) points at a path that no longer exists.  "
        f"Newest stale path: {skipped[0] if skipped else '?'}.  "
        "Re-run plexos2gtopt or pass an explicit path."
    )


def _resolve_overlay_path(path: Path) -> Path:
    """Resolve --plexos-overlay PATH to the gtopt JSON file.

    Accepts:
      * a ``.json`` file directly,
      * a directory (prefers ``<dir>/<dir.name>.json``, the
        plexos2gtopt naming convention; falls back to any single
        top-level ``*.json``; raises on ambiguity),
      * the literal sentinel ``"latest"`` (resolves to the most
        recent plexos2gtopt run via :func:`_resolve_latest_run`).
    """
    # "latest" sentinel — the literal Path("latest") doesn't exist on
    # disk, so the regular file/dir branches would fall through to the
    # "no such file" error.  Catch it here BEFORE the disk checks.
    if str(path) == "latest":
        return _resolve_latest_run()
    if path.is_file():
        return path
    if path.is_dir():
        # Each name also matches its .json.gz / .json.zst variant.
        preferred = find_json_file(path / f"{path.name}.json")
        if preferred is not None:
            return preferred
        candidates = json_files_in(path)
        if not candidates:
            raise FileNotFoundError(
                f"--plexos-overlay {path}: no .json file in directory"
            )
        if len(candidates) == 1:
            return candidates[0]
        names = ", ".join(c.name for c in candidates)
        raise FileNotFoundError(
            f"--plexos-overlay {path}: multiple .json files; point to "
            f"one explicitly. Candidates: {names}"
        )
    raise FileNotFoundError(f"--plexos-overlay {path}: no such file or directory")


# ---------------------------------------------------------------------------
# Overlay engine
# ---------------------------------------------------------------------------


#: Fuel tokens of CEN unit names (PLP and PLEXOS spell them alike).
_FUEL_TOKENS: dict[str, str] = {
    "DIE": "DIE",
    "DIESEL": "DIE",
    "IFO": "IFO",
    "FO": "IFO",
    "FO6": "IFO",
    "HFO": "IFO",
    "GNL": "GNL",
    "GN": "GN",
    "GLP": "GLP",
    "CARBON": "CARBON",
    "PETCOKE": "PETCOKE",
}

#: Leading name words shared by unrelated plants (``NUEVA_RENCA`` vs
#: ``NUEVA_TOCOPILLA``): never enough for a first-token match.
_GENERIC_NAME_TOKENS: frozenset[str] = frozenset(
    {"NUEVA", "NUEVO", "SAN", "SANTA", "LOS", "LAS", "EL", "LA", "CENTRAL", "CERRO"}
)

#: Back-up fuel classes: an aggregate unit takes them only when its
#: plant has no other fuel.
_BACKUP_FUEL_CLASSES: frozenset[str] = frozenset({"DIE", "IFO"})

#: Generator.type prefixes that never burn fuel.
_NON_FOSSIL_TYPES: tuple[str, ...] = (
    "renewable",
    "hydro",
    "solar",
    "wind",
    "storage",
    "battery",
    "thermal:cogen",
)


def _name_tokens(name: str) -> list[str]:
    """Split a unit name into upper-case tokens on space, ``_`` and ``-``."""
    out = name.strip().upper()
    for sep in (" ", "-"):
        out = out.replace(sep, "_")
    return [t for t in out.split("_") if t]


def _fuel_token(tokens: list[str]) -> str | None:
    """Fuel class of the last fuel token of ``tokens`` (``GN`` / ``GNL`` apart)."""
    for tok in reversed(tokens):
        if tok in _FUEL_TOKENS:
            return _FUEL_TOKENS[tok]
    return None


def _common_prefix_len(a: list[str], b: list[str]) -> int:
    """Length of the common leading token run of ``a`` and ``b``."""
    n = 0
    for x, y in zip(a, b):
        if x != y:
            break
        n += 1
    return n


def _median_heat_rate_unit(units: list[dict[str, Any]]) -> dict[str, Any] | None:
    """Return the unit with the median ``heat_rate`` (lower median), or None."""
    if not units:
        return None
    ordered = sorted(units, key=lambda g: (float(g["heat_rate"]), str(g.get("name"))))
    return ordered[(len(ordered) - 1) // 2]


def _looks_fossil(gen: dict[str, Any]) -> bool:
    """True for a generator whose type may burn fuel (thermal / gas / ...)."""
    gtype = str(gen.get("type") or "").lower()
    return not gtype.startswith(_NON_FOSSIL_TYPES)


class PlexosOverlay:
    """In-memory view of a plexos2gtopt gtopt-JSON source ready to overlay.

    Indexes generators and fuels by their normalized name so a single
    :meth:`apply` pass can do O(1) lookups against the plp2gtopt
    planning dict.
    """

    def __init__(
        self,
        source: dict[str, Any],
        source_path: Path,
        *,
        mode: str = "full",
    ) -> None:
        if mode not in OVERLAY_MODES:
            raise ValueError(
                f"plexos overlay mode {mode!r} is not one of {OVERLAY_MODES}"
            )
        self.source = source
        self.source_path = source_path
        self.mode = mode
        plexos_sys = source.get("system", {}) or {}
        self._plexos_gens_by_name: dict[str, dict[str, Any]] = {
            _normalize(str(g.get("name", ""))): g
            for g in plexos_sys.get("generator_array", []) or []
            if g.get("name")
        }
        self._plexos_fuels_by_name: dict[str, dict[str, Any]] = {
            _normalize(str(f.get("name", ""))): f
            for f in plexos_sys.get("fuel_array", []) or []
            if f.get("name")
        }

    # ----- public ----------------------------------------------------------

    def apply(self, planning: dict[str, Any]) -> OverlayReport:
        """Overlay heat-rate / fuel data onto ``planning`` in place.

        Returns a :class:`OverlayReport` summarizing what was touched.
        """
        system = planning.setdefault("system", {})
        gens: list[dict[str, Any]] = system.setdefault("generator_array", [])
        fuels: list[dict[str, Any]] = system.setdefault("fuel_array", [])

        plp_by_norm: dict[str, dict[str, Any]] = {
            _normalize(str(g.get("name", ""))): g for g in gens if g.get("name")
        }

        matched: list[str] = []
        skipped_fields: dict[str, list[str]] = {}
        needed_fuel_names: set[str] = set()

        # 1) Generator overlay
        for plp_norm, gen in plp_by_norm.items():
            plexos_gen = self._plexos_gens_by_name.get(plp_norm)
            if plexos_gen is None:
                continue
            if self._overlay_one_generator(
                gen, plexos_gen, skipped_fields, mode=self.mode
            ):
                matched.append(str(gen.get("name", plp_norm)))
            fuel_ref = gen.get("fuel")
            if isinstance(fuel_ref, str):
                needed_fuel_names.add(_normalize(fuel_ref))

        # 1b) ``emissions`` mode: borrow the heat rate + fuel of a PLEXOS
        # sibling for fossil PLP units without an exact name match.
        sibling_matched: dict[str, str] = {}
        fossil_unaccounted: list[str] = []
        if self.mode == "emissions":
            sibling_matched, fossil_unaccounted = self._sibling_overlay(
                gens, skipped_fields
            )
            for gen in gens:
                if str(gen.get("name")) in sibling_matched:
                    needed_fuel_names.add(_normalize(str(gen["fuel"])))

        # 2) Fuel overlay / synthesis
        existing_fuels_by_norm: dict[str, dict[str, Any]] = {
            _normalize(str(f.get("name", ""))): f for f in fuels if f.get("name")
        }
        max_uid = max(
            (int(f.get("uid", 0) or 0) for f in fuels if isinstance(f, dict)),
            default=0,
        )
        fuels_added: list[str] = []
        fuels_reused: list[str] = []
        for need_norm in sorted(needed_fuel_names):
            plexos_fuel = self._plexos_fuels_by_name.get(need_norm)
            if plexos_fuel is None:
                # Generator points at a fuel name that's not in the
                # PLEXOS source: skip silently — the FK will resolve
                # against whatever the planning already has, or gtopt
                # will warn at LP-build time.
                continue
            plexos_fuel_name = str(plexos_fuel.get("name", ""))
            if need_norm in existing_fuels_by_norm:
                target = existing_fuels_by_norm[need_norm]
                self._overlay_one_fuel(target, plexos_fuel, mode=self.mode)
                fuels_reused.append(str(target.get("name", plexos_fuel_name)))
                continue
            max_uid += 1
            new_entry: dict[str, Any] = {"uid": max_uid, "name": plexos_fuel_name}
            self._overlay_one_fuel(new_entry, plexos_fuel, mode=self.mode)
            fuels.append(new_entry)
            existing_fuels_by_norm[need_norm] = new_entry
            fuels_added.append(plexos_fuel_name)

        # 3) Carry the emission-infrastructure arrays so the LP layer
        # actually consumes the per-fuel emission_factors the overlay
        # just transferred.  Without these, gtopt's
        # ``expand_fuel_emission_sources`` silently drops every factor
        # ("unresolved emission name" + "empty zone array short-circuit").
        # Dedupe by lower-cased name so an existing plp-side row wins.
        emissions_carried = self._merge_emission_array(system)
        zones_carried = self._merge_emission_zone_array(system)

        # 4) Bookkeeping for the report
        unmatched_plp_norms = sorted(set(plp_by_norm) - set(self._plexos_gens_by_name))
        unmatched_plexos_norms = sorted(
            set(self._plexos_gens_by_name) - set(plp_by_norm)
        )
        unmatched_plp = tuple(
            str(plp_by_norm[n].get("name", n)) for n in unmatched_plp_norms
        )
        unmatched_plexos = tuple(
            str(self._plexos_gens_by_name[n].get("name", n))
            for n in unmatched_plexos_norms
        )

        return OverlayReport(
            source_path=str(self.source_path),
            matched=tuple(matched),
            unmatched_plp_only=unmatched_plp,
            unmatched_plexos_only=unmatched_plexos,
            fuels_added=tuple(fuels_added),
            fuels_reused=tuple(fuels_reused),
            skipped_fields=skipped_fields,
            emissions_carried=emissions_carried,
            emission_zones_carried=zones_carried,
            sibling_matched=sibling_matched,
            fossil_unaccounted=tuple(fossil_unaccounted),
        )

    def _co2_intensity(self, pg: dict[str, Any]) -> float:
        """CO2 combustion rate [t/MWh] of a PLEXOS unit (0 when unknown)."""
        fuel = self._plexos_fuels_by_name.get(_normalize(str(pg.get("fuel", ""))))
        if fuel is None:
            return 0.0
        co2 = 0.0
        for ef in fuel.get("emission_factors", []) or []:
            if isinstance(ef, dict) and str(ef.get("emission", "")).lower() == "co2":
                co2 = float(ef.get("combustion", 0.0) or 0.0)
        heat = fuel.get("heat_content")
        heat_gj = float(heat) if isinstance(heat, (int, float)) else 0.0
        return float(pg["heat_rate"]) * heat_gj * co2

    def _median_intensity_unit(
        self, units: list[dict[str, Any]]
    ) -> dict[str, Any] | None:
        """The unit with the median CO2 intensity (lower median), or None.

        Back-up fuel units (diesel / fuel oil) are left out when the plant
        has units on another fuel.
        """
        if not units:
            return None
        primary = [
            g
            for g in units
            if _fuel_token(_name_tokens(str(g.get("name", ""))))
            not in _BACKUP_FUEL_CLASSES
        ]
        units = primary or units
        ordered = sorted(
            units, key=lambda g: (self._co2_intensity(g), str(g.get("name")))
        )
        return ordered[(len(ordered) - 1) // 2]

    def _sibling_overlay(
        self,
        gens: list[dict[str, Any]],
        skipped: dict[str, list[str]],
    ) -> tuple[dict[str, str], list[str]]:
        """Give unmatched fossil PLP units the heat rate + fuel of a sibling.

        PLP and PLEXOS split the same plant differently (``NUEVA_RENCA-
        FA_GNL_F`` vs ``NUEVA_RENCA-FA_GNL_A``; ``HUASCO-TG_U1_DIE`` vs
        ``HUASCO-TG_U3_DIE``).  A sibling is a PLEXOS generator with a
        scalar heat rate and a fuel that shares the PLP unit's fuel token
        (``DIE``, ``IFO``, ``GNL``, ``GN``, ``GLP``, ...) and at least its
        first name token; the longest common token prefix wins (ties: the
        name that sorts first).  With a fuel token but no sibling, the unit
        takes the PLEXOS unit of that fuel token with the median heat rate
        (a fuel-class default).  A unit with no fuel token (an aggregate
        PLP unit such as ``NEHUENCO_1`` or ``KELAR``) takes, among the
        PLEXOS units whose name tokens start with its own (else that share
        its first token, unless that is a generic word such as ``NUEVA``),
        the one with the median CO2 intensity (heat rate
        x heat content x CO2 factor), back-up diesel / fuel-oil units
        left out when the plant has another fuel.
        Units with no candidate are returned as unaccounted.
        """
        candidates: list[tuple[list[str], str, dict[str, Any]]] = []
        fueled: list[tuple[list[str], dict[str, Any]]] = []
        for pg in self._plexos_gens_by_name.values():
            hr = pg.get("heat_rate")
            if not pg.get("fuel") or not isinstance(hr, (int, float)) or hr <= 0:
                continue
            toks = _name_tokens(str(pg.get("name", "")))
            fueled.append((toks, pg))
            tok = _fuel_token(toks)
            if tok is not None:
                candidates.append((toks, tok, pg))
        candidates.sort(key=lambda c: str(c[2].get("name", "")))
        fueled.sort(key=lambda c: str(c[1].get("name", "")))

        matched: dict[str, str] = {}
        unaccounted: list[str] = []
        for gen in gens:
            if not isinstance(gen, dict) or gen.get("fuel"):
                continue
            name = str(gen.get("name", ""))
            if _normalize(name) in self._plexos_gens_by_name:
                continue
            if not _looks_fossil(gen):
                continue
            toks = _name_tokens(name)
            tok = _fuel_token(toks)
            best: dict[str, Any] | None = None
            best_len = 0
            if tok is not None:
                for ctoks, ctok, pg in candidates:
                    if ctok != tok:
                        continue
                    n = _common_prefix_len(toks, ctoks)
                    if n > best_len:
                        best, best_len = pg, n
            if best is None and tok is not None:
                best = _median_heat_rate_unit(
                    [pg for _, ctok, pg in candidates if ctok == tok]
                )
            if best is None and tok is None:
                # Aggregate PLP unit (``NEHUENCO_1``, ``KELAR``): the PLEXOS
                # units whose names extend it, median CO2 intensity.
                best = self._median_intensity_unit(
                    [pg for ctoks, pg in fueled if ctoks[: len(toks)] == toks]
                ) or (
                    self._median_intensity_unit(
                        [pg for ctoks, pg in fueled if ctoks[:1] == toks[:1]]
                    )
                    if toks and toks[0] not in _GENERIC_NAME_TOKENS
                    else None
                )
            if best is None:
                unaccounted.append(name)
                continue
            gen["heat_rate"] = float(best["heat_rate"])
            gen["fuel"] = best["fuel"]
            matched[name] = str(best.get("name", ""))
            skipped.setdefault(name, []).append(
                f"heat_rate+fuel (sibling {best.get('name')})"
            )
        if matched:
            logger.info(
                "PLEXOS overlay (mode emissions): %d PLP units took the "
                "heat rate and fuel of a PLEXOS sibling",
                len(matched),
            )
        if unaccounted:
            logger.warning(
                "PLEXOS overlay (mode emissions): %d fossil-looking PLP units "
                "have no fuel and emit nothing: %s",
                len(unaccounted),
                ", ".join(unaccounted),
            )
        return matched, unaccounted

    def _merge_emission_array(self, system: dict[str, Any]) -> tuple[str, ...]:
        """Carry the source's ``emission_array`` rows into ``system``.

        Each Emission entry (pollutant definition: ``{uid, name}``) is
        added when the plp side doesn't already have a row with the
        same lower-cased name.  Returns the tuple of pollutant names
        that were freshly added.
        """
        src_arr = (self.source.get("system", {}) or {}).get("emission_array", []) or []
        if not isinstance(src_arr, list) or not src_arr:
            return ()
        plp_arr: list[dict[str, Any]] = system.setdefault("emission_array", [])
        plp_names = {
            str(row.get("name", "")).strip().lower()
            for row in plp_arr
            if isinstance(row, dict)
        }
        max_uid = max(
            (int(r.get("uid", 0) or 0) for r in plp_arr if isinstance(r, dict)),
            default=0,
        )
        added: list[str] = []
        for src_row in src_arr:
            if not isinstance(src_row, dict):
                continue
            name = str(src_row.get("name", "")).strip()
            if not name or name.lower() in plp_names:
                continue
            max_uid += 1
            # Copy uid from source if available, but rewrite if it
            # collides with an existing plp uid (defensive — pollutant
            # uids are local to the planning, not source-stable).
            new_row = dict(src_row)
            new_row["uid"] = max_uid
            plp_arr.append(new_row)
            plp_names.add(name.lower())
            added.append(name)
        return tuple(added)

    def _merge_emission_zone_array(self, system: dict[str, Any]) -> tuple[str, ...]:
        """Carry the source's ``emission_zone_array`` rows into ``system``.

        Each EmissionZone entry (pollutant balance + optional cap /
        price) is added when the plp side doesn't already have a row
        with the same lower-cased name.  Returns the tuple of zone
        names that were freshly added.
        """
        src_arr = (self.source.get("system", {}) or {}).get(
            "emission_zone_array", []
        ) or []
        if not isinstance(src_arr, list) or not src_arr:
            return ()
        plp_arr: list[dict[str, Any]] = system.setdefault("emission_zone_array", [])
        plp_names = {
            str(row.get("name", "")).strip().lower()
            for row in plp_arr
            if isinstance(row, dict)
        }
        max_uid = max(
            (int(r.get("uid", 0) or 0) for r in plp_arr if isinstance(r, dict)),
            default=0,
        )
        added: list[str] = []
        for src_row in src_arr:
            if not isinstance(src_row, dict):
                continue
            name = str(src_row.get("name", "")).strip()
            if not name or name.lower() in plp_names:
                continue
            max_uid += 1
            new_row = json.loads(json.dumps(src_row))  # defensive deep copy
            new_row["uid"] = max_uid
            plp_arr.append(new_row)
            plp_names.add(name.lower())
            added.append(name)
        return tuple(added)

    # ----- internal --------------------------------------------------------

    @staticmethod
    def _overlay_one_generator(
        plp_gen: dict[str, Any],
        plexos_gen: dict[str, Any],
        skipped: dict[str, list[str]],
        *,
        mode: str = "full",
    ) -> bool:
        """Apply the allowlisted fields from ``plexos_gen`` onto ``plp_gen``.

        ``mode="emissions"`` restricts the fields to
        ``_GENERATOR_EMISSIONS_FIELDS``.  Returns ``True`` when at least
        one field was overlaid.
        """
        name = str(plp_gen.get("name", "?"))
        applied = False
        if mode == "emissions":
            plexos_gen = {
                k: v for k, v in plexos_gen.items() if k in _GENERATOR_EMISSIONS_FIELDS
            }

        has_segments = (
            "heat_rate_segments" in plexos_gen and "pmax_segments" in plexos_gen
        )
        if has_segments:
            plp_gen["heat_rate_segments"] = list(plexos_gen["heat_rate_segments"])
            plp_gen["pmax_segments"] = list(plexos_gen["pmax_segments"])
            plp_gen.pop("heat_rate", None)
            applied = True
        elif "heat_rate" in plexos_gen:
            hr = plexos_gen["heat_rate"]
            if isinstance(hr, (int, float)):
                plp_gen["heat_rate"] = float(hr)
                plp_gen.pop("heat_rate_segments", None)
                plp_gen.pop("pmax_segments", None)
                applied = True
            else:
                # Non-scalar (Parquet field-file reference): first pass
                # does not copy field files — record and skip.
                skipped.setdefault(name, []).append("heat_rate (non-scalar)")

        if "fuel" in plexos_gen:
            plp_gen["fuel"] = plexos_gen["fuel"]
            applied = True

        if "lossfactor" in plexos_gen:
            lf = plexos_gen["lossfactor"]
            if isinstance(lf, (int, float)):
                plp_gen["lossfactor"] = float(lf)
                applied = True
            else:
                skipped.setdefault(name, []).append("lossfactor (non-scalar)")

        if "gcost" in plexos_gen:
            gc = plexos_gen["gcost"]
            existing = plp_gen.get("gcost")
            if isinstance(gc, (int, float)) and isinstance(existing, (int, float)):
                plp_gen["gcost"] = float(gc)
                applied = True
            elif not isinstance(gc, (int, float)):
                # Non-scalar PLEXOS gcost is unusual (plexos2gtopt emits
                # scalar) — record and skip.
                skipped.setdefault(name, []).append("gcost (non-scalar)")
            else:
                # PLP side carries a per-stage profile; preserving it
                # wins over a scalar overlay.
                skipped.setdefault(name, []).append("gcost (plp profile preserved)")

        # ``cogen_mode`` — first-class C++ field (Generator.cogen_mode in
        # include/gtopt/generator.hpp; see generator_enums.hpp for the
        # valid values "dispatched" | "must_run").  The plexos2gtopt
        # converter stamps it on cogen units (and can be overridden via
        # --cogen-must-run); plp2gtopt re-emits the same tag so the
        # downstream cogen treatment stays consistent across both
        # converters.  Plain pass-through — the PLEXOS overlay is the
        # authoritative source for cogen classification.
        if "cogen_mode" in plexos_gen:
            cm = plexos_gen["cogen_mode"]
            if isinstance(cm, str) and cm:
                plp_gen["cogen_mode"] = cm
                applied = True

        # Defensive guard: never let a commitment / UC attribute land on
        # a plp Generator — keeps the no-integer invariant.
        for forbidden in _FORBIDDEN_FIELDS:
            if forbidden in plp_gen:
                plp_gen.pop(forbidden, None)
                skipped.setdefault(name, []).append(f"{forbidden} (forbidden)")

        return applied

    @staticmethod
    def _overlay_one_fuel(
        target: dict[str, Any],
        plexos_fuel: dict[str, Any],
        *,
        mode: str = "full",
    ) -> None:
        """Copy allowlisted Fuel fields from ``plexos_fuel`` onto ``target``.

        ``mode="emissions"`` copies only ``heat_content`` and
        ``emission_factors`` (no price, no offtake limits).
        """
        keys = _FUEL_EMISSIONS_FIELDS if mode == "emissions" else _FUEL_OVERLAY_FIELDS
        for key in keys:
            if key in plexos_fuel:
                value = plexos_fuel[key]
                if isinstance(value, list):
                    # Defensive deep copy for nested structures (emission_factors).
                    target[key] = json.loads(json.dumps(value))
                else:
                    target[key] = value


# ---------------------------------------------------------------------------
# Public entry points
# ---------------------------------------------------------------------------


def _warn_double_counted_fuel_cost(
    planning: dict[str, Any], report: OverlayReport
) -> int:
    """Warn about units whose fuel cost is counted twice in ``full`` mode.

    A PLP per-stage ``gcost`` profile already holds the fuel cost; when
    the overlay keeps it and also attaches a priced Fuel, gtopt adds
    ``fuel.price x heat_rate`` on top.  Returns the number of such units.
    """
    system = planning.get("system", {}) or {}
    priced = {
        str(f.get("name")): f.get("price")
        for f in system.get("fuel_array", []) or []
        if isinstance(f, dict)
    }
    kept_profile = {
        name
        for name, fields in report.skipped_fields.items()
        if "gcost (plp profile preserved)" in fields
    }
    doubled = sorted(
        str(g.get("name"))
        for g in system.get("generator_array", []) or []
        if isinstance(g, dict)
        and str(g.get("name")) in kept_profile
        and priced.get(str(g.get("fuel")))
    )
    if doubled:
        logger.warning(
            "PLEXOS overlay (mode full): %d generators keep their PLP gcost "
            "profile AND get a priced fuel, so their fuel cost is counted "
            "twice (e.g. %s); use --plexos-overlay-mode emissions to keep "
            "the PLP costs",
            len(doubled),
            ", ".join(doubled[:5]),
        )
    return len(doubled)


def load_plexos_overlay(path: Path, *, mode: str = "full") -> PlexosOverlay:
    """Load the plexos2gtopt gtopt-JSON case from ``path``.

    ``path`` may be the JSON file or a directory holding it (see
    :func:`_resolve_overlay_path` for the resolution rule).
    """
    json_path = _resolve_overlay_path(path)
    data = load_json(json_path)
    if not isinstance(data, dict):
        raise ValueError(
            f"--plexos-overlay {json_path}: expected a JSON object, "
            f"got {type(data).__name__}"
        )
    return PlexosOverlay(data, json_path, mode=mode)


def apply_plexos_overlay(
    planning: dict[str, Any],
    source_path: Path,
    *,
    report_path: Path | None = None,
    emissions_fallback_path: Path | None = None,
    mode: str = "full",
) -> OverlayReport:
    """Load + apply the PLEXOS overlay onto ``planning`` in place.

    Writes the report JSON to ``report_path`` when given.  Returns the
    in-memory :class:`OverlayReport` so callers can also log / inspect.

    When ``emissions_fallback_path`` is set (typically
    ``scripts/gtopt_shared/data/emissions/cen_chile.json``), the emissions JSON's
    optional ``generator_overrides`` section is consulted AFTER the
    PLEXOS overlay merge: for each PLP-side generator whose name
    appears in the overrides BUT whose post-overlay state still leaves
    the LP under-specified (fuel set without heat_rate, or a non-
    commercial energy source that PLEXOS itself recorded with HR=0),
    the override drops the spurious fuel ref and stamps the canonical
    ``Generator.type`` tag (``thermal:cogen`` /
    ``renewable:geothermal``).  See
    :class:`gtopt_shared.emissions.GeneratorOverride` for the data
    contract.
    """
    overlay = load_plexos_overlay(source_path, mode=mode)
    report = overlay.apply(planning)
    logger.info(
        "PLEXOS overlay (mode %s): %d matched, %d plp-only, %d plexos-only, "
        "%d fuels added, %d fuels reused (source: %s)",
        mode,
        len(report.matched),
        len(report.unmatched_plp_only),
        len(report.unmatched_plexos_only),
        len(report.fuels_added),
        len(report.fuels_reused),
        report.source_path,
    )
    if mode == "full":
        _warn_double_counted_fuel_cost(planning, report)

    # Emissions-file fallback for per-generator metadata the PLEXOS
    # overlay couldn't (or shouldn't) supply.  Applied unconditionally
    # when a path is given — the override is a no-op on every
    # generator that doesn't appear in the file's
    # ``generator_overrides`` section.
    if emissions_fallback_path is not None:
        from gtopt_shared.emissions import (  # noqa: PLC0415
            load_emission_defaults,
        )

        defaults = load_emission_defaults(emissions_fallback_path)
        if defaults.generator_overrides:
            system = planning.setdefault("system", {})
            gens = system.setdefault("generator_array", [])
            applied: list[str] = []
            for gen in gens:
                if not isinstance(gen, dict):
                    continue
                name = str(gen.get("name", "")).strip()
                ov = defaults.override_for_generator(name)
                if ov is None:
                    continue
                current_fuel = gen.get("fuel")
                current_fuel_name = (
                    current_fuel.get("name")
                    if isinstance(current_fuel, dict)
                    else (str(current_fuel) if current_fuel else None)
                )
                if (
                    ov.expected_fuel_match
                    and current_fuel_name
                    and current_fuel_name != ov.expected_fuel_match
                ):
                    continue
                if current_fuel is not None:
                    gen.pop("fuel", None)
                if ov.type_tag:
                    gen["type"] = ov.type_tag
                applied.append(name)
            if applied:
                logger.info(
                    "Emissions fallback: %d generator overrides applied "
                    "(source: %s) — %s",
                    len(applied),
                    emissions_fallback_path,
                    ", ".join(applied[:10]) + (" …" if len(applied) > 10 else ""),
                )
    if report_path is not None:
        report_path.parent.mkdir(parents=True, exist_ok=True)
        with open(report_path, "w", encoding="utf-8") as f:
            json.dump(report.to_dict(), f, indent=2, sort_keys=False)
    return report
