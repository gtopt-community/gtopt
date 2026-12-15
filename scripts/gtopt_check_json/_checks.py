# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Library of validation checks for gtopt JSON planning files.

Each public ``check_*`` function accepts a *planning* dict and returns a list
of :class:`Finding` objects.  The :func:`run_all_checks` function orchestrates
every check and returns a combined list.

Implementation is split across domain-specific sub-modules:

- :mod:`._checks_common`      -- Finding data model and shared helpers
- :mod:`._general_checks`     -- Uniqueness, SDDP options, boundary cuts, AI
- :mod:`._reference_checks`   -- Element reference validation
- :mod:`._topology_checks`    -- Bus connectivity and topology
- :mod:`._hydro_checks`       -- Hydro, cascade, battery, capacity adequacy

This module re-exports every public name so that existing imports from
``gtopt_check_json._checks`` continue to work unchanged.
"""

from typing import Any

from gtopt_shared.checks import CheckRegistry, CheckSpec

# -- Re-export data model ---------------------------------------------------
from gtopt_check_json._checks_common import (
    Finding,
    Severity,
    _ELEMENT_ARRAYS,
    _build_uid_name_maps,
    _extract_scalar_values,
    _get_name_set,
    _get_uid_set,
    _resolve_bus_lookup,
    _resolve_bus_ref,
    _resolve_uid_ref,
)

# -- Re-export general checks -----------------------------------------------
from gtopt_check_json._general_checks import (
    _build_state_variable_names,
    check_ai_system_analysis,
    check_boundary_cuts,
    check_cascade_solver_type,
    check_demand_fail_segments,
    check_demand_lmax_nonneg,
    check_future_cost_aliases,
    check_name_uniqueness,
    check_schema_keys,
    check_sddp_options,
    check_simulation_mode,
    check_uid_uniqueness,
)

# -- Re-export hydro / cascade checks ---------------------------------------
from gtopt_check_json._hydro_checks import (
    check_affluent_nonneg,
    check_battery_efficiency,
    check_capacity_adequacy,
    check_cascade_levels,
    check_seepage_at_vmin,
    check_state_bound_rules,
)

# -- Re-export reference checks ---------------------------------------------
from gtopt_check_json._reference_checks import (
    check_element_references,
)

# -- Re-export engine-side validation (delegates to gtopt --lp-only) --------
from gtopt_check_json._engine_validate import (
    check_engine_validate,
)

# -- Re-export topology checks ----------------------------------------------
from gtopt_check_json._topology_checks import (
    IslandInfo,
    _BusAnalysis,
    _bus_connectivity_analysis,
    analyse_bus_islands,
    check_bus_connectivity,
    check_unreferenced_elements,
)

# ---------------------------------------------------------------------------
# Registry and runner
# ---------------------------------------------------------------------------


def _spec(check_id: str, fn: Any, *needs: str) -> CheckSpec:
    return CheckSpec(check_id, fn, needs=frozenset(needs))


# Registry of all checks, in output order (gtopt_shared.checks).
CHECKS = CheckRegistry(
    [
        _spec("schema_keys", check_schema_keys),
        _spec("uid_uniqueness", check_uid_uniqueness),
        _spec("name_uniqueness", check_name_uniqueness),
        _spec("demand_lmax_nonneg", check_demand_lmax_nonneg),
        _spec("demand_fail_segments", check_demand_fail_segments),
        _spec("affluent_nonneg", check_affluent_nonneg),
        _spec("element_references", check_element_references),
        _spec("bus_connectivity", check_bus_connectivity),
        _spec("unreferenced_elements", check_unreferenced_elements),
        _spec("capacity_adequacy", check_capacity_adequacy),
        _spec("battery_efficiency", check_battery_efficiency),
        _spec("seepage_at_vmin", check_seepage_at_vmin),
        _spec("cascade_levels", check_cascade_levels),
        _spec("state_bound_rules", check_state_bound_rules),
        _spec("simulation_mode", check_simulation_mode),
        _spec("sddp_options", check_sddp_options),
        _spec("cascade_solver_type", check_cascade_solver_type),
        _spec("future_cost_aliases", check_future_cost_aliases),
        _spec("boundary_cuts", check_boundary_cuts, "base_dir"),
        _spec("engine_validate", check_engine_validate, "json_paths", "base_dir"),
        _spec("ai_system_analysis", check_ai_system_analysis, "ai_options"),
    ]
)

# Legacy view: (check_id, function, needs_ai).
_CHECK_REGISTRY: list[tuple[str, Any, bool]] = [
    (s.check_id, s.fn, "ai_options" in s.needs) for s in CHECKS
]


def run_all_checks(
    planning: dict[str, Any],
    enabled_checks: set[str] | None = None,
    ai_options: Any = None,
    base_dir: str = "",
    json_paths: list[str] | None = None,
) -> list[Finding]:
    """Run all enabled checks and return combined findings.

    Parameters
    ----------
    planning:
        The merged planning dict (loaded from JSON).
    enabled_checks:
        Set of check IDs to run.  ``None`` means all non-AI checks.
    ai_options:
        AI options for the AI system analysis check.  ``None`` disables it.
    base_dir:
        Case directory for resolving relative file paths.
    json_paths:
        Original JSON paths the user passed; needed by ``engine_validate``
        to invoke the gtopt binary on the same inputs.
    """
    return CHECKS.run(
        planning,
        enabled_checks,
        run_costly=True,
        ai_options=ai_options,
        base_dir=base_dir,
        json_paths=json_paths,
    )


# Ensure all re-exported names are visible to static analysis and wildcard
# imports.
__all__ = [
    "Finding",
    "IslandInfo",
    "Severity",
    "_BusAnalysis",
    "CHECKS",
    "_CHECK_REGISTRY",
    "_ELEMENT_ARRAYS",
    "_build_state_variable_names",
    "_build_uid_name_maps",
    "_bus_connectivity_analysis",
    "_extract_scalar_values",
    "_get_name_set",
    "_get_uid_set",
    "_resolve_bus_lookup",
    "_resolve_bus_ref",
    "_resolve_uid_ref",
    "analyse_bus_islands",
    "check_affluent_nonneg",
    "check_ai_system_analysis",
    "check_battery_efficiency",
    "check_boundary_cuts",
    "check_bus_connectivity",
    "check_capacity_adequacy",
    "check_cascade_levels",
    "check_cascade_solver_type",
    "check_demand_lmax_nonneg",
    "check_element_references",
    "check_engine_validate",
    "check_future_cost_aliases",
    "check_name_uniqueness",
    "check_schema_keys",
    "check_sddp_options",
    "check_seepage_at_vmin",
    "check_simulation_mode",
    "check_state_bound_rules",
    "check_uid_uniqueness",
    "check_unreferenced_elements",
    "run_all_checks",
]
