# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``run_gtopt --sign-run`` / ``--sign-key``: signed run certificates.

With ``--sign-run`` run_gtopt makes a fresh Ed25519 key for this run
(PyNaCl), hands it to gtopt as a private file (mode 0600 in a fresh 0700
directory, created with ``os.open(O_EXCL)``; the key material is never on
argv or in the environment) and turns the run certificate on.  gtopt signs
``gtopt_output.cert.json`` and embeds the public key; after the run the
key file is overwritten and removed, then run_gtopt verifies the
certificate (signature, every output hash, the credential link) and prints
a one-line verdict.

run_gtopt writes into the output directory after gtopt sealed it (the
post-flight checks, ``--postproc``).  While the key still exists,
:func:`reseal_run` adds every such file to the certificate and signs it
again, so the whole output directory is covered; when a step that writes
output fails, :func:`withdraw_certificate` moves the certificate aside so
no valid certificate claims an incomplete output.

An ephemeral key proves the outputs did not change after the run; it does
not identify the signer.  ``--sign-key PATH`` signs with a long-term key
instead (``gtopt-case keygen``); verifiers that hold its ``.pub`` then see
a trusted signature.  See docs/design/certification-spec.md, 6.2.
"""

from __future__ import annotations

import json
import logging
import os
import shutil
import stat
import tempfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

log = logging.getLogger(__name__)

VERIFY_FILE = "run_gtopt.verify.json"
#: Suffix of a certificate withdrawn because the output is incomplete.
WITHDRAWN_SUFFIX = ".incomplete"


@dataclass
class RunSigner:
    """Key handling for one signed run (use as a context manager)."""

    sign_run: bool = False
    sign_key: str | None = None
    _tmp_dir: Path | None = field(default=None, init=False, repr=False)
    _key_path: Path | None = field(default=None, init=False, repr=False)

    @property
    def active(self) -> bool:
        """Whether the run is signed at all."""
        return self.sign_run or bool(self.sign_key)

    def __enter__(self) -> RunSigner:
        if self.sign_key:
            check_key_permissions(Path(self.sign_key))
            self._key_path = Path(self.sign_key)
        elif self.sign_run:
            self._key_path = self._write_ephemeral_key()
        return self

    def __exit__(self, *exc: object) -> None:
        self.cleanup()

    def _write_ephemeral_key(self) -> Path:
        # pylint: disable-next=import-outside-toplevel
        from gtopt_cuts.signing import generate_keypair, secret_key_text

        self._tmp_dir = Path(tempfile.mkdtemp(prefix="gtopt-runkey-"))
        path = self._tmp_dir / "run.key"
        fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
        with os.fdopen(fd, "w", encoding="ascii") as fh:
            fh.write(secret_key_text(generate_keypair()))
        return path

    @property
    def key_path(self) -> Path | None:
        """The signing key file (inside the ``with`` block)."""
        return self._key_path

    def gtopt_args(self) -> list[str]:
        """Extra gtopt arguments: certificate on, signed with the key."""
        if not self.active or self._key_path is None:
            return []
        return [
            "--output-cert",
            "on",
            "--set",
            f"integrity_options.output_sign_key={self._key_path}",
        ]

    def cleanup(self) -> None:
        """Overwrite and remove the ephemeral key (idempotent)."""
        if self._tmp_dir is None:
            return
        key = self._tmp_dir / "run.key"
        try:
            size = key.stat().st_size
            with key.open("r+b") as fh:
                fh.write(b"\0" * size)
        except OSError:
            pass
        shutil.rmtree(self._tmp_dir, ignore_errors=True)
        self._tmp_dir = None


def check_key_permissions(path: Path) -> None:
    """Refuse a long-term key that others can read (POSIX only)."""
    if not path.is_file():
        raise ValueError(
            f"--sign-key {path}: no such file (make one with `gtopt-case keygen`)"
        )
    if os.name != "posix":
        return
    mode = path.stat().st_mode
    if mode & (stat.S_IRWXG | stat.S_IRWXO):
        raise ValueError(
            f"--sign-key {path}: readable by group/others (mode "
            f"{stat.S_IMODE(mode):o}); run `chmod 600 {path}`"
        )


def verify_run(
    output_dir: Path, *, write_json: bool = True
) -> tuple[bool, dict[str, Any]]:
    """Verify the run certificate; returns ``(integrity_ok, report)``."""
    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_fingerprint import _case

    try:
        r = _case.verify_output(output_dir, _case.load_output_trust_dir(None))
    except _case.CredentialError as exc:
        report: dict[str, Any] = {"verdict": "FAIL", "problems": [str(exc)]}
        print(f"run_gtopt: certificate FAIL: {exc}")
        return False, report
    report = {
        "verdict": "OK" if r.integrity_ok else "FAIL",
        "signature": r.sig.state,
        "key_id": r.key_id,
        "trusted": r.trusted,
        "files_verified": r.files_verified,
        "files_skipped": r.files_skipped,
        "credential_link_checked": r.credential_checked,
        "problems": r.problems + r.signature_problems,
        "summary": _case._output_verdict(r),  # pylint: disable=protected-access
    }
    print(f"run_gtopt: certificate {report['verdict']}: {report['summary']}")
    for p in r.problems:
        print(f"  - {p}")
    if write_json:
        try:
            (output_dir / VERIFY_FILE).write_text(
                json.dumps(report, indent=2) + "\n", encoding="utf-8"
            )
        except OSError as exc:
            log.warning("cannot write %s: %s", VERIFY_FILE, exc)
    return r.integrity_ok, report


def _cert_names() -> tuple[str, str, str]:
    # pylint: disable-next=import-outside-toplevel
    from gtopt_check_fingerprint._case import CERT_FILE_NAME
    from gtopt_shared.case_credential import (  # pylint: disable=import-outside-toplevel
        SIGNATURE_SUFFIX,
        SUMS_FILE_NAME,
    )

    return CERT_FILE_NAME, SIGNATURE_SUFFIX, SUMS_FILE_NAME


class ResealError(RuntimeError):
    """The certificate cannot be re-sealed with this run's key."""


