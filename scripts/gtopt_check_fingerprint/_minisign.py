# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Pure-Python reader / verifier of minisign signatures (Ed25519 via PyNaCl).

The file formats are those of the stock ``minisign`` tool, so an approver
signs with ``minisign -S`` and an auditor verifies here without gtopt:

* public key: ``untrusted comment: ...`` + base64(``Ed`` | key_id[8] | pk[32])
* signature: ``untrusted comment: ...``, base64(alg[2] | key_id[8] | sig[64]),
  ``trusted comment: ...``, base64(global_sig[64])

``alg`` = ``ED`` (default since minisign 0.8): ``sig`` signs
BLAKE2b-512(message); ``Ed`` (legacy, ``minisign -l``): ``sig`` signs the
message.  ``global_sig`` signs ``sig || trusted comment``.  Verification
only: nothing here creates keys or signatures.
"""

from __future__ import annotations

import base64
import binascii
import hashlib
from dataclasses import dataclass

UNTRUSTED_PREFIX = "untrusted comment:"
TRUSTED_PREFIX = "trusted comment: "


class MinisignError(ValueError):
    """A key or signature cannot be parsed, or a signature does not verify."""


def key_id_hex(key_id: bytes) -> str:
    """Key id as minisign prints it (little-endian, upper-case hex)."""
    return key_id[::-1].hex().upper()


@dataclass(frozen=True)
class PublicKey:
    """One minisign public key."""

    key_id: bytes
    public_key: bytes

    @property
    def key_id_hex(self) -> str:
        """The key id as minisign prints it."""
        return key_id_hex(self.key_id)


@dataclass(frozen=True)
class Signature:
    """A parsed ``.minisig`` file."""

    algorithm: bytes
    key_id: bytes
    signature: bytes
    untrusted_comment: str
    trusted_comment: str
    global_signature: bytes

    @property
    def prehashed(self) -> bool:
        """True for ``ED`` (BLAKE2b-512 of the message is signed)."""
        return self.algorithm == b"ED"


@dataclass(frozen=True)
class Verified:
    """What a successful verification established."""

    key_id: str
    trusted_comment: str
    algorithm: str


def _lines(text: str) -> list[str]:
    lines = [ln[:-1] if ln.endswith("\r") else ln for ln in text.split("\n")]
    while lines and not lines[-1]:
        lines.pop()
    return lines


def _decode(b64: str, size: int, what: str) -> bytes:
    try:
        raw = base64.b64decode(b64.strip(), validate=True)
    except (binascii.Error, ValueError) as exc:
        raise MinisignError(f"{what}: not base64") from exc
    if len(raw) != size:
        raise MinisignError(f"{what}: expected {size} bytes, got {len(raw)}")
    return raw


def parse_public_keys(text: str) -> list[PublicKey]:
    """Every key of a minisign public key text (comments / blanks skipped)."""
    keys: list[PublicKey] = []
    for i, raw in enumerate(_lines(text), start=1):
        line = raw.strip()
        if not line or line.startswith(UNTRUSTED_PREFIX):
            continue
        data = _decode(line, 42, f"line {i}: not a minisign public key")
        if data[:2] != b"Ed":
            raise MinisignError(f"line {i}: unsupported public key algorithm")
        keys.append(PublicKey(key_id=data[2:10], public_key=data[10:42]))
    if not keys:
        raise MinisignError("no minisign public key found")
    return keys


def parse_signature(text: str) -> Signature:
    """Parse a ``.minisig`` signature file."""
    lines = _lines(text)
    if len(lines) != 4:
        raise MinisignError(
            f"a minisign signature has 4 lines, this one has {len(lines)}"
        )
    if not lines[0].startswith(UNTRUSTED_PREFIX):
        raise MinisignError("line 1 must start with 'untrusted comment:'")
    if not lines[2].startswith(TRUSTED_PREFIX):
        raise MinisignError("line 3 must start with 'trusted comment: '")
    sig = _decode(lines[1], 74, "line 2: not a minisign signature")
    glob = _decode(lines[3], 64, "line 4: not a minisign global signature")
    if sig[:2] not in (b"ED", b"Ed"):
        raise MinisignError("unsupported signature algorithm")
    return Signature(
        algorithm=sig[:2],
        key_id=sig[2:10],
        signature=sig[10:74],
        untrusted_comment=lines[0][len(UNTRUSTED_PREFIX) :].strip(),
        trusted_comment=lines[2][len(TRUSTED_PREFIX) :],
        global_signature=glob,
    )


def _ed25519_ok(public_key: bytes, message: bytes, signature: bytes) -> bool:
    try:
        # pylint: disable-next=import-outside-toplevel
        from nacl.exceptions import BadSignatureError

        # pylint: disable-next=import-outside-toplevel
        from nacl.signing import VerifyKey
    except ImportError as exc:  # environment without the pinned dependency
        raise MinisignError(
            "PyNaCl is required to verify signatures (pip install pynacl)"
        ) from exc
    try:
        VerifyKey(public_key).verify(message, signature)
    except BadSignatureError:
        return False
    return True


def verify(message: bytes, signature: Signature, keys: list[PublicKey]) -> Verified:
    """Verify ``message`` with the trusted key whose id the signature names.

    Raises :class:`MinisignError` naming the reason (unknown key, bad
    signature, changed trusted comment).
    """
    key = next((k for k in keys if k.key_id == signature.key_id), None)
    if key is None:
        known = ", ".join(k.key_id_hex for k in keys) or "none"
        raise MinisignError(
            f"signed by key {key_id_hex(signature.key_id)}, which is not a "
            f"trusted key (trusted: {known})"
        )
    signed = (
        hashlib.blake2b(message, digest_size=64).digest()
        if signature.prehashed
        else message
    )
    if not _ed25519_ok(key.public_key, signed, signature.signature):
        raise MinisignError(
            f"signature verification failed (key {key.key_id_hex}): the file "
            "was changed after signing, or the signature belongs to another file"
        )
    comment = signature.signature + signature.trusted_comment.encode()
    if not _ed25519_ok(key.public_key, comment, signature.global_signature):
        raise MinisignError(
            "the trusted comment of the signature was changed after signing"
        )
    return Verified(
        key_id=key.key_id_hex,
        trusted_comment=signature.trusted_comment,
        algorithm=signature.algorithm.decode(),
    )
