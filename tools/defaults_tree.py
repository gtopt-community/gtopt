#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Built-in option defaults: a tree of groups, one assembled file.

The defaults are edited in ``share/gtopt/defaults/<group>/<subgroup>.conf``:
the directory of an option is its group.  gtopt itself reads one file,
``share/gtopt/gtopt-defaults.conf``, which this tool assembles from the
tree (never edit it by hand).

Modes:

- ``python tools/defaults_tree.py``          rewrite the assembled file,
  its copy in ``gtopt_shared`` and the pages ``docs/reference/options/``;
- ``python tools/defaults_tree.py --check``  exit 1 when one is stale;
- ``python tools/defaults_tree.py --list``   print the group tree.

``groups.json`` in the same directory lists the groups, the sections and
the moments of a run.  Above each option the line ``# at: <moments>`` says
when a run uses it.  The line ``# also: Line.loss_segments`` names the
element or stage fields that replace the option for one element or stage
(``(by stage)``: the field takes one value per stage).  An option in two files, an option without moments, an
unknown section or moment, or an unlisted file is an error.

The pages show, for every option, its moments and its name on each
surface: defaults file, JSON, ``--set``, command line, igtopt sheet and
PAMPL.  The names of the command-line flags come from
``tools/option_cli_paths.json``.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from collections.abc import Iterator, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT / "scripts"))
sys.path.insert(0, str(ROOT / "tools"))

# pylint: disable=wrong-import-position
import options_catalog
from gtopt_shared import builtin_defaults as bd
from gtopt_shared import options_meta as om

TREE = Path("share/gtopt/defaults")
ASSEMBLED = Path("share/gtopt/gtopt-defaults.conf")
BUNDLED = Path("scripts/gtopt_shared/data/gtopt-defaults.conf")
PAGES = Path("docs/reference/options")
CLI_PATHS = Path("tools/option_cli_paths.json")
DIALECTS = Path("share/gtopt/naming_dialects.json")

_KEY_RE = re.compile(r"([a-z0-9][a-z0-9-]*)\s*=")
_NOTE_RE = re.compile(r"# ([a-z0-9][a-z0-9-]*): (?:unset|structured|fixed) = ")
_AT_RE = re.compile(r"# at: ([a-z, -]+?)( \(not confirmed\))?")
_ALSO_RE = re.compile(r"# also: (.+)")
_FIELD_RE = re.compile(r"([A-Z]\w*)\.([a-z_0-9]+)( \(by stage\))?")
_SCALAR_RE = re.compile(
    r'add_ampl_scalar\(\s*options_class,\s*"([a-z0-9_]+)"', re.DOTALL
)


class TreeError(ValueError):
    """The tree of defaults is not consistent."""


@dataclass
class Item:
    """One option: its line, the comments above it and its moments."""

    group: str
    section: str
    key: str
    lines: list[str]
    moments: list[str]
    confirmed: bool
    fields: list[str]


@dataclass
class Tree:
    """The parsed tree."""

    header: str
    groups: dict[str, str]
    sections: dict[str, str]
    moments: dict[str, str]
    items: list[Item] = field(default_factory=list)

    def group_of(self) -> dict[tuple[str, str], str]:
        """``(section, key) -> group`` of every option."""
        return {(i.section, i.key): i.group for i in self.items}


def _moments(lines: list[str], where: str) -> tuple[list[str], bool]:
    found = [m for m in (_AT_RE.fullmatch(line) for line in lines) if m]
    if len(found) != 1:
        raise TreeError(f"{where}: needs one '# at: <moments>' line")
    return [x.strip() for x in found[0][1].split(",")], found[0][2] is None


def _fields(lines: list[str], where: str) -> list[str]:
    fields = [
        field_name.strip()
        for m in (_ALSO_RE.fullmatch(line) for line in lines)
        if m
        for field_name in m[1].split(",")
    ]
    if bad := [f for f in fields if not _FIELD_RE.fullmatch(f)]:
        raise TreeError(f"{where}: not an element field: {bad}")
    return fields


