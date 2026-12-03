# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The ``gtseal`` v1 container: sealed (encrypted) gtopt input / output files.

Python twin of ``include/gtopt/sealed_file.hpp``; files written by one side
are read by the other.  Layout (little-endian)::

    magic "GTSEAL\\0" + version 0x01            8 bytes
    suite 0x01, flags 0x00                     2 bytes
    role length (u16) + role (UTF-8)           2 + n bytes
    recipient count (u8, 1..16)                1 byte
    per recipient: key id (8) + crypto_box_seal(file key) (80)
    payload chunk size (u32)                   4 bytes
    secretstream header                        24 bytes
    header MAC: BLAKE2b-256 keyed with KDF(file key, 1, "gtsealhd")
                over every preceding byte      32 bytes
    payload: secretstream XChaCha20-Poly1305 chunks keyed with
             KDF(file key, 2, "gtsealpl"), AAD = header MAC, last one FINAL.

``KDF`` is libsodium's ``crypto_kdf_derive_from_key`` (BLAKE2b with the
subkey id as salt and the context as personalisation), reproduced with
:func:`hashlib.blake2b`.  See ``docs/security/encrypted-inputs.md``.
"""

from __future__ import annotations

import base64
import hashlib
import hmac
import os
import stat
import struct
from dataclasses import dataclass, field
from pathlib import Path

from nacl import bindings as nb
from nacl.exceptions import CryptoError
from nacl.public import PrivateKey, PublicKey, SealedBox

FILE_SUFFIX = ".gtseal"
MAGIC = b"GTSEAL\x00\x01"
SUITE_V1 = 0x01
KEY_BYTES = 32
KEY_ID_BYTES = 8
MAX_RECIPIENTS = 16
MAX_ROLE_BYTES = 1024
DEFAULT_CHUNK = 65536
MIN_CHUNK = 1024
MAX_CHUNK = 16 * 1024 * 1024
MAC_BYTES = 32
SS_HEADER_BYTES = nb.crypto_secretstream_xchacha20poly1305_HEADERBYTES
ABYTES = nb.crypto_secretstream_xchacha20poly1305_ABYTES
TAG_FINAL = nb.crypto_secretstream_xchacha20poly1305_TAG_FINAL
WRAPPED_BYTES = KEY_BYTES + 48
STANZA_BYTES = KEY_ID_BYTES + WRAPPED_BYTES
SECRET_PREFIX = "gtseal-sk1:"  # noqa: S105 -- a format tag, not a secret
PUBLIC_PREFIX = "gtseal-pk1:"
_KEY_ID_CONTEXT = b"gtopt-seal-keyid-v1"
_MAC_CONTEXT = b"gtsealhd"
_PAYLOAD_CONTEXT = b"gtsealpl"


class SealError(ValueError):
    """A sealed file cannot be opened (never carries plaintext)."""


def _kdf(master: bytes, subkey_id: int, context: bytes) -> bytes:
    """libsodium ``crypto_kdf_derive_from_key`` (32-byte subkey)."""
    salt = struct.pack("<Q", subkey_id) + bytes(8)
    person = context + bytes(8)
    return hashlib.blake2b(
        b"", digest_size=KEY_BYTES, key=master, salt=salt, person=person
    ).digest()


def key_id(public_key: bytes) -> str:
    """Hex key id (16 characters) of an X25519 public key."""
    digest = hashlib.blake2b(_KEY_ID_CONTEXT + public_key, digest_size=32)
    return digest.digest()[:KEY_ID_BYTES].hex()


def _header_mac(file_key: bytes, data: bytes) -> bytes:
    mac_key = _kdf(file_key, 1, _MAC_CONTEXT)
    return hashlib.blake2b(data, digest_size=MAC_BYTES, key=mac_key).digest()


@dataclass
class SealHeader:
    """Public part of a sealed file's header (never the content)."""

    version: int
    role: str
    key_ids: list[str] = field(default_factory=list)
    chunk_size: int = 0
    header_size: int = 0
    payload_size: int = 0


