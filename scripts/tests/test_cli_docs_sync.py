# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Keep every console script's ``--help`` in step with its documentation.

The option set of each tool is read from the LIVE parser: the entry point
of every ``[project.scripts]`` entry (and of the subcommands that a
``main`` dispatches by hand, ``HIDDEN_SUBCOMMANDS``) runs until it calls
``parse_args``, where the parser is captured.  Against it:

1. every parser has ``--check-options`` (``parse_args_checked``, the
   rule of the options catalogue), except ``NO_CHECK_OPTIONS``;
2. every long flag appears in the tool's documentation (its
   ``docs/scripts/<package>.md`` page, its ``docs/scripts-guide.md``
   section, its ``scripts/<package>/README.md``), except the frozen list
   ``data/cli_docs_undocumented.json``, which may only shrink;
3. a row of an option table in those pages names a flag the package
   still has (no documented-but-removed flags);
4. a default written in an option table as a literal (`` `x` ``, a
   number, ``on`` / ``off``) is the parser's default, or the default
   that the flag's help states when the parser's is ``None``;
5. every option has a ``help=`` text, except the frozen list
   ``data/cli_help_missing.json``, which may only shrink.

Regenerate the frozen lists after documenting flags with::

    GTOPT_UPDATE_CLI_DOCS_BASELINE=1 python -m pytest scripts/tests/test_cli_docs_sync.py
