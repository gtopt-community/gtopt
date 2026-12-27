# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Validation checks for gtopt PAMPL / TAMPL constraint files.

Each check function returns a list of :class:`Finding` objects describing
any issues found.  The :func:`run_all_checks` orchestrator calls every
enabled check and returns the combined list.
"""

from __future__ import annotations

import re
from dataclasses import dataclass, field
from enum import Enum
from typing import Callable

from gtopt_check_pampl._limits import find_limit_issues


# ── Severity / Finding ──────────────────────────────────────────────────────


class Severity(Enum):
    """Finding severity levels."""

    CRITICAL = "CRITICAL"
    WARNING = "WARNING"
    NOTE = "NOTE"


@dataclass
class Finding:
    """A single validation finding."""

    check_id: str
    severity: Severity
    message: str
    action: str = ""
    line: int | None = None
    file: str = ""


# ── Known gtopt element types and LP variables ──────────────────────────────

# Kept in sync with `register_ampl_iter` calls in
# source/ampl_dispatch_registry.cpp — every class registered there must
# appear here so PAMPL element references resolve.  The CI gate
# `scripts/gtopt_shared/tests/test_ampl_dispatch_consistency.py` (via
# `tools/check_ampl_dispatch.py`) fails when the two drift.
ELEMENT_TYPES = {
    "allowance_pool",
    "ammonia_node",
    "ammonia_storage",
    "battery",
    "bus",
    "capacitor",
    "carrier_converter",
    "carrier_process",
    "coal_demand",
    "coal_generator_link",
    "coal_node",
    "coal_route",
    "coal_stockpile",
    "coal_supply",
    "commitment",
    "commodity_demand",
    "commodity_node",
    "commodity_storage",
    "converter",
    "decision_variable",
    "demand",
    "diesel_demand",
    "diesel_generator_link",
    "diesel_node",
    "diesel_route",
    "diesel_supply",
    "diesel_tank",
    "emission_source",
    "emission_zone",
    "firewood_demand",
    "firewood_generator_link",
    "firewood_node",
    "firewood_supply",
    "flow",
    "flow_right",
    "flowgate",
    "fuel",
    "fuel_group",
    "fuel_oil_demand",
    "fuel_oil_generator_link",
    "fuel_oil_node",
    "fuel_oil_route",
    "fuel_oil_supply",
    "fuel_oil_tank",
    "gas_compressor",
    "gas_demand",
    "gas_node",
    "gas_pipe",
    "gas_supply",
    "gas_turbine",
    "generator",
    "hydrogen_demand",
    "hydrogen_node",
    "hydrogen_storage",
    "inertia_provision",
    "inertia_zone",
    "junction",
    "kerosene_demand",
    "kerosene_node",
    "kerosene_supply",
    "line",
    "line_commitment",
    "lng_terminal",
    "lpg_demand",
    "lpg_node",
    "lpg_supply",
    "reliability_zone",
    "operating_map",
    "operation_table",
    "reserve_provision",
    "reserve_zone",
    "reservoir",
    "reservoir_discharge_limit",
    "seepage",
    "simple_commitment",
    "thermal_demand",
    "thermal_node",
    "thermal_storage",
    "turbine",
    "user_constraint",
    "volume_right",
    "waterway",
}

LP_VARIABLES = {
    "generation",
    "load",
    "fail",
    "flow",
    "flowp",
    "theta",
    "energy",
    "charge",
    "discharge",
    "volume",
    "spill",
    "capacity",
    "capainst",
    "expmod",
    # Converter charge/discharge mode binary (Battery.mode_binary)
    "mode",
    # CarrierProcess activity per mode of operation
    "activity",
    "activity_2",
    "activity_3",
    "activity_4",
    "activity_5",
    "activity_6",
    "activity_7",
    "activity_8",
    "pmax",
    "lmax",
    # controllable phase-shifting transformer angle (Line, degrees)
    "phase_shift_angle",
    # LinDistFlow squared bus voltage (Bus) and reactive output (Generator)
    "vsq",
    "qgen",
    # gas network / LNG terminal (GasNode.pi, GasPipe line pack,
    # GasCompressor fuel/power, GasTurbine/LngTerminal fuel draw,
    # GasDemand served gas, LngTerminal delivery)
    "pi",
    "flow_in",
    "flow_out",
    "linepack",
    "fuel",
    "power",
    "served",
    "delivery",
    "diversion",
    "spot",
    "regas",
    "flare",
    # Every column name registered via `add_ampl_variable` in source/ and
    # include/gtopt/ (storage state, reserves, commitment, emissions,
    # gas / LNG, user models).  Gate: tests/test_check_pampl_registry.py.
    "auction",
    "bypass",
    "capacost",
    "dn",
    "drain",
    "efin",
    "eini",
    "emissions",
    "extraction",
    "forfeit",
    "free_allocation",
    "input",
    "offtake",
    "prov",
    "req",
    # reliability_zone (reliability_mode = radial_flow)
    "eens",
    "saidi",
    "saifi",
    "saving",
    "shutdown",
    "slack_neg",
    "soft_emin",
    "startup",
    "status",
    "throughput",
    "up",
    "value",
    "value_in",
    "loss",
    "slack",
    "slack_pos",
    # Aliases documented in include/gtopt/constraint_expr.hpp
    "angle",
    "dn_provision",
    "dn_requirement",
    "down",
    "dprovision",
    "drequirement",
    "flown",
    "fout",
    "lossn",
    "lossp",
    "seepage",
    "up_provision",
    "up_requirement",
    "uprovision",
    "urequirement",
    "filtration",
}

# Filter-key schema of `sum(class(all : key ...))`, kept equal to
# `register_ampl_filter_key_schemas` in source/ampl_dispatch_registry.cpp
# and to the docs/user-constraints.md §5 metadata table (gate:
# tests/test_filter_keys.py).  A predicate on any other key is a build
# error in gtopt.
_TYPE_ONLY = frozenset({"type"})
_GAS_NODE_REF = frozenset({"type", "gas_node"})
FILTER_KEYS: dict[str, frozenset[str]] = {
    "generator": frozenset({"type", "bus", "fuel"}),
    "demand": frozenset({"type", "bus"}),
    "line": frozenset({"type", "bus_a", "bus_b"}),
    "battery": _TYPE_ONLY,
    "bus": _TYPE_ONLY,
    "gas_node": _TYPE_ONLY,
    "gas_supply": _GAS_NODE_REF,
    "gas_demand": _GAS_NODE_REF,
    "gas_pipe": frozenset({"type", "gas_node_a", "gas_node_b"}),
    "gas_compressor": frozenset({"type", "gas_node_in", "gas_node_out"}),
    "gas_turbine": frozenset({"type", "gas_node", "generator"}),
    "carrier_converter": _TYPE_ONLY,
    "carrier_process": _TYPE_ONLY,
    "thermal_storage": _TYPE_ONLY,
    "hydrogen_storage": _TYPE_ONLY,
    "ammonia_storage": _TYPE_ONLY,
    "commodity_storage": _TYPE_ONLY,
}

# Per-class params registered in source/ampl_dispatch_registry.cpp
# (`register_ampl_param` and the param tables): `generator('G1').pmax`
# resolves to the param's value.  Gate: tests/test_check_pampl_registry.py.
PARAM_ATTRIBUTES = {
    "annual_fixed_cost",
    "auction_cap",
    "auction_price",
    "cap",
    "cap_cost",
    "capacity",
    "capacity_factor",
    "capacity_to_activity",
    "capacity_value",
    "capmin",
    "combustion_emission_factor",
    "conductor_rating_ab",
    "conductor_rating_ba",
    "cost",
    "delivery",
    "delivery_cost",
    "demand",
    "diversion_cost",
    "diversion_value",
    "ecost",
    "efficiency",
    "emax",
    "emin",
    "emission_rate",
    "equipment_rating_ab",
    "equipment_rating_ba",
    "fail_cost",
    "fcost",
    "fmax",
    "fmin",
    "fuel_active",
    "fuel_rate",
    "gcost",
    "heat_content",
    "heat_rate",
    "initial_generation",
    "input_efficiency",
    "lmax",
    "lmin",
    "load",
    "loss_envelope",
    "lossfactor",
    "lte_rating_ab",
    "lte_rating_ba",
    "max_energy",
    "max_flow",
    "max_offtake",
    "max_offtake_cost",
    "max_offtake_day",
    "max_offtake_day_cost",
    "max_rating",
    "max_ratio",
    "max_sulfur",
    "min_energy",
    "min_energy_cost",
    "min_flow",
    "min_heating_value",
    "min_offtake",
    "min_offtake_cost",
    "min_rating",
    "ocost",
    "outage_max_rating",
    "outage_min_rating",
    "output_efficiency",
    "overload_max_rating",
    "overload_min_rating",
    "phase_shift_deg",
    "pmax",
    "pmin",
    "power_max",
    "pressure_cost",
    "price",
    "production_factor",
    "qload",
    "rate",
    "ratio_1",
    "ratio_2",
    "ratio_3",
    "ratio_4",
    "ratio_5",
    "ratio_6",
    "ratio_7",
    "ratio_8",
    "reactance",
    "resistance",
    "rhs",
    "saving_rate",
    "security_limit_ab",
    "security_limit_ba",
    "spot_cargo_max",
    "spot_cost",
    "state_1",
    "state_2",
    "state_3",
    "state_4",
    "ste_rating_ab",
    "ste_rating_ba",
    "tap_ratio",
    "target",
    "tcost",
    "tmax_ab",
    "tmax_ba",
    "units_out",
    "upstream_emission_factor",
    "upstream_fuel_rate",
    "upstream_rate",
    "uvalue",
    "vcost",
    "voltage",
    "volume",
}

COMPARISON_OPERATORS = {"<=", ">=", "="}

# Regex patterns for PAMPL syntax elements
_RE_CONSTRAINT_HEADER = re.compile(
    r"^\s*(?:inactive\s+)?constraint\s+(\w+)", re.MULTILINE
)
_RE_PARAM_DECL = re.compile(r"^\s*param\s+(\w+)", re.MULTILINE)
_RE_ELEMENT_REF = re.compile(
    r"\b(\w+)\s*\(\s*(?:'([^']*)'|\"([^\"]*)\"|all)\s*\)\s*\.\s*(\w+)"
)
_RE_FILTERED_ALL = re.compile(r"\b(\w+)\s*\(\s*all\s*[:,]")
_RE_QUOTED = re.compile(r"'[^']*'|\"[^\"]*\"")
_RE_SET_BODY = re.compile(r"\{[^{}]*\}")
_RE_PRED_SPLIT = re.compile(r"\band\b|&&")
_RE_PRED_KEY = re.compile(r"^\s*([A-Za-z_]\w*)")
_RE_FOR_CLAUSE = re.compile(r"\bfor\s*\(")
_RE_SUM_EXPR = re.compile(r"\bsum\s*\(")
_RE_TEMPLATE_VAR = re.compile(r"\{\{.*?\}\}")
_RE_TEMPLATE_BLOCK = re.compile(r"\{%.*?%\}")
_RE_MONTHLY_PARAM = re.compile(r"\bparam\s+\w+\s*\[\s*month\s*\]")
_RE_PARAM_VALUE = re.compile(r"\bparam\s+(\w+)\s*(?:\[\s*month\s*\])?\s*=\s*")


# ── Individual check functions ──────────────────────────────────────────────


def check_syntax(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check basic PAMPL syntax: balanced brackets, quotes, comment style."""
    findings: list[Finding] = []
    lines = source.splitlines()

    paren_depth = 0
    bracket_depth = 0
    brace_depth = 0
    in_template = _has_template_syntax(source)

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line)

        # Strip template variables {{ }} and {% %} once per line
        clean = re.sub(r"\{\{.*?\}\}", "", stripped)
        clean = re.sub(r"\{%.*?%\}", "", clean)

        # Check quote balance on each line (single and double)
        for quote_char in ('"', "'"):
            count = clean.count(quote_char)
            if count % 2 != 0:
                findings.append(
                    Finding(
                        check_id="syntax",
                        severity=Severity.WARNING,
                        message=f"Unbalanced {quote_char} quote on line {lineno}",
                        line=lineno,
                        file=filename,
                        action="Check that all string literals are properly closed.",
                    )
                )

        for ch in stripped:
            if ch == "(":
                paren_depth += 1
            elif ch == ")":
                paren_depth -= 1
            elif ch == "[":
                bracket_depth += 1
            elif ch == "]":
                bracket_depth -= 1
            elif ch == "{" and not in_template:
                brace_depth += 1
            elif ch == "}" and not in_template:
                brace_depth -= 1

            if paren_depth < 0:
                findings.append(
                    Finding(
                        check_id="syntax",
                        severity=Severity.CRITICAL,
                        message=f"Unmatched ')' on line {lineno}",
                        line=lineno,
                        file=filename,
                        action="Add the missing '(' or remove the extra ')'.",
                    )
                )
                paren_depth = 0
            if bracket_depth < 0:
                findings.append(
                    Finding(
                        check_id="syntax",
                        severity=Severity.CRITICAL,
                        message=f"Unmatched ']' on line {lineno}",
                        line=lineno,
                        file=filename,
                        action="Add the missing '[' or remove the extra ']'.",
                    )
                )
                bracket_depth = 0

    if paren_depth != 0:
        findings.append(
            Finding(
                check_id="syntax",
                severity=Severity.CRITICAL,
                message=f"Unbalanced parentheses: {paren_depth} unclosed '('",
                file=filename,
                action="Ensure every '(' has a matching ')'.",
            )
        )
    if bracket_depth != 0:
        findings.append(
            Finding(
                check_id="syntax",
                severity=Severity.CRITICAL,
                message=f"Unbalanced brackets: {bracket_depth} unclosed '['",
                file=filename,
                action="Ensure every '[' has a matching ']'.",
            )
        )

    return findings


