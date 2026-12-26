#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate the catalogue of every gtopt option from the code.

The catalogue is extracted from the sources, never from the docs; the
docs are only cross-checked against it.  Surfaces:

* ``gtopt-cli``   the C++ command line (``make_options_description`` in
  ``include/gtopt/main_options.hpp``);
* ``gtopt-json``  the planning-JSON ``options`` block and its sub-blocks,
  from the daw_json_link contracts (``include/gtopt/json/``); every entry
  is also a ``--set`` key (``set_key``);
* ``gtopt-conf``  the ``[gtopt]`` section of ``.gtopt.conf``;
* ``gtopt-env``   ``GTOPT_*`` (and other) environment variables read by
  ``source/``, ``standalone/``, ``plugins/`` and ``include/``;
* ``py-cli``      every ``argparse`` option of ``scripts/<package>/``;
* ``py-conf``     ``.gtopt.conf`` keys read by the Python tools;
* ``py-env``      environment variables read by the Python tools.

Enum value sets (names and aliases) come from every
``std::to_array<EnumEntry<E>>`` table in ``include/gtopt/``.

Output: ``docs/options-catalog.json.zst`` (the machine-readable seed of
the option registry; zstd per ``tools/check_committed_json.py``, read it
with ``load_catalog()`` or ``zstd -dc``) and
``docs/reference/options-catalog.md``.

Usage::

    python tools/options_catalog.py            # regenerate both files
    python tools/options_catalog.py --check    # exit 1 when stale
    python tools/options_catalog.py --report   # doc cross-check summary