def _parse_fragment(path: Path, group: str) -> Iterator[Item]:
    section = ""
    pending: list[str] = []
    for lineno, raw in enumerate(path.read_text("utf-8").splitlines(), start=1):
        line = raw.strip()
        if not line:
            pending = []
            continue
        if line.startswith("["):
            section, pending = line.strip("[]"), []
            continue
        match = _NOTE_RE.match(line) or _KEY_RE.match(line)
        if match is None:
            if not line.startswith("#"):
                raise TreeError(f"{path}:{lineno}: cannot read {line!r}")
            pending.append(line)
            continue
        if not section:
            raise TreeError(f"{path}:{lineno}: {match[1]!r} is outside a [section]")
        moments, confirmed = _moments(pending, f"{path}:{lineno}")
        yield Item(
            group,
            section,
            match[1],
            [*pending, line],
            moments,
            confirmed,
            _fields(pending, f"{path}:{lineno}"),
        )
        pending = []


def load_tree(root: Path = ROOT) -> Tree:
    """Read and check the tree."""
    base = root / TREE
    meta = json.loads((base / "groups.json").read_text("utf-8"))
    tree = Tree(
        header=(base / "header.conf").read_text("utf-8"),
        groups={g["group"]: g["title"] for g in meta["groups"]},
        sections={s["section"]: s["object"] for s in meta["sections"]},
        moments={m["moment"]: m["title"] for m in meta["moments"]},
    )
    found = {
        str(p.relative_to(base).with_suffix(""))
        for p in base.glob("**/*.conf")
        if p.parent != base
    }
    if found != set(tree.groups):
        raise TreeError(
            f"groups.json and the files differ: {sorted(found ^ set(tree.groups))}"
        )
    seen: dict[tuple[str, str], str] = {}
    for group in tree.groups:
        for item in _parse_fragment(base / f"{group}.conf", group):
            where = (item.section, item.key)
            name = f"[{item.section}] {item.key}"
            if item.section not in tree.sections:
                raise TreeError(f"{group}: unknown section [{item.section}]")
            if where in seen:
                raise TreeError(f"{name} is in two groups: {seen[where]} and {group}")
            if unknown := sorted(set(item.moments) - set(tree.moments)):
                raise TreeError(f"{name}: unknown moments {unknown}")
            seen[where] = group
            tree.items.append(item)
    return tree


def assemble(tree: Tree) -> str:
    """Text of ``gtopt-defaults.conf``."""
    out = [tree.header.rstrip("\n")]
    for section, obj in tree.sections.items():
        out += ["", f"# {obj}", f"[{section}]"]
        for group, title in tree.groups.items():
            lines = [
                line
                for item in tree.items
                if item.section == section and item.group == group
                for line in item.lines
            ]
            if lines:
                out += [f"# --- {group} --- {title}", *lines]
    return "\n".join(out) + "\n"


# --- names of an option on every surface ---------------------------------


def json_path(section: str, key: str) -> str:
    """Path of an option in the planning JSON."""
    name = bd.snake(key)
    if section == "future-cost":
        return f"system.future_cost_array[].{name}"
    if section == "simulation":
        return f"simulation.{name}"
    if section == "planning":
        return f"options.{name}"
    group = {s: g for g, s in bd.SECTION_OF_GROUP.items()}[section]
    return f"options.{group}.{name}"


def _exists(path: str, known: Mapping[str, Any]) -> bool:
    return path in known or any(k.startswith(f"{path}.") for k in known)


def resolve_path(path: str, known: Mapping[str, Any]) -> str:
    """The JSON path that exists, or empty when the option is not in the JSON.

    ``[cascade]`` also holds the options of a level and of its transition.
    """
    if not path.startswith("options."):
        return path
    base, _, name = path.rpartition(".")
    for prefix in (base, f"{base}.level_array.N", f"{base}.level_array.N.transition"):
        if _exists(set_path(f"{prefix}.{name}"), known):
            return f"{prefix}.{name}"
    return ""


def set_path(path: str) -> str:
    """``--set`` path of a JSON path (empty: ``--set`` cannot reach it)."""
    return path.removeprefix("options.") if path.startswith("options.") else ""


