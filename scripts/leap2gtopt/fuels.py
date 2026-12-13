# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""LEAP fuel names -> canonical fuels -> gtopt carrier routes.

The catalogue is ``data/fuels.json``.  A user map (``--fuel-map``, a JSON
object ``{"<LEAP name>": "<canonical key>"}``) is applied first, so a
model with its own fuel names never needs a code change.
"""

from __future__ import annotations

import json
from collections.abc import Mapping
from dataclasses import dataclass, field, replace
from functools import lru_cache
from importlib import resources
from pathlib import Path
from typing import Any

from leap2gtopt.units import fold

__all__ = ["ROUTES", "Fuel", "FuelCatalog", "load_catalog"]

#: gtopt element families a fuel can map to on master.
ROUTES = ("electric", "gas", "hydrogen", "heat", "pending")


@dataclass(frozen=True)
class Fuel:
    """One canonical fuel of the catalogue."""

    key: str
    route: str
    bne: str | None = None
    physical: Mapping[str, float] = field(default_factory=dict)


class FuelCatalog:
    """Resolves LEAP fuel labels to :class:`Fuel` entries."""

    def __init__(
        self, raw: Mapping[str, Any], user_map: Mapping[str, Any] | None = None
    ) -> None:
        self.fuels: dict[str, Fuel] = {}
        self._alias: dict[str, str] = {}
        for entry in raw["fuels"]:
            fuel = Fuel(
                key=entry["key"],
                route=entry["route"],
                bne=entry.get("bne"),
                physical=dict(entry.get("physical", {})),
            )
            if fuel.route not in ROUTES:
                raise ValueError(f"fuel {fuel.key}: unknown route {fuel.route!r}")
            self.fuels[fuel.key] = fuel
            for alias in (fuel.key, *entry.get("aliases", [])):
                self._alias[fold(alias)] = fuel.key
        self._tech: dict[str, str] = {
            fold(k): v for k, v in raw.get("technology_aliases", {}).items()
        }
        self._user: dict[str, str] = {}
        for name, value in (user_map or {}).items():
            self._add_user(name, value)

    def _add_user(self, name: str, value: str | Mapping[str, Any]) -> None:
        """``"label": "fuel_key"`` or ``"label": {"fuel": key, "physical": {...}}``.

        ``physical`` overrides the heating values [GJ per unit] of the fuel,
        e.g. the values of the LEAP area's own fuel table.
        """
        spec: dict[str, Any] = (
            {"fuel": value} if isinstance(value, str) else dict(value)
        )
        key: str | None = spec.get("fuel")
        if key is None:
            found = self.resolve(name)
            key = found.key if found else None
        if key not in self.fuels:
            raise ValueError(f"--fuel-map: {name!r} -> unknown fuel {key!r}")
        self._user[fold(name)] = key
        extra: dict[str, Any] = dict(spec.get("physical") or {})
        if extra:
            fuel = self.fuels[key]
            physical = {**fuel.physical, **{k: float(v) for k, v in extra.items()}}
            self.fuels[key] = replace(fuel, physical=physical)

    def resolve(self, label: str | None) -> Fuel | None:
        """The fuel of a LEAP label, or ``None`` when it is unknown."""
        if label is None:
            return None
        key = fold(label)
        for table in (self._user, self._alias, self._tech):
            if key in table:
                return self.fuels[table[key]]
        return None

    def is_technology_alias(self, label: str) -> bool:
        """True when ``label`` is a vehicle/device name mapped to a fuel."""
        key = fold(label)
        return key in self._tech and key not in self._user and key not in self._alias

    def by_route(self, route: str) -> list[Fuel]:
        """All catalogue fuels of one route."""
        return [f for f in self.fuels.values() if f.route == route]


@lru_cache(maxsize=1)
def _builtin() -> dict[str, Any]:
    text = resources.files("leap2gtopt").joinpath("data/fuels.json").read_text("utf-8")
    data: dict[str, Any] = json.loads(text)
    return data


def load_catalog(fuel_map: Path | Mapping[str, Any] | None = None) -> FuelCatalog:
    """The built-in catalogue plus an optional user map (path or dict)."""
    user: Mapping[str, Any] | None
    if isinstance(fuel_map, Path):
        user = json.loads(fuel_map.read_text(encoding="utf-8"))
    else:
        user = fuel_map
    return FuelCatalog(_builtin(), user)