"""

from __future__ import annotations

import argparse
import ast
import importlib
import io
import json
import os
import re
import sys
import tomllib
from contextlib import redirect_stderr, redirect_stdout
from dataclasses import dataclass
from functools import cache
from pathlib import Path
from typing import Any


SCRIPTS_DIR = Path(__file__).resolve().parents[1]
ROOT = SCRIPTS_DIR.parent
BASELINE = Path(__file__).with_name("data") / "cli_docs_undocumented.json"
HELP_BASELINE = Path(__file__).with_name("data") / "cli_help_missing.json"

# Subcommands a ``main`` dispatches before building its own parser
# (``if argv[0] == "slp": ...``): invisible to ``main --help``.
HIDDEN_SUBCOMMANDS: dict[str, list[list[str]]] = {
    "gtopt_private_eval": [["capex-trajectory"], ["fuel-trajectory"]],
    "gtopt-marginal-units": [
        ["storage-impact"],
        ["bess-screen"],
        ["bess-screen", "fetch-cen"],
    ],
    "cen2gtopt": [["heat-rate"]],
    "gtopt2opendss": [["slp"]],
}

# Parsers that do not go through ``parse_args_checked``, with the reason.
NO_CHECK_OPTIONS = {
    # The sealed-install tools import nothing outside gtopt_sealed and the
    # standard library: they verify the very tree gtopt_shared lives in.
    "gtopt-verify-install",
    "gtopt-sealed-install",
}

# Documentation of a package that lives in another package's page.
EXTRA_DOCS: dict[str, list[str]] = {
    "gtopt2opendss": ["docs/scripts/opendss2gtopt.md"],
    "gtopt_reduce_network": ["docs/scripts-guide.md#gtopt-net"],
    "gtopt_operators": ["docs/scripts-guide.md#gtopt-fetch"],
    "gtopt_sealed": ["docs/security/sealed-install.md"],
    "gtopt_shared": ["docs/reserve-market.md", "docs/security/encrypted-inputs.md"],
    "gtopt_mcp": ["docs/mcp.md"],
}

# Flags every parser has, documented once for all tools.
UNIVERSAL = {"--help", "--check-options", "--version"}

_FLAG = re.compile(r"(?<![\w-])(--[a-z0-9][a-z0-9-]*)")


class _Captured(BaseException):  # noqa: N818 - control flow, not an error
    def __init__(self, parser: argparse.ArgumentParser) -> None:
        super().__init__()
        self.parser = parser


@dataclass(frozen=True)
class Tool:
    """One parser: a console script, or a hand-dispatched subcommand."""

    key: str  # "script" or "script sub ..."
    script: str
    package: str
    parser: argparse.ArgumentParser


def _scripts() -> dict[str, str]:
    with (SCRIPTS_DIR / "pyproject.toml").open("rb") as fh:
        return dict(tomllib.load(fh)["project"]["scripts"])


def _capture(target: str, argv: list[str]) -> argparse.ArgumentParser:
    module, func = target.split(":")
    names = (
        "parse_args",
        "parse_known_args",
        "parse_intermixed_args",
        "parse_known_intermixed_args",
    )
    saved = {n: getattr(argparse.ArgumentParser, n) for n in names}

    def _raise(self: argparse.ArgumentParser, *_a: Any, **_k: Any) -> Any:
        raise _Captured(self)

    old_argv = sys.argv
    try:
        for n in names:
            setattr(argparse.ArgumentParser, n, _raise)
        sys.argv = argv
        with redirect_stdout(io.StringIO()), redirect_stderr(io.StringIO()):
            getattr(importlib.import_module(module), func)()
    except _Captured as cap:
        return cap.parser
    finally:
        sys.argv = old_argv
        for n, f in saved.items():
            setattr(argparse.ArgumentParser, n, f)
    raise AssertionError(f"{argv[0]}: {target} returned without parsing arguments")


@cache
def tools() -> tuple[Tool, ...]:
    out = []
    for script, target in _scripts().items():
        package = target.split(":")[0].split(".")[0]
        for sub in [[], *HIDDEN_SUBCOMMANDS.get(script, [])]:
            out.append(
                Tool(
                    " ".join([script, *sub]),
                    script,
                    package,
                    _capture(target, [script, *sub]),
                )
            )
    return tuple(out)


def _actions(parser: argparse.ArgumentParser) -> list[argparse.Action]:
    acts = []
    for a in parser._actions:  # pylint: disable=protected-access
        if isinstance(a, argparse._SubParsersAction):  # pylint: disable=protected-access
            for sub in dict.fromkeys(a.choices.values()):
                acts.extend(_actions(sub))
        else:
            acts.append(a)
    return acts


def _guide_sections() -> dict[str, str]:
    out: dict[str, list[str]] = {}
    cur = None
    text = (ROOT / "docs/scripts-guide.md").read_text(encoding="utf-8")
    for line in text.splitlines():
        if line.startswith("## "):
            cur = line[3:].replace("\\", "").strip()
            out[cur] = []
        elif cur is not None:
            out[cur].append(line)
    return {k: "\n".join(v) for k, v in out.items()}


@cache
def doc_texts(package: str) -> tuple[tuple[str, str], ...]:
    """``(path, text)`` of every page that documents *package*."""
    scripts = [
        s for s, t in _scripts().items() if t.split(".")[0].split(":")[0] == package
    ]
    names = {package, *scripts}
    found: dict[str, str] = {}
    for n in sorted(names):
        for p in (
            ROOT / f"docs/scripts/{n}.md",
            ROOT / f"docs/scripts/{n.replace('-', '_')}.md",
        ):
            if p.is_file():
                found[str(p.relative_to(ROOT))] = p.read_text(encoding="utf-8")
    readme = SCRIPTS_DIR / package / "README.md"
    if readme.is_file():
        found[str(readme.relative_to(ROOT))] = readme.read_text(encoding="utf-8")
    for head, body in _guide_sections().items():
        if set(re.split(r"[\s,`]+|\band\b", head)) & names:
            found[f"docs/scripts-guide.md#{head}"] = body
    for extra in EXTRA_DOCS.get(package, []):
        path, _, head = extra.partition("#")
        if head:
            found[extra] = _guide_sections().get(head, "")
        elif (ROOT / path).is_file():
            found[path] = (ROOT / path).read_text(encoding="utf-8")
    return tuple(found.items())


def undocumented() -> dict[str, list[str]]:
    """``{script key: [long flags absent from its docs]}``."""
    out: dict[str, list[str]] = {}
    for tool in tools():
        text = "\n".join(t for _, t in doc_texts(tool.package))
        documented = set(_FLAG.findall(text))
        flags = {
            o
            for a in _actions(tool.parser)
            for o in a.option_strings
            if o.startswith("--") and o not in UNIVERSAL
        }
        missing = sorted(flags - documented)
        if missing:
            out[tool.key] = missing
    return out


# ── 1. --check-options ─────────────────────────────────────────────────


def test_every_parser_has_check_options() -> None:
    missing = [
        t.key
        for t in tools()
        if t.script not in NO_CHECK_OPTIONS
        and not any("--check-options" in a.option_strings for a in _actions(t.parser))
    ]
    assert not missing, (
        f"parse these through gtopt_shared.check_options.parse_args_checked: {missing}"
    )


# ── 2. every flag documented ───────────────────────────────────────────


def _check_frozen(now: dict[str, list[str]], baseline: Path, what: str) -> None:
    """*now* may only shrink against the frozen *baseline*."""
    if os.environ.get("GTOPT_UPDATE_CLI_DOCS_BASELINE"):
        baseline.write_text(json.dumps(now, indent=1, sort_keys=True) + "\n")
        return
    frozen: dict[str, list[str]] = json.loads(baseline.read_text(encoding="utf-8"))
    new = {k: sorted(set(v) - set(frozen.get(k, []))) for k, v in now.items()}
    new = {k: v for k, v in new.items() if v}
    assert not new, f"{what}: {new}"
    stale = {k: sorted(set(v) - set(now.get(k, []))) for k, v in frozen.items()}
    stale = {k: v for k, v in stale.items() if v}
    assert not stale, (
        f"fixed or removed; drop them from {baseline.name} "
        f"(GTOPT_UPDATE_CLI_DOCS_BASELINE=1): {stale}"
    )


def test_flags_documented() -> None:
    _check_frozen(
        undocumented(),
        BASELINE,
        "flags missing from the tool's docs (add them to its option table in "
        "docs/scripts/<tool>.md or docs/scripts-guide.md)",
    )


# ── 3. no documented-but-removed flags ─────────────────────────────────


@cache
def _package_flags(package: str) -> frozenset[str]:
    """Every option string of every ``add_argument`` in *package*'s sources
    (static: also the ``python -m <package>.<module>`` tools)."""
    flags: set[str] = set()
    for f in (SCRIPTS_DIR / package).rglob("*.py"):
        if "tests" in f.relative_to(SCRIPTS_DIR / package).parts:
            continue
        tree = ast.parse(f.read_text(encoding="utf-8", errors="replace"))
        for node in ast.walk(tree):
            if isinstance(node, ast.Constant) and isinstance(node.value, str):
                if re.fullmatch(r"--[a-z0-9][a-z0-9-]*", node.value):
                    flags.add(node.value)
    return frozenset(flags)


_ROW = re.compile(r"^\|\s*`(--[a-z0-9][a-z0-9-]*)")
_OWN_PAGE_ONLY = {"run_gtopt"}  # its guide section quotes gtopt's flags


def _runtime_flags(package: str) -> set[str]:
    return {
        o
        for t in tools()
        if t.package == package
        for a in _actions(t.parser)
        for o in a.option_strings
    }


def test_table_rows_name_existing_flags() -> None:
    owners: dict[str, set[str]] = {}
    pages: dict[str, str] = {}
    for package in sorted({t.package for t in tools()}):
        for path, text in doc_texts(package):
            owners.setdefault(path, set()).add(package)
            pages[path] = text
    ghosts: dict[str, list[str]] = {}
    for path, text in pages.items():
        if path.startswith("docs/scripts-guide.md#") and owners[path] & _OWN_PAGE_ONLY:
            continue
        if not path.startswith(("docs/scripts", "scripts/")):
            continue  # a shared page (security, MCP) names flags of many tools
        known = set(UNIVERSAL) | _package_flags("gtopt_shared")
        for package in owners[path]:
            known |= _package_flags(package) | _runtime_flags(package)
        for n, line in enumerate(text.splitlines(), 1):
            m = _ROW.match(line)
            if m and m.group(1) not in known:
                ghosts.setdefault(f"{path}:{n}", []).append(m.group(1))
    assert not ghosts, (
        f"option-table rows naming flags the tool no longer has: {ghosts}"
    )


# ── 4. table defaults ──────────────────────────────────────────────────

_SPLIT = re.compile(r"(?<!\\)\|")
_LITERAL = re.compile(r"`([^`<>~$]+)`|([-+]?[0-9][0-9.eE+-]*)|(on|off|ON|OFF)")


def _norm(value: Any) -> Any:
    if isinstance(value, Path):
        value = str(value)
    if isinstance(value, bool) or value is None:
        return value
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, (list, tuple)) and len(value) == 1:
        return _norm(value[0])
    if isinstance(value, str):
        try:
            return float(value)
        except ValueError:
            return value.strip()
    return value


def _flag_state(action: argparse.Action) -> Any:
    """The default as a table writes it: a switch is on / off."""
    if isinstance(action, argparse._StoreTrueAction):  # pylint: disable=protected-access
        return bool(action.default)
    if isinstance(action, argparse._StoreFalseAction):  # pylint: disable=protected-access
        return not action.default
    if isinstance(action, argparse._StoreConstAction):  # pylint: disable=protected-access
        return action.default not in (None, False)
    return _norm(action.default)


def _same(code: Any, doc: str) -> bool:
    """*code* (a parser default) is the table's literal *doc*."""
    doc = doc.replace("\\|", "|")
    low = doc.lower()
    doc_v: Any = {"on": True, "off": False, "true": True, "false": False}.get(
        low, _norm(doc)
    )
    if isinstance(code, (list, tuple)):
        return ",".join(str(c) for c in code) == doc.replace(", ", ",")
    if isinstance(code, str):
        return code.lower() == low or (
            "/" in doc and code.replace("\\", "/").endswith(doc)
        )
    if isinstance(doc_v, bool) and not isinstance(code, bool):
        return doc_v is False and code in (None, "", 0.0)
    return code == doc_v


