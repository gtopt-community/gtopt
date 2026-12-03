# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""minisign-compatible key generation and signing (Ed25519, PyNaCl).

Verification reuses :mod:`gtopt_check_fingerprint._minisign` (the same
reader / verifier as the signed run policies); this module only
adds the signing half, so a key made here works with ``minisign -S -s``
and a signature made here verifies with ``minisign -V`` and with gtopt
(``source/minisign.cpp``).

Secret keys are written UNENCRYPTED (``minisign -W`` layout: kdf ``\\0\\0``)
with mode 0600.  Encrypted minisign keys are not read: sign the manifest
with ``minisign -S -m <cuts>.manifest.json`` instead.  Never commit a
secret key.
"""

from __future__ import annotations

import base64
import hashlib
import os
import secrets
import time
from dataclasses import dataclass
from pathlib import Path

from gtopt_check_fingerprint._minisign import (
    MinisignError,
    PublicKey,
    Signature,
    Verified,
    key_id_hex,
    parse_public_keys,
    parse_signature,
    verify,
)

__all__ = [
    "MinisignError",
    "PublicKey",
    "SecretKey",
    "Signature",
    "Verified",
    "generate_keypair",
    "load_trusted_keys",
    "parse_public_keys",
    "parse_secret_key",
    "parse_signature",
    "sign",
    "verify",
]

_SIG_ALG = b"Ed"
_KDF_NONE = b"\x00\x00"
_CHK_ALG = b"B2"


@dataclass(frozen=True)
class SecretKey:
    """An unencrypted minisign secret key."""

    key_id: bytes
    secret_key: bytes  # 64 bytes: seed || public key

    @property
    def key_id_hex(self) -> str:
        """Key id as minisign prints it."""
        return key_id_hex(self.key_id)

    @property
    def public_key(self) -> bytes:
        """The 32-byte Ed25519 public key."""
        return self.secret_key[32:]


def _nacl_signing_key(seed: bytes):  # type: ignore[no-untyped-def]
    try:
        # pylint: disable-next=import-outside-toplevel
        from nacl.signing import SigningKey
    except ImportError as exc:  # pragma: no cover - pinned dependency
        raise MinisignError("PyNaCl is required to sign (pip install pynacl)") from exc
    return SigningKey(seed)


def _checksum(key_id: bytes, sk: bytes) -> bytes:
    return hashlib.blake2b(_SIG_ALG + key_id + sk, digest_size=32).digest()


def public_key_text(key: SecretKey) -> str:
    """``minisign -G`` public key file text."""
    raw = _SIG_ALG + key.key_id + key.public_key
    return (
        f"untrusted comment: minisign public key {key.key_id_hex}\n"
        f"{base64.b64encode(raw).decode()}\n"
    )


def secret_key_text(key: SecretKey) -> str:
    """Unencrypted minisign secret key file text."""
    raw = (
        _SIG_ALG
        + _KDF_NONE
        + _CHK_ALG
        + bytes(32)  # kdf salt (unused)
        + bytes(8)  # opslimit
        + bytes(8)  # memlimit
        + key.key_id
        + key.secret_key
        + _checksum(key.key_id, key.secret_key)
    )
    return (
        "untrusted comment: minisign secret key (unencrypted, gtopt-cuts)\n"
        f"{base64.b64encode(raw).decode()}\n"
    )


def generate_keypair() -> SecretKey:
    """A fresh Ed25519 key with a random minisign key id."""
    seed = secrets.token_bytes(32)
    sk = _nacl_signing_key(seed)
    return SecretKey(
        key_id=secrets.token_bytes(8),
        secret_key=seed + bytes(sk.verify_key),
    )


def keypair_from_seed(seed: bytes, key_id: bytes) -> SecretKey:
    """A deterministic key from a 32-byte seed (published test vectors only)."""
    if len(seed) != 32 or len(key_id) != 8:
        raise MinisignError("seed must be 32 bytes and key_id 8 bytes")
    sk = _nacl_signing_key(seed)
    return SecretKey(key_id=key_id, secret_key=seed + bytes(sk.verify_key))


def write_keypair(key: SecretKey, secret_path: Path, public_path: Path) -> None:
    """Write both key files (secret with mode 0600, never overwritten)."""
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL
    fd = os.open(secret_path, flags, 0o600)
    with os.fdopen(fd, "w", encoding="ascii") as fh:
        fh.write(secret_key_text(key))
    public_path.write_text(public_key_text(key), encoding="ascii")


def parse_secret_key(text: str) -> SecretKey:
    """Parse an UNENCRYPTED minisign secret key."""
    lines = [ln.strip() for ln in text.splitlines() if ln.strip()]
    data_lines = [ln for ln in lines if not ln.startswith("untrusted comment:")]
    if len(data_lines) != 1:
        raise MinisignError("not a minisign secret key")
    try:
        raw = base64.b64decode(data_lines[0], validate=True)
    except ValueError as exc:
        raise MinisignError("secret key: not base64") from exc
    if len(raw) != 158 or raw[:2] != _SIG_ALG:
        raise MinisignError("not a minisign Ed25519 secret key")
    if raw[2:4] != _KDF_NONE:
        raise MinisignError(
            "the secret key is encrypted: sign the manifest with "
            "'minisign -S -s <key> -m <cuts>.manifest.json' instead"
        )
    key_id = raw[54:62]
    sk = raw[62:126]
    if _checksum(key_id, sk) != raw[126:158]:
        raise MinisignError("secret key checksum mismatch")
    return SecretKey(key_id=key_id, secret_key=sk)


def sign(
    message: bytes, key: SecretKey, file_name: str = "", timestamp: int | None = None
) -> str:
    """``minisign -S`` signature text (prehashed ``ED``).

    ``timestamp`` (UNIX seconds, default now) goes into the signed trusted
    comment; a fixed value makes the signature reproducible (test vectors).
    """
    signer = _nacl_signing_key(key.secret_key[:32])
    digest = hashlib.blake2b(message, digest_size=64).digest()
    sig = signer.sign(digest).signature
    stamp = int(time.time()) if timestamp is None else int(timestamp)
    trusted = f"timestamp:{stamp}\tfile:{file_name}\thashed"
    glob = signer.sign(sig + trusted.encode()).signature
    line2 = base64.b64encode(b"ED" + key.key_id + sig).decode()
    return (
        "untrusted comment: signature from gtopt-cuts secret key\n"
        f"{line2}\ntrusted comment: {trusted}\n"
        f"{base64.b64encode(glob).decode()}\n"
    )


def load_trusted_keys(trust_dir: str | Path | None) -> list[PublicKey]:
    """Every ``*.pub`` key of a trust directory (none when it is missing)."""
    if trust_dir is None:
        trust_dir = os.environ.get("GTOPT_CUT_TRUST_DIR", "/etc/gtopt/cut_keys.d")
    path = Path(trust_dir)
    keys: list[PublicKey] = []
    if not path.is_dir():
        return keys
    for pub in sorted(path.glob("*.pub")):
        keys.extend(parse_public_keys(pub.read_text(encoding="ascii")))
    return keys
