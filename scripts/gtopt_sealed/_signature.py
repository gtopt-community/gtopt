# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Signature of a sealed manifest (minisign, Ed25519).

The trusted keys are the ``*.pub`` minisign public keys of the release
trust dir -- ``$GTOPT_RELEASE_TRUST_DIR``, default
``/etc/gtopt/release_keys.d``, the same directory the C++ install manifest
check uses -- minus the key ids in its ``revoked.list``.  The directory
and its key files must not be writable by group or others (a key anyone
can replace proves nothing).

Rule: when the trust dir holds at least one usable key, the manifest MUST
carry a valid signature by one of them; a file inside the tree cannot
relax that.  Without keys, an unsigned install is reported as
``unverified`` (or refused when a signature is required explicitly).

PyNaCl is imported (lazily, by :mod:`gtopt_check_fingerprint._minisign`)
only after the tree's hashes were verified, so the Ed25519 code that runs
is the one the manifest lists.
"""

from __future__ import annotations

import os
import stat
from dataclasses import dataclass
from pathlib import Path

from gtopt_check_fingerprint._minisign import (
    MinisignError,
    PublicKey,
    key_id_hex,
    parse_public_keys,
    parse_signature,
    verify,
)

RELEASE_TRUST_ENV = "GTOPT_RELEASE_TRUST_DIR"
RELEASE_TRUST_DEFAULT = "/etc/gtopt/release_keys.d"
REVOKED_LIST = "revoked.list"


class TrustError(ValueError):
    """The trust dir is unsafe or holds an unreadable key."""


def _writable_by_others(st: os.stat_result) -> bool:
    return bool(st.st_mode & (stat.S_IWGRP | stat.S_IWOTH))


def load_trusted_keys(trust_dir: Path | None = None) -> tuple[list[PublicKey], Path]:
    """Usable keys of the trust dir and the dir that was read.

    A missing directory has no keys.  Raises :class:`TrustError` when the
    directory or a key file is writable by group or others, or a key file
    cannot be parsed.
    """
    path = Path(
        trust_dir
        if trust_dir is not None
        else os.environ.get(RELEASE_TRUST_ENV, RELEASE_TRUST_DEFAULT)
    )
    if not path.is_dir():
        return [], path
    if _writable_by_others(path.stat()):
        raise TrustError(f"trust dir {path} is writable by group or others")
    revoked: set[str] = set()
    rev = path / REVOKED_LIST
    if rev.is_file():
        for line in rev.read_text(encoding="utf-8").splitlines():
            line = line.strip()
            if line and not line.startswith("#"):
                revoked.add(line.split()[0].upper())
    keys: list[PublicKey] = []
    for pub in sorted(path.glob("*.pub")):
        if _writable_by_others(pub.stat()):
            raise TrustError(f"trusted key {pub} is writable by group or others")
        try:
            keys.extend(parse_public_keys(pub.read_text(encoding="ascii")))
        except (MinisignError, UnicodeDecodeError) as exc:
            raise TrustError(f"trusted key {pub}: {exc}") from exc
    return [k for k in keys if key_id_hex(k.key_id) not in revoked], path


@dataclass
class SignatureState:
    """Outcome of :func:`check_manifest_signature`."""

    state: str  # verified / unverified / unsigned / unverifiable / invalid
    detail: str = ""

    @property
    def acceptable(self) -> bool:
        """The install may run."""
        return self.state in ("verified", "unverified")


def check_manifest_signature(
    raw: bytes,
    sig_path: Path,
    trust_dir: Path | None = None,
    require: bool = False,
) -> SignatureState:
    """Verify the ``.minisig`` of the manifest bytes *raw*.

    * signature valid with a usable trusted key: ``verified``;
    * no trusted key: ``unverified`` (acceptable), or ``unverifiable``
      (refused) when *require*;
    * trusted keys present but no signature: ``unsigned`` (refused);
    * any signature that does not verify: ``invalid`` (refused).
    """
    try:
        keys, where = load_trusted_keys(trust_dir)
    except TrustError as exc:
        return SignatureState("invalid", str(exc))
    if not sig_path.is_file():
        if keys:
            return SignatureState(
                "unsigned",
                f"no signature {sig_path.name}, but {where} holds trusted "
                "release keys: a signed manifest is required",
            )
        if require:
            return SignatureState(
                "unverifiable",
                f"no signature {sig_path.name} and no trusted release key in "
                f"{where} (a verified signature is required)",
            )
        return SignatureState(
            "unverified", f"unsigned manifest; no trusted release key in {where}"
        )
    try:
        sig = parse_signature(sig_path.read_text(encoding="ascii"))
    except (MinisignError, UnicodeDecodeError) as exc:
        return SignatureState("invalid", f"{sig_path.name}: {exc}")
    if not keys:
        return SignatureState(
            "unverifiable" if require else "unverified",
            f"signed by key {key_id_hex(sig.key_id)}, but no trusted release key "
            f"in {where} to check it",
        )
    try:
        v = verify(raw, sig, keys)
    except MinisignError as exc:
        return SignatureState("invalid", str(exc))
    return SignatureState("verified", f"key {v.key_id} ({v.trusted_comment})")
