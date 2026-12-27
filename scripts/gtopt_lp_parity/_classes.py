# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Model classes of the PLP and gtopt phase LPs, as data tables.

Every column and row of an LP is mapped to one *parity class* (a name
both models share, e.g. ``bus_balance``).  The mapping is three tables:

* :data:`COLUMN_CLASSES` -- parity class <- name keys, per dialect;
* :data:`ROW_CLASSES` -- the same for rows that carry a class in their
  name (gtopt);
* :data:`ROW_RULES` -- for rows without one (PLP ``cN``): the parity
  class follows from the classes of the columns in the row.

A *name key* is the LP name with its indices removed: PLP ``g1384_1``
-> ``gN_N``, ``l35fp2_1`` -> ``lNfpN_N``; gtopt
``generator_generation_12_51_26_136`` -> ``generator_generation``.
Table entries are regular expressions matched against the whole key.
To support a new name, add its key to the table; nothing else changes.
"""

from __future__ import annotations

import re
from dataclasses import dataclass
from functools import lru_cache

PLP = "plp"
GTOPT = "gtopt"
DIALECTS = (PLP, GTOPT)


@dataclass(frozen=True)
class ClassDef:
    """One parity class and the name keys that belong to it per dialect."""

    name: str
    plp: tuple[str, ...] = ()
    gtopt: tuple[str, ...] = ()
    note: str = ""
    forbidden: bool = False

    def keys(self, dialect: str) -> tuple[str, ...]:
        """Return the key patterns of *dialect*."""
        return self.plp if dialect == PLP else self.gtopt


@dataclass(frozen=True)
class RowRule:
    """Classify a row from the set of column classes it contains.

    The rule matches when the row has every class of *all_of*, at least
    one of *any_of* (when given) and nothing outside *only* (when given).
    Rules are tried in table order; the first match wins.
    """

    name: str
    all_of: frozenset[str] = frozenset()
    any_of: frozenset[str] = frozenset()
    only: frozenset[str] | None = None

    def matches(self, classes: frozenset[str]) -> bool:
        """Return whether *classes* satisfies the rule."""
        if not self.all_of <= classes:
            return False
        if self.any_of and not self.any_of & classes:
            return False
        return self.only is None or classes <= self.only


# gtopt labels an LP name with the lower-cased class name (``Commitment``,
# ``SimpleCommitment``, ``LineCommitment`` in include/gtopt/*commitment.hpp);
# the snake_case spelling is accepted too.  Every column and row of those
# classes (status, startup, shutdown, logic, gen_upper, min_up_time, ...)
# is a commitment element, binary or relaxed.
_COMMITMENT = r"(?:simple_?|line_?)?commitment_.*"

COLUMN_CLASSES: tuple[ClassDef, ...] = (
    ClassDef(
        "generation",
        plp=("gN_N",),
        gtopt=("generator_generation",),
        note="PLP g = thermal, renewable, failure (unserved) and battery"
        " discharge units; gtopt hydro units are generator_generation too",
    ),
    ClassDef(
        "load",
        gtopt=("demand_load",),
        note="PLP: demand is the bus-balance RHS, unserved energy a failure g",
    ),
    ClassDef("unserved_load", gtopt=("demand_fail",)),
    ClassDef("generation_pmin_slack", gtopt=("generator_unserved",)),
    ClassDef("line_flow_pos", plp=("lNfpN_N",), gtopt=("line_flowp(?:_seg)?",)),
    ClassDef("line_flow_neg", plp=("lNfnN_N",), gtopt=("line_flown(?:_seg)?",)),
    ClassDef("line_loss", gtopt=("line_loss[pn]?(?:_seg)?",)),
    ClassDef("bus_angle", plp=("thN_N",), gtopt=("bus_theta",)),
    ClassDef("turbine_flow", plp=("qgN_N",), gtopt=("turbine_flow",)),
    ClassDef("hydro_spill", plp=("qvN_N",), gtopt=("junction_drain",)),
    ClassDef(
        "waterway_flow",
        gtopt=("waterway_flow",),
        note="PLP has no arc variable: qg/qv enter the downstream balance",
    ),
    ClassDef(
        "inflow",
        plp=("qafN_N",),
        gtopt=("flow_flow",),
        note="PLP: inflow is the RHS of the hydro balance unless qaf exists",
    ),
    ClassDef(
        "reservoir_volume",
        plp=("vfN", "veN"),
        gtopt=("reservoir_(?:energy|sini|eini|efin)",),
        note="PLP: one vf/ve per stage; gtopt: one energy per block + sini",
    ),
    ClassDef("reservoir_extraction", plp=("qeN_N",), gtopt=("reservoir_extraction",)),
    ClassDef("reservoir_spill", plp=("qrbN",), gtopt=("reservoir_drain",)),
    ClassDef("reservoir_spill_volume", plp=("vrbpN", "vrbnN")),
    ClassDef("reservoir_soft_min", plp=("vmhN",), gtopt=("reservoir_soft_emin",)),
    ClassDef(
        "filtration",
        plp=("qfN",),
        note="gtopt: seepage is a waterway_flow tied by a seepage row",
    ),
    ClassDef(
        "irrigation",
        plp=("qxN@N_N", "qxN_N", "l_.*", "m_.*"),
        gtopt=("flowright_.*", "volumeright_.*"),
        note="PLP: extractions qx and the Laja (l_) / Maule (m_) agreements",
    ),
    ClassDef("battery_energy", plp=("socN_N",), gtopt=("battery_energy",)),
    ClassDef("battery_charge", plp=("cenNiN_N",), gtopt=("battery_finp",)),
    ClassDef("battery_discharge", plp=("denN_N",), gtopt=("battery_fout",)),
    ClassDef(
        "battery_stage",
        plp=("tenN",),
        gtopt=("battery_(?:sini|eini|efin)",),
        note="one per battery and stage; PLP ten = charged energy of the"
        " stage, gtopt sini = state at the start of the stage",
    ),
    ClassDef("future_cost", plp=("varphiN",), gtopt=("sddp_alpha",)),
    ClassDef("sddp_elastic", gtopt=("sddp_elastic_.*",)),
    ClassDef(
        "commitment",
        gtopt=(_COMMITMENT,),
        note="commitment elements must not be in an SDDP phase LP",
        forbidden=True,
    ),
)

ROW_CLASSES: tuple[ClassDef, ...] = (
    ClassDef("bus_balance", gtopt=("bus_balance",)),
    ClassDef("kirchhoff", gtopt=("line_theta", "kirchhoff_.*")),
    ClassDef(
        "turbine_conversion",
        gtopt=("turbine_conversion",),
        note="PLP: the efficiency is the qg coefficient of the bus balance",
    ),
    ClassDef("hydro_balance", gtopt=("junction_balance",)),
    ClassDef(
        "reservoir_balance",
        gtopt=("reservoir_energy_balance",),
        note="PLP: per stage (ve, vf); gtopt: one row per block",
    ),
    ClassDef("reservoir_spill_volume"),
    ClassDef("reservoir_soft_min", gtopt=("reservoir_semin_.*",)),
    ClassDef("filtration", gtopt=("reservoirseepage_seepage",)),
    ClassDef("battery_energy_balance", gtopt=("battery_energy_balance",)),
    ClassDef("battery_stage_close", gtopt=("battery_storage_close",)),
    ClassDef("battery_discharge_link", gtopt=("converter_generation",)),
    ClassDef(
        "battery_charge_link",
        gtopt=(
            "converter_demand",
            "battery_charge_source",
            ".*_charge_source_constraint",
        ),
        note="PLP: two rows per charge source; gtopt: converter_demand plus"
        " the native Battery.charge_source rows (or charge-source user"
        " constraints)",
    ),
    ClassDef("battery_power_envelope", gtopt=("converter_power_envelope",)),
    ClassDef("generation_pmin_slack", gtopt=("generator_pmin_soft",)),
    # Cut rows (include/gtopt/sddp_types.hpp): class ``sddp`` with the tags
    # scut, bcut, ecut, share_cut, aperture_cut (optimality) and fcut,
    # frcut, afcut (feasibility); classes ``loaded`` / ``boundary`` with
    # tag ``cut``; mcut (optimality) and plpcut (feasibility) rows carry
    # the class of their state variable (``reservoir_mcut``).
    ClassDef("feasibility_cut", gtopt=("sddp_a?fr?cut.*", ".+_plpcut")),
    ClassDef(
        "optimality_cut",
        gtopt=("sddp_.*cut.*", ".+_mcut", "(?:boundary|loaded)_.*"),
    ),
    ClassDef("irrigation", gtopt=("flowright_.*", "volumeright_.*")),
    ClassDef("user_constraint", gtopt=(".*_constraint",)),
    ClassDef("empty_row", note="a row without any column"),
    ClassDef(
        "commitment",
        gtopt=(_COMMITMENT,),
        note="commitment elements must not be in an SDDP phase LP",
        forbidden=True,
    ),
)

_NETWORK = frozenset({"generation", "turbine_flow", "line_flow_pos", "line_flow_neg"})
_FLOWS = frozenset({"line_flow_pos", "line_flow_neg"})
_BATTERY = frozenset(
    {"battery_energy", "battery_charge", "battery_discharge", "battery_stage"}
)
_HYDRO = frozenset(
    {
        "turbine_flow",
        "hydro_spill",
        "inflow",
        "reservoir_extraction",
        "reservoir_spill",
        "filtration",
        "irrigation",
    }
)

ROW_RULES: tuple[RowRule, ...] = (
    RowRule("empty_row", only=frozenset()),
    RowRule("optimality_cut", all_of=frozenset({"future_cost"})),
    RowRule("kirchhoff", all_of=frozenset({"bus_angle"}), only=_FLOWS | {"bus_angle"}),
    RowRule("bus_balance", any_of=_FLOWS | {"generation"}, only=_NETWORK | {"load"}),
    RowRule(
        "battery_discharge_link",
        all_of=frozenset({"battery_discharge", "generation"}),
        only=frozenset({"battery_discharge", "generation"}),
    ),
    RowRule(
        "battery_charge_link",
        all_of=frozenset({"battery_charge", "generation"}),
        only=frozenset({"battery_charge", "generation"}),
    ),
    RowRule(
        "battery_energy_balance", all_of=frozenset({"battery_energy"}), only=_BATTERY
    ),
    RowRule(
        "battery_stage_close",
        all_of=frozenset({"battery_charge", "battery_stage"}),
        only=frozenset({"battery_charge", "battery_stage"}),
    ),
    RowRule(
        "hydro_balance", all_of=frozenset({"turbine_flow", "hydro_spill"}), only=_HYDRO
    ),
    RowRule("reservoir_spill_volume", all_of=frozenset({"reservoir_spill_volume"})),
    RowRule(
        "reservoir_balance",
        all_of=frozenset({"reservoir_volume"}),
        any_of=frozenset({"reservoir_extraction", "reservoir_spill"}),
        only=frozenset({"reservoir_volume", "reservoir_extraction", "reservoir_spill"}),
    ),
    RowRule(
        "filtration",
        all_of=frozenset({"filtration", "reservoir_volume"}),
        only=frozenset({"filtration", "reservoir_volume"}),
    ),
    RowRule(
        "reservoir_soft_min",
        all_of=frozenset({"reservoir_soft_min", "reservoir_volume"}),
        only=frozenset({"reservoir_soft_min", "reservoir_volume"}),
    ),
    RowRule("irrigation", all_of=frozenset({"irrigation"})),
)

# gtopt element classes (``class_name`` of include/gtopt/*.hpp, plus the
# SDDP row / column classes).  An LP name starts with the lower-cased
# class name (``reservoirseepage_...``) or its snake_case form.  A name of
# one of these classes that no table entry lists is its own class
# (reported on the gtopt side only), never "unclassified".
_GTOPT_CLASS_NAMES: tuple[str, ...] = (
    "AllowancePool",
    "AmmoniaNode",
    "AmmoniaStorage",
    "Battery",
    "Boundary",
    "Bus",
    "Capacitor",
    "CapacityProfile",
    "CarrierConverter",
    "CarrierProcess",
    "CommodityDemand",
    "CommodityNode",
    "CommodityStorage",
    "Contingency",
    "Converter",
    "DecisionVariable",
    "Demand",
    "DemandProfile",
    "Emission",
    "EmissionSource",
    "EmissionZone",
    "Flow",
    "FlowRight",
    "Flowgate",
    "FuelGroup",
    "Fuel",
    "FutureCost",
    "GasCompressor",
    "GasDemand",
    "GasNode",
    "GasPipe",
    "GasSupply",
    "GasTurbine",
    "Generator",
    "GeneratorProfile",
    "HydrogenDemand",
    "HydrogenNode",
    "HydrogenStorage",
    "InertiaProvision",
    "InertiaZone",
    "Junction",
    "Kirchhoff",
    "Line",
    "LngTerminal",
    "Loaded",
    "Plant",
    "Pump",
    "ReserveMarket",
    "ReserveProvision",
    "ReserveZone",
    "Reservoir",
    "ReservoirDischargeLimit",
    "ReservoirProductionFactor",
    "ReservoirSeepage",
    "RiskMeasure",
    "Sddp",
    "ThermalNode",
    "ThermalStorage",
    "Turbine",
    "UserConstraint",
    "UserModel",
    "VolumeRight",
    "Waterway",
)
_CAMEL_RE = re.compile(r"(?<!^)(?=[A-Z])")
GTOPT_ELEMENT_CLASSES: frozenset[str] = frozenset(
    spelling
    for name in _GTOPT_CLASS_NAMES
    for spelling in (name.lower(), _CAMEL_RE.sub("_", name).lower())
)

_DIGITS_RE = re.compile(r"\d+")
# gtopt indices ``_uid_scenario_stage_block``; a ``#N`` suffix is the
# row/column number some dumps append to keep names unique.
_GTOPT_INDEX_RE = re.compile(r"((?:_\d+)*)(?:#\d+)?$")


def name_key(dialect: str, name: str) -> str:
    """Return *name* without its indices (the key the tables match)."""
    if dialect == PLP:
        return _DIGITS_RE.sub("N", name)
    return _GTOPT_INDEX_RE.sub("", name, count=1)


def element_id(dialect: str, name: str) -> str:
    """Return the element index of *name* (its first index).

    A name without an index is its own element (PLP ``m_vmutil``).
    """
    if dialect == PLP:
        match = _DIGITS_RE.search(name)
        return match.group() if match else name
    indices = _GTOPT_INDEX_RE.search(name)
    return indices.group(1).split("_")[1] if indices and indices.group(1) else name


@lru_cache(maxsize=None)
def _compiled(kind: str, dialect: str) -> tuple[tuple[re.Pattern[str], str], ...]:
    table = COLUMN_CLASSES if kind == "column" else ROW_CLASSES
    # forbidden classes first: no other pattern may claim their names
    ordered = sorted(table, key=lambda cls: not cls.forbidden)
    return tuple(
        (re.compile(pattern), cls.name)
        for cls in ordered
        for pattern in cls.keys(dialect)
    )


@lru_cache(maxsize=None)
def classify_key(kind: str, dialect: str, key: str) -> str | None:
    """Return the parity class of a name *key*, ``None`` when unknown.

    *kind* is ``"column"`` or ``"row"``.
    """
    for pattern, name in _compiled(kind, dialect):
        if pattern.fullmatch(key):
            return name
    if dialect == GTOPT:
        parts = key.split("_")
        for size in range(min(3, len(parts) - 1), 0, -1):  # class of <= 3 words
            if "_".join(parts[:size]) in GTOPT_ELEMENT_CLASSES:
                return key
    return None


def classify_signature(classes: frozenset[str]) -> str | None:
    """Return the row class for a set of column classes (see ROW_RULES)."""
    for rule in ROW_RULES:
        if rule.matches(classes):
            return rule.name
    return None


def class_def(kind: str, name: str) -> ClassDef | None:
    """Return the table entry of parity class *name*, if it has one."""
    table = COLUMN_CLASSES if kind == "column" else ROW_CLASSES
    for cls in table:
        if cls.name == name:
            return cls
    return None