_SHEET_BY_NAME = {
    "sddp_options": om.SDDP_OPTION_KEYS,
    "model_options": om.MODEL_OPTION_KEYS,
    "lp_matrix_options": om.LP_MATRIX_OPTION_KEYS,
    "gas_options": om.GAS_OPTION_KEYS,
}
_SHEET_BY_PREFIX: dict[str, tuple[str, frozenset[str]]] = {
    "solver_options": ("solver_", om.SOLVER_OPTION_KEYS),
    "monolithic_options": ("monolithic_", om.MONOLITHIC_OPTION_KEYS),
    "sanity_options": ("sanity_", om.SANITY_OPTION_KEYS),
    "integrity_options": ("integrity_", om.INTEGRITY_OPTION_KEYS),
    "reserve_market_options": ("reserve_market_", om.RESERVE_MARKET_OPTION_KEYS),
    "cascade_options": ("cascade_", om.CASCADE_OPTION_KEYS),
    "input_options": ("input_options_", om.INPUT_OPTION_KEYS),
}


def sheet_name(path: str) -> str:
    """Key of an option in the igtopt ``options`` sheet (empty: none)."""
    if path.startswith("system.future_cost_array[]."):
        return "future_cost_" + path.rpartition(".")[2]
    parts = set_path(path).split(".")
    if len(parts) == 1:
        return parts[0]
    if len(parts) > 2:
        return ""  # a nested object is one JSON cell of its parent
    group, name = parts
    if name in _SHEET_BY_NAME.get(group, ()):
        return name
    prefix, keys = _SHEET_BY_PREFIX.get(group, ("", frozenset()))
    return prefix + name if name in keys else ""


def pampl_scalars(root: Path = ROOT) -> set[str]:
    """``options.<name>`` scalars a PAMPL constraint can read."""
    text = (root / "source/system_lp.cpp").read_text("utf-8")
    return set(_SCALAR_RE.findall(text))


def cli_paths(root: Path = ROOT) -> dict[str, list[str]]:
    """``--set`` paths each command-line flag writes."""
    data = json.loads((root / CLI_PATHS).read_text("utf-8"))
    return {flag: list(paths) for flag, paths in data["flags"].items()}


def flag_matches(flag: str, path: str) -> bool:
    """True when the flag is spelled like the option it sets."""
    parts = path.split(".")
    name = parts[-1]
    prefix = parts[0].removesuffix("_options") + "_" if len(parts) > 1 else ""
    return bd.snake(flag) in (name, prefix + name)


def alias_names(root: Path = ROOT) -> dict[tuple[str, str], list[str]]:
    """``(JSON object, field) -> "name (dialect)"`` from the naming registry."""
    data = json.loads((root / DIALECTS).read_text("utf-8"))
    out: dict[tuple[str, str], list[str]] = {}
    for row in [*data["aliases"], *data["class_aliases"]]:
        cls = "" if row["class"] == "options" else row["class"]
        names = out.setdefault((cls, row["canonical"]), [])
        text = f"{row['alt']} ({row['dialect']})"
        if text not in names:
            names.append(text)
    return out


# --- pages ----------------------------------------------------------------


def _cell(text: str) -> str:
    return text.replace("|", "\\|").replace("\n", " ") if text else "–"


def _code(names: Sequence[str]) -> str:
    return ", ".join(f"`{n}`" for n in names)