def reseal_run(output_dir: Path, key_path: Path) -> list[str]:
    """Add the files written after the certificate to it and re-sign it.

    Every regular file of *output_dir* that is not a subject, not in
    ``outputs.skipped`` and not the certificate / ``SHA256SUMS`` / their
    signatures / the verdict file becomes a subject (``outputs.files``
    entry with ``hash = "post"``); ``*.log`` files, which may still grow,
    go to ``outputs.skipped`` like gtopt's own.  ``outputs_digest``,
    ``SHA256SUMS`` and both signatures are rewritten with *key_path*.
    Returns the added subjects (nothing is rewritten when there are none).
    Raises :class:`ResealError` when the certificate was not signed with
    *key_path* (a stale certificate of another run).
    """
    # pylint: disable=import-outside-toplevel
    from gtopt_check_fingerprint._case import load_certificate, outputs_digest
    from gtopt_cuts.signing import parse_secret_key, sign
    from gtopt_shared.atomic_write import write_bytes_atomic
    from gtopt_shared.case_credential import (
        credential_bytes,
        sha256_file,
        sums_safe_path,
        sums_text,
    )

    cert_name, sig_suffix, default_sums = _cert_names()
    cert = output_dir / cert_name
    if not cert.is_file():
        return []
    doc, _ = load_certificate(cert)
    outputs = doc["predicate"].setdefault("outputs", {})
    sums_name = str(outputs.get("sums_file") or default_sums)
    own = {
        cert_name,
        cert_name + sig_suffix,
        sums_name,
        sums_name + sig_suffix,
        VERIFY_FILE,
    }
    listed = {str(s.get("name", "")) for s in doc.get("subject", [])}
    skipped = [str(p) for p in outputs.get("skipped") or []]
    added: list[str] = []
    new_skipped: list[str] = []
    for f in sorted(output_dir.rglob("*")):
        if f.is_symlink() or not f.is_file():
            continue
        rel = f.relative_to(output_dir).as_posix()
        if rel in own or rel in listed or rel in skipped:
            continue
        if f.suffix == ".log":
            new_skipped.append(rel)
            continue
        if not sums_safe_path(rel):
            unsafe = outputs.setdefault("unlisted_unsafe_names", [])
            if rel not in unsafe:
                unsafe.append(rel)
            continue
        sha = sha256_file(f)
        doc["subject"].append({"name": rel, "digest": {"sha256": sha}})
        outputs.setdefault("files", []).append(
            {"path": rel, "size": f.stat().st_size, "hash": "post"}
        )
        added.append(rel)
    if not added and not new_skipped:
        return []
    key = parse_secret_key(key_path.read_text(encoding="ascii"))
    signer = doc["predicate"].get("signer") or {}
    if str(signer.get("key_id", "")).upper() != key.key_id_hex.upper():
        raise ResealError(
            f"{cert.name} was not signed by this run's key "
            f"(certificate key {signer.get('key_id') or 'none'}, run key "
            f"{key.key_id_hex}): a stale certificate cannot be re-sealed"
        )
    if new_skipped:
        outputs["skipped"] = skipped + new_skipped
    outputs["outputs_digest"] = outputs_digest(doc["subject"])
    data = credential_bytes(doc)
    sums = sums_text((s["name"], s["digest"]["sha256"]) for s in doc["subject"]).encode(
        "utf-8"
    )
    sums_path = output_dir / sums_name
    write_bytes_atomic(sums_path, sums)
    write_bytes_atomic(cert, data)
    write_bytes_atomic(
        Path(str(cert) + sig_suffix), sign(data, key, cert.name).encode("ascii")
    )
    write_bytes_atomic(
        Path(str(sums_path) + sig_suffix),
        sign(sums, key, sums_path.name).encode("ascii"),
    )
    log.info(
        "run certificate re-sealed: %d file(s) written after gtopt added", len(added)
    )
    return added


def withdraw_certificate(output_dir: Path, reason: str) -> bool:
    """Move the certificate and its signature aside (``*.incomplete``).

    For an output that a failed run_gtopt step left incomplete: no valid
    certificate may claim it is complete.  Returns whether one was moved.
    """
    cert_name, sig_suffix, _ = _cert_names()
    moved = False
    for name in (cert_name, cert_name + sig_suffix):
        path = output_dir / name
        if path.is_file():
            path.replace(path.with_name(path.name + WITHDRAWN_SUFFIX))
            moved = True
    if moved:
        print(
            f"run_gtopt: certificate WITHDRAWN ({reason}): the output is "
            f"incomplete; {cert_name} moved to {cert_name}{WITHDRAWN_SUFFIX}"
        )
    return moved
