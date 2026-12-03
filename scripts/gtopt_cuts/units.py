# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cut-file units through the strict SI catalog.

Every unit string of a cut manifest is a catalog expression
(``share/gtopt/units_catalog.json``, :mod:`gtopt_shared.units`): symbols
are case-sensitive (``kWh``, never ``KWh``), conversions are checked for
dimension, and the factors are bit-identical to the C++ side
(``unit_conversion`` in ``source/cut_audit.cpp`` uses ``UnitCatalog``).
"""

from __future__ import annotations

from gtopt_shared import units as _catalog

#: Placeholder of a state whose physical unit gtopt does not know.
UNKNOWN_UNIT = "unknown"


class UnitError(ValueError):
    """Unknown symbol or incompatible dimensions."""


def unit_conversion(src: str, dst: str) -> float:
    """Factor ``f`` with ``x_dst = x_src * f`` (strict catalog)."""
    try:
        return _catalog.conversion_factor(src, dst, _catalog.UnitMode.STRICT)
    except _catalog.UnitError as exc:
        raise UnitError(f"units '{src}' -> '{dst}': {exc}") from exc


def validate_unit(symbol: str) -> None:
    """Raise :class:`UnitError` unless @symbol is a strict catalog expression.

    ``unknown`` (a state gtopt has no unit for) is accepted.
    """
    if symbol == UNKNOWN_UNIT:
        return
    try:
        _catalog.parse_unit(symbol, _catalog.UnitMode.STRICT)
    except _catalog.UnitError as exc:
        raise UnitError(f"unit '{symbol}': {exc}") from exc


def state_unit(cls: str, attribute: str = "efin") -> str:
    """Physical unit of a gtopt state (``hm3`` storage, ``MWh`` battery)."""
    if attribute != "efin":
        return UNKNOWN_UNIT
    if cls == "Battery":
        return "MWh"
    if cls == "LngTerminal":
        return UNKNOWN_UNIT
    return "hm3"