@dataclass
class Surfaces:
    """Everything the pages need besides the tree."""

    defaults: bd.BuiltinDefaults
    catalog: Mapping[str, Mapping[str, Any]]
    flags: Mapping[str, list[str]]
    scalars: set[str]
    aliases: Mapping[tuple[str, str], list[str]]
    docs: Mapping[tuple[str, str], str]

    def flags_of(self, path: str) -> list[str]:
        """Command-line flags that write the option."""
        return [f"--{f}" for f, paths in self.flags.items() if path in paths]

    def pampl(self, path: str) -> bool:
        """True when a PAMPL constraint can read the option."""
        leaf = path.rpartition(".")[2]
        parent = path.split(".")[-2]
        return leaf in self.scalars and parent in ("options", "model_options")

    def per_level(self, path: str) -> bool:
        """True when a cascade level can give its own value."""
        if ".level_array.N." in path:
            return True
        return f"cascade_options.level_array.N.{set_path(path)}" in self.catalog

    def row(self, item: Item) -> str:
        """Table row of one option."""
        path = json_path(item.section, item.key)
        flags = self.flags_of(set_path(path))
        sheet = sheet_name(path)
        path = resolve_path(path, self.catalog)
        setp = set_path(path)
        text = self.defaults.texts.get(item.section, {}).get(item.key)
        note = self.defaults.notes.get(item.section, {}).get(item.key)
        default = f"`{text}`" if text is not None else ""
        meaning = ""
        if note is not None:
            default = f"*{note.kind}*"
            meaning = f"{note.kind}: {note.text}"
        entry = self.catalog.get(setp, {})
        doc = entry.get("help") or self.docs.get((item.section, item.key), "")
        meaning = "; ".join(x for x in (str(doc), meaning) if x)
        leaf = bd.snake(item.key)
        obj = json_path(item.section, item.key).split(".")[-2].removesuffix("[]")
        cells = [
            f"`[{item.section}] {item.key}`",
            ", ".join(item.moments) + ("" if item.confirmed else " (not confirmed)"),
            ", ".join(
                options_catalog.scopes(
                    item.fields,
                    path or json_path(item.section, item.key),
                    bool(setp) and self.per_level(path),
                )
            )
            + (f" ({_code(item.fields)})" if item.fields else ""),
            f"`{path}`" if path else "",
            default,
            _code(flags),
            _code([sheet] if sheet and path else []),
            f"`options.{leaf}`" if path and self.pampl(path) else "",
            ", ".join(self.aliases.get(("" if obj == "options" else obj, leaf), [])),
            meaning,
        ]
        return "| " + " | ".join(_cell(c) for c in cells) + " |"


def load_surfaces(text: str, root: Path = ROOT) -> Surfaces:
    """Read the names and the descriptions from the checkout."""
    catalog = options_catalog.load_catalog(root / options_catalog.JSON_OUT) or {}
    return Surfaces(
        defaults=bd.parse_defaults_text(text, root / ASSEMBLED),
        catalog={
            o["set_key"]: o
            for o in catalog.get("options", [])
            if o["surface"] == "gtopt-json"
        },
        flags=cli_paths(root),
        scalars=pampl_scalars(root),
        aliases=alias_names(root),
        docs={k: v["doc"] for k, v in options_catalog.extract_specs().items()},
    )


_GENERATED = "<!-- Generated by tools/defaults_tree.py. Do not edit. -->"
_TABLE_HEAD = (
    "| Defaults file | Applies at | Scope | JSON | Default | Command line "
    "| igtopt sheet | PAMPL | Other names | Meaning |\n"
    "|---|---|---|---|---|---|---|---|---|---|"
)


def _other_names(surfaces: Surfaces) -> list[str]:
    rows = []
    for flag, paths in surfaces.flags.items():
        if paths and not (len(paths) == 1 and flag_matches(flag, paths[0])):
            rows.append(f"| `--{flag}` | {_code(paths)} |")
    return rows


