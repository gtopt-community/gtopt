# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Verify a derived planning JSON (``<export>.derived.json``).

``run_gtopt --export-json`` writes a rewritten copy of a certified
planning JSON plus a derived-input statement
(:mod:`gtopt_shared.derived_input`).  The statement is not signed: every
claim in it is recomputed here, so it adds no trust of its own.  The
trust comes from the source case's credential:

1. the copy hashes to the statement's subject (else it was edited after
   the export: FAIL);
2. a statement that says ``"certified": false`` makes the verdict
   UNCERTIFIED (the copy is intact but carries no certification), never
   FAIL;
3. the source planning JSON and its credential hash to the recorded
   digests, the credential verifies (signature, expiry, input hashes) and
   lists the source planning JSON with that hash;
4. the recomputed changed-member set equals the recorded one, every
   member in it is a run-environment member, and the copy resolves to the
   same input files as the source.

The format is section 4.4 of docs/design/certification-spec.md.
"""

from __future__ import annotations

import hashlib
import json
import os
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.json_input import load_json
from gtopt_shared.case_credential import sha256_file
from gtopt_shared.derived_input import (
    DERIVED_FORMAT,
    DERIVED_FORMAT_VERSION,
    DERIVED_PREDICATE_TYPE,
    DERIVED_SUFFIX,
    classify,
    derived_path_for,
)

from ._case import (
    CaseReport,
    CredentialError,
    TrustStore,
    _load_statement,
    verify_credential,
)
from ._minisign import PublicKey


@dataclass
class DerivedReport:  # pylint: disable=too-many-instance-attributes
    """Outcome of verifying one derived-input statement."""

    path: Path
    export: Path
    certified_claim: bool = False
    reason: str = ""
    source: CaseReport | None = None
    doc: dict[str, Any] = field(default_factory=dict)
    problems: list[str] = field(default_factory=list)

    @property
    def uncertified(self) -> bool:
        """Intact copy that the statement marks as not certified."""
        return not self.certified_claim and not self.problems

    @property
    def integrity_ok(self) -> bool:
        """Certified chain intact (copy, source JSON, credential, members)."""
        return (
            self.certified_claim
            and not self.problems
            and self.source is not None
            and self.source.integrity_ok
        )

    @property
    def trusted(self) -> bool:
        """The source credential is signed by a trusted key."""
        return self.integrity_ok and self.source is not None and self.source.trusted

    @property
    def all_problems(self) -> list[str]:
        """Own problems plus the source credential's."""
        src = self.source.all_problems if self.source is not None else []
        return self.problems + [f"source credential: {p}" for p in src]


def resolve_derived_path(target: str | Path) -> Path:
    """The statement of *target*: the ``.derived.json`` itself or its copy."""
    p = Path(target)
    if p.name.endswith(DERIVED_SUFFIX):
        return p
    return derived_path_for(p)


def is_derived(target: str | Path) -> bool:
    """True for a ``.derived.json`` or a JSON that has one next to it."""
    p = Path(target)
    if p.is_dir():
        return False
    return p.name.endswith(DERIVED_SUFFIX) or (
        p.name.endswith(".json") and derived_path_for(p).is_file()
    )


def load_derived(path: Path) -> tuple[dict[str, Any], bytes]:
    """Parse a derived-input statement (format checked)."""
    return _load_statement(
        path, DERIVED_PREDICATE_TYPE, DERIVED_FORMAT, DERIVED_FORMAT_VERSION
    )


def _member(node: Any, *keys: str) -> Any:
    for k in keys:
        node = node.get(k) if isinstance(node, dict) else None
    return node


def _local(base: Path, rel: Any, what: str) -> Path:
    if not isinstance(rel, str) or not rel:
        raise CredentialError(f"{what}: path missing")
    p = Path(rel)
    return p if p.is_absolute() else base / p


