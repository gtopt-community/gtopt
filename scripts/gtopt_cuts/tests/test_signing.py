# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Keys and signatures are minisign-compatible and verify with the shared
verifier of gtopt_check_fingerprint (the same as gtopt's C++ verifier)."""

from __future__ import annotations

import base64
import os
import stat

import pytest

from gtopt_cuts.signing import (
    MinisignError,
    generate_keypair,
    load_trusted_keys,
    parse_public_keys,
    parse_secret_key,
    parse_signature,
    public_key_text,
    secret_key_text,
    sign,
    verify,
    write_keypair,
)


def test_sign_verify_round_trip(tmp_path):
    key = generate_keypair()
    write_keypair(key, tmp_path / "k.key", tmp_path / "k.pub")
    assert stat.S_IMODE(os.stat(tmp_path / "k.key").st_mode) == 0o600
    back = parse_secret_key((tmp_path / "k.key").read_text())
    assert back == key
    pubs = parse_public_keys((tmp_path / "k.pub").read_text())
    msg = b"manifest bytes"
    sig = parse_signature(sign(msg, back, "m.json"))
    assert sig.prehashed
    assert verify(msg, sig, pubs).key_id == key.key_id_hex
    with pytest.raises(MinisignError):
        verify(msg + b"x", sig, pubs)
    with pytest.raises(MinisignError):
        verify(msg, sig, parse_public_keys(public_key_text(generate_keypair())))
    with pytest.raises(FileExistsError):
        write_keypair(key, tmp_path / "k.key", tmp_path / "k2.pub")


def test_secret_key_errors():
    key = generate_keypair()
    text = secret_key_text(key)
    raw = bytearray(base64.b64decode(text.splitlines()[1]))
    with pytest.raises(MinisignError):
        parse_secret_key("garbage\nmore\n")
    with pytest.raises(MinisignError):
        parse_secret_key("untrusted comment: x\n!!!\n")
    enc = bytearray(raw)
    enc[2:4] = b"Sc"
    with pytest.raises(MinisignError, match="encrypted"):
        parse_secret_key(
            "untrusted comment: c\n" + base64.b64encode(bytes(enc)).decode()
        )
    bad = bytearray(raw)
    bad[-1] ^= 1
    with pytest.raises(MinisignError, match="checksum"):
        parse_secret_key(base64.b64encode(bytes(bad)).decode())
    with pytest.raises(MinisignError):
        parse_secret_key(base64.b64encode(bytes(raw[:10])).decode())


def test_trust_dir(tmp_path, monkeypatch):
    assert not load_trusted_keys(tmp_path / "missing")
    key = generate_keypair()
    (tmp_path / "a.pub").write_text(public_key_text(key))
    (tmp_path / "ignored.txt").write_text("x")
    assert len(load_trusted_keys(tmp_path)) == 1
    monkeypatch.setenv("GTOPT_CUT_TRUST_DIR", str(tmp_path))
    assert len(load_trusted_keys(None)) == 1
