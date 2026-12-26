# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read gtopt's built-in option defaults file.

The value of every built-in option default of the gtopt solver lives in one
INI file, ``share/gtopt/gtopt-defaults.conf`` (same dialect as
``.gtopt.conf``): one ``[section]`` per option group (``[model]``,
``[sddp]``, ``[cascade]``, ``[planning]`` for the top-level options, ...)
and the JSON field names in kebab-case as keys.  The C++ binary reads it
from its install prefix, checks its SHA-256 and validates it against the
schema in ``include/gtopt/*_defaults.hpp``.

This module gives the Python tools the same values.  The wheel ships a
byte-identical copy as package data (``gtopt_shared/data/``);
``gtopt_shared/tests/test_builtin_defaults_sync.py`` fails when the copy is
stale, and ``python -m gtopt_shared.builtin_defaults --update`` refreshes it
from a source checkout.

Parsing is strict like the C++ loader: a line that is not a comment, a
section header or ``key = value``, a key outside a section, an empty key or
a repeated key is an error naming the file and the line.  Values are typed
from their spelling (``true`` / ``false``, integers, numbers, text); the
C++ schema is the authority on types and ranges.
"""

from __future__ import annotations

import argparse
import hashlib
import re
import shutil
import sys
from dataclasses import dataclass, field
from functools import lru_cache
from pathlib import Path

from gtopt_shared.resources import package_data_file

#: File name, both in ``<prefix>/share/gtopt`` and in the package data.
DEFAULTS_FILE_NAME = "gtopt-defaults.conf"

#: Package-data location of the bundled copy.
PACKAGE_RELPATH = ("data", DEFAULTS_FILE_NAME)

#: Section / key holding the schema version.
META_SECTION = "defaults"
META_SCHEMA_KEY = "schema-version"

Value = bool | int | float | str

_INT_RE = re.compile(r"[+-]?\d+")

#: Comment line of an option without an entry (see the head of the file).
_NOTE_RE = re.compile(r"# ([a-z0-9-]+): (unset|structured|fixed) = (\S.*)")


class DefaultsFileError(ValueError):
    """The defaults file is missing or not valid INI."""


@dataclass(frozen=True)
class OptionNote:
    """An option the file documents without an entry.

    ``kind``: ``unset`` (no built-in value; ``text`` says what gtopt does),
    ``structured`` (a list or sub-object) or ``fixed`` (``text`` starts with
    a value that is part of the code).
    """

    kind: str
    text: str


@dataclass(frozen=True)
class BuiltinDefaults:
    """The parsed defaults file."""

    path: Path
    sha256: str
    schema_version: int
    values: dict[str, dict[str, Value]] = field(default_factory=dict)
    texts: dict[str, dict[str, str]] = field(default_factory=dict)
    notes: dict[str, dict[str, OptionNote]] = field(default_factory=dict)

    def get(self, section: str, key: str) -> Value:
        """Value of ``[section] key``; ``KeyError`` names both when absent."""
        try:
            return self.values[section][key]
        except KeyError:
            raise KeyError(f"{self.path}: no default [{section}] {key}") from None

    def section(self, section: str) -> dict[str, Value]:
        """All entries of ``[section]`` (empty when the section is absent)."""
        return dict(self.values.get(section, {}))

    def option_default(self, group: str, json_key: str) -> Value:
        """Default of the JSON option ``group.json_key``.

        ``group`` is the JSON sub-object (``"model_options"``, ...; ``""``
        for a top-level ``PlanningOptions`` field) and ``json_key`` the
        snake_case field name.
        """
        return self.get(SECTION_OF_GROUP[group], kebab(json_key))

    def entries(self) -> list[tuple[str, str, Value]]:
        """``(section, key, value)`` of every entry, in file order."""
        return [
            (sec, key, val)
            for sec, items in self.values.items()
            for key, val in items.items()
        ]


def kebab(json_key: str) -> str:
    """JSON field name -> defaults-file key (``max_iterations`` ->
    ``max-iterations``)."""
    return json_key.replace("_", "-")


def snake(conf_key: str) -> str:
    """Defaults-file key -> JSON field name."""
    return conf_key.replace("-", "_")


#: Sections of ``options`` sub-objects.  ``[future-cost]`` (``FutureCost``
#: elements) and ``[simulation]`` are not in ``options``: read them with
#: :meth:`BuiltinDefaults.get`.
_SECTIONS: tuple[str, ...] = (
    "gas",
    "input",
    "integrity",
    "reserve-market",
    "sanity",
    "sanity.pampl-limits",
    "lp-matrix",
    "lp-matrix.validation",
    "monolithic",
    "monolithic.mip-start",
    "monolithic.mip-start.relax",
    "monolithic.mip-start.round",
    "monolithic.mip-start.domain-rules",
    "monolithic.mip-start.domain-rules.peak-injection",
    "monolithic.mip-start.domain-rules.peak-injection.peak-window",
    "monolithic.mip-start.domain-rules.peak-injection.solar-window",
    "monolithic.mip-start.dive",
    "monolithic.mip-start.scip-repair",
    "monolithic.mip-start.unserved-guard",
    "monolithic.mip-start.unserved-check",
    "monolithic.mip-start.inject",
    "monolithic.mip-start.skip-proven",
    "cascade",
    "sddp",
    "solver",
    "model",
)


def _group_of_section(section: str) -> str:
    """``"lp-matrix.validation"`` -> ``"lp_matrix_options.validation"``."""
    first, *nested = snake(section).split(".")
    return ".".join([f"{first}_options", *nested])


#: JSON option sub-object -> defaults-file section.
SECTION_OF_GROUP: dict[str, str] = {
    "": "planning",
    **{_group_of_section(section): section for section in _SECTIONS},
}


def parse_value(text: str) -> Value:
    """Type a value from its spelling."""
    if text in ("true", "false"):
        return text == "true"
    if _INT_RE.fullmatch(text):
        return int(text)
    try:
        return float(text)
    except ValueError:
        return text


def parse_defaults_text(text: str, path: Path) -> BuiltinDefaults:
    """Parse the content of a defaults file (strict INI)."""
    values: dict[str, dict[str, Value]] = {}
    texts: dict[str, dict[str, str]] = {}
    notes: dict[str, dict[str, OptionNote]] = {}
    section: str | None = None
    schema: int | None = None
    for lineno, raw in enumerate(text.splitlines(), start=1):
        line = raw.strip()
        where = f"{path}:{lineno}"
        if not line or line[0] in "#;":
            note = _NOTE_RE.fullmatch(line)
            if note and section is not None:
                items = notes.setdefault(section, {})
                if note[1] in items:
                    raise DefaultsFileError(
                        f"{where}: duplicate comment of {note[1]!r} in [{section}]"
                    )
                items[note[1]] = OptionNote(note[2], note[3])
            continue
        if line.startswith("["):
            if not line.endswith("]"):
                raise DefaultsFileError(f"{where}: malformed section header {line!r}")
            section = line[1:-1].strip()
            if not section:
                raise DefaultsFileError(f"{where}: empty section name")
            values.setdefault(section, {})
            texts.setdefault(section, {})
            continue
        key, sep, val = line.partition("=")
        key, val = key.strip(), val.strip()
        if not sep:
            raise DefaultsFileError(f"{where}: expected 'key = value', got {line!r}")
        if not key:
            raise DefaultsFileError(f"{where}: empty key")
        if section is None:
            raise DefaultsFileError(f"{where}: key {key!r} outside of any [section]")
        if key in values[section]:
            raise DefaultsFileError(f"{where}: duplicate key {key!r} in [{section}]")
        if section == META_SECTION:
            if key != META_SCHEMA_KEY or not _INT_RE.fullmatch(val):
                raise DefaultsFileError(f"{where}: [{section}] {key}: invalid")
            schema = int(val)
            continue
        values[section][key] = parse_value(val)
        texts[section][key] = val
    if schema is None:
        raise DefaultsFileError(f"{path}: missing [{META_SECTION}] {META_SCHEMA_KEY}")
    values.pop(META_SECTION, None)
    texts.pop(META_SECTION, None)
    return BuiltinDefaults(
        path=path,
        sha256=hashlib.sha256(text.encode("utf-8")).hexdigest(),
        schema_version=schema,
        values=values,
        texts=texts,
        notes=notes,
    )


def load_defaults(path: Path | str | None = None) -> BuiltinDefaults:
    """Parse the defaults file at ``path`` (default: the bundled copy)."""
    target = Path(path) if path is not None else bundled_defaults_path()
    try:
        data = target.read_bytes()
    except OSError as exc:
        raise DefaultsFileError(f"{target}: cannot read defaults file: {exc}") from exc
    result = parse_defaults_text(data.decode("utf-8"), target)
    # Hash the bytes, as the C++ loader and sha256sum do.
    return BuiltinDefaults(
        path=result.path,
        sha256=hashlib.sha256(data).hexdigest(),
        schema_version=result.schema_version,
        values=result.values,
        texts=result.texts,
        notes=result.notes,
    )


def bundled_defaults_path() -> Path:
    """Path of the copy shipped in the ``gtopt_shared`` package."""
    return package_data_file(
        "gtopt_shared", *PACKAGE_RELPATH, purpose="gtopt option defaults"
    )


@lru_cache(maxsize=1)
def builtin_defaults() -> BuiltinDefaults:
    """The bundled defaults (parsed once)."""
    return load_defaults()


def builtin_default(group: str, json_key: str) -> Value:
    """Shortcut: default of ``group.json_key`` from the bundled copy."""
    return builtin_defaults().option_default(group, json_key)


def source_defaults_path(start: Path | None = None) -> Path | None:
    """``share/gtopt/gtopt-defaults.conf`` of the enclosing source checkout."""
    here = (start or Path(__file__)).resolve()
    for parent in here.parents:
        candidate = parent / "share" / "gtopt" / DEFAULTS_FILE_NAME
        if candidate.is_file() and (parent / "include" / "gtopt").is_dir():
            return candidate
    return None


def main(argv: list[str] | None = None) -> int:
    """``--update``: copy the checkout's file over the bundled copy;
    ``--check``: exit 1 when the bundled copy is stale; default: print."""
    parser = argparse.ArgumentParser(
        prog="python -m gtopt_shared.builtin_defaults",
        description="Show or refresh the bundled gtopt defaults file.",
    )
    group = parser.add_mutually_exclusive_group()
    group.add_argument("--update", action="store_true")
    group.add_argument("--check", action="store_true")
    args = parser.parse_args(argv)

    bundled = bundled_defaults_path()
    if args.update or args.check:
        source = source_defaults_path()
        if source is None:
            print("no source checkout found", file=sys.stderr)
            return 2
        same = source.read_bytes() == bundled.read_bytes()
        if args.check:
            print(f"{bundled}: {'up to date' if same else 'STALE'}")
            return 0 if same else 1
        if not same:
            shutil.copyfile(source, bundled)
        print(f"{bundled}: {'unchanged' if same else 'updated'} from {source}")
        return 0

    defaults = load_defaults(bundled)
    print(f"# {defaults.path} (schema {defaults.schema_version})")
    print(f"# sha256 {defaults.sha256}")
    for sec, key, _val in defaults.entries():
        print(f"[{sec}] {key} = {defaults.texts[sec][key]}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