@dataclass
class _Parsed:
    info: SealHeader
    stanzas: list[tuple[bytes, bytes]]
    ss_header: bytes
    mac: bytes
    mac_input: bytes
    payload: bytes


def is_sealed(data: bytes) -> bool:
    """True when *data* starts with the gtseal magic."""
    return data[: len(MAGIC)] == MAGIC


def _parse(data: bytes) -> _Parsed:  # noqa: C901 -- one linear layout walk
    def fail(why: str) -> SealError:
        return SealError(f"not a valid sealed file: {why}")

    if not is_sealed(data) or len(data) < len(MAGIC) + 2:
        raise fail("bad magic")
    pos = len(MAGIC)
    if data[pos] != SUITE_V1:
        raise fail(f"unknown suite {data[pos]}")
    pos += 2
    if len(data) < pos + 2:
        raise fail("truncated header")
    (role_len,) = struct.unpack_from("<H", data, pos)
    pos += 2
    if role_len > MAX_ROLE_BYTES or len(data) < pos + role_len + 1:
        raise fail("bad role length")
    try:
        role = data[pos : pos + role_len].decode("utf-8")
    except UnicodeDecodeError as exc:
        raise fail("role is not UTF-8") from exc
    pos += role_len
    count = data[pos]
    pos += 1
    if count == 0 or count > MAX_RECIPIENTS:
        raise fail("bad recipient count")
    need = pos + count * STANZA_BYTES + 4 + SS_HEADER_BYTES + MAC_BYTES
    if len(data) < need:
        raise fail("truncated header")
    stanzas = []
    for _ in range(count):
        stanzas.append(
            (
                data[pos : pos + KEY_ID_BYTES],
                data[pos + KEY_ID_BYTES : pos + STANZA_BYTES],
            )
        )
        pos += STANZA_BYTES
    (chunk,) = struct.unpack_from("<I", data, pos)
    pos += 4
    if chunk < MIN_CHUNK or chunk > MAX_CHUNK:
        raise fail("bad chunk size")
    ss_header = data[pos : pos + SS_HEADER_BYTES]
    pos += SS_HEADER_BYTES
    mac_input = data[:pos]
    mac = data[pos : pos + MAC_BYTES]
    pos += MAC_BYTES
    payload = data[pos:]
    if len(payload) < ABYTES:
        raise fail("truncated payload")
    info = SealHeader(
        version=MAGIC[-1],
        role=role,
        key_ids=[kid.hex() for kid, _ in stanzas],
        chunk_size=chunk,
        header_size=pos,
        payload_size=len(payload),
    )
    return _Parsed(info, stanzas, ss_header, mac, mac_input, payload)


def inspect(data: bytes) -> SealHeader:
    """Parse the header of a sealed file (no key, content untouched)."""
    return _parse(data).info


def seal(
    plain: bytes,
    role: str,
    recipients: list[bytes],
    chunk_size: int = DEFAULT_CHUNK,
) -> bytes:
    """Encrypt *plain* to every public key in *recipients*, bound to *role*."""
    if not 1 <= len(recipients) <= MAX_RECIPIENTS:
        raise SealError(f"1 to {MAX_RECIPIENTS} recipients required")
    role_b = role.encode("utf-8")
    if len(role_b) > MAX_ROLE_BYTES:
        raise SealError("role too long")
    if not MIN_CHUNK <= chunk_size <= MAX_CHUNK:
        raise SealError("bad chunk size")
    file_key = nb.crypto_secretstream_xchacha20poly1305_keygen()
    payload_key = _kdf(file_key, 2, _PAYLOAD_CONTEXT)
    out = bytearray(MAGIC)
    out += bytes([SUITE_V1, 0])
    out += struct.pack("<H", len(role_b)) + role_b
    out.append(len(recipients))
    for pk in recipients:
        out += bytes.fromhex(key_id(pk))
        out += SealedBox(PublicKey(pk)).encrypt(file_key)
    out += struct.pack("<I", chunk_size)
    state = nb.crypto_secretstream_xchacha20poly1305_state()
    out += nb.crypto_secretstream_xchacha20poly1305_init_push(state, payload_key)
    mac = _header_mac(file_key, bytes(out))
    out += mac
    view = memoryview(plain)
    done = 0
    while True:
        n = min(chunk_size, len(plain) - done)
        last = done + n == len(plain)
        out += nb.crypto_secretstream_xchacha20poly1305_push(
            state,
            bytes(view[done : done + n]),
            mac,
            TAG_FINAL if last else 0,
        )
        done += n
        if last:
            break
    return bytes(out)


