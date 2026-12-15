# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Neutral in-memory model of a LEAP area (what the readers produce).

The readers (Excel/CSV data tables, results exports) all turn their input
into :class:`LeapData`: a flat list of :class:`DataRecord` (one LEAP
branch x variable x scenario x region with its yearly values or an
expression), the scenario inheritance, the time slices and any LEAP
results found next to the data.  Everything downstream (the demand tree
walk, the gtopt writer, the balance report) works on this model only.

Vocabulary: LEAP's English names and the Spanish names of the Chilean
PELP sheets are folded to one canonical key (:data:`VARIABLES`,
:data:`ROOTS`, :data:`BASE_SCENARIOS`, :data:`ALL_SCENARIOS`).
"""

from __future__ import annotations

from collections.abc import Iterable
from dataclasses import dataclass, field

from leap2gtopt.units import fold

__all__ = [
    "ALL_SCENARIOS",
    "BASE_SCENARIO",
    "BASE_SCENARIOS",
    "ROOTS",
    "VARIABLES",
    "DataRecord",
    "LeapData",
    "ResultRecord",
    "TimeSlice",
    "canonical_root",
    "canonical_variable",
]

#: Canonical name of LEAP's base-year scenario.
BASE_SCENARIO = "Current Accounts"

#: Labels of the base-year scenario.
BASE_SCENARIOS = frozenset(
    fold(s) for s in ("Current Accounts", "Cuentas Actuales", "Cuentas Corrientes")
)
#: Scenario labels meaning "every scenario" (PELP's ``Ambos``, blanks).
ALL_SCENARIOS = frozenset(
    fold(s) for s in ("Ambos", "Both", "All", "All Scenarios", "Todos", "")
)

#: Top-level branches of a LEAP tree -> canonical root key.
ROOTS: dict[str, str] = {
    fold(k): v
    for k, v in {
        "Demand": "demand",
        "Key": "key",
        "Demanda": "demand",
        "Key Assumptions": "key",
        "Key Variables": "key",
        "Supuestos Clave": "key",
        "Variables Clave": "key",
        "Transformation": "transformation",
        "Transformación": "transformation",
        "Resources": "resources",
        "Recursos": "resources",
        "Indicators": "indicators",
        "Indicadores": "indicators",
    }.items()
}

#: LEAP variable names (English and Spanish) -> canonical variable key.
VARIABLES: dict[str, str] = {
    fold(k): v
    for k, v in {
        # demand
        "Activity Level": "activity_level",
        "Nivel de Actividad": "activity_level",
        "Final Energy Intensity": "final_intensity",
        "Energy Intensity": "final_intensity",
        "Intensidad Energética Final": "final_intensity",
        "Intensidad Energetica": "final_intensity",
        "Useful Energy Intensity": "useful_intensity",
        "Intensidad de Energía Útil": "useful_intensity",
        "Efficiency": "efficiency",
        "Eficiencia": "efficiency",
        "Fuel Share": "fuel_share",
        "Participación de la Fuente": "fuel_share",
        "Participación del Combustible": "fuel_share",
        "Total Energy": "total_energy",
        "Final Energy Demand": "total_energy",
        "Energía Total": "total_energy",
        "Load Shape": "load_shape",
        "Forma de Carga": "load_shape",
        # transformation
        "Exogenous Capacity": "exogenous_capacity",
        "Capacidad Exógena": "exogenous_capacity",
        "Process Efficiency": "process_efficiency",
        "Eficiencia del Proceso": "process_efficiency",
        "Maximum Availability": "max_availability",
        "Disponibilidad Máxima": "max_availability",
        "Capital Cost": "capital_cost",
        "Costo de Capital": "capital_cost",
        "Fixed O&M Cost": "fixed_om_cost",
        "Costo Fijo de O&M": "fixed_om_cost",
        "Variable O&M Cost": "variable_om_cost",
        "Costo Variable de O&M": "variable_om_cost",
        "Lifetime": "lifetime",
        "Vida Útil": "lifetime",
        "Merit Order": "merit_order",
        "Orden de Mérito": "merit_order",
        "Feedstock Fuel Share": "feedstock_share",
        "Participación del Insumo": "feedstock_share",
        "Output Share": "output_share",
        # resources
        "Import Cost": "import_cost",
        "Costo de Importación": "import_cost",
        "Indigenous Cost": "indigenous_cost",
        "Costo Local": "indigenous_cost",
        "Export Cost": "export_cost",
        "Export Benefit": "export_cost",
        "Base Year Reserves": "reserves",
        "Yield": "resource_yield",
    }.items()
}


def canonical_variable(name: str | None) -> str | None:
    """Canonical key of a LEAP variable name (``None`` when unknown)."""
    if name is None:
        return None
    return VARIABLES.get(fold(name))


def canonical_root(name: str | None) -> str | None:
    """Canonical key of a top-level branch name (``None`` when unknown)."""
    if name is None:
        return None
    return ROOTS.get(fold(name))


@dataclass
class DataRecord:
    """One LEAP data entry: branch x variable x scenario x region.

    ``branch`` is the full path below the root (the root is ``root``);
    for the PELP layout the fuel column becomes the last path element.
    ``scenario`` is ``None`` for "every scenario".  ``values`` maps a year
    to a number; ``expression`` is the raw LEAP expression when the
    source carries expressions instead of yearly values.
    """

    root: str
    branch: tuple[str, ...]
    variable: str
    raw_variable: str
    unit: str | None = None
    scenario: str | None = None
    region: str | None = None
    values: dict[int, float] = field(default_factory=dict)
    expression: str | None = None
    source: str = ""

    @property
    def path(self) -> str:
        """Backslash-joined path, LEAP style (``Demand\\Industry\\...``)."""
        return "\\".join((self.root, *self.branch))


@dataclass(frozen=True)
class TimeSlice:
    """A LEAP time slice: name and its hours per year."""

    name: str
    hours: float


@dataclass
class ResultRecord:
    """One value of a LEAP results export (validation target)."""

    variable: str
    scenario: str | None
    branch: str
    unit: str
    dimension: str
    item: str
    year: int
    value: float
    filters: str = ""
    source: str = ""


@dataclass
class LeapData:
    """Everything a reader extracted from a LEAP area or its exports."""

    records: list[DataRecord] = field(default_factory=list)
    scenario_parents: dict[str, str | None] = field(default_factory=dict)
    slices: list[TimeSlice] = field(default_factory=list)
    results: list[ResultRecord] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)

    def extend(self, other: LeapData) -> None:
        """Merge another reader's output into this one."""
        self.records.extend(other.records)
        for name, parent in other.scenario_parents.items():
            self.scenario_parents.setdefault(name, parent)
        if other.slices and not self.slices:
            self.slices = list(other.slices)
        self.results.extend(other.results)
        self.notes.extend(other.notes)

    def scenarios(self) -> list[str]:
        """Named scenarios (base and 'every scenario' excluded), sorted."""
        names = set(self.scenario_parents)
        names.update(r.scenario for r in self.records if r.scenario is not None)
        return sorted(n for n in names if fold(n) not in BASE_SCENARIOS)

    def years(self) -> list[int]:
        """Every year with a value in any record."""
        out: set[int] = set()
        for rec in self.records:
            out.update(rec.values)
        return sorted(out)

    def chain(self, scenario: str | None) -> list[str]:
        """Scenario inheritance chain, most specific first, base last."""
        out: list[str] = []
        current = scenario
        seen: set[str] = set()
        while current is not None and fold(current) not in BASE_SCENARIOS:
            if current in seen:
                raise ValueError(f"scenario inheritance cycle at {current!r}")
            seen.add(current)
            out.append(current)
            current = self.scenario_parents.get(current)
        return out


def records_of(records: Iterable[DataRecord], root: str) -> list[DataRecord]:
    """Records under one canonical root."""
    return [r for r in records if r.root == root]