Entry schema (stable; ``SCHEMA_VERSION``): ``id``, ``surface``, ``tool``,
``name``, ``set_key``, ``type``, ``enum``, ``values``, ``default``,
``default_source``, ``range``, ``unit``, ``source`` (file:line), ``help``,
``documented`` (doc files), ``doc_default``, ``default_conflict``,
``effect``, ``effect_evidence``, ``secure_mode``, ``class`` (``model`` |
``numerical`` | ``cosmetic`` | ``security`` for ``gtopt-json`` options,
read from ``source/option_class.cpp``, the table behind the manifest's
run-configuration signatures), ``group``, ``moments``, ``scope`` and
``element_fields`` (``gtopt-json`` options: the group of the option, when a
run uses it, and where it can have its own value; read from the defaults
file, see ``tools/defaults_tree.py``).
"""

from __future__ import annotations

import argparse
import ast
import json
import math
import re
import sys
import tomllib
from collections import defaultdict
from collections.abc import Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

SCHEMA_VERSION = 1
ROOT = Path(__file__).resolve().parent.parent
JSON_OUT = Path("docs/options-catalog.json.zst")
MD_OUT = Path("docs/reference/options-catalog.md")

# Fields kept from the previous catalogue on regeneration: they are
# written by tools/verify_option_effects.py / tools/fuzz_options.py or by
# hand, never extracted from the code.
PRESERVED_FIELDS = (
    "effect",
    "effect_evidence",
    "secure_mode",
    "secure_mode_evidence",
)

# User-facing documentation searched by the cross-check.  Investigations,
# design notes, internal drafts and white papers do not document options.
DOC_GLOBS = (
    "README.md",
    "BUILDING.md",
    "docs/*.md",
    "docs/manual/**/*.md",
    "docs/scripts/**/*.md",
    "docs/tools/**/*.md",
    "docs/methods/**/*.md",
    "docs/elements/**/*.md",
    "docs/security/**/*.md",
    "docs/examples/**/*.md",
    "docs/reference/**/*.md",
    "scripts/*/README.md",
    "tools/README.md",
)

# Read by CMake itself (``find_package`` honours ``<Pkg>_ROOT``), not by
# gtopt: a doc that names them is not stale.
CMAKE_ENV = frozenset({"GTOPT_ROOT"})

# Environment variables that are not gtopt options (process environment
# read for paths / platform detection).
EXTERNAL_ENV = frozenset(
    {
        "HOME",
        "PATH",
        "USER",
        "USERNAME",
        "LOGNAME",
        "TMPDIR",
        "TEMP",
        "TMP",
        "SHELL",
        "TERM",
        "LANG",
        "LC_ALL",
        "PWD",
        "XDG_CACHE_HOME",
        "XDG_CONFIG_HOME",
        "XDG_DATA_HOME",
        "XDG_RUNTIME_DIR",
        "COMPUTERNAME",
        "HOSTNAME",
        "LD_LIBRARY_PATH",
        "LD_PRELOAD",
        "COLUMNS",
        "LINES",
        "NO_COLOR",
        "FORCE_COLOR",
        "CI",
        "GITHUB_ACTIONS",
        "VIRTUAL_ENV",
        "CONDA_PREFIX",
        "PYTHONPATH",
        "APPDATA",
        "LOCALAPPDATA",
        "USERPROFILE",
        "SystemRoot",
        "WSL_DISTRO_NAME",
        "SSH_CONNECTION",
        "DISPLAY",
        "EDITOR",
        "PAGER",
    }
)


def rel(path: Path) -> str:
    return path.resolve().relative_to(ROOT).as_posix()


def line_of(text: str, pos: int) -> int:
    return text.count("\n", 0, pos) + 1


@dataclass
class Entry:  # pylint: disable=too-many-instance-attributes
    """One option of one surface."""

    surface: str
    tool: str
    name: str
    source: str
    type: str = ""
    set_key: str = ""
    enum: str = ""
    values: list[str] = field(default_factory=list)
    default: Any = None
    default_source: str = ""
    range: str = ""
    unit: str = ""
    help: str = ""
    extra: dict[str, Any] = field(default_factory=dict)

    @property
    def id(self) -> str:
        return f"{self.surface}:{self.tool}:{self.name}"

    def to_json(self) -> dict[str, Any]:
        out: dict[str, Any] = {
            "id": self.id,
            "surface": self.surface,
            "tool": self.tool,
            "name": self.name,
            "set_key": self.set_key,
            "type": self.type,
            "enum": self.enum,
            "values": self.values,
            "default": self.default,
            "default_source": self.default_source,
            "range": self.range,
            "unit": self.unit,
            "source": self.source,
            "help": self.help,
            "documented": [],
            "doc_default": None,
            "default_conflict": False,
            "effect": None,
            "effect_evidence": None,
            "secure_mode": None,
            "class": "",
            "group": "",
            "moments": [],
            "scope": [],
            "element_fields": [],
        }
        out.update(self.extra)
        return out


#: A path of the machine a tool ran on (possibly cut short), as captured
#: in an error message.
_HOST_PATH_RE = re.compile(r"/(?:home|root|Users|nsv)/[^\s'\"`,;]*")


def redact_host_paths(value: Any) -> Any:
    """*value* with the host paths of its strings replaced by ``<path>``:
    captured messages are published with the catalogue."""
    if isinstance(value, str):
        return _HOST_PATH_RE.sub("<path>", value)
    if isinstance(value, list):
        return [redact_host_paths(v) for v in value]
    if isinstance(value, dict):
        return {k: redact_host_paths(v) for k, v in value.items()}
    return value


def short_help(text: str, limit: int = 160) -> str:
    text = " ".join(text.split())
    return text if len(text) <= limit else text[: limit - 3] + "..."


# ── C++ enums ────────────────────────────────────────────────────────────

_ENUM_TABLE_RE = re.compile(
    r"std::to_array<\s*(?:gtopt::)?EnumEntry<\s*(\w+)\s*>\s*>\s*\(\s*\{(.*?)\}\s*\)\s*;",
    re.DOTALL,
)
_ENUM_ITEM_RE = re.compile(r"\{\s*\.name\s*=\s*\"([^\"]*)\"([^{}]*)\}", re.DOTALL)


def extract_enums() -> dict[str, dict[str, Any]]:
    enums: dict[str, dict[str, Any]] = {}
    for hdr in sorted((ROOT / "include/gtopt").rglob("*.hpp")):
        text = hdr.read_text(encoding="utf-8", errors="replace")
        for m in _ENUM_TABLE_RE.finditer(text):
            name, body = m.group(1), m.group(2)
            values: list[str] = []
            aliases: list[str] = []
            for item in _ENUM_ITEM_RE.finditer(body):
                if re.search(r"\.is_alias\s*=\s*true", item.group(2)):
                    aliases.append(item.group(1))
                else:
                    values.append(item.group(1))
            if name in enums:  # a second table (e.g. legacy spellings)
                enums[name]["aliases"].extend(values + aliases)
                continue
            enums[name] = {
                "values": values,
                "aliases": aliases,
                "source": f"{rel(hdr)}:{line_of(text, m.start())}",
            }
    return enums


# ── C++ option structs: member name -> declared type ────────────────────

_STRUCT_RE = re.compile(r"^\s*struct\s+(\w+)\b[^;]*$")
_MEMBER_RE = re.compile(
    r"^\s*(?:std::optional<\s*([\w:]+)\s*>|(Opt\w+))\s+(\w+)\s*(?:\{[^}]*\})?\s*;"
)


def extract_struct_members() -> dict[str, dict[str, str]]:
    members: dict[str, dict[str, str]] = defaultdict(dict)
    for hdr in sorted((ROOT / "include/gtopt").glob("*.hpp")):
        stack: list[tuple[str, int]] = []
        depth = 0
        pending: str | None = None
        for raw in hdr.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw.split("//")[0]
            sm = _STRUCT_RE.match(line)
            if sm:
                pending = sm.group(1)
            for ch in line:
                if ch == "{":
                    depth += 1
                    if pending:
                        stack.append((pending, depth))
                        pending = None
                elif ch == "}":
                    if stack and stack[-1][1] == depth:
                        stack.pop()
                    depth -= 1
            if stack:
                mm = _MEMBER_RE.match(line)
                if mm:
                    typ = (mm.group(1) or mm.group(2)).split("::")[-1]
                    members[stack[-1][0]][mm.group(3)] = typ
    return members


# ── gtopt defaults file + descriptors ───────────────────────────────────

_SPEC_RE = re.compile(
    r"defaults_spec::(\w+)(?:<(?:\w+::)*(\w+)>)?\(\s*\"([\w.-]+)\"\s*,\s*\"([\w-]+)\"\s*,(.*?)\)\s*,\s*$",
    re.MULTILINE,
)
_SECTION_TO_BLOCK = {
    "planning": "",
    "gas": "gas_options",
    "input": "input_options",
    "integrity": "integrity_options",
    "reserve-market": "reserve_market_options",
    "sanity": "sanity_options",
    "sanity.pampl-limits": "sanity_options.pampl_limits",
    "lp-matrix": "lp_matrix_options",
    "lp-matrix.validation": "lp_matrix_options.validation",
    "monolithic": "monolithic_options",
    "monolithic.mip-start": "monolithic_options.mip_start",
    "monolithic.mip-start.relax": "monolithic_options.mip_start.relax",
    "monolithic.mip-start.round": "monolithic_options.mip_start.round",
    "monolithic.mip-start.domain-rules": "monolithic_options.mip_start.domain_rules",
    "monolithic.mip-start.domain-rules.peak-injection": "monolithic_options.mip_start.domain_rules.peak_injection",
    "monolithic.mip-start.domain-rules.peak-injection.peak-window": "monolithic_options.mip_start.domain_rules.peak_injection.peak_window",
    "monolithic.mip-start.domain-rules.peak-injection.solar-window": "monolithic_options.mip_start.domain_rules.peak_injection.solar_window",
    "monolithic.mip-start.dive": "monolithic_options.mip_start.dive",
    "monolithic.mip-start.scip-repair": "monolithic_options.mip_start.scip_repair",
    "monolithic.mip-start.unserved-guard": "monolithic_options.mip_start.unserved_guard",
    "monolithic.mip-start.unserved-check": "monolithic_options.mip_start.unserved_check",
    "monolithic.mip-start.inject": "monolithic_options.mip_start.inject",
    "monolithic.mip-start.skip-proven": "monolithic_options.mip_start.skip_proven",
    "cascade": "cascade_options",
    "sddp": "sddp_options",
    "solver": "solver_options",
    "model": "model_options",
}


_BANNER_RE = re.compile(r"# --- (\S+) ---")
_AT_RE = re.compile(r"# at: ([a-z, -]+?)(?: \(not confirmed\))?")
_OPTION_RE = re.compile(
    r"(?:# ([a-z0-9-]+): (?:unset|structured|fixed) = |([a-z0-9-]+)\s*=)"
)


def scopes(fields: list[str], json_name: str, per_level: bool) -> list[str]:
    """Where the option can have its own value."""
    if json_name.startswith("system."):
        return ["element"]
    level_only = ".level_array.N." in json_name
    out = [] if level_only else ["global"]
    if per_level or level_only:
        out.append("cascade level")
    in_time = [f for f in fields if f.startswith(("Stage.", "Phase."))]
    if len(in_time) < len(fields):
        out.append("element")
    if in_time or any(f.endswith("(by stage)") for f in fields):
        out.append("stage")
    return out


def extract_element_fields() -> dict[str, list[str]]:
    """``JSON path -> element fields that replace it`` (``# also:`` lines)."""
    text = (ROOT / "share/gtopt/gtopt-defaults.conf").read_text(encoding="utf-8")
    out: dict[str, list[str]] = {}
    block: str | None = None
    fields: list[str] = []
    for line in text.splitlines():
        if line.startswith("["):
            block = _SECTION_TO_BLOCK.get(line.strip("[]"))
        elif line.startswith("# also: "):
            fields = [x.strip() for x in line.removeprefix("# also: ").split(",")]
        elif fields and block is not None and (m := _OPTION_RE.match(line)):
            key = (m[1] or m[2]).replace("-", "_")
            out[f"{block}.{key}" if block else key] = fields
            fields = []
    return out


def extract_groups() -> dict[str, tuple[str, list[str]]]:
    """``JSON path -> (group, moments)`` from the defaults file."""
    text = (ROOT / "share/gtopt/gtopt-defaults.conf").read_text(encoding="utf-8")
    out: dict[str, tuple[str, list[str]]] = {}
    block: str | None = None
    group = ""
    moments: list[str] = []
    for line in text.splitlines():
        if line.startswith("["):
            block, group = _SECTION_TO_BLOCK.get(line.strip("[]")), ""
        elif m := _BANNER_RE.match(line):
            group = m[1]
        elif m := _AT_RE.fullmatch(line):
            moments = [x.strip() for x in m[1].split(",")]
        elif group and block is not None and (m := _OPTION_RE.match(line)):
            key = (m[1] or m[2]).replace("-", "_")
            out[f"{block}.{key}" if block else key] = (group, moments)
    return out


#: Options that exist only in a cascade level, so the defaults file has none.
_LEVEL_ONLY = {"sddp_options.forward_scenes": ("sddp/sampling", ["forward"])}
_LEVEL_RE = re.compile(r"cascade_options\.level_array\.N\.(?=\w+_options\b)")
_PASS_RE = re.compile(r"(sddp_options\.(?:for|back)ward_solver_options)\.(\w+)")


def group_of_json_path(
    path: str, groups: Mapping[str, tuple[str, list[str]]]
) -> tuple[str, list[str]]:
    """Group and moments of an option path.

    A cascade level uses those of the same option outside the level; a
    solver option of one SDDP pass applies when that pass runs.
    """
    path = _LEVEL_RE.sub("", path)
    if path in _LEVEL_ONLY:
        return _LEVEL_ONLY[path]
    if (m := _PASS_RE.fullmatch(path)) and m[1] in groups:
        group = groups.get(f"solver_options.{m[2]}", groups[m[1]])[0]
        return group, groups[m[1]][1]
    path = path.replace(".N.", ".")
    while path:
        if path in groups:
            return groups[path]
        path = path.rpartition(".")[0]
    return "", []


def extract_specs() -> dict[tuple[str, str], dict[str, Any]]:
    """C++ descriptor of every entry, keyed by ``(section, key)``."""
    specs: dict[tuple[str, str], dict[str, Any]] = {}
    for hdr in sorted((ROOT / "include/gtopt").glob("*_defaults.hpp")):
        text = hdr.read_text(encoding="utf-8")
        for m in _SPEC_RE.finditer(text):
            kind, enum_t, sec, key, rest = m.groups()
            rng = re.search(r"defaults_range::(\w+)", rest)
            strs = re.findall(r"\"((?:[^\"\\]|\\.)*)\"", rest)
            specs[(sec, key)] = {
                "kind": kind,
                "enum": enum_t or "",
                "range": rng.group(1) if rng else "",
                "unit": strs[0] if kind in ("real", "integer") and strs else "",
                "doc": strs[-1] if strs else "",
                "source": f"{rel(hdr)}:{line_of(text, m.start())}",
            }
    return specs


def extract_defaults() -> dict[str, dict[str, Any]]:
    """Defaults keyed by JSON path (``sddp_options.max_iterations``)."""
    conf = ROOT / "share/gtopt/gtopt-defaults.conf"
    values: dict[tuple[str, str], tuple[str, int]] = {}
    section = ""
    for n, raw in enumerate(conf.read_text(encoding="utf-8").splitlines(), 1):
        line = raw.strip()
        if not line or line[0] in "#;":
            continue
        if line.startswith("["):
            section = line.strip("[]")
            continue
        key, _, val = line.partition("=")
        values[(section, key.strip())] = (val.strip(), n)
    specs = extract_specs()
    out: dict[str, dict[str, Any]] = {}
    for (sec, key), (val, n) in values.items():
        block = _SECTION_TO_BLOCK.get(sec)
        if block is None:
            continue
        path = (f"{block}." if block else "") + key.replace("-", "_")
        spec = specs.get((sec, key), {})
        out[path] = {
            "value": val,
            "line": n,
            **spec,
        }
    return out


# ── planning JSON contracts ─────────────────────────────────────────────

_CONTRACT_RE = re.compile(
    r"struct\s+json_data_contract<\s*(?:gtopt::)?(\w+)\s*>\s*\{(.*?)\n\};", re.DOTALL
)
_MEMBER_LIST_RE = re.compile(
    r"using\s+type\s*=\s*(?://[^\n]*\n\s*)*json_member_list<(.*?)>\s*;", re.DOTALL
)
_JMEMBER_RE = re.compile(
    r"json_(\w+?)<\s*\"(\w+)\"\s*(?:,\s*([\w:]+(?:<\s*[\w:]+\s*>)?))?"
)

_JSON_TYPES = {
    "bool_null": "bool",
    "bool": "bool",
    "string_null": "string",
    "string": "string",
    "number_null": "number",
    "number": "number",
    "class_null": "object",
    "pass_solver_options_null": "object",
    "array_null": "list",
    "variant_null": "variant",
}


def extract_contracts() -> dict[str, list[tuple[str, str, str, int, str]]]:
    """class -> [(json name, kind, c++ type, line, file)]."""
    contracts: dict[str, list[tuple[str, str, str, int, str]]] = {}
    for hdr in sorted((ROOT / "include/gtopt/json").glob("json_*.hpp")):
        text = hdr.read_text(encoding="utf-8", errors="replace")
        for cm in _CONTRACT_RE.finditer(text):
            cls, body = cm.group(1), cm.group(2)
            ml = _MEMBER_LIST_RE.search(body)
            if not ml:
                continue
            base = cm.start(2) + ml.start(1)
            items = []
            for jm in _JMEMBER_RE.finditer(ml.group(1)):
                kind, name, ctype = jm.group(1), jm.group(2), jm.group(3) or ""
                if kind == "pass_solver_options_null":
                    ctype = "SolverOptions"
                if kind == "array_null":
                    tail = ml.group(1)[jm.end() : jm.end() + 200]
                    am = re.search(r"Array<\s*(\w+)\s*>", ctype + tail)
                    ctype = am.group(1) if am else ctype
                words_t = re.findall(r"\w+", ctype)
                ctype = words_t[-1] if words_t else ""
                items.append(
                    (name, kind, ctype, line_of(text, base + jm.start()), rel(hdr))
                )
            contracts[cls] = items
    return contracts


def json_entries(
    contracts: dict[str, list[tuple[str, str, str, int, str]]],
    members: dict[str, dict[str, str]],
    enums: dict[str, dict[str, Any]],
    defaults: dict[str, dict[str, Any]],
) -> list[Entry]:
    entries: list[Entry] = []

    def walk(cls: str, prefix: str, seen: tuple[str, ...]) -> None:
        for name, kind, ctype, line, path in contracts.get(cls, []):
            key = f"{prefix}{name}"
            if ctype in contracts and kind in (
                "class_null",
                "pass_solver_options_null",
            ):
                if ctype not in seen:
                    walk(ctype, key + ".", (*seen, ctype))
                continue
            if kind == "array_null" and ctype in contracts and ctype not in seen:
                walk(ctype, key + ".N.", (*seen, ctype))
                continue
            typ = _JSON_TYPES.get(kind, kind)
            decl = members.get(cls, {}).get(name, "")
            enum_t = decl if decl in enums else ""
            if not enum_t and typ == "string":
                # `foo_str` constructor arguments resolve to the member type
                for k, v in members.get(cls, {}).items():
                    if k == name and v in enums:
                        enum_t = v
            if typ == "number":
                if decl in ("OptInt", "OptUid", "OptIndex", "OptSize") or ctype in (
                    "OptInt",
                    "Int",
                    "OptUid",
                    "OptSize",
                ):
                    typ = "int"
                else:
                    typ = "real"
            if enum_t:
                typ = "enum"
            d = defaults.get(key.replace(".N.", "."), {})
            e = Entry(
                surface="gtopt-json",
                tool="gtopt",
                name=key,
                set_key=key,
                type=typ,
                enum=enum_t,
                values=list(enums[enum_t]["values"]) if enum_t else [],
                source=f"{path}:{line}",
                default=d.get("value"),
                default_source=(
                    f"share/gtopt/gtopt-defaults.conf:{d['line']}" if d else ""
                ),
                range=d.get("range", ""),
                unit=d.get("unit", ""),
                help=short_help(d.get("doc", "")),
            )
            if enum_t:
                e.extra["aliases"] = list(enums[enum_t]["aliases"])
            entries.append(e)

    walk("PlanningOptions", "", ("PlanningOptions",))
    return entries


# ── hardcoded defaults (value_or literals / default_* constants) ───────

_DEFCONST_RE = re.compile(
    r"constexpr\s+([\w:<>, ]+?)\s+(default_\w+)\s*(?:=\s*([^;]+?)|\{\s*([^;]*?)\s*\})\s*;",
    re.DOTALL,
)
_VALUE_OR_RE = re.compile(r"(\w+)\s*\.value_or\(\s*([^;]*?)\s*\)\s*[;,)]")
_LITERAL_RE = re.compile(
    r"^(?:-?[0-9][0-9.eE+'-]*[fFuUlL]*|true|false|\"[^\"]*\""
    r"|[A-Z]\w*::\w+|std::string\s*\{\s*\"[^\"]*\"\s*\})$"
)


def _cpp_files_for_defaults() -> list[Path]:
    files = sorted((ROOT / "include/gtopt").glob("*.hpp"))
    files += sorted((ROOT / "source").glob("*.cpp"))
    return files


def extract_default_constants() -> dict[str, dict[str, Any]]:
    out: dict[str, dict[str, Any]] = {}
    for f in _cpp_files_for_defaults():
        text = f.read_text(encoding="utf-8", errors="replace")
        for m in _DEFCONST_RE.finditer(text):
            typ, name = m.group(1), m.group(2)
            val = (m.group(3) or m.group(4) or "").strip()
            src = f"{rel(f)}:{line_of(text, m.start())}"
            if "DefaultRef" in typ:
                keys = re.findall(r"\"([\w-]+)\"", val)
                out.setdefault(name, {"kind": "conf", "conf_key": keys, "source": src})
            else:
                out.setdefault(
                    name,
                    {
                        "kind": "hardcoded",
                        "value": " ".join(val.split()),
                        "source": src,
                    },
                )
    return out


def extract_value_or_uses() -> dict[str, list[dict[str, Any]]]:
    """member leaf -> [{parent, arg, source}]."""
    out: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for f in _cpp_files_for_defaults():
        text = f.read_text(encoding="utf-8", errors="replace")
        for m in _VALUE_OR_RE.finditer(text):
            before = re.search(
                r"(\w+)\s*(?:\.|->)\s*$", text[max(0, m.start() - 80) : m.start()]
            )
            parent = before.group(1) if before else ""
            out[m.group(1)].append(
                {
                    "parent": parent,
                    "arg": " ".join(m.group(2).split()),
                    "source": f"{rel(f)}:{line_of(text, m.start())}",
                }
            )
    return out


def _norm_lit(v: str) -> str:
    v = v.strip().strip('"')
    v = re.sub(r"^std::string\s*\{\s*\"?|\"?\s*\}$", "", v)
    v = v.split("::")[-1]
    v = re.sub(r"(?<=\d)[fFuUlL]+$", "", v).replace("'", "")
    try:
        return repr(float(v))
    except ValueError:
        return v.lower()


def classify_json_defaults(
    entries: list[Entry],
    defaults: dict[str, dict[str, Any]],
) -> list[dict[str, Any]]:
    """Set ``default_source`` = conf | hardcoded | none on the gtopt-json
    entries; return the hardcoded literals that differ from the .conf."""
    consts = extract_default_constants()
    uses = extract_value_or_uses()
    mismatches: list[dict[str, Any]] = []
    for e in entries:
        if e.surface != "gtopt-json":
            continue
        parts = e.name.replace(".N.", ".").split(".")
        leaf, parent = parts[-1], (parts[-2] if len(parts) > 1 else "options")
        conf = defaults.get(".".join(parts))
        exact = [u for u in uses.get(leaf, []) if u["parent"] == parent]
        cands = exact or uses.get(leaf, [])
        hard: list[tuple[str, str]] = []
        via_conf = False
        for u in cands:
            arg = u["arg"]
            ident = re.sub(r"^(?:\w+::)*", "", arg)
            ident = re.sub(r"\(\)$|\.value\(\)$|\.get\(\)$", "", ident)
            if ident in consts:
                c = consts[ident]
                if c["kind"] == "conf":
                    via_conf = True
                elif _LITERAL_RE.match(c["value"]):
                    hard.append((c["value"], c["source"]))
            elif _LITERAL_RE.match(arg):
                hard.append((arg, u["source"]))
        if conf:
            e.default_source = f"conf:share/gtopt/gtopt-defaults.conf:{conf['line']}"
            for val, src in hard:
                # value_or("") / value_or("none") on an enum string: an
                # "explicitly set?" sentinel (warning guards, messages),
                # reviewed 1.4.1 (line_losses.cpp, validate_planning.cpp)
                if val in ('""', '"none"') and not exact:
                    continue
                if _norm_lit(val) != _norm_lit(conf["value"]):
                    mismatches.append(
                        {
                            "name": e.name,
                            "conf": conf["value"],
                            "hardcoded": val,
                            "where": src,
                            # value_or() of the same member name: may be a
                            # "not set" sentinel rather than a default
                            "confidence": "high" if exact else "suspect",
                        }
                    )
        elif hard and not exact and len({_norm_lit(v) for v, _ in hard}) > 1:
            e.default_source = "hardcoded:ambiguous"
            e.extra["hardcoded_variants"] = [f"{v} @ {s}" for v, s in hard]
        elif hard:
            e.default = hard[0][0]
            e.default_source = f"hardcoded:{hard[0][1]}"
            if len({_norm_lit(v) for v, _ in hard}) > 1:
                e.extra["hardcoded_variants"] = [f"{v} @ {s}" for v, s in hard]
        elif via_conf:
            e.default_source = "conf"
        else:
            e.default_source = "none"
    return mismatches


# ── solver_options x solver plugin (static) ─────────────────────────────

SOLVER_PLUGINS = ("cplex", "highs", "gurobi", "mindopt", "osi", "scip", "cuopt")


def solver_plugin_matrix(fields: list[str]) -> dict[str, dict[str, str]]:
    """field -> plugin -> ``mapped`` / ``not-mapped``.

    Static: a plugin maps a ``SolverOptions`` field when its sources read
    ``.<field>`` (comments stripped; a designated initializer
    ``.<field> =`` of a defaults report does not count).  A
    ``not-mapped`` field is accepted but silently has no effect with
    that solver."""
    texts: dict[str, str] = {}
    for plugin in SOLVER_PLUGINS:
        parts = []
        for f in sorted((ROOT / "plugins" / plugin).rglob("*")):
            if f.suffix in (".cpp", ".hpp", ".h"):
                t = f.read_text(encoding="utf-8", errors="replace")
                t = re.sub(r"/\*.*?\*/", "", t, flags=re.DOTALL)
                parts.append(re.sub(r"//[^\n]*", "", t))
        texts[plugin] = "\n".join(parts)
    core_parts = []
    for top in ("source", "plugins/common"):
        for f in sorted((ROOT / top).rglob("*.cpp")):
            t = f.read_text(encoding="utf-8", errors="replace")
            core_parts.append(re.sub(r"//[^\n]*", "", t))
    core = "\n".join(core_parts)
    out: dict[str, dict[str, str]] = {}
    for fld in fields:
        rx = re.compile(
            r"\."
            + re.escape(fld)
            + r"\b(?!\s*=[^=])"
            + r"|\b"
            + re.escape(fld)
            + r"_[a-z_]*\(\)"
        )
        row = {
            p: ("mapped" if rx.search(t) else "not-mapped") for p, t in texts.items()
        }
        # read by gtopt itself (source/, plugins/common): a gtopt-side
        # option whose effect does not depend on a plugin mapping it
        row["core"] = "reads" if rx.search(core) else "no"
        out[fld] = row
    return out


# ── C++ CLI ─────────────────────────────────────────────────────────────

_CLI_OPT_RE = re.compile(r"\(\s*\"([a-z0-9][a-z0-9-]*)(?:,([A-Za-z]))?\"\s*,")


def extract_cpp_cli() -> list[Entry]:
    hdr = ROOT / "include/gtopt/main_options.hpp"
    text = hdr.read_text(encoding="utf-8")
    start = text.index("make_options_description()")
    end = text.index("return desc;", start)
    body = text[start:end]
    entries = []
    matches = list(_CLI_OPT_RE.finditer(body))
    for i, m in enumerate(matches):
        seg = body[
            m.end() : matches[i + 1].start() if i + 1 < len(matches) else len(body)
        ]
        name, short = m.group(1), m.group(2)
        vm = re.match(r"\s*po::value<([^>]+(?:>[^>(]*)?)>\(\)", seg)
        if vm:
            ctype = vm.group(1).strip()
            typ = {
                "bool": "bool",
                "int": "int",
                "double": "real",
                "std::string": "string",
                "std::vector<std::string>": "list",
            }.get(ctype, ctype)
        else:
            typ = "flag"
        implicit = re.search(
            r"implicit_value\(\s*(?:/\*[^*]*\*/)?\s*([^)]*)\)", seg[:200]
        )
        default = re.search(r"default_value\(\s*([^)]*)\)", seg[:200])
        help_strs = re.findall(r"\"((?:[^\"\\]|\\.)*)\"", seg)
        e = Entry(
            surface="gtopt-cli",
            tool="gtopt",
            name=f"--{name}",
            type=typ,
            source=f"{rel(hdr)}:{line_of(text, start + m.start())}",
            help=short_help("".join(help_strs)),
            default=default.group(1).strip() if default else None,
            default_source=(
                f"hardcoded:{rel(hdr)}:{line_of(text, start + m.start())}"
                if default
                else "none"
            ),
        )
        if short:
            e.extra["short"] = f"-{short}"
        if implicit:
            e.extra["implicit_value"] = implicit.group(1).strip().strip('"')
        entries.append(e)
    return entries


_CONF_RE = re.compile(r"get_(str|bool|int|dbl)\(\s*\"([a-z0-9-]+)\"\s*\)")


def extract_cpp_conf() -> list[Entry]:
    hdr = ROOT / "include/gtopt/main_options.hpp"
    text = hdr.read_text(encoding="utf-8")
    types = {"str": "string", "bool": "bool", "int": "int", "dbl": "real"}
    seen: dict[str, Entry] = {}
    for m in _CONF_RE.finditer(text):
        key = m.group(2)
        if key in seen:
            continue
        seen[key] = Entry(
            surface="gtopt-conf",
            tool="gtopt",
            name=f"[gtopt] {key}",
            type=types[m.group(1)],
            source=f"{rel(hdr)}:{line_of(text, m.start())}",
        )
    return list(seen.values())


_GETENV_RE = re.compile(r"\b(?:std::|::)?(?:secure_)?getenv\(\s*\"([A-Za-z0-9_]+)\"")
_GTOPT_LIT_RE = re.compile(r"\"(GTOPT_[A-Z0-9_]+)\"")


def extract_cpp_env() -> list[Entry]:
    found: dict[str, Entry] = {}
    for top in ("source", "standalone", "plugins", "include"):
        for f in sorted((ROOT / top).rglob("*")):
            if f.suffix not in (".cpp", ".hpp", ".h", ".cc") or "test" in f.parts:
                continue
            text = f.read_text(encoding="utf-8", errors="replace")
            for rx, how in ((_GETENV_RE, "getenv"), (_GTOPT_LIT_RE, "literal")):
                for m in rx.finditer(text):
                    name = m.group(1)
                    if name in found and found[name].extra["read_via"] == "getenv":
                        continue
                    if name in found and how == "literal":
                        continue
                    found[name] = Entry(
                        surface="gtopt-env",
                        tool="gtopt",
                        name=name,
                        type="string",
                        source=f"{rel(f)}:{line_of(text, m.start())}",
                        extra={
                            "read_via": how,
                            "external": name in EXTERNAL_ENV
                            or not name.startswith("GTOPT_"),
                            "test_hook": name.startswith("GTOPT_TEST_"),
                        },
                    )
    return list(found.values())


# ── Python ──────────────────────────────────────────────────────────────


def _const(node: ast.AST | None) -> Any:
    if node is None:
        return None
    try:
        return ast.literal_eval(node)
    except (ValueError, TypeError, SyntaxError, MemoryError, RecursionError):
        return ast.unparse(node)


def _jsonable(value: Any) -> Any:
    if value is None or isinstance(value, (bool, int, float, str)):
        if isinstance(value, float) and math.isnan(value):
            return "nan"
        return value
    if isinstance(value, (list, tuple, set, frozenset)):
        return [_jsonable(v) for v in value]
    return repr(value)


def py_packages() -> list[Path]:
    return sorted(
        p
        for p in (ROOT / "scripts").iterdir()
        if p.is_dir() and (p / "__init__.py").exists() or (p / "__main__.py").exists()
    )


def py_console_scripts() -> dict[str, list[str]]:
    data = tomllib.loads((ROOT / "scripts/pyproject.toml").read_text(encoding="utf-8"))
    out: dict[str, list[str]] = defaultdict(list)
    for script, target in data["project"].get("scripts", {}).items():
        out[target.split(".")[0].split(":")[0]].append(script)
    return out


def _py_sources(pkg: Path) -> list[Path]:
    return sorted(
        f
        for f in pkg.rglob("*.py")
        if "tests" not in f.relative_to(pkg).parts
        and not f.name.startswith("test_")
        and f.name != "conftest.py"
    )


def _arg_type(kw: Mapping[str, ast.AST]) -> str:
    action = _const(kw.get("action"))
    if action in ("store_true", "store_false", "BooleanOptionalAction") or (
        isinstance(action, str) and action.endswith("BooleanOptionalAction")
    ):
        return "bool"
    if action == "count":
        return "count"
    if action in ("append", "extend"):
        return "list"
    if action in ("version", "help"):
        return "flag"
    if "choices" in kw:
        return "enum"
    t = kw.get("type")
    if t is not None:
        name = ast.unparse(t)
        # gtopt_shared.arg_types range-checked types
        if name.startswith("int_at_least("):
            return "int"
        if name.startswith("finite_float("):
            return "real"
        return {"int": "int", "float": "real", "str": "string", "Path": "path"}.get(
            name, name
        )
    nargs = _const(kw.get("nargs"))
    if nargs in ("*", "+") or isinstance(nargs, int) and nargs > 1:
        return "list"
    return "string"


#: gtopt_shared.check_options.CHECK_OPTIONS_FLAG (tools/ does not import
#: the scripts packages).
CHECK_OPTIONS_FLAG = "--check-options"
#: Shared module whose flag helpers (``add_*_argument``) and
#: ``parse_args_checked`` register options in every tool that calls them.
_SHARED_PKG = "gtopt_shared"


def _module_constants(tree: ast.Module) -> dict[str, str]:
    """Module-level ``NAME = "text"`` assignments (flag-name constants
    such as ``CHECK_OPTIONS_FLAG``)."""
    out: dict[str, str] = {}
    for node in tree.body:
        if (
            isinstance(node, ast.Assign)
            and isinstance(node.value, ast.Constant)
            and isinstance(node.value.value, str)
        ):
            for target in node.targets:
                if isinstance(target, ast.Name):
                    out[target.id] = node.value.value
    return out


def _with_constants(node: ast.Call, consts: Mapping[str, str]) -> ast.Call:
    """*node* with the ``Name`` positional args that are known string
    constants replaced by their value (``add_argument(CHECK_OPTIONS_FLAG,
    ...)`` was skipped: only literal flag names were catalogued)."""
    if not (
        isinstance(node.func, ast.Attribute) and node.func.attr == "add_argument"
    ) or not any(isinstance(a, ast.Name) and a.id in consts for a in node.args):
        return node
    args: list[ast.expr] = [
        ast.Constant(consts[a.id]) if isinstance(a, ast.Name) and a.id in consts else a
        for a in node.args
    ]
    return ast.copy_location(
        ast.Call(func=node.func, args=args, keywords=node.keywords), node
    )


def _shared_helpers(
    scripts: dict[str, list[str]],
) -> tuple[dict[str, list[Entry]], dict[str, str]]:
    """``{helper: entries}`` of the gtopt_shared ``add_*`` functions that
    call ``add_argument``, and the shared flag-name constants."""
    helpers: dict[str, list[Entry]] = {}
    consts: dict[str, str] = {}
    trees: list[tuple[Path, ast.Module]] = []
    for f in _py_sources(ROOT / "scripts" / _SHARED_PKG):
        try:
            tree = ast.parse(f.read_text(encoding="utf-8", errors="replace"))
        except SyntaxError:
            continue
        trees.append((f, tree))
        consts.update(_module_constants(tree))
    for f, tree in trees:
        for fn in tree.body:
            if not isinstance(fn, ast.FunctionDef) or not fn.name.lstrip(
                "_"
            ).startswith("add_"):
                continue
            params = _param_defaults(fn)
            found: list[Entry] = []
            for node in ast.walk(fn):
                if (
                    isinstance(node, ast.Call)
                    and isinstance(node.func, ast.Attribute)
                    and node.func.attr == "add_argument"
                ):
                    call = _with_constants(node, consts)
                    # ``default=default``: the helper's own parameter
                    call = ast.copy_location(
                        ast.Call(
                            func=call.func,
                            args=call.args,
                            keywords=[
                                ast.keyword(k.arg, params[k.value.id])
                                if isinstance(k.value, ast.Name)
                                and k.value.id in params
                                else k
                                for k in call.keywords
                            ],
                        ),
                        call,
                    )
                    found += _py_call(call, _SHARED_PKG, f, scripts, set())
            if found:
                helpers[fn.name] = found
    return helpers, consts


def _param_defaults(fn: ast.FunctionDef) -> dict[str, ast.expr]:
    """``{parameter: default expression}`` of *fn*."""
    pos = fn.args.posonlyargs + fn.args.args
    out = dict(
        zip([a.arg for a in pos[len(pos) - len(fn.args.defaults) :]], fn.args.defaults)
    )
    for a, d in zip(fn.args.kwonlyargs, fn.args.kw_defaults):
        if d is not None:
            out[a.arg] = d
    return out


def _helper_entries(
    node: ast.Call,
    tool: str,
    f: Path,
    helpers: Mapping[str, list[Entry]],
    scripts: dict[str, list[str]],
) -> list[Entry]:
    """The options a shared helper call (``add_scale_objective_argument(p,
    default=...)``, ``parse_args_checked(...)`` -> ``--check-options``)
    registers in *tool*, sourced at the call site."""
    func = node.func
    fname = func.attr if isinstance(func, ast.Attribute) else getattr(func, "id", "")
    if fname == "parse_args_checked":  # adds --check-options to the parser
        shared = [
            e for es in helpers.values() for e in es if e.name == CHECK_OPTIONS_FLAG
        ][:1]
    else:
        shared = helpers.get(fname, [])
    if not shared:
        return []
    kw = {k.arg: k.value for k in node.keywords if k.arg}
    out = []
    for e in shared:
        c = Entry(**{**e.__dict__, "extra": dict(e.extra)})
        c.tool = tool
        c.source = f"{rel(f)}:{node.lineno}"
        c.extra["console_scripts"] = scripts.get(tool, [])
        c.extra["shared_helper"] = fname
        if fname == "parse_args_checked":
            c.default = False
            c.default_source = "hardcoded:scripts/gtopt_shared/check_options.py"
        if len(shared) == 1 and "default" in kw:
            value = _const(kw["default"])
            if value is not None or isinstance(kw["default"], ast.Constant):
                c.default = _jsonable(value)
                c.default_source = f"hardcoded:{rel(f)}:{node.lineno}"
        out.append(c)
    return out


def extract_python() -> list[Entry]:
    entries: list[Entry] = []
    scripts = py_console_scripts()
    env_seen: set[tuple[str, str]] = set()
    helpers, shared_consts = _shared_helpers(scripts)
    for pkg in py_packages():
        tool = pkg.name
        for f in _py_sources(pkg):
            text = f.read_text(encoding="utf-8", errors="replace")
            try:
                tree = ast.parse(text)
            except SyntaxError:
                continue
            consts = {**shared_consts, **_module_constants(tree)}
            for node in ast.walk(tree):
                if isinstance(node, ast.Call):
                    node = _with_constants(node, consts)
                    entries.extend(_py_call(node, tool, f, scripts, env_seen))
                    if tool != _SHARED_PKG:
                        entries.extend(_helper_entries(node, tool, f, helpers, scripts))
                elif (
                    isinstance(node, ast.Subscript)
                    and ast.unparse(node.value) in ("os.environ", "environ")
                    and isinstance(node.slice, ast.Constant)
                    and isinstance(node.slice.value, str)
                ):
                    entries.extend(
                        _py_env(node.slice.value, tool, f, node.lineno, env_seen)
                    )
    return entries


def _py_env(
    name: str, tool: str, f: Path, line: int, seen: set[tuple[str, str]]
) -> list[Entry]:
    if (tool, name) in seen or not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
        return []
    seen.add((tool, name))
    return [
        Entry(
            surface="py-env",
            tool=tool,
            name=name,
            type="string",
            source=f"{rel(f)}:{line}",
            extra={
                "external": name in EXTERNAL_ENV
                or not (name.startswith("GTOPT_") or name.isupper()),
            },
        )
    ]


def _py_call(
    node: ast.Call,
    tool: str,
    f: Path,
    scripts: dict[str, list[str]],
    env_seen: set[tuple[str, str]],
) -> list[Entry]:
    func = node.func
    fname = func.attr if isinstance(func, ast.Attribute) else getattr(func, "id", "")
    strs = [
        a.value
        for a in node.args
        if isinstance(a, ast.Constant) and isinstance(a.value, str)
    ]
    if fname == "add_argument" and strs:
        kw = {k.arg: k.value for k in node.keywords if k.arg}
        opts = [s for s in strs if s.startswith("-")]
        name = max(opts, key=len) if opts else strs[0]
        e = Entry(
            surface="py-cli",
            tool=tool,
            name=name,
            type=_arg_type(kw),
            source=f"{rel(f)}:{node.lineno}",
            help=short_help(str(_const(kw.get("help")) or "")),
            default=_jsonable(_const(kw["default"])) if "default" in kw else None,
            default_source=f"hardcoded:{rel(f)}:{node.lineno}"
            if "default" in kw
            else "none",
        )
        if "choices" in kw:
            ch = _const(kw["choices"])
            e.values = (
                [str(c) for c in ch] if isinstance(ch, (list, tuple, set)) else []
            )
            if not e.values:
                e.extra["choices_expr"] = str(ch)
        e.extra["aliases"] = [s for s in opts if s != name]
        e.extra["positional"] = not opts
        e.extra["required"] = bool(_const(kw.get("required"))) or (
            not opts and _const(kw.get("nargs")) not in ("?", "*")
        )
        e.extra["console_scripts"] = scripts.get(tool, [])
        if "nargs" in kw:
            e.extra["nargs"] = _jsonable(_const(kw["nargs"]))
        if "action" in kw:
            e.extra["action"] = str(_const(kw["action"]))
        return [e]
    if fname in ("get_section",) and len(strs) >= 2:
        return [_py_conf(strs[0], strs[1], tool, f, node.lineno)]
    if fname == "get_global" and strs:
        return [_py_conf("global", strs[0], tool, f, node.lineno)]
    if fname in ("conf_bool", "conf_number") and strs:
        return [_py_conf(tool, strs[0], tool, f, node.lineno)]
    if (
        fname == "get"
        and strs
        and isinstance(func, ast.Attribute)
        and ast.unparse(func.value) == "conf"
        and re.fullmatch(r"[a-z0-9_]+", strs[0])
    ):
        # ``conf = dict(cfg.items("<tool>"))``: the tool's own section
        return [_py_conf(tool, strs[0], tool, f, node.lineno)]
    if _is_configparser_get(fname, func, strs):
        return [_py_conf(strs[0], strs[1], tool, f, node.lineno)]
    if strs and (
        fname == "getenv"
        or (
            fname in ("get", "setdefault", "pop")
            and isinstance(func, ast.Attribute)
            and ast.unparse(func.value) in ("os.environ", "environ", "env")
        )
    ):
        return _py_env(strs[0], tool, f, node.lineno, env_seen)
    return []


def _is_configparser_get(fname: str, func: ast.expr, strs: list[str]) -> bool:
    """``cfg.get("section", "key")`` and the typed getters."""
    if fname not in ("getboolean", "getint", "getfloat", "get") or len(strs) < 2:
        return False
    if not isinstance(func, ast.Attribute):
        return False
    owner = ast.unparse(func.value)
    return bool(
        re.search(r"cfg|conf|parser|config", owner, re.IGNORECASE)
        and re.fullmatch(r"[a-z0-9_]+", strs[0])
        and re.fullmatch(r"[a-z0-9_-]+", strs[1])
    )


def _py_conf(section: str, key: str, tool: str, f: Path, line: int) -> Entry:
    return Entry(
        surface="py-conf",
        tool=tool,
        name=f"[{section}] {key}",
        type="string",
        source=f"{rel(f)}:{line}",
    )


# ── docs cross-check ────────────────────────────────────────────────────


def doc_files() -> list[Path]:
    files: set[Path] = set()
    for g in DOC_GLOBS:
        files.update(p for p in ROOT.glob(g) if p.is_file())
    files.discard(ROOT / MD_OUT)
    # the pages by group are generated from this catalogue
    files -= set((ROOT / "docs/reference/options").glob("**/*.md"))
    # design plans under docs/scripts/plans/ propose names; they document
    # no option
    plans = ROOT / "docs/scripts/plans"
    return sorted(f for f in files if plans not in f.parents)


_DOC_ROW_RE = re.compile(r"^\|\s*`([a-z_0-9.]+)`\s*\|\s*([^|]*)\|\s*([^|]*)\|")
_DOC_SECTION_RE = re.compile(r"^##+\s+(\w+)\s+Fields|^###\s+(\w+)\s+\(`([a-z_.]+)`\)")

_CLASS_TO_BLOCK = {
    "PlanningOptions": "",
    "ModelOptions": "model_options.",
    "SolverOptions": "solver_options.",
    "MonolithicOptions": "monolithic_options.",
    "CascadeOptions": "cascade_options.",
    "GasOptions": "gas_options.",
    "LpMatrixOptions": "lp_matrix_options.",
    "SanityOptions": "sanity_options.",
    "ResourceLimits": "resource_limits.",
    "InputOptions": "input_options.",
    "IntegrityOptions": "integrity_options.",
    "ReserveMarketOptions": "reserve_market_options.",
    "SddpOptions": "sddp_options.",
}


def planning_doc_table() -> dict[str, tuple[str, str, int]]:
    """JSON path -> (doc default, doc file, line) from planning-options.md."""
    doc = ROOT / "docs/planning-options.md"
    out: dict[str, tuple[str, str, int]] = {}
    prefix: str | None = None
    for n, line in enumerate(doc.read_text(encoding="utf-8").splitlines(), 1):
        sm = _DOC_SECTION_RE.match(line)
        if sm:
            if sm.group(1):
                prefix = _CLASS_TO_BLOCK.get(sm.group(1))
            elif sm.group(3):
                prefix = sm.group(3) + "."
            continue
        if line.startswith("## "):
            prefix = None
            continue
        rm = _DOC_ROW_RE.match(line)
        if rm and prefix is not None:
            name = rm.group(1)
            key = (
                name
                if "." in name and name.split(".")[0].endswith("options")
                else prefix + name
            )
            out.setdefault(key, (rm.group(3).strip(), rel(doc), n))
    return out


def _norm_default(v: Any) -> Any:
    if v is None:
        return None
    s = str(v).strip().strip("`").strip().strip('"').strip("'")
    if not s or s.lower() in (
        "unset",
        "none",
        "null",
        "--",
        "-",
        "auto-detected",
        "auto",
    ):
        return None
    low = s.lower()
    if low in ("true", "false"):
        return low == "true"
    try:
        return float(s)
    except ValueError:
        pass
    if re.fullmatch(r"[a-z_][a-z0-9_-]*", low):
        return low
    return None  # prose: not comparable


def cross_check(entries: list[dict[str, Any]]) -> dict[str, Any]:
    docs = {p: p.read_text(encoding="utf-8", errors="replace") for p in doc_files()}
    table = planning_doc_table()
    tool_docs: dict[str, list[Path]] = defaultdict(list)
    for p, text in docs.items():
        for m in re.finditer(
            r"\b([a-z][a-z0-9_]*(?:2gtopt|gtopt_[a-z0-9_]+|_gtopt))\b", text
        ):
            if p not in tool_docs[m.group(1)]:
                tool_docs[m.group(1)].append(p)
    # Token indexes, one pass per doc: flags, back-ticked names, words.
    flags: dict[str, set[str]] = defaultdict(set)
    ticks: dict[str, set[str]] = defaultdict(set)
    words: dict[str, set[str]] = defaultdict(set)
    conf_keys: dict[str, set[str]] = defaultdict(set)
    flags_by_doc: dict[Path, set[str]] = {}
    for p, text in docs.items():
        r = rel(p)
        fl = set(re.findall(r"(?<![\w-])(--[a-z0-9][a-z0-9-]*)", text))
        flags_by_doc[p] = fl
        for t in fl:
            flags[t].add(r)
        for t in re.findall(r"`([^`\n]+)`", text):
            ticks[t.split(".")[-1].split("=")[0].strip()].add(r)
        for t in set(re.findall(r"\b[A-Za-z_][A-Za-z0-9_]*\b", text)):
            words[t].add(r)
        for t in re.findall(r"^\s*([a-z0-9_-]+)\s*=", text, re.MULTILINE):
            conf_keys[t].add(r)
    for e in entries:
        where: set[str] = set()
        surf, name = e["surface"], e["name"]
        if surf == "gtopt-cli":
            where = flags.get(name, set())
        elif surf == "gtopt-json":
            leaf = name.split(".")[-1]
            if name.replace(".N.", ".") in table or name in table:
                where = {"docs/planning-options.md"}
            else:
                where = ticks.get(leaf, set())
            row = table.get(name.replace(".N.", ".")) or table.get(name)
            if row:
                e["doc_default"] = row[0]
                cd, dd = _norm_default(e["default"]), _norm_default(row[0])
                if cd is not None and dd is not None and cd != dd:
                    e["default_conflict"] = True
        elif surf in ("gtopt-env", "py-env"):
            where = words.get(name, set())
        elif surf == "gtopt-conf":
            where = conf_keys.get(name.split("] ")[1], set())
        elif surf == "py-cli":
            if e.get("positional"):
                where = {"(positional)"}
            else:
                names = [e["tool"], *e.get("console_scripts", [])]
                cands = {p for n in names for p in tool_docs.get(n, [])}
                readme = ROOT / "scripts" / e["tool"] / "README.md"
                if readme in docs:
                    cands.add(readme)
                where = {rel(p) for p in cands if name in flags_by_doc.get(p, ())}
        elif surf == "py-conf":
            where = words.get(name.split("] ")[1], set())
        e["documented"] = sorted(set(where))
    return {
        "nonexistent": documented_but_missing(entries, docs, table),
    }


def documented_but_missing(
    entries: list[dict[str, Any]], docs: dict[Path, str], table: dict[str, Any]
) -> list[dict[str, str]]:
    json_names = {
        e["name"].replace(".N.", ".") for e in entries if e["surface"] == "gtopt-json"
    }
    # every path component: a table row of a sub-block (``transition`` of
    # ``level_array[]``) names a block, not a leaf
    json_leaves = {part for n in json_names for part in n.split(".")}
    cli_names = {e["name"] for e in entries if e["surface"] == "gtopt-cli"}
    cli_names |= {e.get("short", "") for e in entries if e["surface"] == "gtopt-cli"}
    env_names = {e["name"] for e in entries if e["surface"] in ("gtopt-env", "py-env")}
    code_env = _all_env_mentions()
    out: list[dict[str, str]] = []
    for key, (_d, f, n) in sorted(table.items()):
        is_block = any(n.startswith(key + ".") for n in json_names)
        if (
            key not in json_names
            and not is_block
            and key.split(".")[-1] not in json_leaves
        ):
            out.append({"surface": "gtopt-json", "name": key, "where": f"{f}:{n}"})
    for p, text in docs.items():
        fenced = False
        for n, line in enumerate(text.splitlines(), 1):
            if line.lstrip().startswith("```"):
                fenced = not fenced
                continue
            s = line.strip().lstrip("$ ").strip()
            # command lines only (inside a fenced block): prose such as
            # "gtopt itself is found through `--gtopt-bin`" names flags of
            # other tools
            if fenced and re.match(r"^(?:\./build[^ ]*/standalone/)?gtopt\s", s):
                for flag in re.findall(r"(?<![\w-])(--[a-z][a-z0-9-]*)", s):
                    if flag not in cli_names and f"{flag}" not in ("--",):
                        out.append(
                            {
                                "surface": "gtopt-cli",
                                "name": flag,
                                "where": f"{rel(p)}:{n}",
                            }
                        )
            # not variables: file names (GTOPT_GUI.md), a prefix
            # (GTOPT_SANDBOX_*), the metavar of a flag (`--gtopt-dir
            # GTOPT_DIR`), CMake's <Pkg>_ROOT
            metavars = set(re.findall(r"--[a-z0-9-]+[ =]([A-Z][A-Z0-9_]+)", line))
            for m in re.finditer(r"\b(GTOPT_[A-Z0-9_]+)\b", line):
                env = m.group(1)
                if (
                    env.endswith("_")
                    or line[m.end() : m.end() + 3] == ".md"
                    or env in metavars
                    or env in CMAKE_ENV
                ):
                    continue
                if env not in env_names and env not in code_env:
                    out.append(
                        {"surface": "env", "name": env, "where": f"{rel(p)}:{n}"}
                    )
    uniq = {(o["surface"], o["name"]): o for o in out}
    return sorted(uniq.values(), key=lambda o: (o["surface"], o["name"]))


def _all_env_mentions() -> set[str]:
    """GTOPT_* names anywhere in build files / scripts / tools (CMake
    options, test hooks, shell wrappers): not options of the binaries but
    real names, so a doc that mentions them is not stale."""
    names: set[str] = set()
    for top in (
        "CMakeLists.txt",
        "cmake",
        "cmake_local",
        "all",
        "test",
        "tools",
        "scripts",
        "standalone",
        "source",
        "plugins",
        "include",
        "integration_test",
        ".github",
        "install.sh",
        "guiservice",
        "guiservice-plus",
        "webservice",
    ):
        base = ROOT / top
        files = [base] if base.is_file() else (base.rglob("*") if base.exists() else [])
        for f in files:
            if "node_modules" in f.parts:
                continue
            if f.is_file() and f.suffix in (
                ".js",
                ".mjs",
                ".ts",
                ".service",
                ".bat",
                "",
                ".txt",
                ".cmake",
                ".sh",
                ".py",
                ".yml",
                ".yaml",
                ".cpp",
                ".hpp",
                ".in",
                ".toml",
            ):
                try:
                    names.update(
                        re.findall(
                            r"\bGTOPT_[A-Z0-9_]+\b",
                            f.read_text(encoding="utf-8", errors="replace"),
                        )
                    )
                except OSError:
                    continue
    return names


# ── assembly ────────────────────────────────────────────────────────────


_TOP_LEVEL_CLASS_RE = re.compile(
    r'\{(?:\.key = )?"([a-z0-9_]+)",\s*(?:\.cls = )?OptionClass::(model|numerical|cosmetic|security)\}'
)
_OVERRIDE_CLASS_RE = re.compile(
    r'\{(?:\.group = )?"([a-z0-9_]+)",\s*(?:\.leaf = )?"([a-z0-9_]+)",\s*(?:\.cls = )?OptionClass::(model|numerical|cosmetic|security)\}'
)


def extract_option_classes() -> tuple[dict[str, str], dict[tuple[str, str], str]]:
    """Option classes from ``source/option_class.cpp`` (single source of
    truth shared with the manifest's run-configuration signatures)."""
    src = (ROOT / "source/option_class.cpp").read_text(encoding="utf-8")
    top_block = src.split("k_top_level =", 1)[1].split("});", 1)[0]
    ovr_block = src.split("k_overrides =", 1)[1].split("});", 1)[0]
    top = {m.group(1): m.group(2) for m in _TOP_LEVEL_CLASS_RE.finditer(top_block)}
    ovr = {
        (m.group(1), m.group(2)): m.group(3)
        for m in _OVERRIDE_CLASS_RE.finditer(ovr_block)
    }
    return top, ovr


def classify_json_path(
    name: str,
    top: dict[str, str],
    overrides: dict[tuple[str, str], str],
) -> str:
    """Class of a ``PlanningOptions`` JSON path (``""`` when unknown)."""
    group, _, leaf = name.partition(".")
    if not leaf:
        return top.get(group, "")
    return overrides.get((group, leaf), top.get(group, ""))


def build_catalog(previous: dict[str, Any] | None = None) -> dict[str, Any]:
    enums = extract_enums()
    members = extract_struct_members()
    defaults = extract_defaults()
    contracts = extract_contracts()
    raw: list[Entry] = []
    raw += extract_cpp_cli()
    jentries = json_entries(contracts, members, enums, defaults)
    default_mismatches = classify_json_defaults(jentries, defaults)
    raw += jentries
    raw += extract_cpp_conf()
    raw += extract_cpp_env()
    raw += extract_python()
    by_id: dict[str, dict[str, Any]] = {}
    for e in raw:
        j = e.to_json()
        if j["id"] in by_id:  # same flag declared twice (sub-parsers)
            by_id[j["id"]].setdefault("also_at", []).append(j["source"])
            continue
        by_id[j["id"]] = j
    entries = sorted(by_id.values(), key=lambda j: (j["surface"], j["tool"], j["name"]))
    prev = {p["id"]: p for p in (previous or {}).get("options", [])}
    for j in entries:
        for k in PRESERVED_FIELDS:
            if j["id"] in prev and prev[j["id"]].get(k) not in (None, ""):
                j[k] = redact_host_paths(prev[j["id"]][k])
    # The class is always re-read from source/option_class.cpp (never kept
    # from the previous catalogue): a reclassified option must make the
    # committed catalogue stale, as the manifest signatures change with it.
    top_classes, class_overrides = extract_option_classes()
    groups = extract_groups()
    element_fields = extract_element_fields()
    names = {j["name"] for j in entries if j["surface"] == "gtopt-json"}
    for j in entries:
        if j["surface"] == "gtopt-json":
            j["class"] = classify_json_path(j["name"], top_classes, class_overrides)
            j["group"], j["moments"] = group_of_json_path(j["name"], groups)
            own = _LEVEL_RE.sub("", j["name"])
            j["element_fields"] = element_fields.get(own, [])
            j["scope"] = scopes(
                j["element_fields"],
                own if own in names else j["name"],
                f"cascade_options.level_array.N.{own}" in names,
            )
    solver_fields = sorted(
        {
            j["name"].split(".")[-1]
            for j in entries
            if j["surface"] == "gtopt-json" and ".solver_options." in "." + j["name"]
        }
    )
    matrix = solver_plugin_matrix(solver_fields)
    for j in entries:
        if j["surface"] == "gtopt-json" and ".solver_options." in "." + j["name"]:
            j["solver_plugins"] = matrix[j["name"].split(".")[-1]]
    checks = cross_check(entries)
    counts: dict[str, int] = defaultdict(int)
    undocumented: dict[str, int] = defaultdict(int)
    for j in entries:
        counts[j["surface"]] += 1
        if not j["documented"] and not j.get("external") and not j.get("test_hook"):
            undocumented[j["surface"]] += 1
    return {
        "schema_version": SCHEMA_VERSION,
        "generator": "tools/options_catalog.py",
        "stats": {
            "options": dict(sorted(counts.items())),
            "undocumented": dict(sorted(undocumented.items())),
            "documented_but_missing": len(checks["nonexistent"]),
            "default_conflicts": sum(1 for j in entries if j["default_conflict"]),
            "default_source": _default_source_counts(entries),
            "hardcoded_vs_conf_mismatches": len(default_mismatches),
            "enums": len(enums),
        },
        "enums": dict(sorted(enums.items())),
        "options": entries,
        "documented_but_missing": checks["nonexistent"],
        "hardcoded_vs_conf_mismatches": default_mismatches,
    }


def _default_source_counts(entries: list[dict[str, Any]]) -> dict[str, dict[str, int]]:
    out: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))
    for j in entries:
        src = (j["default_source"] or "none").split(":")[0]
        key = (
            j["surface"]
            if j["surface"].startswith("gtopt")
            else f"{j['surface']}:{j['tool']}"
        )
        out[key][src] += 1
    return {k: dict(v) for k, v in sorted(out.items())}