def _unwrap(parsed: _Parsed, secret_key: bytes) -> bytes:
    sk = PrivateKey(secret_key)
    mine = bytes.fromhex(key_id(bytes(sk.public_key)))
    matched = False
    for kid, wrapped in parsed.stanzas:
        if kid != mine:
            continue
        matched = True
        try:
            return SealedBox(sk).decrypt(wrapped)
        except CryptoError:
            continue
    ids = ", ".join(parsed.info.key_ids)
    what = (
        "the file key cannot be unwrapped (tampered stanza?)"
        if matched
        else "not sealed to this key"
    )
    raise SealError(f"{what} (key id {mine.hex()}; the file is sealed to {ids})")


def open_sealed(data: bytes, secret_key: bytes, expected_role: str | None) -> bytes:
    """Decrypt *data*; *expected_role* ``None`` accepts any role."""
    parsed = _parse(data)
    file_key = _unwrap(parsed, secret_key)
    mac = _header_mac(file_key, parsed.mac_input)
    if not hmac.compare_digest(mac, parsed.mac):
        raise SealError("header authentication failed (tampered header)")
    if expected_role is not None and parsed.info.role != expected_role:
        raise SealError(
            f"role mismatch: the file is sealed as '{parsed.info.role}', "
            f"expected '{expected_role}'"
        )
    payload_key = _kdf(file_key, 2, _PAYLOAD_CONTEXT)
    state = nb.crypto_secretstream_xchacha20poly1305_state()
    nb.crypto_secretstream_xchacha20poly1305_init_pull(
        state, parsed.ss_header, payload_key
    )
    cchunk = parsed.info.chunk_size + ABYTES
    payload = parsed.payload
    out = bytearray()
    pos = 0
    final = False
    while pos < len(payload):
        if final:
            raise SealError("trailing data after the final chunk")
        chunk = payload[pos : pos + cchunk]
        try:
            msg, tag = nb.crypto_secretstream_xchacha20poly1305_pull(state, chunk, mac)
        except Exception as exc:  # noqa: BLE001 -- nacl raises CryptoError
            raise SealError(
                "payload authentication failed at byte "
                f"{parsed.info.header_size + pos} (tampered or corrupted chunk)"
            ) from exc
        out += msg
        final = tag == TAG_FINAL
        pos += len(chunk)
    if not final:
        raise SealError("truncated payload (no final chunk)")
    return bytes(out)


# ── Keys ──────────────────────────────────────────────────────────────────


def generate_secret_key() -> bytes:
    """A fresh X25519 secret key (32 bytes)."""
    return bytes(PrivateKey.generate())


def public_key_of(secret_key: bytes) -> bytes:
    """X25519 public key paired with *secret_key*."""
    return bytes(PrivateKey(secret_key).public_key)


def format_secret_key(secret_key: bytes) -> str:
    """Key-file text of *secret_key*."""
    kid = key_id(public_key_of(secret_key))
    b64 = base64.b64encode(secret_key).decode("ascii")
    return (
        f"# gtopt-seal X25519 secret key, key id {kid} -- keep 0600, never share\n"
        f"{SECRET_PREFIX}{b64}\n"
    )


