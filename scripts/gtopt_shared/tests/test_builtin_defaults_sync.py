# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Drift gate of the built-in option defaults file.

``share/gtopt/gtopt-defaults.conf`` is the single source of truth for
the value of every built-in option default.  This module fails when:

* the copy bundled in ``gtopt_shared/data`` differs from it
  (refresh: ``python -m gtopt_shared.builtin_defaults --update``);
* an entry has no spec in the C++ schema (``include/gtopt/*_defaults.hpp``)
  or a spec has no entry, or a value does not have the spec's type;
* an entry does not map to a real option (a field of the JSON contract
  in ``json_contracts.json`` / of the C++ options struct);
* an option field of a migrated group has no entry and is not listed
  below as having no built-in default;
* ``options_meta.OPTIONS_FIELDS`` or the default column of
  ``docs/planning-options.md`` disagrees with the file.
"""

from __future__ import annotations

import re
from pathlib import Path

import pytest

from gtopt_shared import builtin_defaults as bd
from gtopt_shared import json_contracts as jc
from gtopt_shared import options_meta

REPO_ROOT = jc.find_repo_root(Path(__file__))

needs_checkout = pytest.mark.skipif(
    REPO_ROOT is None, reason="gtopt C++ sources not available (wheel install)"
)

#: Defaults-file section -> JSON contract types whose fields it holds.
SECTION_CONTRACTS: dict[str, tuple[str, ...]] = {
    "planning": ("PlanningOptions",),
    "model": ("ModelOptions",),
    "sddp": ("SddpOptions",),
    "cascade": ("CascadeOptions", "CascadeLevel", "CascadeTransition"),
    "solver": ("SolverOptions",),
    "monolithic": ("MonolithicOptions",),
    "lp-matrix": ("LpMatrixOptions",),
    "sanity": ("SanityOptions",),
}

#: Entries that are not a JSON field of their group but still a real option:
#: ``{(section, key): option they are the default of}``.
NON_CONTRACT_ENTRIES: dict[tuple[str, str], str] = {
    # C++ SddpOptions fields set from the CLI (--cpu-factor /
    # --memory-limit), not part of the JSON contract.
    ("sddp", "pool-cpu-factor"): "SddpOptions::pool_cpu_factor",
    ("sddp", "pool-memory-limit-mb"): "SddpOptions::pool_memory_limit_mb",
    # Default of pool_cpu_factor for the LP-build pool when it is unset.
    ("sddp", "build-pool-cpu-factor"): "SddpOptions::pool_cpu_factor",
    # Default of max_iterations for cascade level 0 only, when neither the
    # level nor the global cascade budget sets a cap.
    ("sddp", "max-iterations-level0"): "SddpOptions::max_iterations",
}

#: Option fields of a migrated group with NO built-in default: unset has
#: its own meaning (feature off / all / per-case data / derived value) or
#: the field is structured (array / sub-object).
NO_BUILTIN_DEFAULT: dict[str, frozenset[str]] = {
    "model": frozenset(
        {
            "commitment_breaks",  # array; unset = no breaks
            "seepage_mode_reservoirs",  # array; unset = every reservoir
            "contingency_min_kv",  # unset = every voltage
            "contingency_penalty",  # unset = hard N-1 rows
            "continuous_phases",  # unset = no phase relaxed
            "skip_commitment",  # unset = commitment active (SDDP+UC as before)
            "demand_fail_segments",  # array; unset = demand_fail_cost
            "dlr_limit_mode",  # unset = per-line rule
            "emission_slack_zone",  # unset = automatic (the only zone)
            "hydro_spill_cost",  # unset = element fail_cost / 0
            "hydro_use_value",  # unset = element use_value / 0
            "ldf_boundary_pf_cap",  # unset = ldf_boundary_pf
            "ldf_boundary_pf_ind",  # unset = ldf_boundary_pf
            "ldf_voltage_max",  # unset = no mixed LinDistFlow zone
            "line_impedance_units",  # unset = no declared unit (per line)
            "lossless",  # unset = follows the forced line-loss switch
            "ac_check_emit_operating_points",  # unset = off (opt-in output)
            "long_transition",  # unset = none
            "loss_allocation_mode",  # unset = follows the losses mode
            "loss_flow_abs_cost",  # unset = no |f| proxy (opt-in)
            "loss_overflow_cost",  # unset = demand_fail_cost
            "naming_dialect",  # unset = no dialect enforced
            "f_base",  # unset = not fixed (stability keeps its default)
            "objective_mode",  # unset = cost objective
            "operating_map_mode",  # unset = each map's own formulation
            "price_convention",  # unset = no market preset
            "reserve_shortage_cost",  # unset = per-zone cost
        }
    ),
    "sddp": frozenset(
        {
            "alpha_min",  # unset = no bound
            "aperture_directory",  # unset = none
            "aperture_drop_fcuts",  # deprecated, ignored
            "aperture_system_file",  # unset = none
            "apertures",  # array; unset = Phase.apertures
            "backward_solver_options",  # sub-object
            "cuts_input_file",  # unset = none
            "elastic_base_cost",  # unset = per-phase mean energy weight
            "forward_max_fallbacks",  # unset = solver_options.max_fallbacks
            "forward_solver_options",  # sub-object
            "lp_debug_passes",  # unset = none
            "markov_states",  # array
            "markov_transition",  # array
            "num_apertures",  # unset = all apertures of the phase
            "aperture_quantile",  # unset = aperture_selection_mode decides
            "sentinel_file",  # unset = none
        }
    ),
    "cascade": frozenset(
        {
            # transition state map: unset = none
            "inherit_cuts_state_map_file",
            # sub-objects / arrays of CascadeOptions
            "model_options",
            "sddp_options",
            "level_array",
            # per-level data without a built-in default
            "uid",
            "name",
            "active",
            "system_file",
            "aperture_system_file",
            "exclude_files",  # array; unset = no file filter
            "only_files",  # array; unset = no file filter
            "ampl",  # map; unset = the global PAMPL option values
            "transition",
        }
    ),
}

#: Option fields WITH a built-in default that still lives in the code (not
#: migrated yet).  An entry here must not have a file entry.
NOT_YET_MIGRATED: dict[str, frozenset[str]] = {
    # AC feasibility check / LinDistFlow AC options (AC-OPF merge, landed
    # while the migration was in review): defaults still in the code.
    "model": frozenset(
        {
            # N-1 contingency options (defaults in ContingencyConfig)
            "contingency_mode",
            "contingency_auto",
            "contingency_phases",
            "contingency_screening",
            "contingency_rating",
            "contingency_tolerance",
            "contingency_max_rows_per_round",
            "contingency_max_rounds",
            "contingency_lodf_threshold",
            "contingency_islanding",
            "contingency_corrective_minutes",
            "contingency_post_rating",
            "contingency_copy",
            # battery simultaneity options (defaults in the code)
            "battery_energy_envelope",
            "battery_simultaneity_check",
            "battery_simultaneity_tol",
            "battery_mode_binary",
            # battery single-flow options (defaults in the code)
            "battery_flow_mode",
            "battery_spill_check",
            "battery_spill_tol",
            # demand emin formulation (default in the code)
            "demand_emin_mode",
            # AC check options of the ac-transmission stack (defaults in the code)
            "ac_check_max_mip_resolves",
            "ac_check_reactive_candidate_cost",
            "ac_check_reactive_candidate_model",
            "ac_check_reactive_candidates_pv",
            "ac_check_reactive_invest",
            "ac_check_reoptimize_investment",
            "ac_check_shunt_dispatch",
            "ac_check_vmin_floor",
            "ac_check_voltage_trust_region",
            # candidate KVL build indicator (default fraction, in the code)
            "candidate_line_kvl_indicator",
            "ac_check",
            "ac_check_base_mva",
            "ac_check_block_hours",
            "ac_check_block_selectors",
            "ac_check_block_uids",
            "ac_check_blocks",
            "ac_check_blocks_per_selector",
            "ac_check_calibrate",
            "ac_check_calibrate_margin",
            "ac_check_calibrate_slack_q",
            "ac_check_calibrate_zones",
            "ac_check_chunk_mode",
            "ac_check_chunk_size",
            "ac_check_cold_start",
            "ac_check_derate_damping",
            "ac_check_derate_freeze_after",
            "ac_check_derate_strategy",
            "ac_check_derate_tolerance",
            "ac_check_iterations",
            "ac_check_linear_solver",
            "ac_check_loss_update",
            "ac_check_lu_growth_limit",
            "ac_check_lu_pivot_mode",
            "ac_check_lu_threshold_fallback",
            "ac_check_mva_update",
            "ac_check_q_limits",
            "ac_check_reactive_candidates",
            "ac_check_reactive_step",
            "ac_check_selection_scope",
            "ac_check_shunt_control",
            "ac_check_slack",
            "ac_check_subset_apply",
            "ac_check_threads",
            "ac_check_tie_mode",
            "ac_check_lindistflow",
            "ac_check_slack_buses",
            "ac_check_voltage_control",
            "ac_check_pv_dispatched",
            "ac_check_q_limits_retry",
            "ac_check_tolerance",
            "ac_check_validator",
            "ac_check_voltage_row_cost",
            "ac_check_voltage_rows",
            "ac_check_warm_max_iterations",
            "ac_check_warm_start",
            "ldf_ac_block_stride",
            "ldf_ac_check",
            "ldf_ac_fractional",
            "ldf_ac_method",
            "ldf_ac_slack",
            "ldf_ac_threads",
            "ldf_ac_tolerance",
            "ldf_calibrate",
            "ldf_slp_damping",
            "ldf_slp_fix_integers",
            "ldf_slp_iterations",
            "ldf_slp_obj_tolerance",
            "ldf_slp_tolerance",
            "ldf_slp_trust_region",
            "ldf_use_smax",
            "ldf_use_vset",
        }
    ),
    # inherited-cut transfer checks (defaults in the code)
    "cascade": frozenset(
        {
            "demand_loss_estimate",
            "demand_loss_scale",
            "inherit_cuts_key_match",
            "inherit_cuts_key_mismatch",
            "inherit_cuts_lb_failed",
            "inherit_cuts_lb_tol",
            "inherit_cuts_max_loss",
        }
    ),
}

#: options-sheet rows whose template value is an example, not the default.
TEMPLATE_EXAMPLE_VALUES = frozenset(
    {
        "annual_discount_rate",  # template shows a typical 10 % rate
        "scale_theta",  # template shows 1000 (milliradians); unset = auto
    }
)

_SPEC_RE = re.compile(
    r"defaults_spec::(boolean|integer|real|string|enumeration<[\w:]+>)\(\s*"
    r'"([a-z-]+)",\s*"([a-z0-9-]+)"'
)


def _repo() -> Path:
    assert REPO_ROOT is not None
    return REPO_ROOT


def _source_defaults() -> bd.BuiltinDefaults:
    return bd.load_defaults(_repo() / "share" / "gtopt" / bd.DEFAULTS_FILE_NAME)


def _cpp_specs() -> dict[tuple[str, str], str]:
    specs: dict[tuple[str, str], str] = {}
    for hdr in sorted((_repo() / "include" / "gtopt").glob("*_defaults.hpp")):
        for kind, sec, key in _SPEC_RE.findall(hdr.read_text(encoding="utf-8")):
            assert (sec, key) not in specs, f"duplicate spec [{sec}] {key} ({hdr})"
            specs[(sec, key)] = kind.split("<", 1)[0]
    return specs


def _types() -> dict[str, dict]:
    return jc.load_snapshot()["types"]


@needs_checkout
def test_bundled_copy_is_byte_identical() -> None:
    source = _repo() / "share" / "gtopt" / bd.DEFAULTS_FILE_NAME
    assert bd.bundled_defaults_path().read_bytes() == source.read_bytes(), (
        "gtopt_shared/data/gtopt-defaults.conf is stale: run "
        "`python -m gtopt_shared.builtin_defaults --update`"
    )


@needs_checkout
def test_file_and_cpp_schema_agree() -> None:
    specs = _cpp_specs()
    entries = {(s, k): v for s, k, v in _source_defaults().entries()}
    assert specs, "no defaults_spec:: entries found in include/gtopt"
    assert sorted(set(entries) - set(specs)) == [], "entries without a C++ spec"
    assert sorted(set(specs) - set(entries)) == [], "C++ specs without an entry"
    for (sec, key), kind in specs.items():
        value = entries[(sec, key)]
        where = f"[{sec}] {key} = {value!r} ({kind})"
        if kind == "boolean":
            assert isinstance(value, bool), where
        elif kind == "integer":
            assert isinstance(value, int) and not isinstance(value, bool), where
        elif kind == "real":
            assert isinstance(value, (int, float)), where
            assert not isinstance(value, bool), where
        else:  # string / enumeration
            assert isinstance(value, str), where


@needs_checkout
def test_every_entry_maps_to_a_real_option() -> None:
    types = _types()
    bad = []
    for sec, key, _v in _source_defaults().entries():
        if (sec, key) in NON_CONTRACT_ENTRIES:
            continue
        fields: set[str] = set()
        for contract in SECTION_CONTRACTS[sec]:
            fields |= set(types[contract]["fields"])
        if bd.snake(key) not in fields:
            bad.append(f"[{sec}] {key}")
    assert not bad, f"entries that are not an option field: {bad}"


@needs_checkout
@pytest.mark.parametrize("section", sorted(NO_BUILTIN_DEFAULT))
def test_every_option_field_has_an_entry(section: str) -> None:
    types = _types()
    keys = {bd.snake(k) for k in _source_defaults().section(section)}
    pending = NOT_YET_MIGRATED.get(section, frozenset())
    missing = []
    for contract in SECTION_CONTRACTS[section]:
        skip = set(jc.DEPRECATED_KEYS.get(contract, {}))
        skip |= set(jc.REMOVED_KEYS.get(contract, {}))
        for f in types[contract]["fields"]:
            if f in keys or f in skip or f in NO_BUILTIN_DEFAULT[section]:
                continue
            if f in pending:
                continue
            missing.append(f"{contract}.{f}")
    assert not missing, (
        f"[{section}] option fields without a defaults entry (add one to "
        f"share/gtopt/gtopt-defaults.conf + the C++ schema, or list them in "
        f"NO_BUILTIN_DEFAULT): {missing}"
    )
    # The waiver list must not go stale either.
    stale = [
        f
        for f in NO_BUILTIN_DEFAULT[section] | pending
        if f in keys
        or not any(f in types[c]["fields"] for c in SECTION_CONTRACTS[section])
    ]
    assert not stale, f"stale NO_BUILTIN_DEFAULT[{section!r}] entries: {stale}"


def _sheet_section(key: str) -> tuple[str, str]:
    """options-sheet row key -> (section, json field) of the defaults file."""
    if key in options_meta.MODEL_OPTION_KEYS:
        return "model", key
    if key in options_meta.SDDP_OPTION_KEYS:
        return "sddp", key
    if key.startswith("cascade_"):
        return "cascade", key.removeprefix("cascade_")
    if key.startswith("solver_"):
        return "solver", key.removeprefix("solver_")
    if key.startswith("sanity_"):
        return "sanity", key.removeprefix("sanity_")
    return "planning", key


def _same(a: object, b: object) -> bool:
    if isinstance(a, bool) or isinstance(b, bool):
        return a is b
    if isinstance(a, (int, float)) and isinstance(b, (int, float)):
        return float(a) == pytest.approx(float(b))
    return a == b


def test_options_sheet_defaults_match_the_file() -> None:
    d = bd.builtin_defaults()
    bad = []
    for key, _desc, default in options_meta.OPTIONS_FIELDS:
        if default is None or key in TEMPLATE_EXAMPLE_VALUES:
            continue
        sec, field = _sheet_section(key)
        conf_key = bd.kebab(field)
        if conf_key not in d.section(sec):
            continue
        if not _same(default, d.get(sec, conf_key)):
            bad.append(f"{key}: sheet {default!r} != [{sec}] {d.get(sec, conf_key)!r}")
    assert not bad, bad


def test_template_examples_are_real_rows() -> None:
    rows = {key for key, _d, _v in options_meta.OPTIONS_FIELDS}
    assert TEMPLATE_EXAMPLE_VALUES <= rows


#: docs/planning-options.md heading -> defaults-file section.
_DOC_SECTIONS = {
    "## ModelOptions Fields": "model",
    "## SddpOptions Fields": "sddp",
    "## SanityOptions Fields": "sanity",
}

_ROW_RE = re.compile(r"^\| `([a-z0-9_]+)` \| [^|]+ \| `([^`|]+)` \|")


def _doc_literal(text: str) -> object | None:
    text = text.strip().strip('"')
    if text in ("--", ""):
        return None
    return bd.parse_value(text)


@needs_checkout
def test_docs_default_column_matches_the_file() -> None:
    doc = (_repo() / "docs" / "planning-options.md").read_text(encoding="utf-8")
    d = _source_defaults()
    section = None
    bad = []
    checked = 0
    for line in doc.splitlines():
        if line.startswith("## "):
            section = _DOC_SECTIONS.get(line.strip())
            continue
        if section is None:
            continue
        m = _ROW_RE.match(line)
        if not m:
            continue
        field, literal = m.groups()
        conf_key = bd.kebab(field)
        if conf_key not in d.section(section):
            continue
        value = _doc_literal(literal)
        if value is None:
            continue
        checked += 1
        if not _same(value, d.get(section, conf_key)):
            bad.append(
                f"{section}.{field}: docs `{literal}` != {d.texts[section][conf_key]}"
            )
    assert checked > 20, "docs tables not found / not parsed"
    assert not bad, bad
