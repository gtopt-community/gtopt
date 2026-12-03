# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Derived-input statement ``<export>.derived.json``.

``run_gtopt --export-json FILE`` writes a rewritten copy of the planning
JSON (output compression, solver threads, absolute directories, option
fixes).  The copy has other bytes than the certified planning JSON, so the
case credential (``gtopt_case.cred.json``) does not cover it.  When the
source case is certified, run_gtopt also writes this in-toto statement
next to the copy.  It names the copy (subject), the source planning JSON
and its credential (both by SHA-256), and the JSON members the rewrite
changed.  The copy keeps the certification only when every changed member
is a run-environment member, the ones the credential's model-options pin
leaves out (:data:`gtopt_shared.jcs.MODEL_OPTIONS_EXCLUDED`), and when it
resolves to the same input files as the source.  Otherwise the statement
says ``"certified": false`` with the reason.

``gtopt-case verify <export>`` checks the chain: the copy's hash, the
source JSON's hash, the source credential (signature and input hashes),
and the recomputed changed-member set.  The definition is section 4.4 of
``docs/design/certification-spec.md``.
"""

from __future__ import annotations

import hashlib
import json
import os
from pathlib import Path
from typing import Any

from gtopt_shared.case_credential import (
    CREDENTIAL_FILE_NAME,
    DERIVED_PREDICATE_TYPE,
    STATEMENT_TYPE,
    collect_case_files,
    sha256_file,
    utc_now,
)
from gtopt_shared.jcs import MODEL_OPTIONS_EXCLUDED

__all__ = [
    "DERIVED_FORMAT",
    "DERIVED_FORMAT_VERSION",
    "DERIVED_PREDICATE_TYPE",
    "DERIVED_SUFFIX",
    "SANITIZE_TRANSFORMATION",
    "build_derived",
    "changed_members",
    "classify",
    "credential_of",
    "derived_path_for",
    "run_environment_member",
    "write_derived",
]

DERIVED_FORMAT = "gtopt-derived-input"
DERIVED_FORMAT_VERSION = 1
DERIVED_SUFFIX = ".derived.json"
#: Name of the rewrite recorded in ``predicate.transformation.name``.
SANITIZE_TRANSFORMATION = "run_gtopt.sanitize_json"
#: At most this many member names are quoted in a reason.
_MAX_LISTED = 5


def derived_path_for(export_json: Path) -> Path:
    """``foo.json`` -> ``foo.derived.json`` (same directory)."""
    p = Path(export_json)
    return p.with_name(p.stem + DERIVED_SUFFIX)


def credential_of(planning_json: Path, planning: dict[str, Any]) -> Path | None:
    """The case credential of *planning_json*, or ``None``.

    ``gtopt_case.cred.json`` next to it, else the file named by
    ``options.integrity_options.case_credential`` (relative paths resolved
    against the JSON's directory, as gtopt does).
    """
    sibling = Path(planning_json).parent / CREDENTIAL_FILE_NAME
    if sibling.is_file():
        return sibling
    opts = planning.get("options") if isinstance(planning, dict) else None
    integ = (opts or {}).get("integrity_options") if isinstance(opts, dict) else None
    named = integ.get("case_credential") if isinstance(integ, dict) else None
    if not isinstance(named, str) or not named:
        return None
    p = Path(named)
    if not p.is_absolute():
        p = Path(planning_json).parent / p
    return p if p.is_file() else None


def changed_members(a: Any, b: Any, path: str = "") -> list[str]:
    """Sorted dotted paths of the JSON members that differ between a and b.

    Objects are compared member by member; a member present on one side
    only is reported by its leaves (an added ``solver_options`` object with
    ``threads`` is ``options.solver_options.threads``).  Arrays and scalars
    are compared whole.  The root itself is ``""`` when the two are not
    both objects.
    """
    if isinstance(a, dict) and isinstance(b, dict):
        out: list[str] = []
        for key in sorted(set(a) | set(b), key=str):
            sub = f"{path}.{key}" if path else str(key)
            if key in a and key in b:
                out.extend(changed_members(a[key], b[key], sub))
                continue
            only = a[key] if key in a else b[key]
            if isinstance(only, dict) and only:
                out.extend(changed_members(only, {}, sub))
            else:
                out.append(sub)
        return sorted(out)
    # bool is an int in Python: 1 == True must still count as a change.
    if type(a) is not type(b) or a != b:
        return [path]
    return []


def run_environment_member(path: str) -> bool:
    """True for ``options.<m>`` (or below it), m in MODEL_OPTIONS_EXCLUDED."""
    if not path.startswith("options."):
        return False
    rest = path.removeprefix("options.")
    return any(rest == m or rest.startswith(m + ".") for m in MODEL_OPTIONS_EXCLUDED)


def _input_set(planning_json: Path, planning: dict[str, Any]) -> set[Path]:
    """Resolved input files of a planning JSON, the JSON itself left out."""
    return {
        p
        for role, p in collect_case_files(planning_json, planning)
        if role != "planning_json"
    }


def _listed(names: list[str]) -> str:
    head = ", ".join(n or "(root)" for n in names[:_MAX_LISTED])
    more = len(names) - _MAX_LISTED
    return head + (f" and {more} more" if more > 0 else "")


def classify(
    source_json: Path,
    source: dict[str, Any],
    export_json: Path,
    export: dict[str, Any],
) -> tuple[list[str], str]:
    """``(changed members, reason)``; an empty reason means certifiable.

    Certifiable: every changed member is a run-environment member and the
    copy resolves to the same input files as the source.
    """
    changed = changed_members(source, export)
    other = [c for c in changed if not run_environment_member(c)]
    if other:
        return changed, f"the copy changes model data or options: {_listed(other)}"
    src_files = _input_set(Path(source_json), source)
    exp_files = _input_set(Path(export_json), export)
    if src_files != exp_files:
        missing = sorted(str(p) for p in src_files - exp_files)
        extra = sorted(str(p) for p in exp_files - src_files)
        parts = []
        if missing:
            parts.append(f"{len(missing)} certified input(s) not reached")
        if extra:
            parts.append(f"{len(extra)} other input(s) reached")
        return changed, (
            "the copy resolves to other input files than the certified case ("
            + "; ".join(parts)
            + "): keep it next to the case or use absolute paths"
        )
    return changed, ""


def _relpath(path: Path, base: Path) -> str:
    return os.path.relpath(Path(path).resolve(), Path(base).resolve()).replace(
        os.sep, "/"
    )


# pylint: disable-next=too-many-arguments
def build_derived(
    source_json: Path,
    export_json: Path,
    credential: Path,
    *,
    tool: str,
    version: str,
    parameters: dict[str, Any] | None = None,
    created_at: str | None = None,
) -> dict[str, Any]:
    """The derived-input statement for an already written *export_json*.

    Paths in the statement are relative to the directory of the statement
    (= of the export), so the copy and its case can move together.
    """
    source_json = Path(source_json)
    export_json = Path(export_json)
    source = json.loads(source_json.read_text(encoding="utf-8"))
    export = json.loads(export_json.read_text(encoding="utf-8"))
    changed, reason = classify(source_json, source, export_json, export)
    base = export_json.parent
    return {
        "_type": STATEMENT_TYPE,
        "subject": [
            {"name": export_json.name, "digest": {"sha256": sha256_file(export_json)}}
        ],
        "predicateType": DERIVED_PREDICATE_TYPE,
        "predicate": {
            "format": DERIVED_FORMAT,
            "format_version": DERIVED_FORMAT_VERSION,
            "certified": not reason,
            "reason": reason,
            "source": {
                "planning_json": {
                    "path": _relpath(source_json, base),
                    "digest": {"sha256": sha256_file(source_json)},
                },
                "case_credential": {
                    "path": _relpath(credential, base),
                    "digest": {
                        "sha256": hashlib.sha256(
                            Path(credential).read_bytes()
                        ).hexdigest()
                    },
                },
            },
            "transformation": {
                "name": SANITIZE_TRANSFORMATION,
                "parameters": parameters or {},
                "changed_members": changed,
            },
            "producer": {
                "tool": tool,
                "version": version,
                "created_at": created_at or utc_now(),
            },
        },
    }


def write_derived(statement: dict[str, Any], export_json: Path) -> Path:
    """Write *statement* to ``derived_path_for(export_json)``."""
    path = derived_path_for(export_json)
    tmp = path.with_name(path.name + ".tmp")
    tmp.write_text(
        json.dumps(statement, indent=2, ensure_ascii=False) + "\n", encoding="utf-8"
    )
    tmp.replace(path)
    return path