def format_public_key(public_key: bytes) -> str:
    """Key-file text of *public_key*."""
    b64 = base64.b64encode(public_key).decode("ascii")
    return (
        f"# gtopt-seal X25519 public key, key id {key_id(public_key)}\n"
        f"{PUBLIC_PREFIX}{b64}\n"
    )


def _key_line(text: str, prefix: str, what: str) -> bytes:
    for line in text.splitlines():
        line = line.strip()
        if line.startswith(prefix):
            try:
                raw = base64.b64decode(line[len(prefix) :], validate=True)
            except ValueError as exc:
                raise SealError(f"malformed gtopt-seal {what} key") from exc
            if len(raw) != KEY_BYTES:
                raise SealError(f"malformed gtopt-seal {what} key")
            return raw
    raise SealError(f"not a gtopt-seal {what} key: no '{prefix}' line")


def parse_secret_key(text: str) -> bytes:
    """Secret key bytes of key-file *text*."""
    return _key_line(text, SECRET_PREFIX, "secret")


def parse_public_key(text: str) -> bytes:
    """Public key bytes of key-file *text*."""
    return _key_line(text, PUBLIC_PREFIX, "public")


def _read_nofollow(path: Path, limit: int = 4096) -> tuple[bytes, os.stat_result]:
    flags = os.O_RDONLY | getattr(os, "O_NOFOLLOW", 0)
    try:
        fd = os.open(path, flags)
    except OSError as exc:
        if Path(path).is_symlink():
            raise SealError(f"{path} is a symlink (refused)") from exc
        raise SealError(f"cannot open {path}: {exc.strerror}") from exc
    try:
        st = os.fstat(fd)
        if not stat.S_ISREG(st.st_mode):
            raise SealError(f"{path} is not a regular file")
        if st.st_size > limit:
            raise SealError(f"{path} is too large")
        data = os.read(fd, limit + 1)
    finally:
        os.close(fd)
    return data, st


def load_secret_key_file(path: Path | str) -> bytes:
    """Read a secret key file: owner-only (0600 / 0400), owned by us, no link."""
    data, st = _read_nofollow(Path(path))
    if hasattr(os, "geteuid"):
        if st.st_uid != os.geteuid():
            raise SealError(
                f"decrypt key file {path}: owned by uid {st.st_uid}, "
                f"must be owned by uid {os.geteuid()}"
            )
        if st.st_mode & (stat.S_IRWXG | stat.S_IRWXO):
            raise SealError(
                f"decrypt key file {path}: group / world permission bits are "
                "set; chmod 600 it"
            )
    return parse_secret_key(data.decode("utf-8", errors="replace"))


def load_public_key_file(path: Path | str) -> bytes:
    """Read a public key file (no symlink)."""
    data, _ = _read_nofollow(Path(path))
    return parse_public_key(data.decode("utf-8", errors="replace"))


def write_private_file(path: Path, data: bytes) -> None:
    """Create *path* with mode 0600 (refuses to overwrite)."""
    flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | getattr(os, "O_NOFOLLOW", 0)
    fd = os.open(path, flags, 0o600)
    try:
        os.write(fd, data)
    finally:
        os.close(fd)


def default_role(path: Path | str) -> str:
    """Role gtopt expects for an input file at *path* (before ``.gtseal``).

    ``planning:<name>.json`` for a planning JSON file, else
    ``table:<parent dir>/<name>`` (e.g. ``table:ReserveMarket/offers.parquet``).
    """
    p = Path(path)
    if p.suffix == FILE_SUFFIX:
        p = p.with_suffix("")
    if p.suffix == ".json":
        return f"planning:{p.name}"
    return f"table:{p.parent.name}/{p.name}"


def read_maybe_sealed(path: Path | str, secret_key: bytes | None) -> bytes:
    """Bytes of *path*; a ``.gtseal`` file is decrypted with *secret_key*."""
    p = Path(path)
    data = p.read_bytes()
    if not is_sealed(data):
        return data
    if secret_key is None:
        raise SealError(f"{p} is sealed: a decrypt key (--key) is required")
    return open_sealed(data, secret_key, None)