def _check_source(
    r: DerivedReport, keys: list[PublicKey] | TrustStore, light: bool
) -> Path | None:
    pred = r.doc["predicate"]
    base = r.path.parent
    src = _member(pred, "source", "planning_json")
    cred = _member(pred, "source", "case_credential")
    src_json = _local(base, _member(src, "path"), "source.planning_json")
    cred_path = _local(base, _member(cred, "path"), "source.case_credential")
    if not src_json.is_file():
        r.problems.append(f"source planning JSON {src_json} is missing")
        return None
    if sha256_file(src_json) != _member(src, "digest", "sha256"):
        r.problems.append(
            f"source planning JSON {src_json} changed since the export: re-export it"
        )
    if not cred_path.is_file():
        r.problems.append(f"source credential {cred_path} is missing")
        return None
    cred_sha = hashlib.sha256(cred_path.read_bytes()).hexdigest()
    if cred_sha != _member(cred, "digest", "sha256"):
        r.problems.append(
            f"source credential {cred_path} changed since the export: re-export it"
        )
    r.source = verify_credential(cred_path, keys, light=light)
    rel = os.path.relpath(src_json.resolve(), cred_path.parent.resolve())
    listed = {
        str(s.get("name")): _member(s, "digest", "sha256")
        for s in r.source.doc.get("subject", [])
    }
    if listed.get(rel.replace(os.sep, "/")) != sha256_file(src_json):
        r.problems.append(
            f"the source credential does not certify {src_json.name} with this content"
        )
    return src_json


def verify_derived(
    target: str | Path,
    keys: list[PublicKey] | TrustStore,
    *,
    light: bool = False,
) -> DerivedReport:
    """Verify the derived copy *target* (or its ``.derived.json``)."""
    path = resolve_derived_path(target)
    doc, _ = load_derived(path)
    pred = doc["predicate"]
    subjects = doc["subject"]
    if len(subjects) != 1 or not isinstance(subjects[0], dict):
        raise CredentialError(f"{path}: subject must name exactly one file")
    export = _local(path.parent, subjects[0].get("name"), "subject")
    r = DerivedReport(
        path=path,
        export=export,
        certified_claim=pred.get("certified") is True,
        reason=str(pred.get("reason") or ""),
        doc=doc,
    )
    if not export.is_file():
        r.problems.append(f"the exported copy {export} is missing")
        return r
    if sha256_file(export) != _member(subjects[0], "digest", "sha256"):
        r.problems.append(
            f"the exported copy {export.name} was modified after the export "
            "(sha256 differs from the derived statement)"
        )
    if not r.certified_claim:
        return r

    src_json = _check_source(r, keys, light)
    if src_json is None:
        return r
    try:
        source = load_json(src_json)
        copy = json.loads(export.read_text(encoding="utf-8"))
    except (OSError, ValueError) as exc:
        r.problems.append(f"cannot read the planning JSON: {exc}")
        return r
    changed, reason = classify(src_json, source, export, copy)
    if reason:
        r.problems.append(f"the statement claims a certified copy, but {reason}")
    recorded = _member(pred, "transformation", "changed_members")
    if not isinstance(recorded, list) or sorted(map(str, recorded)) != changed:
        r.problems.append(
            "transformation.changed_members does not match the actual "
            f"differences ({', '.join(changed) or 'none'})"
        )
    return r


def derived_verdict(r: DerivedReport) -> str:
    """One-line summary of a derived-copy verification."""
    if not r.certified_claim:
        return (
            f"derived copy {r.export.name}: NOT certified "
            f"({r.reason or 'no reason recorded'}); certify it with "
            "`gtopt-case certify` if it is meant to be used as a case"
        )
    changed = _member(r.doc, "predicate", "transformation", "changed_members")
    n = len(changed) if isinstance(changed, list) else 0
    if r.source is None:
        return f"derived copy {r.export.name}: source case not verified"
    cred = r.source.credential_id[:12]
    state = "certified" if r.source.sig.ok else r.source.signature_state
    return (
        f"derived copy {r.export.name}: {n} run-environment member(s) "
        f"changed from {r.source.path.parent.name}, source credential "
        f"{cred} ({state}), {r.source.files_verified} input(s) verified"
    )