def default_conflicts() -> list[str]:
    owners: dict[str, set[str]] = {}
    pages: dict[str, str] = {}
    for package in sorted({t.package for t in tools()}):
        for path, text in doc_texts(package):
            owners.setdefault(path, set()).add(package)
            pages[path] = text
    by_flag: dict[tuple[str, str], list[argparse.Action]] = {}
    for tool in tools():
        for a in _actions(tool.parser):
            for o in a.option_strings:
                by_flag.setdefault((tool.package, o), []).append(a)
    out = []
    for path, text in pages.items():
        col = None
        for n, line in enumerate(text.splitlines(), 1):
            if not line.startswith("|"):
                col = None
                continue
            cells = [c.strip() for c in _SPLIT.split(line.strip().strip("|"))]
            low = [c.lower() for c in cells]
            if "default" in low:
                col = low.index("default")
                continue
            if col is None or col >= len(cells) or not cells[0].startswith("`-"):
                continue
            flags = _FLAG.findall(cells[0])
            m = _LITERAL.fullmatch(cells[col])
            if not flags or not m:
                continue
            actions = [
                a for pkg in owners[path] for a in by_flag.get((pkg, flags[0]), [])
            ]
            if not actions:
                continue
            doc = m.group(1) or m.group(2) or m.group(3)
            ok = False
            for a in actions:
                code = _flag_state(a)
                if code is None and not isinstance(a.default, bool):
                    # resolved later: the default the help states, if any
                    text = str(a.help or "")
                    clauses = [
                        c
                        for c in re.split(r"[.;]\s|\)", text)
                        if "default" in c.lower()
                    ]
                    token = re.compile(
                        r"(?<![\w.-])" + re.escape(doc) + r"(?![\w-])", re.IGNORECASE
                    )
                    ok = ok or not clauses or any(token.search(c) for c in clauses)
                    continue
                ok = ok or _same(code, doc)
            if not ok:
                out.append(
                    f"{path}:{n}: {flags[0]} documented `{doc}`, "
                    f"parser {[_flag_state(a) for a in actions]}"
                )
    return out


