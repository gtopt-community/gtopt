# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read an OSeMOSYS GNU MathProg data file (``utopia.txt`` style).

The data file is parsed with :mod:`amply` (a GNU MathProg / AMPL data
parser).  A MathProg data section does not declare the dimension of its
parameters, so :data:`PARAM_DIMS` declares them as the OSeMOSYS model
(``src/osemosys.txt``) does; the ``default`` of each parameter is the
one the data file states (``param X default V := ...``), else
:data:`MODEL_DEFAULTS`, else 0.
"""

from __future__ import annotations

import re
from collections.abc import Iterable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import amply

#: Index sets of every OSeMOSYS parameter (src/osemosys.txt, v.2017+).
PARAM_DIMS: dict[str, tuple[str, ...]] = {
    "YearSplit": ("TIMESLICE", "YEAR"),
    "DiscountRate": ("REGION",),
    "DiscountRateIdv": ("REGION", "TECHNOLOGY"),
    "OperationalLife": ("REGION", "TECHNOLOGY"),
    "DiscountRateStorage": ("REGION", "STORAGE"),
    "DaySplit": ("DAILYTIMEBRACKET", "YEAR"),
    "Conversionls": ("TIMESLICE", "SEASON"),
    "Conversionld": ("TIMESLICE", "DAYTYPE"),
    "Conversionlh": ("TIMESLICE", "DAILYTIMEBRACKET"),
    "DaysInDayType": ("SEASON", "DAYTYPE", "YEAR"),
    "TradeRoute": ("REGION", "REGION", "FUEL", "YEAR"),
    "DepreciationMethod": ("REGION",),
    "SpecifiedAnnualDemand": ("REGION", "FUEL", "YEAR"),
    "SpecifiedDemandProfile": ("REGION", "FUEL", "TIMESLICE", "YEAR"),
    "AccumulatedAnnualDemand": ("REGION", "FUEL", "YEAR"),
    "CapacityToActivityUnit": ("REGION", "TECHNOLOGY"),
    "CapacityFactor": ("REGION", "TECHNOLOGY", "TIMESLICE", "YEAR"),
    "AvailabilityFactor": ("REGION", "TECHNOLOGY", "YEAR"),
    "ResidualCapacity": ("REGION", "TECHNOLOGY", "YEAR"),
    "InputActivityRatio": (
        "REGION",
        "TECHNOLOGY",
        "FUEL",
        "MODE_OF_OPERATION",
        "YEAR",
    ),
    "OutputActivityRatio": (
        "REGION",
        "TECHNOLOGY",
        "FUEL",
        "MODE_OF_OPERATION",
        "YEAR",
    ),
    "CapitalCost": ("REGION", "TECHNOLOGY", "YEAR"),
    "VariableCost": ("REGION", "TECHNOLOGY", "MODE_OF_OPERATION", "YEAR"),
    "FixedCost": ("REGION", "TECHNOLOGY", "YEAR"),
    "TechnologyToStorage": (
        "REGION",
        "TECHNOLOGY",
        "STORAGE",
        "MODE_OF_OPERATION",
    ),
    "TechnologyFromStorage": (
        "REGION",
        "TECHNOLOGY",
        "STORAGE",
        "MODE_OF_OPERATION",
    ),
    "StorageLevelStart": ("REGION", "STORAGE"),
    "StorageMaxChargeRate": ("REGION", "STORAGE"),
    "StorageMaxDischargeRate": ("REGION", "STORAGE"),
    "MinStorageCharge": ("REGION", "STORAGE", "YEAR"),
    "OperationalLifeStorage": ("REGION", "STORAGE"),
    "CapitalCostStorage": ("REGION", "STORAGE", "YEAR"),
    "ResidualStorageCapacity": ("REGION", "STORAGE", "YEAR"),
    "CapacityOfOneTechnologyUnit": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalAnnualMaxCapacity": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalAnnualMinCapacity": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalAnnualMaxCapacityInvestment": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalAnnualMinCapacityInvestment": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalTechnologyAnnualActivityUpperLimit": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalTechnologyAnnualActivityLowerLimit": ("REGION", "TECHNOLOGY", "YEAR"),
    "TotalTechnologyModelPeriodActivityUpperLimit": ("REGION", "TECHNOLOGY"),
    "TotalTechnologyModelPeriodActivityLowerLimit": ("REGION", "TECHNOLOGY"),
    "ReserveMarginTagTechnology": ("REGION", "TECHNOLOGY", "YEAR"),
    "ReserveMarginTagFuel": ("REGION", "FUEL", "YEAR"),
    "ReserveMargin": ("REGION", "YEAR"),
    "RETagTechnology": ("REGION", "TECHNOLOGY", "YEAR"),
    "RETagFuel": ("REGION", "FUEL", "YEAR"),
    "REMinProductionTarget": ("REGION", "YEAR"),
    "EmissionActivityRatio": (
        "REGION",
        "TECHNOLOGY",
        "EMISSION",
        "MODE_OF_OPERATION",
        "YEAR",
    ),
    "EmissionsPenalty": ("REGION", "EMISSION", "YEAR"),
    "AnnualExogenousEmission": ("REGION", "EMISSION", "YEAR"),
    "AnnualEmissionLimit": ("REGION", "EMISSION", "YEAR"),
    "ModelPeriodExogenousEmission": ("REGION", "EMISSION"),
    "ModelPeriodEmissionLimit": ("REGION", "EMISSION"),
}

#: The defaults the OSeMOSYS model itself gives (used when the data file
#: states none).  -1 means "no limit" for the limit parameters.
MODEL_DEFAULTS: dict[str, float] = {
    "DiscountRate": 0.05,
    "DepreciationMethod": 1.0,
    "OperationalLife": 1.0,
    "CapacityToActivityUnit": 1.0,
    "CapacityFactor": 1.0,
    "AvailabilityFactor": 1.0,
    "TotalAnnualMaxCapacity": -1.0,
    "TotalAnnualMaxCapacityInvestment": -1.0,
    "TotalTechnologyAnnualActivityUpperLimit": -1.0,
    "TotalTechnologyModelPeriodActivityUpperLimit": -1.0,
    "AnnualEmissionLimit": -1.0,
    "ModelPeriodEmissionLimit": -1.0,
}

SETS = (
    "YEAR",
    "TECHNOLOGY",
    "TIMESLICE",
    "FUEL",
    "EMISSION",
    "MODE_OF_OPERATION",
    "REGION",
    "SEASON",
    "DAYTYPE",
    "DAILYTIMEBRACKET",
    "STORAGE",
)

_DEFAULT_RE = re.compile(
    r"^\s*param\s+(\w+)\s+default\s+([-+]?[\d.]+(?:[eE][-+]?\d+)?)", re.M
)


def _key(value: Any) -> Any:
    """Normalise a set element: amply reads ``1990`` as ``1990.0``."""
    if isinstance(value, float) and value.is_integer():
        return int(value)
    return value


def _flatten(data: Any, depth: int, prefix: tuple[Any, ...] = ()) -> Iterable[Any]:
    if depth == 0:
        yield prefix, data
        return
    for k, v in data.items():
        yield from _flatten(v, depth - 1, (*prefix, _key(k)))


@dataclass
class OsemosysData:
    """The sets and parameters of one OSeMOSYS data file."""

    sets: dict[str, list[Any]]
    params: dict[str, dict[tuple[Any, ...], float]]
    defaults: dict[str, float] = field(default_factory=dict)
    source: str = ""

    def get(self, name: str, *index: Any) -> float:
        """Value of ``name[index]`` (the parameter's default when absent)."""
        values = self.params.get(name, {})
        key = tuple(_key(i) for i in index)
        if key in values:
            return float(values[key])
        return self.default(name)

    def default(self, name: str) -> float:
        """Default of parameter ``name``."""
        return self.defaults.get(name, MODEL_DEFAULTS.get(name, 0.0))

    def entries(self, name: str) -> dict[tuple[Any, ...], float]:
        """Explicit (non-default) entries of parameter ``name``."""
        return self.params.get(name, {})

    @property
    def years(self) -> list[int]:
        """The model years, ascending."""
        return sorted(int(y) for y in self.sets["YEAR"])


def _declarations(defaults: dict[str, float]) -> str:
    lines = [f"set {s};" for s in SETS]
    for name, dims in PARAM_DIMS.items():
        dflt = defaults.get(name, MODEL_DEFAULTS.get(name))
        tail = f" default {dflt!r}" if dflt is not None else ""
        lines.append(f"param {name} {{{', '.join(dims)}}}{tail};")
    return "\n".join(lines) + "\n"


def parse_data(text: str, source: str = "") -> OsemosysData:
    """Parse the text of an OSeMOSYS GNU MathProg data file."""
    # Drop the trailing "end;" (amply does not know it).
    body = re.sub(r"^\s*end\s*;\s*$", "", text, flags=re.M)
    defaults = {m.group(1): float(m.group(2)) for m in _DEFAULT_RE.finditer(body)}
    parser = amply.Amply(_declarations(defaults))
    parser.load_string(body)
    sets = {s: [_key(v) for v in (parser[s] or [])] for s in SETS}
    params: dict[str, dict[tuple[Any, ...], float]] = {}
    for name, dims in PARAM_DIMS.items():
        obj = parser.symbols.get(name)
        data = getattr(obj, "data", None)
        if not data:
            continue
        params[name] = {
            key: float(value)
            for key, value in _flatten(data, len(dims))
            if value is not None
        }
    return OsemosysData(sets=sets, params=params, defaults=defaults, source=source)


def read_data(path: str | Path) -> OsemosysData:
    """Read and parse an OSeMOSYS GNU MathProg data file."""
    p = Path(path)
    return parse_data(p.read_text(encoding="utf-8"), source=str(p))
