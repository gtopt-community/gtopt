# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Auto-detect generator technology from PLP type and central name.

PLP classifies generators into broad categories (termica, pasada,
embalse, serie, bateria, falla).  The ``pasada`` and ``termica``
categories are catch-all buckets that include solar, wind, geothermal,
biomass, and other technologies.  This module refines those types by
analysing the central name for technology-specific keywords and
explicit overrides (user-provided or from ``centipo.csv``).

Note: profile presence (``plpmance.dat``) is NOT used as a type
indicator — all pasada centrals have profiles.

Usage::

    from plp2gtopt.tech_detect import detect_technology, load_overrides

    # Auto-detect from PLP type + name
    tech = detect_technology("pasada", "SolarAlmeyda")  # → "solar"
    tech = detect_technology("pasada", "ParqueEolico")  # → "wind"
    tech = detect_technology("termica", "GeotermicaCerro")  # → "geothermal"
    tech = detect_technology("embalse", "RAPEL")  # → "hydro_reservoir"

    # Override specific centrals
    overrides = load_overrides("SolarAlmeyda=solar,Canela=wind")
"""

from __future__ import annotations

import csv
import logging
import os
import re
from typing import Any

from gtopt_shared.element_options import parse_name_value, split_names

log = logging.getLogger(__name__)

# ---------------------------------------------------------------------------
# PLP type → gtopt base type mapping
# ---------------------------------------------------------------------------

_PLP_BASE_TYPE: dict[str, str] = {
    "embalse": "hydro_reservoir",
    "serie": "hydro_ror",
    "pasada": "hydro_ror",
    "termica": "thermal",
    "bateria": "battery",
    "falla": "curtailment",
}


def is_hydro_plp_type(plp_type: str) -> bool:
    """True for the PLP hydro central types (``embalse``/``serie``/``pasada``).

    Classification by the SOURCE type only (no name heuristics): it
    decides whether a central's ``Pmin`` is a hydro downstream /
    ecological minimum flow (kept) or a thermal floor (see
    :mod:`plp2gtopt.pmin_policy`).
    """
    return _PLP_BASE_TYPE.get(str(plp_type).lower(), "").startswith("hydro")


# ---------------------------------------------------------------------------
# Name-based keyword patterns (case-insensitive)
#
# Each entry is (compiled_regex, technology_type).
# Order matters: first match wins.  More specific patterns come first.
# ---------------------------------------------------------------------------

_NAME_PATTERNS: list[tuple[re.Pattern[str], str]] = [
    # Solar
    (
        re.compile(
            r"solar|fotovolt|[\b_]pv[\b_]|[\b_]fv[\b_]|^pv[_]|^fv[_]|_fv$|_pv$",
            re.IGNORECASE,
        ),
        "solar",
    ),
    # Wind
    (
        re.compile(
            r"eolic|eol[_\s]|wind|parque.*eol|[\b_]eo[\b_]|_eo$",
            re.IGNORECASE,
        ),
        "wind",
    ),
    # Geothermal
    (re.compile(r"geoterm|geotherm", re.IGNORECASE), "geothermal"),
    # Biomass / biogas
    (re.compile(r"biomas|biogas|bioenerg", re.IGNORECASE), "biomass"),
    # Diesel / fuel oil
    (re.compile(r"diesel|gasoil|fuel\s*oil", re.IGNORECASE), "diesel"),
    # Natural gas / combined cycle / open cycle
    (
        re.compile(
            r"gnl[_\b]|^gnl$|gas\s*nat|ccombinado|ciclo\s*comb|turbogas",
            re.IGNORECASE,
        ),
        "gas",
    ),
    # Coal
    (re.compile(r"carbon|coal|carbo\b", re.IGNORECASE), "coal"),
    # Nuclear
    (re.compile(r"nuclear|nucleo", re.IGNORECASE), "nuclear"),
    # Concentrated solar power (CSP)
    (re.compile(r"csp|concentr.*solar|torre\s*solar", re.IGNORECASE), "csp"),
    # Small hydro / mini hydro
    (re.compile(r"mini.*hidr|micro.*hidr|pch\b", re.IGNORECASE), "hydro_small"),
    # Pumped hydro storage
    (re.compile(r"bomb|pump.*stor|reversib", re.IGNORECASE), "hydro_pumped"),
    # Generic hydro (for pasada names that are truly run-of-river)
    (re.compile(r"hidr|hydro|agua|rio\b|river", re.IGNORECASE), "hydro_ror"),
]


# ---------------------------------------------------------------------------
# Fuel tokens in CEN/PLP unit names
#
# CEN names a thermal unit ``<PLANT>-<CONFIG>_<FUEL>[_<TRANCHE>]``:
# ``NEHUENCO_1-FA_GN_C`` (natural gas, tranche C), ``…-TG+TV_GNL_A`` (LNG),
# ``…-TG+TV_DIE`` (diesel).  The fuel is a whole ``_`` / ``-`` / space
# separated token, which the substring patterns above cannot see (``GN``
# is too short to match as a substring).  A token match is authoritative
# for a ``termica`` unit: it names the fuel it burns.
# ---------------------------------------------------------------------------

_FUEL_TOKEN_TECH: dict[str, str] = {
    "GN": "gas",
    "GNL": "gas",
    "DIE": "diesel",
    "DIESEL": "diesel",
    "FO": "diesel",  # fuel oil: liquid fossil, grouped with diesel (TFO)
    "FO6": "diesel",
    "IFO": "diesel",
    "HFO": "diesel",
    "CARBON": "coal",
}

#: Fossil tokens with no dedicated technology (they stay ``thermal``) but
#: that still prove the unit burns fuel.
_FOSSIL_ONLY_TOKENS: frozenset[str] = frozenset({"GLP", "PETCOKE"})

_TOKEN_SPLIT = re.compile(r"[_\-\s+]+")


def _name_tokens(central_name: str) -> list[str]:
    """Upper-case tokens of ``central_name`` split on ``_``, ``-``, ``+``, space."""
    return [t for t in _TOKEN_SPLIT.split(central_name.upper()) if t]


def fuel_token_technology(central_name: str) -> str | None:
    """Technology named by a fuel token of ``central_name`` (last one wins).

    Returns ``"gas"`` / ``"diesel"`` / ``"coal"`` for a recognised fuel
    token, ``None`` when the name carries none.
    """
    for tok in reversed(_name_tokens(central_name)):
        tech = _FUEL_TOKEN_TECH.get(tok)
        if tech is not None:
            return tech
    return None


def has_fossil_fuel_token(central_name: str) -> bool:
    """True when ``central_name`` carries a fossil-fuel token (GN, DIE, ...)."""
    return any(
        tok in _FUEL_TOKEN_TECH or tok in _FOSSIL_ONLY_TOKENS
        for tok in _name_tokens(central_name)
    )


_SUSPECT_TYPES = frozenset({"solar", "wind"})


def suspect_technology(
    plp_type: str,
    central_name: str,
) -> str | None:
    """Return suspected technology if the name matches solar/wind patterns.

    Only checks ambiguous PLP types (termica, pasada).  Returns ``None``
    when no solar/wind pattern matches.
    """
    if plp_type not in ("termica", "pasada"):
        return None
    for pattern, tech in _NAME_PATTERNS:
        if tech in _SUSPECT_TYPES and pattern.search(central_name):
            return tech
    return None


def detect_technology(
    plp_type: str,
    central_name: str,
    *,
    overrides: dict[str, str] | None = None,
    auto_detect: bool = True,
) -> str:
    """Determine the generator technology type.

    Resolution order:
    1. Explicit override (if ``central_name`` is in *overrides*).
    2. ``centipo.csv`` overrides (loaded into *overrides* by the caller).
    3. Fuel token of a ``termica`` name (``_GN_``, ``_GNL_``, ``_DIE``, …)
       if *auto_detect* is True.
    4. Name-based keyword detection (if *auto_detect* is True).
    5. PLP base-type mapping.

    Args:
        plp_type: PLP type string (e.g. "termica", "pasada").
        central_name: Name of the central from plpcnfce.dat.
        overrides: Optional {name: type} dict for explicit assignments.
            This includes both user ``--tech-overrides`` and any entries
            loaded from ``centipo.csv``.
        auto_detect: If True, try name-based keyword detection.

    Returns:
        A refined technology string (e.g. "solar", "wind", "thermal").
    """
    # 1. Explicit override (user + centipo.csv)
    if overrides and central_name in overrides:
        return overrides[central_name]

    # 2. Fuel token of a thermal unit name (``…_GN_C``, ``…_DIE``)
    if auto_detect and plp_type == "termica":
        fuel_tech = fuel_token_technology(central_name)
        if fuel_tech is not None:
            return fuel_tech

    # 3. Name-based detection (only for ambiguous PLP types).  A PLP
    #    ``termica`` has no water balance (no inflow, no hydraulic links),
    #    so a hydro keyword in its name never makes it a hydro plant: the
    #    hydro patterns are greedy substrings (``AGUAFRESCA`` and
    #    ``ENAP_ACONCAGUA`` -> "agua", ``SAN_GREGORIO`` -> "rio") and
    #    ``hydro_*`` maps back to the PLP serie / embalse categories.  They
    #    apply to pasada only; a zero-cost small termica is still labelled
    #    ``renewable:hydro`` by the ``CentralWriter`` fallback.
    if auto_detect and plp_type in ("termica", "pasada"):
        for pattern, tech in _NAME_PATTERNS:
            if plp_type == "termica" and tech.startswith("hydro"):
                continue
            if pattern.search(central_name):
                return tech

    # 4. PLP base type
    return _PLP_BASE_TYPE.get(plp_type, plp_type)


# ---------------------------------------------------------------------------
# centipo.csv reader (PLP's own technology override file)
# ---------------------------------------------------------------------------

# PLP centipo.csv label → gtopt technology mapping.
#
# The authoritative CEN ``centipo.csv`` uses the ``Tipo_T`` codes below
# (T?? = thermal by fuel, P?? = renewable park, etc.).  Mapping these is
# what makes coal/gas/diesel/biomass/solar/wind classification data-driven
# instead of name-pattern guesswork.  Legacy single-letter / 3-char codes
# are kept for older fixtures.
_CENTIPO_LABEL_MAP: dict[str, str] = {
    # --- CEN Tipo_T codes (authoritative) ---
    "TCA": "coal",  # Termo Carbón
    "TGN": "gas",  # Termo Gas Natural
    "TDI": "diesel",  # Termo Diésel
    "TFO": "diesel",  # Termo Fuel-Oil (liquid fossil, grouped with diesel)
    "TBM": "biomass",  # Termo Biomasa
    "TBG": "biomass",  # Termo Biogás
    "TPC": "thermal",  # Termo Petcoke (rare)
    "TCO": "thermal",  # Termo Coke (rare)
    "PFV": "solar",  # Planta FotoVoltaica
    "CSP": "csp",  # Concentrated Solar Power
    "PE": "wind",  # Parque Eólico
    "GEO": "geothermal",  # Geotérmica
    "HP": "hydro_ror",  # Hidro Pasada
    "RSA": "battery",  # battery charging side (BAT_*_LOAD)
    # --- Legacy single-letter codes ---
    "E": "hydro_reservoir",
    "A": "hydro_reservoir",
    "S": "hydro_ror",
    "R": "hydro_ror",
    "P": "hydro_ror",
    "T": "thermal",
    "B": "battery",
    "F": "curtailment",
    "M": "modular",
    # --- Legacy 3-char labels ---
    "SOL": "solar",
    "FV": "solar",
    "EO": "wind",
    "EOL": "wind",
    "BIO": "biomass",
    "GNL": "gas",
    "CAR": "coal",
    "DIE": "diesel",
    "NUC": "nuclear",
    "HID": "hydro_ror",
    "MIN": "hydro_small",
    "BOM": "hydro_pumped",
}


def load_centipo_csv(input_dir: str | os.PathLike[str]) -> dict[str, str]:
    """Read PLP's ``centipo.csv`` file if present.

    Returns a {central_name: technology} dict.  Two formats are accepted::

        # header line (skipped)
        Central,Tipo_T          # comma-separated (authoritative CEN export)
        GUACOLDA_1,TCA

        CentralName  Label      # legacy whitespace-separated

    Where the label/Tipo_T code is mapped to a technology string via
    ``_CENTIPO_LABEL_MAP``.
    """
    from pathlib import Path  # noqa: PLC0415

    from .compressed_open import compressed_open, find_compressed_path

    centipo_resolved = find_compressed_path(Path(input_dir) / "centipo.csv")
    if centipo_resolved is None:
        return {}

    result: dict[str, str] = {}
    try:
        with compressed_open(
            centipo_resolved, encoding="latin-1", errors="strict"
        ) as f:
            # Skip header
            next(f, None)
            for line in f:
                line = line.strip()
                if not line or line.startswith("#"):
                    continue
                # CEN export is comma-separated; legacy fixtures use
                # whitespace.  Pick the delimiter present on the line.
                parts = next(csv.reader([line])) if "," in line else line.split()
                if len(parts) >= 2:
                    name = parts[0].strip().strip("'\"")
                    label = parts[1].strip().strip("'\"").upper()
                    tech = _CENTIPO_LABEL_MAP.get(label, label.lower())
                    result[name] = tech
    except OSError as exc:
        log.warning("failed to read centipo.csv: %s", exc)

    if result:
        log.info("loaded %d type overrides from centipo.csv", len(result))

    return result


def load_overrides(spec: str | None) -> dict[str, str]:
    """Parse a comma-separated ``NAME=TYPE`` specification.

    Example: ``"SolarAlmeyda=solar,Canela=wind"`` (the old
    ``NAME:TYPE`` spelling is still read, with a deprecation warning)
    returns ``{"SolarAlmeyda": "solar", "Canela": "wind"}``.

    If *spec* is a file path (ends with ``.json`` or ``.csv``), reads
    overrides from that file instead.
    """
    if not spec:
        return {}

    # Check if it's a file path
    if spec.endswith(".json"):
        return _load_json_overrides(spec)
    if spec.endswith(".csv"):
        return _load_csv_overrides(spec)

    # Inline spec: NAME=TYPE (NAME:TYPE deprecated); a malformed token is
    # skipped with a warning, as before.
    result: dict[str, str] = {}
    for token in split_names(spec):
        try:
            name, tech = parse_name_value(
                token, option="--tech-overrides", legacy_colon=True
            )
        except ValueError:
            log.warning("invalid override token '%s' (expected NAME=TYPE)", token)
            continue
        result[name] = tech
    return result


def _load_json_overrides(path: str) -> dict[str, str]:
    """Load overrides from a JSON file (dict or list of {name, type})."""
    import json  # noqa: PLC0415

    with open(path, encoding="utf-8") as f:
        data = json.load(f)

    if isinstance(data, dict):
        return {str(k): str(v) for k, v in data.items()}
    if isinstance(data, list):
        return {
            str(item["name"]): str(item["type"])
            for item in data
            if "name" in item and "type" in item
        }
    return {}


def _load_csv_overrides(path: str) -> dict[str, str]:
    """Load overrides from a CSV file (name,type columns)."""
    result: dict[str, str] = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            parts = next(csv.reader([line]))
            if len(parts) >= 2:
                result[parts[0].strip()] = parts[1].strip()
    return result


# ---------------------------------------------------------------------------
# Bulk application
# ---------------------------------------------------------------------------


def classify_generators(
    centrals: list[dict[str, Any]],
    *,
    overrides: dict[str, str] | None = None,
    auto_detect: bool = True,
) -> dict[str, str]:
    """Classify all centrals and return a {name: technology} mapping.

    Also logs a summary of the detected types.
    """
    result: dict[str, str] = {}
    type_counts: dict[str, int] = {}

    for central in centrals:
        name = central.get("name", "")
        plp_type = central.get("type", "unknown")
        tech = detect_technology(
            plp_type, name, overrides=overrides, auto_detect=auto_detect
        )
        result[name] = tech
        type_counts[tech] = type_counts.get(tech, 0) + 1

    for tech, count in sorted(type_counts.items(), key=lambda x: -x[1]):
        log.info("  technology: %-20s %d generator(s)", tech, count)

    return result


def available_types() -> list[str]:
    """Return the list of all known technology type strings."""
    base = sorted(set(_PLP_BASE_TYPE.values()))
    pattern_types = sorted({tech for _, tech in _NAME_PATTERNS})
    return sorted(set(base + pattern_types))