def check_semicolons(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check that every constraint and param declaration ends with ';'."""
    findings: list[Finding] = []
    lines = source.splitlines()

    # Track whether we are inside a statement (constraint or param)
    in_statement = False
    statement_start = 0

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line).strip()
        if not stripped:
            continue

        # Detect statement starts (constraint or param)
        if re.match(
            r"^\s*(?:(?:inactive\s+)?constraint\s+\w+|(?:param|set|table|module)\s+\w+"
            r"|read\s+table\s+\w+)",
            stripped,
        ):
            if in_statement:
                findings.append(
                    Finding(
                        check_id="semicolons",
                        severity=Severity.CRITICAL,
                        message=(
                            f"Statement starting at line {statement_start} "
                            f"appears to be missing a terminating ';'"
                        ),
                        line=statement_start,
                        file=filename,
                        action="Add ';' at the end of the statement.",
                    )
                )
            in_statement = True
            statement_start = lineno

        # A bare expression (not starting with keyword) also starts a statement
        if not in_statement and not stripped.startswith("#"):
            # Could be a bare expression like: generator(...) <= 100;
            if _RE_ELEMENT_REF.search(stripped) or _RE_SUM_EXPR.search(stripped):
                in_statement = True
                statement_start = lineno

        if ";" in stripped:
            in_statement = False

    if in_statement:
        findings.append(
            Finding(
                check_id="semicolons",
                severity=Severity.CRITICAL,
                message=(
                    f"Statement starting at line {statement_start} "
                    f"is missing a terminating ';'"
                ),
                line=statement_start,
                file=filename,
                action="Add ';' at the end of the statement.",
            )
        )

    return findings


def check_constraint_names(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check constraint header syntax and naming conventions."""
    findings: list[Finding] = []
    lines = source.splitlines()

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line).strip()

        # Check for 'constraint' keyword without a name
        if re.match(r"^\s*(?:inactive\s+)?constraint\s*:", stripped):
            findings.append(
                Finding(
                    check_id="constraint_names",
                    severity=Severity.CRITICAL,
                    message=f"Missing constraint name after 'constraint' on line {lineno}",
                    line=lineno,
                    file=filename,
                    action="Add a valid identifier after 'constraint'.",
                )
            )

        # Check for 'inactive' without 'constraint'
        match = re.match(r"^\s*inactive\s+(\w+)", stripped)
        if match and match.group(1) != "constraint":
            findings.append(
                Finding(
                    check_id="constraint_names",
                    severity=Severity.CRITICAL,
                    message=(
                        f"'inactive' must be followed by 'constraint' on line "
                        f"{lineno}, got '{match.group(1)}'"
                    ),
                    line=lineno,
                    file=filename,
                    action="Use 'inactive constraint <name>:' syntax.",
                )
            )

        # Check constraint header missing colon
        header_match = re.match(
            r"^\s*(?:inactive\s+)?constraint\s+(\w+)\s*(?:\"[^\"]*\"|'[^']*')?\s*$",
            stripped,
        )
        if header_match:
            findings.append(
                Finding(
                    check_id="constraint_names",
                    severity=Severity.WARNING,
                    message=(
                        f"Constraint '{header_match.group(1)}' on line {lineno} "
                        f"may be missing the ':' separator"
                    ),
                    line=lineno,
                    file=filename,
                    action="Add ':' after the constraint name/description.",
                )
            )

    return findings