def _index(tree: Tree, surfaces: Surfaces) -> list[str]:
    out = [
        "# Options by group",
        "",
        _GENERATED,
        "",
        "Every option belongs to one group. The group is the file of the",
        "option under `share/gtopt/defaults/`. gtopt reads one file with all",
        "the groups: `gtopt-defaults.conf` (`gtopt --show-defaults`).",
        "",
        "The same option has one name on each surface:",
        "",
        "- **JSON:** `options.model_options.use_kirchhoff`.",
        "- **`--set`:** the JSON path without `options.`:",
        "  `--set model_options.use_kirchhoff=false`. It reaches only paths",
        "  that start with `options.`. An option without a JSON path can be",
        "  set by its command-line flag or not at all.",
        "- **Defaults file:** the same words with hyphens:",
        "  `[model] use-kirchhoff`.",
        "- **PAMPL:** `options.use_kirchhoff`, read only, for the options",
        "  marked in the PAMPL column. A PAMPL file declares its own options",
        "  as `ampl.<module>.<param>`: see",
        "  [User constraints](../../user-constraints.md).",
        "",
        "**Scope** says where the option can have its own value:",
        "",
        "- `global`: one value for the run.",
        "- `cascade level`: also in `cascade_options.level_array[]`.",
        "- `element`: also in the field of one element, shown in",
        "  parentheses. The field wins over the option.",
        "- `stage`: that field takes one value per stage, or belongs to a",
        "  stage or a phase.",
        "",
        "The groups `solver/*` hold the generic options, which gtopt translates",
        "for each solver. The settings that only one solver has are not in",
        "this catalogue: give them with the solver's own names in a parameter",
        "file (`solver_options.param_file`).",
        "",
        "## Groups",
        "",
        "| Group | Options | Contents |",
        "|---|---:|---|",
    ]
    for group, title in tree.groups.items():
        count = sum(i.group == group for i in tree.items)
        out.append(f"| [`{group}`]({group}.md) | {count} | {title} |")
    out += [
        "",
        "## Moments of a run",
        "",
        "**Applies at** lists when a run uses the option. An option can",
        "apply at several moments.",
        "",
        "| Moment | Options | Meaning |",
        "|---|---:|---|",
    ]
    for moment, title in tree.moments.items():
        count = sum(moment in i.moments for i in tree.items)
        out.append(f"| `{moment}` | {count} | {title} |")
    return [
        *out,
        "",
        "## Command-line flags with another name",
        "",
        "These flags do not have the name of the option that they set, or",
        "they set more than one option.",
        "",
        "| Flag | `--set` path |",
        "|---|---|",
        *_other_names(surfaces),
    ]


def render_pages(tree: Tree, surfaces: Surfaces) -> dict[Path, str]:
    """``path -> text`` of every page."""
    pages = {PAGES / "README.md": "\n".join(_index(tree, surfaces)) + "\n"}
    for group, title in tree.groups.items():
        up = "../" * group.count("/")
        page = [
            f"# `{group}`",
            "",
            _GENERATED,
            "",
            f"{title}. [All groups]({up}README.md).",
            "",
            _TABLE_HEAD,
            *(surfaces.row(i) for i in tree.items if i.group == group),
        ]
        pages[PAGES / f"{group}.md"] = "\n".join(page) + "\n"
    return pages


def outputs(root: Path = ROOT) -> dict[Path, str]:
    """``relative path -> text`` of every generated file."""
    tree = load_tree(root)
    text = assemble(tree)
    out = {ASSEMBLED: text, BUNDLED: text}
    out.update(render_pages(tree, load_surfaces(text, root)))
    return out


def stale(files: Mapping[Path, str], root: Path = ROOT) -> list[Path]:
    """Generated files that differ from the checkout, and leftover pages."""
    bad = [
        rel
        for rel, text in files.items()
        if not (root / rel).is_file() or (root / rel).read_text("utf-8") != text
    ]
    pages = (p.relative_to(root) for p in (root / PAGES).glob("**/*.md"))
    return bad + [p for p in pages if p not in files]


def write(files: Mapping[Path, str], root: Path = ROOT) -> list[Path]:
    """Write the stale files; delete the leftover pages."""
    old = stale(files, root)
    for rel in old:
        path = root / rel
        if rel not in files:
            path.unlink()
            continue
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(files[rel], "utf-8")
    return old


def main(argv: list[str] | None = None) -> int:
    """Command line."""
    parser = argparse.ArgumentParser(description=(__doc__ or "").splitlines()[0])
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--check", action="store_true", help="exit 1 when stale")
    mode.add_argument("--list", action="store_true", help="print the group tree")
    args = parser.parse_args(argv)
    try:
        if args.list:
            tree = load_tree()
            for group, title in tree.groups.items():
                count = sum(i.group == group for i in tree.items)
                print(f"{group:<34}{count:>4}  {title}")
            return 0
        files = outputs()
    except TreeError as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1
    if args.check:
        old = stale(files)
        for rel in old:
            print(f"stale: {rel} (run python tools/defaults_tree.py)")
        return 1 if old else 0
    for rel in write(files):
        print(f"wrote {rel}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