def _md_cell(x: Any) -> str:
    return str(x).replace("|", "\\|")


def render_md(cat: dict[str, Any]) -> str:
    out = [
        "# Options catalogue",
        "",
        "<!-- GENERATED by tools/options_catalog.py: do not edit by hand. -->",
        "",
        "Every option of gtopt, run_gtopt and the converters, extracted from",
        "the code (`tools/options_catalog.py`; machine-readable form:",
        "[`docs/options-catalog.json.zst`](../options-catalog.json.zst)).  Regenerate",
        "with `python tools/options_catalog.py`; a pytest fails when this file",
        "is stale.",
        "",
        "## Summary",
        "",
        "| Surface | Options | Undocumented |",
        "|---------|---------|--------------|",
    ]
    st = cat["stats"]
    for s, n in st["options"].items():
        out.append(f"| `{s}` | {n} | {st['undocumented'].get(s, 0)} |")
    out += [
        "",
        (
            f"Documented but not in the code: {st['documented_but_missing']}.  "
            f"Doc/code default conflicts: {st['default_conflicts']}.  "
            f"Enums: {st['enums']}."
        ),
        "",
    ]
    by_surface: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for e in cat["options"]:
        by_surface[e["surface"]].append(e)
    for s in sorted(by_surface):
        out += [
            f"## `{s}`",
            "",
            "| Tool | Name | Group | Applies at | Scope | Type | Values | Default | Source "
            + "| Doc |",
            "|---|---|---|---|---|---|---|---|---|---|",
        ]
        for e in by_surface[s]:
            vals = ", ".join(e["values"][:8]) + (" ..." if len(e["values"]) > 8 else "")
            d = "" if e["default"] is None else str(e["default"])
            d = d if len(d) < 40 else d[:37] + "..."
            doc = "yes" if e["documented"] else "**no**"
            if e["default_conflict"]:
                doc += f" (doc default `{e['doc_default']}`)"
            out.append(
                f"| {e['tool']} | `{_md_cell(e['name'])}` "
                f"| {e['group']} | {', '.join(e['moments'])} "
                f"| {', '.join(e['scope'])} "
                f"| {_md_cell(e['type'])} | {_md_cell(vals)} "
                f"| {_md_cell(d)} | {e['source'].split(':')[0]} | {doc} |"
            )
        out.append("")
    if cat["documented_but_missing"]:
        out += [
            "## Documented but not in the code",
            "",
            "| Surface | Name | Where |",
            "|---------|------|-------|",
        ]
        for o in cat["documented_but_missing"]:
            out.append(f"| {o['surface']} | `{o['name']}` | {o['where']} |")
        out.append("")
    return "\n".join(out)