# Conflicts in pages outside docs/scripts/, reported to the docs owners;
# drop an entry when its row is fixed (the test then fails on the stale entry).
KNOWN_CONFLICTS: set[tuple[str, str]] = set()


def test_table_defaults_match_parser() -> None:
    found = default_conflicts()
    keys = {(c.split(":")[0], c.split(": ")[1].split()[0]) for c in found}
    stale = KNOWN_CONFLICTS - keys
    assert not stale, f"fixed, drop from KNOWN_CONFLICTS: {sorted(stale)}"
    bad = [
        c
        for c in found
        if (c.split(":")[0], c.split(": ")[1].split()[0]) not in KNOWN_CONFLICTS
    ]
    assert not bad, "option-table defaults that the parser contradicts:\n" + "\n".join(
        bad
    )


# ── 5. every option has help ───────────────────────────────────────────


def missing_help() -> dict[str, list[str]]:
    """``{script key: [options without help]}`` (positionals by dest)."""
    out: dict[str, set[str]] = {}
    for tool in tools():
        for a in _actions(tool.parser):
            if a.help or isinstance(a, argparse._VersionAction):  # pylint: disable=protected-access
                continue
            name = max(a.option_strings, key=len) if a.option_strings else a.dest
            out.setdefault(tool.key, set()).add(name)
    return {k: sorted(v) for k, v in out.items()}


def test_every_option_has_help() -> None:
    _check_frozen(
        missing_help(),
        HELP_BASELINE,
        "options without help= (say what it does and its default)",
    )
