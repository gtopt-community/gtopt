# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Energy and activity units of LEAP data and results, converted to TJ.

LEAP stores every value with a unit chosen by the modeller: energy in any
of its unit tables (TJ, GWh, toe, kBOE, "Miles de millones Kilocalorie"
...), intensities as ``<energy>/<activity unit>`` and activity levels in
physical units (tonnes, m2, pkm) or as shares (``%``).  This module keeps
the conversion explicit: the factors live in ``data/energy_units.json``
(every factor converts one unit to TJ), and every helper either returns a
factor or raises :class:`UnitError` -- never a silent 1.0.
"""

from __future__ import annotations

import json
import re
import unicodedata
from collections.abc import Mapping
from dataclasses import dataclass
from functools import lru_cache
from importlib import resources
from typing import Any

__all__ = [
    "ActivityUnit",
    "UnitError",
    "activity_ratio",
    "energy_factor",
    "TJ_PER_MWH",
    "fold",
    "is_energy_unit",
    "is_share_unit",
    "parse_activity_unit",
    "physical_factor",
    "split_intensity_unit",
]

#: TJ per MWh (1 MWh = 3.6 GJ), used for every electric MWh <-> TJ step.
TJ_PER_MWH = 3.6e-3


class UnitError(ValueError):
    """An energy or activity unit that the tables cannot resolve."""


def fold(text: str) -> str:
    """Case-, accent- and space-insensitive key of a label."""
    norm = unicodedata.normalize("NFKD", str(text))
    norm = "".join(ch for ch in norm if not unicodedata.combining(ch))
    return re.sub(r"\s+", " ", norm).strip().lower()


@lru_cache(maxsize=1)
def _tables() -> tuple[dict[str, float], list[tuple[str, float]]]:
    raw: dict[str, Any] = json.loads(
        resources.files("leap2gtopt")
        .joinpath("data/energy_units.json")
        .read_text(encoding="utf-8")
    )
    energy: dict[str, float] = {}
    for name, entry in raw["energy"].items():
        factor = float(entry["factor"])
        for alias in (name, *entry.get("aliases", [])):
            energy[fold(alias)] = factor
    scales = sorted(
        (
            (fold(k), float(v))
            for k, v in raw["scales"].items()
            if not k.startswith("_")
        ),
        key=lambda kv: -len(kv[0]),
    )
    return energy, scales


def _strip_scale(text: str) -> tuple[float, str]:
    """Split leading scale words (``Thousand``, ``Miles de millones``)."""
    _, scales = _tables()
    key = fold(text)
    factor = 1.0
    changed = True
    while changed:
        changed = False
        for word, value in scales:
            if key == word:
                break
            if key.startswith(word + " "):
                factor *= value
                key = key[len(word) + 1 :].strip()
                key = key.removeprefix("de ").strip()
                changed = True
                break
    return factor, key


def _power_suffix(key: str) -> tuple[float, str]:
    """Trailing ``x 10^6`` / ``*1e3`` multipliers (PELP intensity units)."""
    match = re.search(r"\s*[x*]\s*10\s*\^\s*(-?\d+)\s*$", key)
    if match:
        return 10.0 ** int(match.group(1)), key[: match.start()].strip()
    return 1.0, key


def energy_factor(unit: str) -> float:
    """TJ per one ``unit`` (``"Miles de millones Kilocalorie"`` -> 4.1868)."""
    if unit is None or not str(unit).strip():
        raise UnitError("empty energy unit")
    energy, _ = _tables()
    scale, key = _strip_scale(str(unit))
    power, key = _power_suffix(key)
    if key in energy:
        return scale * power * energy[key]
    # "1000 GJ", "10^3 toe"
    match = re.match(r"^([0-9.eE+-]+)\s+(.+)$", key)
    if match and fold(match.group(2)) in energy:
        return scale * power * float(match.group(1)) * energy[fold(match.group(2))]
    raise UnitError(f"unknown energy unit {unit!r}")


def is_energy_unit(unit: str | None) -> bool:
    """True when ``unit`` is an energy unit of the table."""
    if unit is None:
        return False
    try:
        energy_factor(unit)
    except UnitError:
        return False
    return True


def is_share_unit(unit: str | None) -> bool:
    """``%`` / ``percent`` / ``share`` / ``% Share`` (LEAP activity shares)."""
    if unit is None:
        return False
    key = fold(unit)
    return key in {"%", "percent", "porcentaje", "share"} or (
        key.startswith("% ") or key.startswith("percent ")
    )


@dataclass(frozen=True)
class ActivityUnit:
    """An activity unit split into its scale and its base name."""

    scale: float
    base: str


def parse_activity_unit(unit: str | None) -> ActivityUnit:
    """``"Miles Ton"`` -> (1000, ``"ton"``); ``None`` -> (1, ``""``)."""
    if unit is None or not str(unit).strip():
        return ActivityUnit(1.0, "")
    scale, key = _strip_scale(str(unit))
    power, key = _power_suffix(key)
    key = re.sub(r"\s*\(.*?\)\s*", " ", key).strip()  # "CLP$ (2003)" -> "clp$"
    key = key.replace("$", "").strip()
    aliases = {
        "tonne": "ton",
        "tonnes": "ton",
        "tons": "ton",
        "t": "ton",
        "tonelada": "ton",
        "toneladas": "ton",
        "metric tonne": "ton",
    }
    key = aliases.get(key, key)
    key = re.sub(r"\s+\d{4}$", "", key)  # currency year: "clp 2013" -> "clp"
    return ActivityUnit(scale * power, key)


#: Physical units -> (factor, catalogue key) of ``fuels.json`` ``physical``.
_PHYSICAL = {
    "ton": (1.0, "tonne"),
    "kg": (1e-3, "tonne"),
    "kilogram": (1e-3, "tonne"),
    "kilogramme": (1e-3, "tonne"),
    "m3": (1.0, "m3"),
    "cubic meter": (1.0, "m3"),
    "cubic metre": (1.0, "m3"),
    "liter": (1e-3, "m3"),
    "litre": (1e-3, "m3"),
    "l": (1e-3, "m3"),
    "litro": (1e-3, "m3"),
    "litros": (1e-3, "m3"),
    "kl": (1.0, "m3"),
    "kiloliter": (1.0, "m3"),
    "barrel": (1.0, "barrel"),
    "barrels": (1.0, "barrel"),
    "bbl": (1.0, "barrel"),
}


def physical_factor(unit: str | None, lhv_gj: Mapping[str, float]) -> float:
    """TJ per physical ``unit`` of a fuel whose LHVs [GJ/unit] are given.

    ``"Thousand Liter"`` of diesel with ``{"m3": 36.1}`` -> 0.0361 TJ.
    Raises :class:`UnitError` when the unit is not physical or the fuel
    has no LHV for it.
    """
    act = parse_activity_unit(unit)
    entry = _PHYSICAL.get(act.base)
    if entry is None or entry[1] not in lhv_gj:
        raise UnitError(f"no heating value for {unit!r}")
    factor, key = entry
    return act.scale * factor * lhv_gj[key] * 1e-3


def split_intensity_unit(unit: str | None) -> tuple[float, ActivityUnit]:
    """``"Mcal/Ton"`` -> (TJ per Mcal, activity unit ``ton``)."""
    if unit is None or "/" not in str(unit):
        raise UnitError(f"intensity unit without '/': {unit!r}")
    num, den = str(unit).split("/", 1)
    return energy_factor(num.strip()), parse_activity_unit(den.strip())


def activity_ratio(activity: ActivityUnit, per: ActivityUnit) -> float:
    """Factor turning ``activity`` amounts into ``per`` amounts.

    ``Miles Ton`` activity times a ``Mcal/Ton`` intensity needs 1000.
    Different base names (``m2`` vs ``ton``, ``clp`` 2013 vs 2003) cannot
    be converted: the caller decides (LEAP itself would refuse or treat
    them as the same unit); this function raises :class:`UnitError`.
    """
    if not activity.base or not per.base or activity.base == per.base:
        return activity.scale / per.scale
    raise UnitError(
        f"activity unit {activity.base!r} does not match intensity "
        f"denominator {per.base!r}"
    )