def normalized(cat: dict[str, Any]) -> str:
    """Catalogue text without line numbers (staleness compares content:
    an edit that only moves an option does not make the catalogue stale)."""
    text = json.dumps(cat, sort_keys=True)
    return re.sub(r"(\.(?:hpp|cpp|py|conf|md)):\d+", r"\1", text)


def load_catalog(path: Path | None = None) -> dict[str, Any] | None:
    """The committed catalogue (``None`` when absent)."""
    path = path or ROOT / JSON_OUT
    if not path.exists():
        return None
    raw = path.read_bytes()
    if path.suffix == ".zst":
        import zstandard  # pylint: disable=import-outside-toplevel

        raw = zstandard.ZstdDecompressor().decompress(raw)
    return json.loads(raw.decode("utf-8"))


def save_catalog(cat: dict[str, Any], path: Path | None = None) -> None:
    path = path or ROOT / JSON_OUT
    path.parent.mkdir(parents=True, exist_ok=True)
    raw = (json.dumps(cat, indent=1, ensure_ascii=False) + "\n").encode("utf-8")
    if path.suffix == ".zst":
        import zstandard  # pylint: disable=import-outside-toplevel

        raw = zstandard.ZstdCompressor(level=19).compress(raw)
    path.write_bytes(raw)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument(
        "--check",
        action="store_true",
        help="exit 1 when the committed catalogue is stale",
    )
    ap.add_argument(
        "--report", action="store_true", help="print the doc cross-check findings"
    )
    ap.add_argument("--json-out", type=Path, default=ROOT / JSON_OUT)
    ap.add_argument("--md-out", type=Path, default=ROOT / MD_OUT)
    args = ap.parse_args(argv)
    previous = load_catalog(args.json_out)
    cat = build_catalog(previous)
    md = render_md(cat)
    if args.check:
        stale = previous is None or normalized(previous) != normalized(cat)
        if stale:
            print(
                "options catalogue is stale: run python tools/options_catalog.py",
                file=sys.stderr,
            )
            return 1
        return 0
    save_catalog(cat, args.json_out)
    args.md_out.parent.mkdir(parents=True, exist_ok=True)
    args.md_out.write_text(md + "\n", encoding="utf-8")
    print(json.dumps(cat["stats"], indent=1))
    if args.report:
        for o in cat["documented_but_missing"]:
            print(f"DOC-ONLY {o['surface']:<11} {o['name']:<45} {o['where']}")
        for e in cat["options"]:
            if e["default_conflict"]:
                print(
                    f"DEFAULT  {e['name']:<50} code={e['default']!r} doc={e['doc_default']!r}"
                )
    return 0


if __name__ == "__main__":
    sys.exit(main())
