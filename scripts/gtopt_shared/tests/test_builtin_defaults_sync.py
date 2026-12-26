# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Drift gate of the built-in option defaults file.

``share/gtopt/gtopt-defaults.conf`` is the single source of truth for
the value of every built-in option default.  This module fails when:

* the copy bundled in ``gtopt_shared/data`` differs from it
  (refresh: ``python tools/defaults_tree.py``);
* an entry has no spec in the C++ schema (``include/gtopt/*_defaults.hpp``)
  or a spec has no entry, or a value does not have the spec's type;
* an entry does not map to a real option (a field of the JSON contract
  in ``json_contracts.json`` / of the C++ options struct);
* an option has neither an entry nor an ``unset`` / ``structured`` /
  ``fixed`` comment line in the file;
* the C++ code holds a default of its own (``value_or(<literal>)``, a
  ``default_*`` constant, a member initializer of ``SDDPOptions``);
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
    "monolithic.mip-start": ("MipStartOptions",),
    "monolithic.mip-start.relax": ("MipStartRelax",),
    "monolithic.mip-start.round": ("MipStartRound",),
    "monolithic.mip-start.domain-rules": ("MipStartDomainRules",),
    "monolithic.mip-start.domain-rules.peak-injection": ("MipStartPeakInjection",),
    "monolithic.mip-start.domain-rules.peak-injection.peak-window": ("MipStartWindow",),
    "monolithic.mip-start.domain-rules.peak-injection.solar-window": (
        "MipStartWindow",
    ),
    "monolithic.mip-start.dive": ("MipStartDive",),
    "monolithic.mip-start.scip-repair": ("MipStartScipRepair",),
    "monolithic.mip-start.unserved-guard": ("MipStartUnservedGuard",),
    "monolithic.mip-start.unserved-check": ("MipUnservedCheck",),
    "monolithic.mip-start.inject": ("MipStartInject",),
    "monolithic.mip-start.skip-proven": ("MipStartSkipProven",),
    "lp-matrix": ("LpMatrixOptions",),
    "lp-matrix.validation": ("LpValidationOptions",),
    "sanity": ("SanityOptions",),
    "sanity.pampl-limits": ("PamplLimits",),
    "input": ("InputOptions",),
    "integrity": ("IntegrityOptions",),
    "gas": ("GasOptions",),
    "reserve-market": ("ReserveMarketOptions",),
    "future-cost": ("FutureCost",),
    "simulation": ("Simulation",),
}

#: Sections of elements, not of an option group: their other fields are
#: case data (uid, name, files), so the file need not name every field.
ELEMENT_SECTIONS = frozenset({"future-cost", "simulation"})

#: Entries that are not a JSON field of their group but still the default of
#: a real option: ``{(section, key): option they are the default of}``.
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
    # solver_options fields in the SDDP passes, when nothing sets them.
    ("sddp", "pass-algorithm"): "SolverOptions::algorithm",
    ("sddp", "pass-threads"): "SolverOptions::threads",
    ("sddp", "pass-scaling"): "SolverOptions::scaling",
    # solver_options.barrier_solver = auto in a monolithic solve.
    ("monolithic", "barrier-solver"): "SolverOptions::barrier_solver",
    # raw_invalid_rows in confidential mode.
    ("reserve-market", "raw-invalid-rows-confidential"): (
        "ReserveMarketOptions::raw_invalid_rows"
    ),
}

#: Reads of an option with a literal that is not its default: they ask
#: whether the user gave a value, or print it.  ``(file, field)``.
PRESENCE_READS = frozenset(
    {
        # 0 = "not given"; PlanningLP::write_out then takes the default
        ("include/gtopt/planning_options_lp.hpp", "output_buffer_cells"),
        # warns when the user asks for a mean shift that is ignored
        ("source/sddp_method.cpp", "mean_shift"),
        # the log line shows "(default)"
        ("source/gtopt_lp_runner.cpp", "input_directory"),
        ("source/gtopt_lp_runner.cpp", "output_directory"),
    }
)

#: SolverOptions fallbacks compiled into the solver plugins, which cannot
#: read the defaults file.  LinearInterface fills the unset options from the
#: file before it calls a plugin; both must agree:
#: ``{(file, C++ text): (solver key, value)}``.
PLUGIN_FALLBACKS: dict[tuple[str, str], tuple[str, str]] = {
    ("include/gtopt/solver_options.hpp", "deterministic_parallel.value_or(false)"): (
        "deterministic-parallel",
        "false",
    ),
    ("include/gtopt/solver_options.hpp", "accept_optimal_infeas.value_or(true)"): (
        "accept-optimal-infeas",
        "true",
    ),
    ("include/gtopt/solver_options.hpp", "reset_native_params.value_or(true)"): (
        "reset-native-params",
        "true",
    ),
    ("include/gtopt/solver_options.hpp", "mip_polish.value_or(true)"): (
        "mip-polish",
        "true",
    ),
    (
        "plugins/highs/highs_solver_backend.cpp",
        "cold_solve_without_basis.value_or(true)",
    ): ("cold-solve-without-basis", "true"),
    ("plugins/highs/highs_solver_backend.cpp", "mip_speed_profile.value_or(false)"): (
        "mip-speed-profile",
        "false",
    ),
    (
        "plugins/highs/highs_solver_backend.cpp",
        "basis_lu.value_or(BasisLu::automatic)",
    ): ("basis-lu", "auto"),
    (
        "plugins/highs/highs_solver_backend.cpp",
        "hipo_engine.value_or(HipoEngine::automatic)",
    ): ("hipo-engine", "auto"),
    (
        "plugins/highs/highs_solver_backend.cpp",
        "mip_root_diving.value_or(MipRootDiving::automatic)",
    ): ("mip-root-diving", "auto"),
    ("include/gtopt/solver_enums.hpp", "bs.value_or(BarrierSolver::automatic)"): (
        "barrier-solver",
        "auto",
    ),
}

#: ``fixed`` lines of [solver] -> C++ member initializer of SolverOptions.
FIXED_SOLVER_VALUES: dict[str, str] = {
    "algorithm": "LPAlgo algorithm {LPAlgo::default_algo};",
    "threads": "int threads {0};",
    "presolve": "bool presolve {true};",
    "log-level": "int log_level {0};",
    "crossover": "CrossoverMode crossover {CrossoverMode::automatic};",
    "advanced-basis": "bool advanced_basis {false};",
    "max-fallbacks": "int max_fallbacks {2};",
}

#: SDDPOptions member -> key of the file when the names differ.
SDDP_MEMBER_KEYS: dict[str, tuple[str, str]] = {
    "cut_sharing": ("sddp", "cut-sharing-mode"),
    "integer_cuts": ("sddp", "integer-cuts-mode"),
    "forward_sampling": ("sddp", "forward-sampling-mode"),
    "elastic_filter_mode": ("sddp", "elastic-mode"),
    "enable_api": ("sddp", "api-enabled"),
    "boundary_cut_sharing": ("future-cost", "sharing"),
    "boundary_cuts_mode": ("future-cost", "mode"),
    "boundary_max_iterations": ("future-cost", "iteration-limit"),
    "boundary_cut_filter": ("future-cost", "cut-filter"),
    "missing_cut_var_mode": ("future-cost", "missing-cut-var-mode"),
    "boundary_cuts_valuation": ("future-cost", "valuation"),
    "boundary_cuts_mean_shift": ("future-cost", "mean-shift"),
}

#: options-sheet rows whose template value is an example, not the default.
TEMPLATE_EXAMPLE_VALUES = frozenset(
    {
        "annual_discount_rate",  # template shows a typical 10 % rate
        "output_compression",  # the template writes gzip; gtopt's own is zstd
        "scale_theta",  # template shows 1000 (milliradians); unset = auto
    }
)

_SPEC_RE = re.compile(
    r"defaults_spec::(boolean|integer|real|string|choice|enumeration<[\w:]+>)\(\s*"
    r'"([a-z.-]+)",\s*"([a-z0-9-]+)"'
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
        "`python tools/defaults_tree.py`"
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
        else:  # string / choice / enumeration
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
@pytest.mark.parametrize("section", sorted(set(SECTION_CONTRACTS) - ELEMENT_SECTIONS))
def test_every_option_field_is_in_the_file(section: str) -> None:
    """Each option has an entry or an ``unset`` / ``structured`` / ``fixed``
    comment line; there is no list of exceptions."""
    types = _types()
    d = _source_defaults()
    entries = {bd.snake(k) for k in d.section(section)}
    notes = {bd.snake(k) for k in d.notes.get(section, {})}
    fields: set[str] = set()
    for contract in SECTION_CONTRACTS[section]:
        skip = set(jc.DEPRECATED_KEYS.get(contract, {}))
        skip |= set(jc.REMOVED_KEYS.get(contract, {}))
        fields |= set(types[contract]["fields"]) - skip
    # A nested object with a section of its own needs no comment here.
    known = {c for cs in SECTION_CONTRACTS.values() for c in cs}
    nested = {
        f
        for contract in SECTION_CONTRACTS[section]
        for f, typ in types[contract].get("nested", {}).items()
        if typ in known
    }
    missing = sorted(fields - entries - notes - nested)
    assert not missing, (
        f"[{section}] options that share/gtopt/gtopt-defaults.conf does not "
        f"name: {missing}.  Add an entry + its C++ spec, or a comment "
        "'# <key>: unset = <what gtopt does>'"
    )
    assert not entries & notes, "both an entry and a comment"
    assert not notes - fields, f"[{section}] comments of unknown options"


@needs_checkout
def test_every_option_group_has_a_section() -> None:
    """A new ``*_options`` object needs a section of its own."""
    known = {c for cs in SECTION_CONTRACTS.values() for c in cs}
    notes = _source_defaults().notes["planning"]
    nested = _types()["PlanningOptions"]["nested"]
    missing = [
        f for f, typ in nested.items() if typ not in known and bd.kebab(f) not in notes
    ]
    assert not missing, missing


_VALUE_OR_RE = re.compile(
    r"\b(\w+)\s*\.value_or\(\s*"
    r"(true|false|[+-]?[\d.][\w.'+-]*|\"[^\"]+\"|std::string\s*\{\"[^\"]+\"\}"
    r"|\w+::\w+)\s*\)"
)
_LITERAL_CONSTANT_RE = re.compile(
    r"constexpr\s+[\w:]+\s+default_(\w+)\s*(?:=|\{)\s*([^;{}]+)"
)


def _cpp_files() -> list[Path]:
    repo = _repo()
    return sorted(
        [
            *(repo / "source").glob("*.cpp"),
            *(repo / "standalone").rglob("*.cpp"),
            *(repo / "include" / "gtopt").glob("*.hpp"),
        ]
    )


def _option_only_fields() -> set[str]:
    """Fields with an entry whose name no other JSON type uses."""
    group_types = {c for cs in SECTION_CONTRACTS.values() for c in cs}
    other = {
        f
        for name, t in _types().items()
        if name not in group_types
        for f in t["fields"]
    }
    # `enabled`, `tolerance`: too general to tell from the name alone
    names = [bd.snake(k) for _s, k, _v in _source_defaults().entries()]
    return {n for n in names if names.count(n) == 1} - other


@needs_checkout
def test_no_default_value_in_the_code() -> None:
    """``option.value_or(<literal>)`` and ``default_<option> = <literal>``
    are second sources of a default."""
    fields = _option_only_fields()
    repo = _repo()
    bad = []
    seen = set()
    for path in _cpp_files():
        rel = path.relative_to(repo).as_posix()
        text = path.read_text(encoding="utf-8")
        for m in _VALUE_OR_RE.finditer(text):
            name, literal = m.groups()
            if name not in fields or "::default_" in literal:
                continue
            line = text.count("\n", 0, m.start()) + 1
            if (rel, name) in PRESENCE_READS:
                seen.add((rel, name))
                continue
            fallback = f"{name}.value_or({literal})"
            if (rel, fallback) in PLUGIN_FALLBACKS:
                continue
            bad.append(f"{rel}:{line}: {fallback}")
        for m in _LITERAL_CONSTANT_RE.finditer(text):
            name = m.group(1).removeprefix("sddp_").removeprefix("cascade_")
            if name not in fields or m.group(2).lstrip().startswith("DefaultRef"):
                continue
            before = text[: m.start()].rstrip().removesuffix("static").rstrip()
            if before.endswith("#else"):
                continue  # the build without Arrow writes CSV
            line = text.count("\n", 0, m.start()) + 1
            bad.append(f"{rel}:{line}: default_{m.group(1)} = {m.group(2).strip()}")
    assert not bad, (
        "option defaults written in the code; use "
        'DefaultRef<T> {"section", "key"}:\n' + "\n".join(bad)
    )
    assert seen == PRESENCE_READS, "stale PRESENCE_READS"


@needs_checkout
def test_sddp_options_members_read_the_file() -> None:
    """The engine struct ``SDDPOptions`` is no second source either."""
    text = (_repo() / "include/gtopt/sddp_types.hpp").read_text(encoding="utf-8")
    body = text[text.index("struct SDDPOptions  //") :]
    body = body[: body.index("\n};")]
    keys = {(s, k) for s, k, _v in _source_defaults().entries()}
    bad = []
    checked = 0
    for m in re.finditer(
        r"(?m)^  ([\w:<>]+) (\w+) \{([^{}]*(?:\{[^{}]*\}[^{}]*)?)\};", body
    ):
        ctype, name, init = m.groups()
        key = SDDP_MEMBER_KEYS.get(name, ("sddp", bd.kebab(name)))
        if key not in keys or ctype.startswith(("std::optional", "Opt")):
            continue
        checked += 1
        if not re.search(rf'DefaultRef<[\w:]+> \{{\s*"{key[0]}",\s*"{key[1]}"', init):
            bad.append(f"{name} {{{init.strip()}}}")
    assert checked > 100, "SDDPOptions members not found / not parsed"
    assert not bad, bad


@needs_checkout
def test_solver_values_of_the_plugins_match_the_file() -> None:
    repo = _repo()
    d = _source_defaults()
    for (rel, cpp), (key, value) in PLUGIN_FALLBACKS.items():
        assert cpp in (repo / rel).read_text(encoding="utf-8"), f"{rel}: {cpp}"
        assert d.texts["solver"][key] == value, key
    fixed = {k: n.text for k, n in d.notes["solver"].items() if n.kind == "fixed"}
    assert set(fixed) == set(FIXED_SOLVER_VALUES)
    header = (repo / "include/gtopt/solver_options.hpp").read_text(encoding="utf-8")
    spelling = {"default": "default_algo", "auto": "automatic"}
    for key, member in FIXED_SOLVER_VALUES.items():
        assert f"  {member}" in header, member
        value = fixed[key].split(" ", 1)[0]
        cpp_value = member.split("{")[1].split("}")[0].split("::")[-1]
        assert spelling.get(value, value) == cpp_value, key
    # `fixed` is for the plugin ABI only.
    others = [
        (sec, k)
        for sec, items in d.notes.items()
        for k, n in items.items()
        if n.kind == "fixed" and sec != "solver"
    ]
    assert not others, others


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
