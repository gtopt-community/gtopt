# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-case``: certify, verify and inspect gtopt attestations.

One verifier entry point, ``gtopt-case verify PATH``, auto-detects what
``PATH`` is -- a case (``gtopt_case.cred.json``), an output
directory (``gtopt_output.cert.json``) or a boundary-cut file --
and prints a one-line verdict (``--json`` for machines).  The other
commands:

* ``certify CASE.json|DIR [--key K]``: (re)write and sign the case
  credential, optionally pinning the options and LP fingerprint of a
  reference run (``--from-manifest``), the LP fingerprint of an LP-only
  build (``--lp-only``), the allowed cut files and an expiry;
  ``--update`` re-hashes the inputs after a reviewed manual edit;
* ``inspect PATH [--json]``: summarise a credential or a certificate;
* ``keygen [NAME]``: make a long-term minisign key in one step.

The files are in-toto Statements v1 with a detached minisign signature
and a GNU ``SHA256SUMS`` file next to them; the normative format and the
verification algorithm are in ``docs/design/certification-spec.md``.
Python twin of ``source/case_credential.cpp`` / ``output_cert.cpp``; an
independent, dependency-light verifier is
``tools/gtopt_verify_standalone.py``.
"""

from __future__ import annotations

import argparse
import hashlib
import json
import os
import shutil
import subprocess
import sys
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_check_fingerprint._minisign import (
    MinisignError,
    PublicKey,
    key_id_hex,
    parse_public_keys,
    parse_signature,
    verify,
)
from gtopt_shared import jcs
from gtopt_shared.gtopt_binary import find_gtopt_binary
from gtopt_shared.json_input import is_json_name, load_json
from gtopt_shared.case_credential import (
    CHEAP_ROLES,
    CREDENTIAL_FILE_NAME,
    CREDENTIAL_FORMAT,
    CREDENTIAL_FORMAT_VERSION,
    CREDENTIAL_PREDICATE_TYPE,
    RUN_PREDICATE_TYPE,
    SIGNATURE_SUFFIX,
    STATEMENT_TYPE,
    SUMS_FILE_NAME,
    build_credential,
    default_author,
    inputs_digest,
    refresh_digest,
    sha256_file,
    state_variables,
    sums_text,
    utc_now,
    write_credential,
)
from gtopt_shared.check_options import parse_args_checked

#: Exit codes (same as ``gtopt-cuts``): 0 ok, 1 not trusted / mismatch,
#: 2 unusable input.
EXIT_OK = 0
EXIT_FAIL = 1
EXIT_USAGE = 2

CERT_FILE_NAME = "gtopt_output.cert.json"
CERT_FORMAT = "gtopt-output-certificate"
CERT_FORMAT_VERSION = 1
REVOKED_LIST = "revoked.list"

CASE_TRUST_ENV = "GTOPT_CASE_TRUST_DIR"
CASE_TRUST_DEFAULT = "/etc/gtopt/case_keys.d"
OUTPUT_TRUST_ENV = "GTOPT_OUTPUT_TRUST_DIR"
OUTPUT_TRUST_DEFAULT = "/etc/gtopt/output_keys.d"


class CredentialError(ValueError):
    """The file cannot be read or is not a gtopt attestation."""


# ─── trust ────────────────────────────────────────────────────────────────


@dataclass
class TrustStore:
    """Trusted public keys of a trust dir plus its revocation list."""

    keys: list[PublicKey] = field(default_factory=list)
    revoked: set[str] = field(default_factory=set)
    source: str = ""

    def usable(self) -> list[PublicKey]:
        """Trusted keys that are not revoked."""
        return [k for k in self.keys if key_id_hex(k.key_id) not in self.revoked]


def load_revoked(trust_dir: Path) -> set[str]:
    """Key ids listed in ``<trust_dir>/revoked.list`` (``KEYID [date] ...``)."""
    path = trust_dir / REVOKED_LIST
    if not path.is_file():
        return set()
    out = set()
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line and not line.startswith("#"):
            out.add(line.split()[0].upper())
    return out


def load_trust(trust_dir: str | Path | None, env: str, default: str) -> TrustStore:
    """Every ``*.pub`` of the trust dir (``$env``, else ``default``)."""
    if trust_dir is None:
        trust_dir = os.environ.get(env, default)
    path = Path(trust_dir)
    store = TrustStore(source=str(path))
    if not path.is_dir():
        return store
    for pub in sorted(path.glob("*.pub")):
        try:
            store.keys.extend(parse_public_keys(pub.read_text(encoding="ascii")))
        except (MinisignError, UnicodeDecodeError) as exc:
            raise CredentialError(f"trusted key {pub}: {exc}") from exc
    store.revoked = load_revoked(path)
    return store


def load_trust_dir(trust_dir: str | Path | None) -> TrustStore:
    """Trusted case keys (default ``$GTOPT_CASE_TRUST_DIR``)."""
    return load_trust(trust_dir, CASE_TRUST_ENV, CASE_TRUST_DEFAULT)


def load_output_trust_dir(trust_dir: str | Path | None) -> TrustStore:
    """Trusted output keys (default ``$GTOPT_OUTPUT_TRUST_DIR``)."""
    return load_trust(trust_dir, OUTPUT_TRUST_ENV, OUTPUT_TRUST_DEFAULT)


def _as_store(keys: list[PublicKey] | TrustStore) -> TrustStore:
    return keys if isinstance(keys, TrustStore) else TrustStore(keys=list(keys))


@dataclass
class SigCheck:
    """Signature outcome of one attestation file."""

    present: bool = False
    ok: bool = False  # verified with a trusted, non-revoked key
    self_signed: bool = False  # verified only with the embedded run key
    key_id: str = ""
    problem: str = ""

    @property
    def state(self) -> str:
        """``unsigned`` / ``verified`` / ``run-key`` / ``untrusted`` / ``invalid``."""
        if not self.present:
            return "unsigned"
        if self.ok:
            return "verified"
        if self.self_signed:
            return "run-key"
        return "invalid" if self.broken else "untrusted"

    @property
    def broken(self) -> bool:
        """The signature does not verify (tampered file or bad signature)."""
        return self.present and self.problem.startswith("signature:")


def check_signature(
    raw: bytes,
    sig_path: Path,
    store: TrustStore,
    embedded_pub: str = "",
) -> SigCheck:
    """Verify ``sig_path`` over ``raw`` against the trust store.

    A key in ``revoked.list`` is rejected.  When the key is not trusted but
    the file embeds its own public key (an ephemeral run key), a valid
    signature proves integrity since signing, not who signed.
    """
    out = SigCheck()
    if not sig_path.is_file():
        out.problem = f"unsigned: no signature {sig_path.name}"
        return out
    out.present = True
    try:
        sig = parse_signature(sig_path.read_text(encoding="ascii"))
    except (MinisignError, UnicodeDecodeError) as exc:
        out.problem = f"signature: {exc}"
        return out
    out.key_id = key_id_hex(sig.key_id)
    if out.key_id in store.revoked:
        out.problem = (
            f"signed by key {out.key_id}, which is revoked ({REVOKED_LIST} "
            f"of {store.source or 'the trust dir'})"
        )
        return out
    candidates = [k for k in store.usable() if k.key_id == sig.key_id]
    trusted = bool(candidates)
    if not candidates and embedded_pub:
        try:
            candidates = [
                k for k in parse_public_keys(embedded_pub) if k.key_id == sig.key_id
            ]
        except MinisignError as exc:
            out.problem = f"signature: embedded public key: {exc}"
            return out
    if not candidates:
        out.problem = (
            f"signed by key {out.key_id}, which is not in the trust dir "
            f"{store.source or '(none)'}: add its .pub there if you trust it"
        )
        return out
    try:
        verify(raw, sig, candidates)
    except MinisignError as exc:
        out.problem = f"signature: {exc}"
        return out
    if trusted:
        out.ok = True
    else:
        out.self_signed = True
        out.problem = (
            f"signed by run key {out.key_id}, not in the trust dir: the "
            "file is intact since signing, the signer is not identified"
        )
    return out


# ─── case credential ─────────────────────────────────────────────────────


def resolve_credential_path(target: str | Path) -> Path:
    """Credential of ``target``: a credential file, a case JSON or its dir."""
    p = Path(target)
    if p.is_dir():
        return p / CREDENTIAL_FILE_NAME
    if p.name.endswith(".cred.json"):
        return p
    return p.parent / CREDENTIAL_FILE_NAME


def _load_statement(
    path: Path, predicate_type: str, fmt: str, max_version: int
) -> tuple[dict[str, Any], bytes]:
    try:
        raw = path.read_bytes()
    except OSError as exc:
        raise CredentialError(
            f"{path}: {exc.strerror or exc} -- run the converter or "
            "`gtopt-case certify` to create it"
        ) from exc
    try:
        doc = json.loads(raw)
    except ValueError as exc:
        raise CredentialError(f"{path}: malformed JSON ({exc})") from exc
    if (
        not isinstance(doc, dict)
        or doc.get("_type") != STATEMENT_TYPE
        or doc.get("predicateType") != predicate_type
        or not isinstance(doc.get("predicate"), dict)
        or doc["predicate"].get("format") != fmt
    ):
        raise CredentialError(f"{path}: not a {fmt} in-toto statement")
    version = doc["predicate"].get("format_version", 0)
    if not isinstance(version, int) or not 1 <= version <= max_version:
        raise CredentialError(
            f"{path}: unsupported format_version {version} (this tool reads "
            f"up to {max_version}: upgrade gtopt-scripts)"
        )
    if not isinstance(doc.get("subject"), list):
        raise CredentialError(f"{path}: subject is not a list")
    return doc, raw


def load_credential(path: Path) -> tuple[dict[str, Any], bytes]:
    """Parse a credential (format checked); returns ``(doc, raw bytes)``."""
    return _load_statement(
        path, CREDENTIAL_PREDICATE_TYPE, CREDENTIAL_FORMAT, CREDENTIAL_FORMAT_VERSION
    )


@dataclass
class CaseReport:  # pylint: disable=too-many-instance-attributes
    """Outcome of verifying one credential."""

    path: Path
    credential_id: str = ""
    sig: SigCheck = field(default_factory=SigCheck)
    files_verified: int = 0
    tables_skipped: int = 0
    doc: dict[str, Any] = field(default_factory=dict)
    problems: list[str] = field(default_factory=list)

    @property
    def has_signature(self) -> bool:
        """A ``.minisig`` is present."""
        return self.sig.present

    @property
    def signature_ok(self) -> bool:
        """Signed by a trusted, non-revoked key."""
        return self.sig.ok

    @property
    def key_id(self) -> str:
        """Key id of the signature (empty when unsigned)."""
        return self.sig.key_id

    @property
    def signature_state(self) -> str:
        """See :attr:`SigCheck.state`."""
        return self.sig.state

    @property
    def all_problems(self) -> list[str]:
        """Integrity problems plus the signature problem."""
        return self.problems + ([self.sig.problem] if self.sig.problem else [])

    @property
    def integrity_ok(self) -> bool:
        """No hash / digest / expiry problem and no broken signature."""
        return not self.problems and not self.sig.broken

    @property
    def trusted(self) -> bool:
        """What ``input_verify = strict`` accepts."""
        return self.sig.ok and not self.problems


def _subject_map(doc: dict[str, Any], problems: list[str]) -> dict[str, str]:
    out: dict[str, str] = {}
    for s in doc.get("subject", []):
        name = str(s.get("name", ""))
        sha = str((s.get("digest") or {}).get("sha256", ""))
        if name in out:
            problems.append(f"subject {name} is listed twice")
        out[name] = sha
    return out


def _check_files(
    base: Path,
    expected: dict[str, str],
    skip: set[str],
    problems: list[str],
    what: str,
) -> int:
    verified = 0
    for name, sha in sorted(expected.items()):
        if name in skip:
            continue
        if not name or ".." in name.split("/") or name.startswith("/"):
            problems.append(f"{what} {name!r}: path escapes the root")
            continue
        f = base / name
        if not f.is_file():
            problems.append(f"{what} {name} is missing")
            continue
        actual = sha256_file(f)
        if actual != sha:
            problems.append(
                f"{what} {name} was modified: certified sha256 {sha}, actual {actual}"
            )
            continue
        verified += 1
    return verified


def verify_credential(
    path: Path,
    keys: list[PublicKey] | TrustStore,
    *,
    light: bool = False,
    now: str | None = None,
) -> CaseReport:
    """Verify signature, expiry, digest and file hashes of a credential.

    ``light`` skips the data tables (the cheap roles are always hashed),
    as gtopt does in its ``light`` security tier.
    """
    doc, raw = load_credential(path)
    pred = doc["predicate"]
    r = CaseReport(path=path, credential_id=hashlib.sha256(raw).hexdigest(), doc=doc)
    r.sig = check_signature(raw, Path(str(path) + SIGNATURE_SUFFIX), _as_store(keys))

    expires = str(pred.get("expires_at") or "")
    if expires and (now or utc_now()) > expires:
        r.problems.append(
            f"the credential expired at {expires}: ask the case owner to "
            "re-certify (`gtopt-case certify --update`)"
        )
    subjects = _subject_map(doc, r.problems)
    if inputs_digest(doc["subject"]) != pred.get("inputs_digest"):
        r.problems.append("inputs_digest does not match the subject list")
    roles = {str(e.get("path")): str(e.get("role")) for e in pred.get("inputs", [])}
    if set(roles) != set(subjects):
        r.problems.append("predicate.inputs and subject name different files")
    skip = (
        {n for n, role in roles.items() if role not in CHEAP_ROLES} if light else set()
    )
    r.tables_skipped = len(skip)
    r.files_verified = _check_files(path.parent, subjects, skip, r.problems, "input")
    return r


def _pin_from_manifest(pred: dict[str, Any], manifest_path: Path) -> None:
    """Pin the model-options hash and the LP fingerprint of a run.

    The run-environment members (directories, compression, threads, the
    integrity setup: :data:`gtopt_shared.jcs.MODEL_OPTIONS_EXCLUDED`) are
    left out, so the pin holds on another host or with other run flags.
    """
    m = json.loads(manifest_path.read_text(encoding="utf-8"))
    if isinstance(m.get("options"), dict):
        pred.setdefault("case", {})["model_options_sha256"] = hashlib.sha256(
            jcs.model_options(m["options"])
        ).hexdigest()
    cells = []
    level = 0
    for fp in m.get("fingerprints", []):
        h = fp.get("hashes", {})
        level = max(level, int(h.get("level", 1)))
        cells.append(
            {
                "scene_uid": fp.get("scene_uid"),
                "phase_uid": fp.get("phase_uid"),
                "structural": h.get("structural", ""),
                "values_exact": h.get("values_exact", ""),
                "values_rounded": h.get("values_rounded", ""),
                "flat": h.get("flat", ""),
            }
        )
    if cells:
        pred["lp_fingerprint"] = {"level": level, "cells": cells}


def fingerprint_cell(path: Path) -> dict[str, Any]:
    """Expected cell of a level >= 2 gtopt fingerprint file."""
    fp = json.loads(path.read_text(encoding="utf-8"))
    values = fp.get("values", {})
    return {
        "scene_uid": fp.get("scene_uid"),
        "phase_uid": fp.get("phase_uid"),
        "structural": fp.get("structural", {}).get("hash", ""),
        "values_exact": values.get("exact", ""),
        "values_rounded": values.get("rounded", ""),
        "flat": fp.get("flat", {}).get("sha256", ""),
        "classes": {c["class"]: c["exact"] for c in values.get("classes", [])},
    }


def _set_input(doc: dict[str, Any], rel: str, role: str, target: Path) -> None:
    pred = doc["predicate"]
    pred["inputs"] = [e for e in pred["inputs"] if e["path"] != rel]
    doc["subject"] = [s for s in doc["subject"] if s["name"] != rel]
    pred["inputs"].append({"path": rel, "role": role, "size": target.stat().st_size})
    doc["subject"].append({"name": rel, "digest": {"sha256": sha256_file(target)}})


def pin_fingerprint_lp_only(
    doc: dict[str, Any], planning_json: Path, gtopt_bin: str
) -> int:
    """Run ``gtopt --lp-only`` at fingerprint level 2 and pin its roots.

    The fingerprint files are copied to ``<case>/fingerprints/`` and listed
    as certified ``fingerprint_reference`` inputs, so a mismatch at run time
    names the element (uid).  Returns the number of pinned cells.
    """
    base = planning_json.resolve().parent
    with tempfile.TemporaryDirectory(prefix="gtopt-case-") as tmp:
        cmd = [
            gtopt_bin,
            str(planning_json),
            "--lp-only",
            "--input-verify",
            "off",
            "--set",
            "integrity_options.fingerprint_level=2",
            "--set",
            f"output_directory={tmp}",
        ]
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            cmd, capture_output=True, text=True, check=False
        )
        if proc.returncode != 0:
            raise CredentialError(
                f"gtopt --lp-only failed ({proc.returncode}): "
                f"{proc.stderr.strip()[-2000:]}"
            )
        files = sorted(Path(tmp).glob("lp_fingerprint_*.json"))
        if not files:
            raise CredentialError("gtopt --lp-only wrote no fingerprint files")
        dest = base / "fingerprints"
        dest.mkdir(exist_ok=True)
        cells = []
        for f in files:
            target = dest / f.name
            shutil.copyfile(f, target)
            rel = os.path.relpath(target, base).replace(os.sep, "/")
            cell = fingerprint_cell(target)
            cell["reference"] = rel
            cells.append(cell)
            _set_input(doc, rel, "fingerprint_reference", target)
    refresh_digest(doc)
    doc["predicate"]["lp_fingerprint"] = {"level": 2, "cells": cells}
    return len(cells)


def _allow_cuts(pred: dict[str, Any], cut_files: list[str]) -> None:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.verify import verify_cut_file

    cuts = list(pred.get("cuts", []))
    for c in cut_files:
        rep = verify_cut_file(Path(c), [])
        entry = {
            "cut_manifest_id": rep.manifest_sha256 or "",
            "payload_sha256": rep.payload_sha256,
            "path": str(c),
        }
        if entry not in cuts:
            cuts.append(entry)
    pred["cuts"] = cuts


def _no_unit(unit: str) -> bool:
    return not unit or unit == "unknown"


def cut_unit_findings(
    pred: dict[str, Any], states: list[dict[str, Any]] | None, cut: str
) -> tuple[list[str], list[str]]:
    """``(problems, notes)`` of a cut file's state units vs the credential.

    Python twin of ``CaseCredentialGuard::check_cut_units``: a state the
    credential pins (``predicate.state_variables``: same name and
    attribute, same class when both name one) in another unit is a
    problem; a credential without units, a cut file without a manifest
    (``states`` None) or a state without a unit is a note.
    """
    if "state_variables" not in pred:
        return [], [
            f"the credential pins no state-variable units (written before "
            f"units were recorded): the units of cut file {cut} are not checked "
            "against it; re-certify the case to pin them"
        ]
    if states is None:
        return [], [
            f"cut file {cut} has no manifest: its state units are not checked "
            "against the credential"
        ]
    pinned = [p for p in pred.get("state_variables") or [] if isinstance(p, dict)]
    problems: list[str] = []
    notes: list[str] = []
    for st in states:
        name = st.get("name", "")
        attr = st.get("attribute") or "efin"
        cls = st.get("class", "")
        pin = next(
            (
                p
                for p in pinned
                if p.get("name") == name
                and (p.get("attribute") or "efin") == attr
                and (not p.get("class") or not cls or p.get("class") == cls)
            ),
            None,
        )
        if pin is None or _no_unit(str(pin.get("unit", ""))):
            continue
        header = st.get("header") or name
        # manifest layout: "state": {"unit": ..., "scale": ...}
        unit = str((st.get("state") or {}).get("unit") or st.get("unit") or "")
        if _no_unit(unit):
            notes.append(
                f"cut file {cut}: state {header} declares no unit (the "
                f"credential pins {pin['unit']})"
            )
        elif unit != pin["unit"]:
            problems.append(
                f"cut file {cut}: state {header} ({attr}) is in {unit}, the "
                f"case credential pins {pin['unit']}"
            )
    return problems, notes


def _set_state_units(
    pred: dict[str, Any], planning_json: Path | None, on: bool
) -> None:
    if not on:
        pred.pop("state_variables", None)
        return
    if planning_json is None or not Path(planning_json).is_file():
        return
    planning = load_json(planning_json)
    if states := state_variables(planning):
        pred["state_variables"] = states
    else:
        pred.pop("state_variables", None)


def _planning_of(target: str | Path) -> Path | None:
    t = str(target)
    # A planning JSON may be stored as .json.gz / .json.zst (certified as
    # the bytes on disk).
    if is_json_name(t) and not t.endswith(".cred.json"):
        return Path(target)
    return None


def _refresh_inputs(doc: dict[str, Any], planning_json: Path, author: str) -> None:
    pred = doc["predicate"]
    prod = pred.get("producer", {})
    fresh = build_credential(
        planning_json,
        tool=prod.get("tool", ""),
        version=prod.get("version", ""),
        author=prod.get("author", ""),
    )
    doc["subject"] = fresh["subject"]
    pred["inputs"] = fresh["predicate"]["inputs"]
    pred["inputs_digest"] = fresh["predicate"]["inputs_digest"]
    pred["cuts"] = fresh["predicate"]["cuts"] or pred.get("cuts", [])
    pred.setdefault("producer", {})["edited_by"] = author or default_author()
    pred["producer"]["edited_at"] = utc_now()


def certify(  # pylint: disable=too-many-arguments
    target: str | Path,
    key: str | Path | None,
    *,
    update: bool = False,
    from_manifest: str | Path | None = None,
    allow_cuts: list[str] | None = None,
    expires_at: str = "",
    author: str = "",
    level: str = "reviewed",
    lp_only_gtopt: str | None = None,
    state_units: bool = True,
) -> Path:
    """(Re)write and sign the credential of ``target``.

    Without a credential one is created (tool ``gtopt-case``).  ``update``
    re-hashes the inputs (after a reviewed manual edit) and records
    ``edited_by`` / ``edited_at``; without it the files must still match.
    ``state_units`` (re)pins the units of the case's state variables
    (``predicate.state_variables``); ``False`` leaves them out.
    """
    path = resolve_credential_path(target)
    planning_json = _planning_of(target)
    if path.is_file():
        doc, _ = load_credential(path)
        planning_files = doc["predicate"].get("case", {}).get("planning_files") or []
        if planning_json is None and planning_files:
            planning_json = path.parent / planning_files[0]
        if update:
            if planning_json is None:
                raise CredentialError("--update needs the planning JSON")
            _refresh_inputs(doc, planning_json, author)
        else:
            report = verify_credential(path, TrustStore())
            if not report.integrity_ok:
                raise CredentialError(
                    "refusing to certify: the case does not match its "
                    f"credential ({'; '.join(report.problems)}); review the "
                    "changes and pass --update"
                )
    else:
        if planning_json is None:
            raise CredentialError(
                f"no credential {path}: pass the planning JSON to create one"
            )
        doc = build_credential(
            planning_json,
            tool="gtopt-case",
            version="",
            author=author or default_author(),
        )
    pred = doc["predicate"]
    _set_state_units(pred, planning_json, state_units)
    if from_manifest:
        _pin_from_manifest(pred, Path(from_manifest))
    if lp_only_gtopt:
        if planning_json is None:
            raise CredentialError("--lp-only needs the planning JSON")
        pin_fingerprint_lp_only(doc, Path(planning_json), lp_only_gtopt)
    if allow_cuts:
        _allow_cuts(pred, allow_cuts)
    if expires_at:
        pred["expires_at"] = expires_at
    return write_credential(doc, path, key, level=level)


# ─── output certificate ──────────────────────────────────────────────────


def outputs_digest(subjects: list[dict[str, Any]]) -> str:
    """SHA-256 of the ``SHA256SUMS`` text of the certificate subjects."""
    text = sums_text((s["name"], s["digest"]["sha256"]) for s in subjects)
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def load_certificate(path: Path) -> tuple[dict[str, Any], bytes]:
    """Parse an output certificate (format checked)."""
    return _load_statement(path, RUN_PREDICATE_TYPE, CERT_FORMAT, CERT_FORMAT_VERSION)


@dataclass
class OutputReport:  # pylint: disable=too-many-instance-attributes
    """Outcome of verifying an output certificate."""

    path: Path
    sig: SigCheck = field(default_factory=SigCheck)
    files_verified: int = 0
    files_skipped: int = 0
    credential_checked: bool = False
    doc: dict[str, Any] = field(default_factory=dict)
    problems: list[str] = field(default_factory=list)

    @property
    def has_signature(self) -> bool:
        """A ``.minisig`` is present."""
        return self.sig.present

    @property
    def signature_ok(self) -> bool:
        """Signed by a trusted, non-revoked key."""
        return self.sig.ok

    @property
    def key_id(self) -> str:
        """Key id of the signature."""
        return self.sig.key_id

    @property
    def signature_problems(self) -> list[str]:
        """The signature problem, if any."""
        return [self.sig.problem] if self.sig.problem else []

    @property
    def integrity_ok(self) -> bool:
        """Every recorded hash, the digests and the credential link match,
        and the signature (if any) is not broken."""
        return not self.problems and not self.sig.broken

    @property
    def trusted(self) -> bool:
        """Integrity ok and signed by a trusted key."""
        return self.integrity_ok and self.sig.ok


def _check_output_links(r: OutputReport, out_dir: Path, case_dir: Path | None) -> None:
    pred = r.doc["predicate"]
    outputs = pred.get("outputs") or {}
    sums = out_dir / str(outputs.get("sums_file") or SUMS_FILE_NAME)
    if sums.is_file():
        if hashlib.sha256(sums.read_bytes()).hexdigest() != outputs.get(
            "outputs_digest"
        ):
            r.problems.append(f"{sums.name} does not match the certificate")
    run = pred.get("run") or {}
    if isinstance(run.get("options"), dict):
        osha = hashlib.sha256(jcs.canonicalize(run["options"])).hexdigest()
        if osha != run.get("options_sha256"):
            r.problems.append("run.options_sha256 does not match run.options")
    root = case_dir if case_dir is not None else out_dir.parent
    for c in (pred.get("inputs") or {}).get("case_credentials", []):
        cpath = root / str(c.get("path", ""))
        if c.get("case_credential_id") and cpath.is_file():
            r.credential_checked = True
            if sha256_file(cpath) != c["case_credential_id"]:
                r.problems.append(
                    f"input credential {cpath} changed since the run "
                    f"(the run used id {c['case_credential_id'][:12]})"
                )


def verify_output(
    out_dir: Path,
    keys: list[PublicKey] | TrustStore,
    case_dir: Path | None = None,
) -> OutputReport:
    """Re-hash the outputs listed in the certificate and check the links.

    ``case_dir``: where the case credential lives (default: the parent of
    the output directory, gtopt's default layout); when the credential is
    there its id must match the one the run recorded.
    """
    cert = out_dir / CERT_FILE_NAME if out_dir.is_dir() else out_dir
    out_dir = cert.parent
    doc, raw = load_certificate(cert)
    pred = doc["predicate"]
    r = OutputReport(path=cert, doc=doc)
    signer = pred.get("signer") or {}
    pub = str(signer.get("public_key") or "")
    r.sig = check_signature(
        raw,
        Path(str(cert) + SIGNATURE_SUFFIX),
        _as_store(keys),
        embedded_pub=f"untrusted comment: embedded\n{pub}\n" if pub else "",
    )
    if r.sig.present and signer.get("key_id") not in ("", r.sig.key_id):
        r.problems.append("signer.key_id does not match the signature")
    subjects = _subject_map(doc, r.problems)
    outputs = pred.get("outputs") or {}
    r.files_skipped = len(outputs.get("skipped") or [])
    r.files_verified = _check_files(out_dir, subjects, set(), r.problems, "output")
    if outputs_digest(doc["subject"]) != outputs.get("outputs_digest"):
        r.problems.append("outputs_digest does not match the subject list")
    _check_output_links(r, out_dir, case_dir)
    return r


# ─── keys ─────────────────────────────────────────────────────────────────


def default_key_dir() -> Path:
    """``$GTOPT_KEY_DIR``, else ``~/.config/gtopt/keys``."""
    env = os.environ.get("GTOPT_KEY_DIR")
    return Path(env) if env else Path.home() / ".config" / "gtopt" / "keys"


def keygen(name: str = "gtopt", key_dir: Path | None = None) -> tuple[Path, Path]:
    """Make a long-term minisign key pair; returns ``(secret, public)``."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_cuts.signing import generate_keypair, write_keypair

    key_dir = key_dir or default_key_dir()
    key_dir.mkdir(parents=True, exist_ok=True)
    try:
        key_dir.chmod(0o700)
    except OSError:  # not supported on every filesystem / platform
        pass
    secret = key_dir / f"{name}.key"
    public = key_dir / f"{name}.pub"
    if secret.exists():
        raise CredentialError(f"{secret} exists: pick another name")
    write_keypair(generate_keypair(), secret, public)
    return secret, public


# ─── CLI ──────────────────────────────────────────────────────────────────


def detect_kind(path: Path) -> str:
    """``case`` / ``output`` / ``cut`` / ``install`` / ``derived`` / ``unknown``."""
    if path.is_dir():
        if (path / CERT_FILE_NAME).is_file():
            return "output"
        if (path / CREDENTIAL_FILE_NAME).is_file():
            return "case"
        if (path / "share" / "gtopt" / "install-manifest.json").is_file():
            return "install"
        return "unknown"
    name = path.name
    if name == "install-manifest.json":
        return "install"
    if name.endswith(".derived.json") or (
        name.endswith(".json") and path.with_name(path.stem + ".derived.json").is_file()
    ):
        return "derived"
    if name.endswith(".cert.json"):
        return "output"
    if name.endswith(".cred.json"):
        return "case"
    if name.endswith(".manifest.json") or Path(str(path) + ".manifest.json").exists():
        return "cut"
    if is_json_name(name):
        return "case"
    return "unknown"


def _sig_phrase(sig: SigCheck, trusted_word: str) -> str:
    if sig.ok:
        return f"{trusted_word} by key {sig.key_id}"
    if sig.self_signed:
        return f"signed by run key {sig.key_id} (integrity only)"
    if sig.present:
        return f"signature {sig.state.upper()} (key {sig.key_id})"
    return "unsigned"


def _case_verdict(r: CaseReport) -> str:
    prod = r.doc.get("predicate", {}).get("producer", {})
    who = f"{prod.get('tool', '?')} {prod.get('version', '')}".strip()
    skipped = f", {r.tables_skipped} table(s) skipped" if r.tables_skipped else ""
    return (
        f"case {r.path.parent.name}: {r.files_verified} input(s) verified"
        f"{skipped}, {_sig_phrase(r.sig, 'certified')}, made by {who}, "
        f"author {prod.get('author', '?')}, credential {r.credential_id[:12]}"
    )


def _output_verdict(r: OutputReport) -> str:
    pred = r.doc.get("predicate", {})
    code = pred.get("code", {})
    creds = (pred.get("inputs") or {}).get("case_credentials") or []
    if creds:
        c = creds[0]
        cred = (
            f"inputs certified by {c.get('tool', '?')} for {c.get('author', '?')} "
            f"(credential {c.get('signature', '?')}"
            + (f", key {c.get('key_id')}" if c.get("key_id") else "")
            + ")"
        )
    else:
        cred = "inputs not certified"
    build_id = (code.get("binary") or {}).get("build_id", "")
    skipped = (
        f", {r.files_skipped} not hashed (light tier / live logs)"
        if r.files_skipped
        else ""
    )
    return (
        f"outputs {_sig_phrase(r.sig, 'signed')}; {r.files_verified} output(s) "
        f"verified{skipped}; {cred}; gtopt {code.get('gtopt_version', '?')}"
        + (f" build-id {build_id[:12]}" if build_id else "")
        + f"; run {(pred.get('run') or {}).get('status', '?')}"
    )


def _verify_any(args: argparse.Namespace) -> dict[str, Any]:
    """Run the right verifier for ``args.target``; a report dict."""
    path = Path(args.target)
    kind = detect_kind(path)
    if kind == "case":
        cr = verify_credential(
            resolve_credential_path(path),
            load_trust_dir(args.trust_dir),
            light=args.light,
        )
        return {
            "kind": kind,
            "path": str(cr.path),
            "id": cr.credential_id,
            "signature": cr.sig.state,
            "key_id": cr.key_id,
            "files_verified": cr.files_verified,
            "integrity_ok": cr.integrity_ok,
            "trusted": cr.trusted,
            "problems": cr.all_problems,
            "summary": _case_verdict(cr),
        }
    if kind == "output":
        orr = verify_output(
            path,
            load_output_trust_dir(args.trust_dir),
            Path(args.case) if args.case else None,
        )
        return {
            "kind": kind,
            "path": str(orr.path),
            "signature": orr.sig.state,
            "key_id": orr.key_id,
            "files_verified": orr.files_verified,
            "files_skipped": orr.files_skipped,
            "credential_link_checked": orr.credential_checked,
            "integrity_ok": orr.integrity_ok,
            "trusted": orr.trusted,
            "problems": orr.problems + orr.signature_problems,
            "summary": _output_verdict(orr),
        }
    if kind == "install":
        # pylint: disable-next=import-outside-toplevel
        from ._install import install_verdict, load_release_trust_dir, verify_install

        ir = verify_install(path, load_release_trust_dir(args.trust_dir))
        return {
            "kind": kind,
            "path": str(ir.path),
            "version": ir.version,
            "signature": ir.sig.state,
            "key_id": ir.sig.key_id,
            "files_verified": ir.files_verified,
            "integrity_ok": ir.integrity_ok,
            "trusted": ir.trusted,
            "problems": ir.problems + ([ir.sig.problem] if ir.sig.broken else []),
            "provenance": ir.provenance,
            "summary": install_verdict(ir),
        }
    if kind == "derived":
        # pylint: disable-next=import-outside-toplevel
        from ._derived import derived_verdict, verify_derived

        dr = verify_derived(path, load_trust_dir(args.trust_dir), light=args.light)
        return {
            "kind": kind,
            "path": str(dr.path),
            "export": str(dr.export),
            "certified": dr.certified_claim,
            "uncertified": dr.uncertified,
            "reason": dr.reason,
            "source_credential": dr.source.credential_id if dr.source else "",
            "signature": dr.source.sig.state if dr.source else "none",
            "key_id": dr.source.key_id if dr.source else "",
            "integrity_ok": dr.integrity_ok,
            "trusted": dr.trusted,
            "problems": dr.all_problems,
            "summary": derived_verdict(dr),
        }
    if kind == "cut":
        # pylint: disable-next=import-outside-toplevel
        from gtopt_cuts.signing import load_trusted_keys

        # pylint: disable-next=import-outside-toplevel
        from gtopt_cuts.verify import verify_cut_file

        suffix = ".manifest.json"
        csv = Path(str(path)[: -len(suffix)]) if str(path).endswith(suffix) else path
        rep = verify_cut_file(csv, load_trusted_keys(args.trust_dir))
        integrity = rep.has_manifest and rep.payload_ok
        problems = list(rep.problems)
        notes: list[str] = []
        if args.case:
            # The state units against those the case credential pins.
            doc, _ = load_credential(resolve_credential_path(Path(args.case)))
            states = rep.manifest.get("states", []) if rep.manifest else None
            unit_problems, notes = cut_unit_findings(doc["predicate"], states, str(csv))
            problems += unit_problems
            integrity = integrity and not unit_problems
        return {
            "kind": kind,
            "path": str(csv),
            "signature": rep.signature_state,
            "key_id": rep.key_id,
            "integrity_ok": integrity,
            "trusted": rep.trusted and integrity,
            "problems": problems,
            "notes": notes,
            "summary": f"cut file {csv.name}: payload "
            f"{'intact' if integrity else 'NOT verified'}, signature "
            f"{rep.signature_state}" + (f" (key {rep.key_id})" if rep.key_id else ""),
        }
    raise CredentialError(
        f"{path}: nothing to verify -- expected a case (with "
        f"{CREDENTIAL_FILE_NAME}), an output directory (with "
        f"{CERT_FILE_NAME}), an install prefix (with share/gtopt/"
        "install-manifest.json), an exported copy with its .derived.json "
        "or a cut file with its .manifest.json"
    )


def _cmd_verify(args: argparse.Namespace) -> int:
    try:
        report = _verify_any(args)
    except CredentialError as exc:
        if args.json:
            print(json.dumps({"verdict": "ERROR", "problems": [str(exc)]}))
        else:
            print(f"ERROR: {exc}")
        return EXIT_USAGE
    passed = report["trusted"] if args.strict else report["integrity_ok"]
    # An intact copy that was exported without certification is not a
    # tampered one: its own verdict (still exit 1).
    report["verdict"] = (
        "OK" if passed else "UNCERTIFIED" if report.get("uncertified") else "FAIL"
    )
    if args.json:
        print(json.dumps(report, indent=2))
        return EXIT_OK if passed else EXIT_FAIL
    note = ""
    if passed and not report["trusted"]:
        note = " [not signed by a trusted key]"
    print(f"{report['verdict']}: {report['summary']}{note}")
    for p in report["problems"]:
        print(f"  - {p}")
    if args.strict and report["integrity_ok"] and not report["trusted"]:
        print(
            "  hint: --strict needs a signature by a key in the trust dir "
            "(--trust-dir DIR holding the signer's .pub)"
        )
    return EXIT_OK if passed else EXIT_FAIL


def _print_output_summary(pred: dict[str, Any]) -> None:
    code = pred.get("code", {})
    run = pred.get("run", {})
    signer = pred.get("signer", {})
    print(f"signed     : {signer.get('signed')} {signer.get('key_id', '')}".rstrip())
    print(f"gtopt      : {code.get('gtopt_version')} {code.get('git_revision')}")
    print(f"solver     : {code.get('solver', {})}")
    print(f"run        : {run.get('status')} {run.get('method')}")
    print(f"outputs    : digest {pred.get('outputs', {}).get('outputs_digest')}")


def _print_case_summary(pred: dict[str, Any]) -> None:
    prod = pred.get("producer", {})
    src = pred.get("source", {})
    cert_m = pred.get("certification", {})
    print(
        f"status     : {pred.get('status')} {cert_m.get('level', '')} "
        f"{cert_m.get('key_id', '')}".rstrip()
    )
    print(f"producer   : {prod.get('tool')} {prod.get('version')}")
    print(f"author     : {prod.get('author')}  created {prod.get('created_at')}")
    if prod.get("edited_by"):
        print(f"edited     : {prod.get('edited_by')} at {prod.get('edited_at')}")
    print(f"source     : {src.get('description')}  {src.get('source_hash', '')}")
    print(f"expires    : {pred.get('expires_at') or 'never'}")
    print(f"inputs     : digest {pred.get('inputs_digest')}")
    roles: dict[str, int] = {}
    for e in pred.get("inputs", []):
        roles[e["role"]] = roles.get(e["role"], 0) + 1
    for role, n in sorted(roles.items()):
        print(f"  {role:18s} {n}")
    fp = pred.get("lp_fingerprint", {})
    print(
        f"fingerprint: level {fp.get('level', 0)}, {len(fp.get('cells', []))} cell(s)"
    )
    print(f"cuts       : {len(pred.get('cuts', []))} allowed")


def _print_install_summary(doc: dict[str, Any]) -> None:
    # pylint: disable-next=import-outside-toplevel
    from ._install import provenance

    bd = doc["predicate"].get("buildDefinition") or {}
    prov = provenance(doc)
    src = prov["source"]
    build = prov["build"]
    print(f"version    : {(bd.get('externalParameters') or {}).get('version')}")
    if src:
        print(f"source     : {src.get('uri')}")
        if src.get("git_commit"):
            dirty = " (dirty)" if src.get("git_dirty") else ""
            print(f"git        : {src.get('git_describe')} {src['git_commit']}{dirty}")
        print(f"tree sha256: {src.get('tree_sha256')}")
    else:
        print("source     : not recorded (manifest without build provenance)")
    if build:
        print(f"compiler   : {build.get('compiler')} ({build.get('build_type')})")
        print(f"flags      : {build.get('cxx_flags')}")
        print(f"system     : {build.get('system')}")
    for name, ver in sorted(prov["dependencies"].items()):
        print(f"dependency : {name} {ver}")


def _print_derived_summary(pred: dict[str, Any]) -> None:
    src = pred.get("source") or {}
    tr = pred.get("transformation") or {}
    prod = pred.get("producer") or {}
    print(f"certified  : {pred.get('certified')}")
    if pred.get("reason"):
        print(f"reason     : {pred.get('reason')}")
    print(f"source     : {(src.get('planning_json') or {}).get('path')}")
    print(f"credential : {(src.get('case_credential') or {}).get('path')}")
    print(f"rewrite    : {tr.get('name')} {json.dumps(tr.get('parameters') or {})}")
    print(f"changed    : {', '.join(tr.get('changed_members') or []) or '-'}")
    print(f"producer   : {prod.get('tool')} {prod.get('version')}")
    print(f"created    : {prod.get('created_at')}")


def _cmd_inspect(args: argparse.Namespace) -> int:
    path = Path(args.target)
    kind = detect_kind(path)
    try:
        if kind == "output":
            cert = path / CERT_FILE_NAME if path.is_dir() else path
            doc, raw = load_certificate(cert)
        elif kind == "derived":
            # pylint: disable-next=import-outside-toplevel
            from ._derived import load_derived, resolve_derived_path

            cert = resolve_derived_path(path)
            doc, raw = load_derived(cert)
        elif kind == "install":
            # pylint: disable-next=import-outside-toplevel
            from ._install import find_manifest, load_manifest

            cert = find_manifest(path) or path
            doc, raw = load_manifest(cert)
        else:
            cert = resolve_credential_path(path)
            doc, raw = load_credential(cert)
    except CredentialError as exc:
        print(f"ERROR: {exc}")
        return EXIT_USAGE
    if args.json:
        sys.stdout.write(raw.decode())
        return EXIT_OK
    pred = doc["predicate"]
    print(f"file       : {cert}")
    print(f"id         : {hashlib.sha256(raw).hexdigest()}")
    fmt = pred
    if kind == "install":
        fmt = (pred.get("buildDefinition") or {}).get("internalParameters") or {}
    print(f"format     : {fmt.get('format')}/{fmt.get('format_version')}")
    print(f"subjects   : {len(doc['subject'])}")
    if kind == "output":
        _print_output_summary(pred)
    elif kind == "derived":
        _print_derived_summary(pred)
    elif kind == "install":
        _print_install_summary(doc)
    else:
        _print_case_summary(pred)
    return EXIT_OK


def _cmd_certify(args: argparse.Namespace) -> int:
    try:
        path = certify(
            args.target,
            args.key,
            update=args.update,
            from_manifest=args.from_manifest,
            allow_cuts=args.allow_cuts,
            expires_at=args.expires_at or "",
            author=args.author or "",
            level=args.level,
            state_units=args.state_units,
            lp_only_gtopt=(
                (args.gtopt or find_gtopt_binary() or "gtopt") if args.lp_only else None
            ),
        )
    except (CredentialError, MinisignError, OSError) as exc:
        print(f"ERROR: {exc}")
        return EXIT_FAIL
    doc, _ = load_credential(path)
    pred = doc["predicate"]
    key_id = pred.get("certification", {}).get("key_id", "")
    print(
        f"OK: {path} {pred.get('status')}"
        + (f" by key {key_id}" if key_id else " (unsigned: pass --key to sign)")
    )
    return EXIT_OK


def _cmd_keygen(args: argparse.Namespace) -> int:
    try:
        secret, public = keygen(args.name, Path(args.dir) if args.dir else None)
    except (CredentialError, OSError) as exc:
        print(f"ERROR: {exc}")
        return EXIT_FAIL
    print(f"secret key : {secret}  (keep private, never commit)")
    print(f"public key : {public}")
    print(
        f"next       : gtopt-case certify CASE --key {secret}\n"
        f"             gtopt --set integrity_options.output_sign_key={secret}\n"
        f"             verifiers trust it by copying {public.name} into "
        "their trust dir"
    )
    return EXIT_OK


def add_case_subcommands(sub: argparse._SubParsersAction) -> None:
    """``verify`` / ``certify`` / ``inspect`` / ``keygen``."""
    p = sub.add_parser(
        "verify",
        help="Verify a case, an output directory, an install, an exported "
        "copy (.derived.json) or a cut file (auto-detected)",
    )
    p.add_argument(
        "target",
        help="Case JSON or dir, output dir, certificate, install prefix / "
        "install-manifest.json, exported JSON / .derived.json, or cut file",
    )
    p.add_argument(
        "--trust-dir",
        default=None,
        help="Trusted *.pub keys (+ revoked.list); default "
        f"${CASE_TRUST_ENV} / ${OUTPUT_TRUST_ENV} / $GTOPT_RELEASE_TRUST_DIR "
        "/ /etc/gtopt/*_keys.d",
    )
    p.add_argument(
        "--strict",
        action="store_true",
        help="Exit 1 unless intact AND signed by a trusted key",
    )
    p.add_argument(
        "--light",
        action="store_true",
        help="Case: skip the data-table hashes (gtopt light tier)",
    )
    p.add_argument(
        "--case",
        default=None,
        help="Output / cut file: case dir holding the credential (a cut "
        "file's state units are checked against the units it pins)",
    )
    p.add_argument("--json", action="store_true", help="Machine-readable report")
    p.set_defaults(func=_cmd_verify)

    p = sub.add_parser(
        "inspect",
        help="Summarise a credential, a certificate, an exported copy's "
        ".derived.json or an install manifest (build provenance)",
    )
    p.add_argument("target")
    p.add_argument("--json", action="store_true", help="Raw file")
    p.set_defaults(func=_cmd_inspect)

    p = sub.add_parser("certify", help="(Re)write and sign a case credential")
    p.add_argument("target", help="Case JSON, case dir or gtopt_case.cred.json")
    p.add_argument(
        "--key",
        default=None,
        help="minisign secret key (`gtopt-case keygen`); without it the "
        "credential is written unsigned",
    )
    p.add_argument(
        "--update",
        action="store_true",
        help="Re-hash the inputs after a reviewed manual edit",
    )
    p.add_argument(
        "--from-manifest",
        default=None,
        help="gtopt_manifest.json of a reference run: pin its options and "
        "LP fingerprints",
    )
    p.add_argument(
        "--allow-cuts",
        nargs="+",
        default=None,
        metavar="CSV",
        help="Boundary-cut files the case may load",
    )
    p.add_argument("--expires-at", default=None, help="UTC YYYY-MM-DDTHH:MM:SSZ expiry")
    p.add_argument("--author", default=None, help="Editor name for --update")
    p.add_argument(
        "--lp-only",
        action="store_true",
        help="Pin the LP fingerprint of an LP-build-only gtopt run (files "
        "kept in <case>/fingerprints)",
    )
    p.add_argument(
        "--gtopt", default=None, help="gtopt binary for --lp-only ($GTOPT_BIN)"
    )
    p.add_argument("--level", default="reviewed", help="Certification level recorded")
    p.add_argument(
        "--no-state-units",
        dest="state_units",
        action="store_false",
        help="Do not pin the units of the case's state variables "
        "(predicate.state_variables; the cut files gtopt loads are checked "
        "against them under input_verify = warn | strict)",
    )
    p.set_defaults(func=_cmd_certify)

    p = sub.add_parser("keygen", help="Make a long-term signing key")
    p.add_argument("name", nargs="?", default="gtopt", help="Key file stem")
    p.add_argument("--dir", default=None, help="Key dir (default ~/.config/gtopt/keys)")
    p.set_defaults(func=_cmd_keygen)


def main(argv: list[str] | None = None) -> int:
    """``gtopt-case`` entry point."""
    parser = argparse.ArgumentParser(
        prog="gtopt-case",
        description="Certify and verify gtopt cases, outputs and cut files "
        "(offline: minisign Ed25519 + SHA-256)",
    )
    sub = parser.add_subparsers(dest="command", required=True)
    add_case_subcommands(sub)
    args = parse_args_checked(parser, argv)
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
