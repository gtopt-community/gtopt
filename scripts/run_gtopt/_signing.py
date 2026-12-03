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
