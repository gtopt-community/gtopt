# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fixtures of the sealed-install tests: a throw-away signer, fake trees."""

from __future__ import annotations

import base64
import hashlib
import os
from pathlib import Path

import pytest
from nacl.signing import SigningKey


class MiniKey:
    """TEST-ONLY minisign-format key pair (gtopt itself never signs)."""

    def __init__(self) -> None:
        self.sk = SigningKey.generate()
        self.key_id = os.urandom(8)

    @property
    def key_id_hex(self) -> str:
        """Key id as minisign prints it."""
        return self.key_id[::-1].hex().upper()

    def public_text(self) -> str:
        """``minisign.pub`` text."""
        raw = b"Ed" + self.key_id + bytes(self.sk.verify_key)
        return (
            f"untrusted comment: minisign public key {self.key_id_hex}\n"
            + base64.b64encode(raw).decode()
            + "\n"
        )

    def sign(self, message: bytes, comment: str = "test") -> str:
        """``.minisig`` text (prehashed ``ED``)."""
        sig = self.sk.sign(hashlib.blake2b(message, digest_size=64).digest()).signature
        glob = self.sk.sign(sig + comment.encode()).signature
        return (
            "untrusted comment: signature from minisign secret key\n"
            + base64.b64encode(b"ED" + self.key_id + sig).decode()
            + f"\ntrusted comment: {comment}\n"
            + base64.b64encode(glob).decode()
            + "\n"
        )


@pytest.fixture
def key() -> MiniKey:
    """A fresh signing key."""
    return MiniKey()


def make_tree(prefix: Path, n: int = 3) -> Path:
    """A small tree: lib/pkg/*.py, bin/tool, share/gtopt-python/."""
    (prefix / "lib" / "pkg").mkdir(parents=True)
    for i in range(n):
        (prefix / "lib" / "pkg" / f"m{i}.py").write_text(f"X = {i}\n")
    (prefix / "bin").mkdir()
    (prefix / "bin" / "tool").write_text("#!/bin/sh\n")
    (prefix / "share" / "gtopt-python").mkdir(parents=True)
    for root, dirs, files in os.walk(prefix):
        os.chmod(root, 0o755)
        for d in dirs:
            os.chmod(Path(root) / d, 0o755)
        for f in files:
            os.chmod(Path(root) / f, 0o644)
    return prefix


@pytest.fixture
def tree(tmp_path: Path) -> Path:
    """A fresh unsealed tree."""
    return make_tree(tmp_path / "prefix")


@pytest.fixture
def trust(tmp_path: Path, key: MiniKey) -> Path:
    """A trust dir holding *key*."""
    d = tmp_path / "trust"
    d.mkdir(mode=0o755)
    os.chmod(d, 0o755)
    (d / "release.pub").write_text(key.public_text())
    os.chmod(d / "release.pub", 0o644)
    return d