def check_param_declarations(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check param declarations for common issues."""
    findings: list[Finding] = []
    lines = source.splitlines()

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line).strip()

        # param without '='
        if (
            re.match(r"^\s*param\s+\w+", stripped)
            and "=" not in stripped
            and "{" not in stripped  # `param p{S1, S2};` is filled by a table
            # `param p binary, default 1;`: a run-time option (module files)
            and not re.search(r"\bdefault\b", stripped)
        ):
            # Could be a multi-line param; check if next lines have '='
            # For simplicity, just warn if the line has a ';' but no '='
            if ";" in stripped:
                findings.append(
                    Finding(
                        check_id="param_declarations",
                        severity=Severity.CRITICAL,
                        message=f"Param on line {lineno} is missing '=' assignment",
                        line=lineno,
                        file=filename,
                        action="Use 'param <name> = <value>;' syntax.",
                    )
                )

        # Monthly param with wrong bracket syntax
        monthly_match = re.match(r"^\s*param\s+\w+\s*\[\s*(\w+)\s*\]", stripped)
        if monthly_match and monthly_match.group(1) != "month":
            findings.append(
                Finding(
                    check_id="param_declarations",
                    severity=Severity.WARNING,
                    message=(
                        f"Param on line {lineno} uses index dimension "
                        f"'{monthly_match.group(1)}'; only 'month' is "
                        f"supported by the PAMPL parser"
                    ),
                    line=lineno,
                    file=filename,
                    action="Use 'param <name>[month] = [...]' for indexed params.",
                )
            )

    findings.extend(_check_sets_and_indexed_params(source, filename))
    return findings


# Mirrors source/pampl_parser.cpp (parse_set / parse_indexed_param).
_RE_SET_STMT = re.compile(r"^set\s+(\w+)(?:\s+within\s+(\w+))?\s*:=(.*)$", re.DOTALL)
_RE_NUM_SET_DECL = re.compile(r"^set\s+(\w+)\s*$")
_RE_MD_PARAM_STMT = re.compile(
    r"^param\s+(\w+)\s*\{\s*(\w+(?:\s*,\s*\w+)*)\s*\}\s*(.*)$", re.DOTALL
)
_RE_TABLE_STMT = re.compile(
    r"^table\s+(\w+)\s+(\w+)\s*(?:\"[^\"]*\"\s*)?\"([^\"]*)\"\s*:\s*"
    r"\[([^\]]*)\]\s*((?:,\s*\w+(?:\s*~\s*\w+)?\s*)*)$",
    re.DOTALL,
)
_RE_READ_TABLE_STMT = re.compile(r"^read\s+table\s+(\w+)\s*$")
_RE_INDEXED_PARAM_STMT = re.compile(
    r"^param\s+(\w+)\s*\{\s*(\w+)\s*\}"
    r"(?:\s*default\s+([^:]+?))?\s*:=(.*)$",
    re.DOTALL,
)
_RE_INT = re.compile(r"^[+-]?\d+$")
_RE_NUMBER = re.compile(r"^[+-]?(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?$")
_SET_AXES = {"stage"}


def _data_tokens(text: str) -> list[str]:
    """AMPL data tokens: whitespace / comma separated."""
    return [t for t in re.split(r"[\s,]+", text) if t]


def _check_sets_and_indexed_params(  # pylint: disable=too-many-branches
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check ``set S within stage := ...;`` and ``param p{S} := k v ...;``.

    Same rules as the C++ PAMPL parser: a stage set (``within stage``)
    lists integer stage uids without duplicates; a set without ``within``
    is a numeric set (OperatingMap axis grid, `_check_numeric_data_stmt`);
    a stage-indexed param must be
    declared over an earlier set, with integer keys that are members of
    the set, each given once, and one numeric value per key.
    """
    findings: list[Finding] = []
    templated = _has_template_syntax(source)
    sets: dict[str, set[int] | None] = {}
    # Numeric sets (OperatingMap axis grids); None = filled by a table.
    num_sets: dict[str, list[float] | None] = {}
    tables: set[str] = set()

    def add(lineno: int, message: str, action: str) -> None:
        findings.append(
            Finding(
                check_id="param_declarations",
                severity=Severity.CRITICAL,
                message=message,
                line=lineno,
                file=filename,
                action=action,
            )
        )

    for stmt_text, lineno in _split_statements(_strip_template_syntax(source)):
        stmt = stmt_text.strip()
        if _check_numeric_data_stmt(stmt, lineno, sets, num_sets, tables, add):
            continue
        if re.match(r"set\b", stmt):
            m = _RE_SET_STMT.match(stmt)
            if m is None:
                add(
                    lineno,
                    f"Malformed set declaration on line {lineno}",
                    "Use 'set <NAME> within stage := <uid> <uid> ...;'.",
                )
                continue
            name, axis, body = m.group(1), m.group(2), m.group(3)
            if axis is None or axis not in _SET_AXES:
                add(
                    lineno,
                    f"Set '{name}' on line {lineno} needs 'within stage' "
                    f"(got {axis or 'no axis'}); PAMPL sets are sets of "
                    "stage uids",
                    f"Use 'set {name} within stage := ...;'.",
                )
            if name in sets:
                add(
                    lineno,
                    f"Duplicate set '{name}' on line {lineno}",
                    "Use unique set names.",
                )
            if templated:
                sets[name] = None  # elements come from the template
                continue
            elems: set[int] = set()
            for tok in _data_tokens(body):
                if not _RE_INT.match(tok):
                    add(
                        lineno,
                        f"Set '{name}' on line {lineno}: element '{tok}' is "
                        "not an integer stage uid",
                        "List integer stage uids.",
                    )
                elif int(tok) in elems:
                    add(
                        lineno,
                        f"Set '{name}' on line {lineno}: duplicate element {tok}",
                        "List each stage uid once.",
                    )
                else:
                    elems.add(int(tok))
            sets[name] = elems
            continue

        m = _RE_INDEXED_PARAM_STMT.match(stmt)
        if m is None:
            if re.match(r"param\s+\w+\s*\{", stmt):
                add(
                    lineno,
                    f"Malformed indexed param on line {lineno}",
                    "Use 'param <name>{<SET>} [default <v>] := <uid> <v> ...;'.",
                )
            continue
        name, set_name, _default, body = m.groups()
        if set_name not in sets:
            add(
                lineno,
                f"Param '{name}' on line {lineno} is indexed over undeclared "
                f"set '{set_name}'",
                f"Declare 'set {set_name} within stage := ...;' before it.",
            )
            continue
        members = sets[set_name]
        if templated or members is None:
            continue
        toks = _data_tokens(body)
        if len(toks) % 2 != 0:
            add(
                lineno,
                f"Param '{name}' on line {lineno}: data must be '<uid> <value>' pairs",
                "Give one value per key.",
            )
            continue
        seen: set[int] = set()
        for key, val in zip(toks[::2], toks[1::2]):
            if not _RE_INT.match(key) or int(key) not in members:
                add(
                    lineno,
                    f"Param '{name}' on line {lineno}: key '{key}' is not a "
                    f"member of set '{set_name}'",
                    f"Add {key} to set '{set_name}' or drop the entry.",
                )
            elif int(key) in seen:
                add(
                    lineno,
                    f"Param '{name}' on line {lineno}: duplicate key {key}",
                    "Give each key once.",
                )
            else:
                seen.add(int(key))
            if not _RE_NUMBER.match(val):
                add(
                    lineno,
                    f"Param '{name}' on line {lineno}: value '{val}' is not a number",
                    "Use numeric literals in indexed param data.",
                )

    return findings


def _check_numeric_data_stmt(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    stmt: str,
    lineno: int,
    sets: dict[str, set[int] | None],
    num_sets: dict[str, list[float] | None],
    tables: set[str],
    add: Callable[[int, str, str], None],
) -> bool:
    """OperatingMap data (numeric sets, n-D params, ``table``, ``read``).

    Returns True when ``stmt`` is one of these statements (checked here);
    the stage-set / stage-indexed forms are left to the caller.
    """
    m_decl = _RE_NUM_SET_DECL.match(stmt)
    if m_decl:
        num_sets[m_decl.group(1)] = None
        return True
    m_set = _RE_SET_STMT.match(stmt)
    if m_set and m_set.group(2) is None:
        name, body = m_set.group(1), m_set.group(3)
        if name in sets or name in num_sets:
            add(
                lineno,
                f"Duplicate set '{name}' on line {lineno}",
                "Use unique set names.",
            )
        elems: list[float] = []
        for tok in _data_tokens(body):
            if not _RE_NUMBER.match(tok):
                add(
                    lineno,
                    f"Set '{name}' on line {lineno}: element '{tok}' is not a number",
                    "List numeric breakpoints (`set S := 22 24.21;`).",
                )
            elif float(tok) in elems:
                add(
                    lineno,
                    f"Set '{name}' on line {lineno}: duplicate element {tok}",
                    "List each element once.",
                )
            else:
                elems.append(float(tok))
        num_sets[name] = elems
        return True
    m_tab = _RE_TABLE_STMT.match(stmt)
    if re.match(r"table\b", stmt):
        if m_tab is None or m_tab.group(2) != "IN":
            add(
                lineno,
                f"Malformed table statement on line {lineno}",
                "Use 'table <NAME> IN \"file.csv\": [K1, K2], p1, p2 ~ col;'.",
            )
            return True
        tables.add(m_tab.group(1))
        for key in _data_tokens(m_tab.group(4)):
            num_sets.setdefault(key, None)
        return True
    m_read = _RE_READ_TABLE_STMT.match(stmt)
    if re.match(r"read\b", stmt):
        if m_read is None or m_read.group(1) not in tables:
            add(
                lineno,
                f"'read table' on line {lineno} names no earlier table statement",
                "Write 'table <NAME> IN ...;' before 'read table <NAME>;'.",
            )
        return True
    m_md = _RE_MD_PARAM_STMT.match(stmt)
    if m_md is None:
        return False
    name, set_list, rest = m_md.groups()
    index_sets = [x.strip() for x in set_list.split(",")]
    if len(index_sets) == 1 and index_sets[0] not in num_sets:
        return False  # stage-indexed param: the caller checks it
    for sname in index_sets:
        if sname not in num_sets:
            add(
                lineno,
                f"Param '{name}' on line {lineno} is indexed over '{sname}', "
                "which is not a numeric set",
                f"Declare 'set {sname} := ...;' (or fill it with a table) first.",
            )
            return True
    rest = rest.strip()
    if rest == "":
        return True  # declared, filled by a table
    grids = [num_sets[s] for s in index_sets]

    def member(j: int, tok: str) -> bool:
        grid = grids[j]
        return grid is None or (
            _RE_NUMBER.match(tok) is not None and float(tok) in grid
        )

    if rest.startswith(":="):
        toks = _data_tokens(rest[2:])
        width = len(index_sets) + 1
        if len(toks) % width != 0:
            add(
                lineno,
                f"Param '{name}' on line {lineno}: list data must be "
                f"{len(index_sets)} keys and a value per entry (ragged list)",
                "Give every entry all its keys and one value ('.' = missing).",
            )
            return True
        for k in range(0, len(toks), width):
            for j, sname in enumerate(index_sets):
                if not member(j, toks[k + j]):
                    add(
                        lineno,
                        f"Param '{name}' on line {lineno}: key '{toks[k + j]}' "
                        f"is not a member of set '{sname}'",
                        "Use keys of the index sets.",
                    )
        return True
    if rest.startswith(":") and len(index_sets) == 2:
        head, _, body = rest[1:].partition(":=")
        cols = _data_tokens(head)
        rows = _data_tokens(body)
        width = len(cols) + 1
        if not cols or len(rows) % width != 0:
            add(
                lineno,
                f"Param '{name}' on line {lineno}: every row needs a key and "
                f"{len(cols)} values (ragged table)",
                "Fill missing entries with '.'.",
            )
            return True
        for c in cols:
            if not member(1, c):
                add(
                    lineno,
                    f"Param '{name}' on line {lineno}: column '{c}' is not a "
                    f"member of set '{index_sets[1]}'",
                    "Use keys of the index sets.",
                )
        for k in range(0, len(rows), width):
            if not member(0, rows[k]):
                add(
                    lineno,
                    f"Param '{name}' on line {lineno}: row '{rows[k]}' is not a "
                    f"member of set '{index_sets[0]}'",
                    "Use keys of the index sets.",
                )
        return True
    add(
        lineno,
        f"Malformed multi-dimensional param on line {lineno}",
        "Use ':= k1 .. kn v ...' (list form) or ': c1 c2 := r v v ...' "
        "(two-dimensional table form).",
    )
    return True


def check_element_references(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check that element references use known gtopt element types and variables."""
    findings: list[Finding] = []

    for match in _RE_ELEMENT_REF.finditer(source):
        elem_type = match.group(1)
        variable = match.group(4)

        if elem_type not in ELEMENT_TYPES:
            # Find line number
            lineno = source[: match.start()].count("\n") + 1
            findings.append(
                Finding(
                    check_id="element_references",
                    severity=Severity.WARNING,
                    message=(
                        f"Unknown element type '{elem_type}' on line {lineno}; "
                        f"known types: {', '.join(sorted(ELEMENT_TYPES))}"
                    ),
                    line=lineno,
                    file=filename,
                    action=f"Use one of: {', '.join(sorted(ELEMENT_TYPES))}.",
                )
            )

        if variable not in LP_VARIABLES and variable not in PARAM_ATTRIBUTES:
            lineno = source[: match.start()].count("\n") + 1
            findings.append(
                Finding(
                    check_id="element_references",
                    severity=Severity.NOTE,
                    message=(
                        f"LP variable '{variable}' on line {lineno} is not in "
                        f"the standard set; it may be a custom variable"
                    ),
                    line=lineno,
                    file=filename,
                    action="Verify this variable name matches the LP model.",
                )
            )

    return findings


def _filter_text(source: str, start: int) -> str:
    """Predicate text from @p start up to the `)` closing `class(all ...`."""
    depth = 0
    quote = ""
    for idx in range(start, len(source)):
        ch = source[idx]
        if quote:
            if ch == quote:
                quote = ""
        elif ch in "'\"":
            quote = ch
        elif ch in "({":
            depth += 1
        elif ch in ")}":
            if depth == 0:
                return source[start:idx]
            depth -= 1
    return source[start:]


def check_filter_keys(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Flag `sum(class(all : key ...))` predicates on a key the class lacks.

    gtopt fails the build on such a predicate (naming the valid keys); it
    used to leave the sum silently empty.
    """
    findings: list[Finding] = []
    text = "\n".join(_strip_comments(line) for line in source.split("\n"))
    for match in _RE_FILTERED_ALL.finditer(text):
        cls = match.group(1)
        if cls not in ELEMENT_TYPES:
            continue  # reported by element_references
        body = _RE_QUOTED.sub("''", _filter_text(text, match.end()))
        body = _RE_SET_BODY.sub("{}", body)
        valid = FILTER_KEYS.get(cls, frozenset())
        lineno = text[: match.start()].count("\n") + 1
        for part in _RE_PRED_SPLIT.split(body):
            key_match = _RE_PRED_KEY.match(part)
            if key_match is None or key_match.group(1) in valid:
                continue
            key = key_match.group(1)
            keys = ", ".join(sorted(valid)) or "(none: no filter metadata)"
            findings.append(
                Finding(
                    check_id="filter_keys",
                    severity=Severity.CRITICAL,
                    message=(
                        f"'{key}' is not a filter key of {cls} on line "
                        f"{lineno}; valid keys: {keys}"
                    ),
                    line=lineno,
                    file=filename,
                    action=f"Filter {cls} on one of: {keys}.",
                )
            )
    return findings


def check_operator_usage(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check that constraint expressions contain valid comparison operators."""
    findings: list[Finding] = []

    # Process each statement (delimited by ';')
    # Skip param declarations and template blocks
    clean = _strip_template_syntax(source)
    statements = _split_statements(clean)

    for stmt_text, stmt_start_line in statements:
        # _split_statements never yields blank statements.
        stripped = stmt_text.strip()

        # Skip param and var declarations (``var slack_<NAME>;`` names the
        # soft-constraint slack column; it has no comparison operator).
        if re.match(r"(?:param|var|set|table|module)\s|read\s+table\s", stripped):
            continue

        # Remove the constraint header if present
        header_match = re.match(
            r"(?:inactive\s+)?constraint\s+\w+\s*(?:\"[^\"]*\"|'[^']*')?\s*:\s*",
            stripped,
        )
        expr = stripped[header_match.end() :] if header_match else stripped

        # Check for comparison operator
        has_operator = False
        for op in COMPARISON_OPERATORS:
            if op in expr:
                has_operator = True
                break

        if not has_operator and expr:
            findings.append(
                Finding(
                    check_id="operator_usage",
                    severity=Severity.WARNING,
                    message=(
                        f"Expression near line {stmt_start_line} lacks a "
                        f"comparison operator (<=, >=, =)"
                    ),
                    line=stmt_start_line,
                    file=filename,
                    action="Add a comparison operator (<=, >=, or =).",
                )
            )

        # Check for accidental use of == instead of =
        if "==" in expr:
            findings.append(
                Finding(
                    check_id="operator_usage",
                    severity=Severity.WARNING,
                    message=(
                        f"'==' found near line {stmt_start_line}; "
                        f"use '=' for equality constraints"
                    ),
                    line=stmt_start_line,
                    file=filename,
                    action="Replace '==' with '='.",
                )
            )

        # Check for accidental use of != or <>
        if "!=" in expr or "<>" in expr:
            findings.append(
                Finding(
                    check_id="operator_usage",
                    severity=Severity.CRITICAL,
                    message=(
                        f"Inequality operator found near line "
                        f"{stmt_start_line}; not supported in "
                        f"LP constraints"
                    ),
                    line=stmt_start_line,
                    file=filename,
                    action="LP constraints only support <=, >=, and =.",
                )
            )

    return findings


def check_domain_clauses(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check for-clause syntax in constraint expressions."""
    findings: list[Finding] = []
    lines = source.splitlines()

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line)

        # Check for 'for(' without proper domain syntax
        for match in re.finditer(r"\bfor\s*\(([^)]*)\)", stripped):
            clause = match.group(1)
            # Should contain 'in' keyword
            if "in" not in clause:
                findings.append(
                    Finding(
                        check_id="domain_clauses",
                        severity=Severity.WARNING,
                        message=(
                            f"for-clause on line {lineno} missing 'in' "
                            f"keyword for domain specification"
                        ),
                        line=lineno,
                        file=filename,
                        action="Use 'for(dim in {values})' or 'for(dim in lo..hi)'.",
                    )
                )

            # Check domain dimensions
            valid_dims = {"stage", "block", "scenario"}
            dim_matches = re.findall(r"(\w+)\s+in\b", clause)
            for dim in dim_matches:
                if dim not in valid_dims:
                    findings.append(
                        Finding(
                            check_id="domain_clauses",
                            severity=Severity.NOTE,
                            message=(
                                f"Domain dimension '{dim}' on line {lineno} "
                                f"is not one of the standard dimensions: "
                                f"{', '.join(sorted(valid_dims))}"
                            ),
                            line=lineno,
                            file=filename,
                            action="Standard dimensions: stage, block, scenario.",
                        )
                    )

    return findings


def check_template_variables(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check Jinja2 template variable/block syntax in .tampl files."""
    findings: list[Finding] = []
    lines = source.splitlines()

    for lineno, line in enumerate(lines, start=1):
        # Check for unclosed {{ or {% blocks
        open_var = line.count("{{")
        close_var = line.count("}}")
        if open_var != close_var:
            findings.append(
                Finding(
                    check_id="template_variables",
                    severity=Severity.CRITICAL,
                    message=f"Unbalanced '{{{{' / '}}}}' template variable on line {lineno}",
                    line=lineno,
                    file=filename,
                    action="Ensure every '{{' has a matching '}}'.",
                )
            )

        open_block = line.count("{%")
        close_block = line.count("%}")
        if open_block != close_block:
            findings.append(
                Finding(
                    check_id="template_variables",
                    severity=Severity.CRITICAL,
                    message=f"Unbalanced '{{% %}}' template block on line {lineno}",
                    line=lineno,
                    file=filename,
                    action="Ensure every '{%' has a matching '%}'.",
                )
            )

    # Check for unmatched {% for %} / {% endfor %}
    for_count = len(re.findall(r"\{%\s*for\b", source))
    endfor_count = len(re.findall(r"\{%\s*endfor\b", source))
    if for_count != endfor_count:
        findings.append(
            Finding(
                check_id="template_variables",
                severity=Severity.CRITICAL,
                message=(
                    f"Unmatched template loops: {for_count} '{{% for %}}' vs "
                    f"{endfor_count} '{{% endfor %}}'"
                ),
                file=filename,
                action="Ensure every '{% for %}' has a matching '{% endfor %}'.",
            )
        )

    # Check for {% if %} / {% endif %}
    if_count = len(re.findall(r"\{%\s*if\b", source))
    endif_count = len(re.findall(r"\{%\s*endif\b", source))
    if if_count != endif_count:
        findings.append(
            Finding(
                check_id="template_variables",
                severity=Severity.CRITICAL,
                message=(
                    f"Unmatched template conditionals: {if_count} '{{% if %}}' vs "
                    f"{endif_count} '{{% endif %}}'"
                ),
                file=filename,
                action="Ensure every '{% if %}' has a matching '{% endif %}'.",
            )
        )

    return findings


def check_duplicate_names(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check for duplicate constraint names and param names within a file."""
    findings: list[Finding] = []

    constraint_names: dict[str, int] = {}
    param_names: dict[str, int] = {}

    lines = source.splitlines()
    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line).strip()

        # Constraint names
        header_match = re.match(r"^\s*(?:inactive\s+)?constraint\s+(\w+)", stripped)
        if header_match:
            name = header_match.group(1)
            if name in constraint_names:
                findings.append(
                    Finding(
                        check_id="duplicate_names",
                        severity=Severity.WARNING,
                        message=(
                            f"Duplicate constraint name '{name}' on line {lineno} "
                            f"(first defined on line {constraint_names[name]})"
                        ),
                        line=lineno,
                        file=filename,
                        action="Use unique constraint names.",
                    )
                )
            else:
                constraint_names[name] = lineno

        # Param names
        param_match = re.match(r"^\s*param\s+(\w+)", stripped)
        if param_match:
            name = param_match.group(1)
            if name in param_names:
                findings.append(
                    Finding(
                        check_id="duplicate_names",
                        severity=Severity.WARNING,
                        message=(
                            f"Duplicate param name '{name}' on line {lineno} "
                            f"(first defined on line {param_names[name]})"
                        ),
                        line=lineno,
                        file=filename,
                        action="Use unique parameter names.",
                    )
                )
            else:
                param_names[name] = lineno

    return findings


def check_inactive_constraints(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Report inactive constraints as notes for visibility."""
    findings: list[Finding] = []
    lines = source.splitlines()

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line).strip()

        match = re.match(r"^\s*inactive\s+constraint\s+(\w+)", stripped)
        if match:
            findings.append(
                Finding(
                    check_id="inactive_constraints",
                    severity=Severity.NOTE,
                    message=f"Constraint '{match.group(1)}' on line {lineno} is marked inactive",
                    line=lineno,
                    file=filename,
                    action="Remove 'inactive' keyword when ready to activate.",
                )
            )

    return findings


# ── Summary statistics ──────────────────────────────────────────────────────


@dataclass
class PamplStats:
    """Summary statistics for a PAMPL/TAMPL file."""

    filename: str = ""
    num_constraints: int = 0
    num_params: int = 0
    num_inactive: int = 0
    num_lines: int = 0
    has_templates: bool = False
    element_types_used: list[str] = field(default_factory=list)
    variables_used: list[str] = field(default_factory=list)


def compute_stats(source: str, filename: str = "") -> PamplStats:
    """Compute summary statistics for a PAMPL/TAMPL source."""
    stats = PamplStats(filename=filename)
    stats.num_lines = len(source.splitlines())
    stats.has_templates = _has_template_syntax(source)

    # Count named constraints (with 'constraint' header)
    constraints = _RE_CONSTRAINT_HEADER.findall(source)
    stats.num_constraints = len(constraints)

    # Also count bare expressions (no 'constraint' keyword) as constraints.
    # Named constraints are excluded by the regex match below.
    clean = _strip_template_syntax(source)
    for stmt_text, _ in _split_statements(clean):
        stripped = stmt_text.strip()
        if stripped and not re.match(
            r"(?:param|set|var|table|read|module)\s", stripped
        ):
            if not re.match(r"(?:inactive\s+)?constraint\s+", stripped):
                # Bare expression counts as a constraint
                stats.num_constraints += 1

    params = _RE_PARAM_DECL.findall(source)
    stats.num_params = len(params)

    inactive_count = len(re.findall(r"\binactive\s+constraint\b", source))
    stats.num_inactive = inactive_count

    elem_types: set[str] = set()
    variables: set[str] = set()
    for match in _RE_ELEMENT_REF.finditer(source):
        elem_types.add(match.group(1))
        variables.add(match.group(4))

    stats.element_types_used = sorted(elem_types)
    stats.variables_used = sorted(variables)

    return stats


# ── Orchestrator ────────────────────────────────────────────────────────────


CheckFunction = Callable[[str, str], list[Finding]]


def check_limits(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """gtopt's PAMPL input limits (``sanity_options.pampl_limits``).

    Same defaults as the solver, so a file this check passes is not
    rejected by gtopt for a size / depth / magnitude limit or a reserved
    name.  See :mod:`gtopt_check_pampl._limits`.
    """
    return [
        Finding(
            check_id="limits",
            severity=Severity.CRITICAL,
            message=issue.message,
            action=issue.action,
            line=issue.line,
            file=filename,
        )
        for issue in find_limit_issues(source, element_types=ELEMENT_TYPES)
    ]


# ── Linearity of products (mirrors ConstraintParser::multiply_terms) ────────
#
# gtopt accepts a product when at most one factor holds a decision
# variable: numbers, per-block profiles ``[...]`` and named params (scalar,
# monthly ``p`` / ``p[month]``, stage-indexed) are coefficients resolved per
# stage.  So are element parameters (``class('x').attr`` with ``attr`` in
# ``PARAM_ATTRIBUTES`` and not in ``LP_VARIABLES``): gtopt reads them per
# block and rejects a product
# of two LP variables at LP build.  Every other ``class(...).attr`` /
# ``state(...)`` / ``prev(...)`` /
# ``sum(...)`` / ``sum{...}`` reference and every ``options.`` /
# ``system.`` / ``stage.`` scalar is a variable-bearing term in the C++
# parser; ``block.duration`` is the one scalar allowed to multiply one.  A
# divisor must be a numeric constant (no param).  A param may be indexed
# only by ``[month]``.

_RE_LIN_TOKEN = re.compile(
    r"\s*(?:"
    r"(?P<num>(?:\d+\.?\d*|\.\d+)(?:[eE][+-]?\d+)?)"
    r"|(?P<str>'[^']*'|\"[^\"]*\")"
    r"|(?P<ident>[A-Za-z_]\w*)"
    r"|(?P<op><=|>=|==|[-+*/()\[\]{},.:=<>])"
    r")"
)

_LIN_SINGLETONS = frozenset({"options", "system", "stage", "block"})
_LIN_CALL_FUNCS = frozenset({"abs", "max", "min"})
#: Classes with params only (no LP column): ``cls('x').attr`` is data.
_LIN_PARAM_ONLY_CLASSES = frozenset({"operating_map"})
#: OperatingMap table interpolation at data arguments (a coefficient).
_LIN_INTERP_FUNCS = frozenset({"interp", "pwl"})
_LIN_WRAP_FUNCS = frozenset({"state", "prev"})
_LIN_STOP = frozenset({"<=", ">=", "=", "==", ",", "for", ")"})


def _lin_number(text: str) -> float | None:
    """Value of a numeric literal token (None when it does not parse)."""
    try:
        return float(text)
    except ValueError:
        return None


class _LinAbort(Exception):
    """The statement uses syntax this light analyser does not model."""


@dataclass
class _Degree:  # pylint: disable=too-many-instance-attributes
    """Shape of a sub-expression, as ``ConstraintParser`` folds it.

    ``variables``: 1 when a decision variable is present; ``number``: a
    pure numeric literal expression (``value`` holds its folded value when
    known); ``profile``: a bare ``[...]`` coefficient profile;
    ``duration``: a bare ``block.duration``; ``multi``: a sum of several
    variable-bearing terms.
    """

    variables: int
    number: bool
    value: float | None = None
    profile: bool = False
    duration: bool = False
    multi: bool = False


class _LinearityAnalyser:
    """Small recursive-descent pass over one constraint expression."""

    def __init__(self, text: str, line: int, filename: str) -> None:
        self.tokens: list[tuple[str, str, int]] = []
        pos = 0
        text = text.rstrip()
        while pos < len(text):
            m = _RE_LIN_TOKEN.match(text, pos)
            if m is None or m.end() == pos:
                raise _LinAbort
            kind = m.lastgroup or ""
            value = m.group(kind)
            self.tokens.append((kind, value, line + text.count("\n", 0, m.start(kind))))
            pos = m.end()
        self.pos = 0
        self.line = line
        self.filename = filename
        self.findings: list[Finding] = []

    # token helpers
    def _peek(self, ahead: int = 0) -> tuple[str, str, int]:
        idx = self.pos + ahead
        if idx < len(self.tokens):
            return self.tokens[idx]
        return ("end", "", self.line)

    def _next(self) -> tuple[str, str, int]:
        tok = self._peek()
        self.pos += 1
        return tok

    def _expect(self, value: str) -> None:
        if self._next()[1] != value:
            raise _LinAbort

    def _skip_group(self, open_ch: str, close_ch: str) -> None:
        self._expect(open_ch)
        depth = 1
        while depth:
            kind, value, _ = self._next()
            if kind == "end":
                raise _LinAbort
            if value == open_ch:
                depth += 1
            elif value == close_ch:
                depth -= 1

    def _add(self, line: int, message: str, action: str) -> None:
        self.findings.append(
            Finding(
                check_id="linearity",
                severity=Severity.CRITICAL,
                message=message,
                line=line,
                file=self.filename,
                action=action,
            )
        )

    # grammar
    def constraint(self) -> None:
        """``expr op expr [op expr] [, for(...)]``."""
        self.add_expr()
        sides: list[tuple[int, int, int]] = []
        while self._peek()[1] in {"<=", ">=", "=", "=="}:
            line = self._next()[2]
            start = self.pos
            self.add_expr()
            sides.append((start, self.pos, line))
        if len(sides) == 2:
            # `lo <= expr <= hi`: abs / max / min are convex on one side
            # only (ConstraintParser rejects them in a range).
            start, end, line = sides[0]
            for idx in range(start, end - 1):
                kind, value, _ = self.tokens[idx]
                if (
                    kind == "ident"
                    and value in _LIN_CALL_FUNCS
                    and self.tokens[idx + 1][1] == "("
                ):
                    self._add(
                        line,
                        f"'{value}(...)' inside a range constraint on line "
                        f"{line}: abs / max / min are convex on one side only",
                        "Split it into two single-sided constraints.",
                    )
                    break

    def add_expr(self) -> _Degree:
        """Sum of products: variables = max over the terms."""
        deg = self.mul_expr()
        while self._peek()[1] in {"+", "-"}:
            _, sign, _ = self._next()
            rhs = self.mul_expr()
            value = None
            if deg.value is not None and rhs.value is not None:
                value = deg.value + rhs.value if sign == "+" else deg.value - rhs.value
            deg = _Degree(
                max(deg.variables, rhs.variables),
                deg.number and rhs.number,
                value=value,
                multi=not (deg.number and rhs.number),
            )
        return deg

    def mul_expr(self) -> _Degree:
        """Products / quotients: variable counts add up."""
        deg = self.unary()
        while self._peek()[1] in {"*", "/"}:
            _, op, line = self._next()
            rhs = self.unary()
            if op == "/":
                deg = self._divide(deg, rhs, line)
                continue
            deg = self._multiply(deg, rhs, line)
        return deg

    def _divide(self, deg: _Degree, rhs: _Degree, line: int) -> _Degree:
        """``deg / rhs``: the divisor must fold to a nonzero constant."""
        if not rhs.number:
            self._add(
                line,
                f"Division by a non-constant on line {line}: the "
                "divisor must be a numeric constant (no variable "
                "or param)",
                "Multiply by the reciprocal constant, or move the "
                "divisor to the other side as a factor.",
            )
        elif rhs.value == 0.0:
            self._add(
                line,
                f"Division by zero on line {line}",
                "The divisor folds to 0; fix the constant.",
            )
        value = None
        if deg.value is not None and rhs.value not in (None, 0.0):
            value = deg.value / rhs.value
        return _Degree(
            deg.variables,
            deg.number and rhs.number,
            value=value,
            profile=deg.profile,
            duration=deg.duration,
            multi=deg.multi,
        )

    def _multiply(self, deg: _Degree, rhs: _Degree, line: int) -> _Degree:
        """``deg * rhs``, with the C++ ``multiply_terms`` rules."""
        if deg.variables and rhs.variables:
            self._add(
                line,
                f"Non-linear product on line {line}: both sides of '*' "
                "contain decision variables (params and constants are "
                "coefficients; variable x variable is rejected by gtopt)",
                "Keep at most one variable factor per product.",
            )
        elif deg.profile and rhs.profile:
            self._add(
                line,
                f"Non-linear product on line {line}: both sides of '*' "
                "are per-block coefficient profiles",
                "A '[...]' profile must multiply a single variable term.",
            )
        elif (deg.profile and rhs.multi) or (rhs.profile and deg.multi):
            self._add(
                line,
                f"Per-block coefficient profile on line {line} multiplies "
                "a sum of terms",
                "A '[...]' profile must multiply a single variable term; "
                "write one profile per term.",
            )
        elif deg.duration and rhs.duration:
            self._add(
                line,
                f"Non-linear product on line {line}: 'block.duration * block.duration'",
                "Apply block.duration once per term.",
            )
        value = None
        if deg.value is not None and rhs.value is not None:
            value = deg.value * rhs.value
        number = deg.number and rhs.number
        # A constant factor keeps the other side's shape (a scaled profile
        # is still a profile); any other product is a plain term.
        if deg.number:
            shape = rhs
        elif rhs.number:
            shape = deg
        else:
            shape = _Degree(0, False)
        return _Degree(
            min(deg.variables + rhs.variables, 1),
            number,
            value=value,
            profile=shape.profile and not number,
            duration=shape.duration and not number,
            multi=(deg.multi or rhs.multi) and not number,
        )

    def unary(self) -> _Degree:
        """Leading ``+`` / ``-`` signs."""
        negate = False
        while self._peek()[1] in {"+", "-"}:
            negate ^= self._next()[1] == "-"
        deg = self.primary()
        if negate and deg.value is not None:
            deg.value = -deg.value
        return deg

    def primary(self) -> _Degree:  # pylint: disable=too-many-return-statements
        """Numbers, groups, profiles, references, wrappers and params."""
        kind, value, line = self._peek()
        if kind in {"num", "str"}:
            # A string here is a stripped ``{{ ... }}`` template value.
            self._next()
            return _Degree(0, True, value=_lin_number(value) if kind == "num" else None)
        if value == "(":
            self._next()
            deg = self.add_expr()
            self._expect(")")
            return deg
        if value == "[":
            self._skip_group("[", "]")
            return _Degree(0, False, profile=True)
        if kind != "ident":
            raise _LinAbort
        self._next()
        nxt = self._peek()[1]
        if value == "if":
            raise _LinAbort
        if value in _TIME_AGGREGATES and nxt == "{":
            self._skip_group("{", "}")
            inner = self.mul_expr()
            return _Degree(max(inner.variables, 1), False)
        if value in _LIN_INTERP_FUNCS and nxt == "(":
            # interp(T, x...) / pwl(x, T) with data arguments: a coefficient
            self._skip_group("(", ")")
            return _Degree(0, False, profile=True)
        if value in _LIN_CALL_FUNCS and nxt == "(":
            self._next()
            variables = self.add_expr().variables
            while self._peek()[1] == ",":
                self._next()
                variables = max(variables, self.add_expr().variables)
            self._expect(")")
            return _Degree(min(variables, 1), False)
        if nxt == "(":
            # class(...).attr, state(...), prev(...), sum(...)
            self._skip_group("(", ")")
            if value not in _LIN_WRAP_FUNCS and value != "sum":
                self._expect(".")
                kind, attr, _ = self._next()
                if kind != "ident":
                    raise _LinAbort
                if value in _LIN_PARAM_ONLY_CLASSES or (
                    attr in PARAM_ATTRIBUTES and attr not in LP_VARIABLES
                ):
                    # An element parameter is a coefficient (only
                    # `var * var` is non-linear); an attribute that is
                    # both counts as a variable, as in gtopt.
                    return _Degree(0, False)
            return _Degree(1, False)
        if value in _LIN_SINGLETONS and nxt == ".":
            self._next()
            attr = self._next()[1]
            is_duration = value == "block" and attr == "duration"
            return _Degree(0 if is_duration else 1, False, duration=is_duration)
        if nxt == "[":
            if value == "dur":
                self._skip_group("[", "]")
                return _Degree(0, False)
            self._next()
            index = self._next()[1]
            if index == "month" and self._peek()[1] != "]":
                raise _LinAbort  # unclosed bracket: a syntax-check matter
            if index != "month":
                self._add(
                    line,
                    f"Param '{value}' on line {line} is indexed by "
                    f"'[{index}...]': only '[month]' may index a param in a "
                    "constraint",
                    f"Write '{value}[month]' (or the bare '{value}') for a "
                    "monthly param; a stage-indexed param is referenced by "
                    "its bare name.",
                )
                raise _LinAbort
            self._next()
        return _Degree(0, False)


def check_linearity(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Flag the products / quotients / param indexing gtopt rejects.

    Mirrors ``ConstraintParser::multiply_terms``: param x param and
    param x variable are linear (params are coefficients), variable x
    variable is not; a divisor must be a numeric constant; a param may be
    indexed only by ``[month]``.  Statements using syntax this light pass
    does not model (``if ... then``) are skipped.
    """
    findings: list[Finding] = []
    clean = _strip_template_syntax(source)
    for stmt_text, start_line in _split_statements(clean):
        stripped = stmt_text.lstrip()
        if not re.match(r"(?:inactive\s+)?constraint\s", stripped):
            continue
        # Header (name, description, penalty / rhs / scope clauses) ends at
        # the first ':' outside quotes and brackets.
        depth = 0
        quote = ""
        colon = -1
        for idx, ch in enumerate(stmt_text):
            if quote:
                quote = "" if ch == quote else quote
            elif ch in "\"'":
                quote = ch
            elif ch in "([{":
                depth += 1
            elif ch in ")]}":
                depth -= 1
            elif ch == ":" and depth == 0:
                colon = idx
                break
        if colon < 0:
            continue
        body_line = start_line + stmt_text.count("\n", 0, colon)
        try:
            analyser = _LinearityAnalyser(stmt_text[colon + 1 :], body_line, filename)
        except _LinAbort:
            continue
        try:
            analyser.constraint()
        except _LinAbort:
            pass  # findings recorded before the unmodelled syntax are kept
        findings.extend(analyser.findings)
    return findings


#: ``sum{b in W}`` / ``mean{b in W}`` (``parse_time_agg_expr`` in C++).
_TIME_AGGREGATES = frozenset({"sum", "mean"})
_TIME_WINDOWS = ("stage", "day", "week", "month")
#: Longest ``rolling(H)`` window [h] (``max_rolling_hours``).
_MAX_ROLLING_HOURS = 8784.0
_RE_TIME_AGG = re.compile(
    r"\b(?P<func>sum|mean)\s*\{\s*(?P<index>\w+)\s+in\s+(?P<window>[^{}]*?)\s*\}"
    r"\s*(?P<dur>dur\b)?"
)
_RE_ROLLING = re.compile(r"rolling\s*\(\s*(?P<hours>[^()\s]+)\s*\)")


def _time_window_error(window: str) -> str | None:
    """What is wrong in the text of a time window (None = valid)."""
    if window in _TIME_WINDOWS:
        return None
    if not window.startswith("rolling"):
        return f"unknown time window '{window}'"
    rolling = _RE_ROLLING.fullmatch(window)
    hours = _lin_number(rolling["hours"]) if rolling else None
    if hours is None or not 0.0 < hours <= _MAX_ROLLING_HOURS:
        return (
            f"'{window}' needs a number of hours in "
            f"(0, {_MAX_ROLLING_HOURS:g}], e.g. rolling(12)"
        )
    return None


def check_time_windows(
    source: str,
    filename: str = "",
) -> list[Finding]:
    """Check the windows of ``sum{b in W}`` and ``mean{b in W}``.

    Whether a stage has the dates or the order that a window needs depends
    on the case: gtopt checks it when it builds the LP.
    """
    findings: list[Finding] = []
    # Quoted text is blanked, so that positions and lines do not change.
    clean = "\n".join(
        _RE_QUOTED.sub(lambda m: " " * len(m.group(0)), _strip_comments(line))
        for line in _strip_template_syntax(source).splitlines()
    )
    for match in _RE_TIME_AGG.finditer(clean):
        line = clean.count("\n", 0, match.start()) + 1
        error = _time_window_error(match["window"])
        action = "Valid windows: stage, day, week, month, rolling(<hours>)."
        if error is None and match["func"] == "mean" and match["dur"]:
            error = "'mean{...}' already weights every block by its hours"
            action = "Drop 'dur[...] *', or write 'sum{...} dur[...] * ...'."
        if error is not None:
            findings.append(
                Finding(
                    check_id="time_windows",
                    severity=Severity.CRITICAL,
                    message=f"Line {line}: {error}",
                    line=line,
                    file=filename,
                    action=action,
                )
            )
    return findings


_CHECK_FUNCTIONS: dict[str, CheckFunction] = {
    "limits": check_limits,
    "syntax": check_syntax,
    "semicolons": check_semicolons,
    "constraint_names": check_constraint_names,
    "param_declarations": check_param_declarations,
    "element_references": check_element_references,
    "operator_usage": check_operator_usage,
    "domain_clauses": check_domain_clauses,
    "template_variables": check_template_variables,
    "duplicate_names": check_duplicate_names,
    "inactive_constraints": check_inactive_constraints,
    "linearity": check_linearity,
    "filter_keys": check_filter_keys,
    "time_windows": check_time_windows,
}


def run_all_checks(
    source: str,
    enabled_checks: set[str] | None = None,
    filename: str = "",
) -> list[Finding]:
    """Run all enabled checks and return combined findings.

    Parameters
    ----------
    source
        The PAMPL/TAMPL source text.
    enabled_checks
        Set of check IDs to run.  When None, all checks are run.
    filename
        Source filename for diagnostics.

    Returns
    -------
    list[Finding]
        Combined findings from all checks.
    """
    findings: list[Finding] = []

    for check_id, check_fn in _CHECK_FUNCTIONS.items():
        if enabled_checks is not None and check_id not in enabled_checks:
            continue
        findings.extend(check_fn(source, filename))

    # Sort by severity (CRITICAL first), then by line number
    severity_order = {Severity.CRITICAL: 0, Severity.WARNING: 1, Severity.NOTE: 2}
    findings.sort(key=lambda f: (severity_order.get(f.severity, 9), f.line or 0))

    return findings


# ── Helpers ─────────────────────────────────────────────────────────────────


def _strip_comments(line: str) -> str:
    """Remove # and // comments from a line (respecting quoted strings)."""
    result: list[str] = []
    in_single = False
    in_double = False
    i = 0
    while i < len(line):
        ch = line[i]
        if ch == '"' and not in_single:
            in_double = not in_double
        elif ch == "'" and not in_double:
            in_single = not in_single
        elif not in_single and not in_double:
            if ch == "#":
                break
            if ch == "/" and i + 1 < len(line) and line[i + 1] == "/":
                break
        result.append(ch)
        i += 1
    return "".join(result)


def _split_outside_quotes(line: str) -> list[str]:
    """Split *line* at every ``;`` that is not inside a quoted string."""
    parts: list[str] = []
    current: list[str] = []
    quote = ""
    i = 0
    while i < len(line):
        ch = line[i]
        if quote:
            current.append(ch)
            if ch == "\\" and i + 1 < len(line):
                current.append(line[i + 1])
                i += 1
            elif ch == quote:
                quote = ""
        elif ch in "\"'":
            quote = ch
            current.append(ch)
        elif ch == ";":
            parts.append("".join(current))
            current = []
        else:
            current.append(ch)
        i += 1
    parts.append("".join(current))
    return parts


def _strip_template_syntax(source: str) -> str:
    """Remove Jinja2 {{ }} and {% %} blocks for analysis."""
    result = re.sub(r"\{\{.*?\}\}", '""', source)
    result = re.sub(r"\{%.*?%\}", "", result)
    return result


def _has_template_syntax(source: str) -> bool:
    """Return True if the source contains Jinja2 template syntax."""
    return bool(_RE_TEMPLATE_VAR.search(source) or _RE_TEMPLATE_BLOCK.search(source))


def _split_statements(
    source: str,
) -> list[tuple[str, int]]:
    """Split source into statements (delimited by ';').

    Returns a list of (statement_text, start_line_number) tuples.
    """
    statements: list[tuple[str, int]] = []
    lines = source.splitlines()

    current_stmt: list[str] = []
    start_line = 1

    for lineno, line in enumerate(lines, start=1):
        stripped = _strip_comments(line)

        # Handle semicolons within the line (not inside a quoted name,
        # as in gtopt's scanner)
        parts = _split_outside_quotes(stripped)
        for i, part in enumerate(parts):
            if not current_stmt:
                start_line = lineno
            current_stmt.append(part)

            if i < len(parts) - 1:
                # Semicolon was found
                stmt = "\n".join(current_stmt)
                if stmt.strip():
                    statements.append((stmt, start_line))
                current_stmt = []

    # Handle any remaining text (no trailing semicolon)
    if current_stmt:
        stmt = "\n".join(current_stmt)
        if stmt.strip():
            statements.append((stmt, start_line))

    return statements
