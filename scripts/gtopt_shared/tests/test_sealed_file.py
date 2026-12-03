# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of the gtseal container and the ``gtopt-seal`` CLI."""

from __future__ import annotations

import json
import os
import struct
from pathlib import Path

import pytest
from nacl import bindings as nb

from gtopt_shared import seal_cli
from gtopt_shared import sealed_file as sf

SENTINEL = b"987654.321"


def _keys() -> tuple[bytes, bytes]:
    sk = sf.generate_secret_key()
    return sk, sf.public_key_of(sk)


def test_round_trip_sizes() -> None:
    sk, pk = _keys()
    for size in (0, 1, sf.MIN_CHUNK, 3 * sf.MIN_CHUNK, 3 * sf.MIN_CHUNK + 7):
        plain = os.urandom(size)
        sealed = sf.seal(plain, "table:X/a.parquet", [pk], chunk_size=sf.MIN_CHUNK)
        assert sf.is_sealed(sealed)
        assert SENTINEL not in sealed
        assert sf.open_sealed(sealed, sk, "table:X/a.parquet") == plain
        assert sf.open_sealed(sealed, sk, None) == plain


def test_plaintext_not_in_ciphertext() -> None:
    _, pk = _keys()
    sealed = sf.seal(b"price," + SENTINEL * 50, "r", [pk])
    assert SENTINEL not in sealed


def test_multi_recipient_and_wrong_key() -> None:
    sk1, pk1 = _keys()
    sk2, pk2 = _keys()
    sk3, _ = _keys()
    sealed = sf.seal(b"abc", "r", [pk1, pk2])
    assert sf.open_sealed(sealed, sk1, "r") == b"abc"
    assert sf.open_sealed(sealed, sk2, "r") == b"abc"
    with pytest.raises(sf.SealError, match="not sealed to this key"):
        sf.open_sealed(sealed, sk3, "r")
    info = sf.inspect(sealed)
    assert info.key_ids == [sf.key_id(pk1), sf.key_id(pk2)]
    assert info.role == "r"
    assert info.version == 1


def test_role_mismatch() -> None:
    sk, pk = _keys()
    sealed = sf.seal(b"abc", "planning:delta.json", [pk])
    with pytest.raises(sf.SealError, match="role mismatch"):
        sf.open_sealed(sealed, sk, "table:ReserveMarket/offers.parquet")


def _tampered(data: bytes, pos: int) -> bytes:
    b = bytearray(data)
    b[pos] ^= 0x01
    return bytes(b)


def test_tampering_detected() -> None:
    sk, pk = _keys()
    plain = os.urandom(5000)
    sealed = sf.seal(plain, "role-x", [pk], chunk_size=sf.MIN_CHUNK)
    info = sf.inspect(sealed)
    # role byte (header MAC fails)
    with pytest.raises(sf.SealError, match="header authentication"):
        sf.open_sealed(_tampered(sealed, 12), sk, None)
    # chunk size field (header MAC fails or layout refused)
    pos_chunk = 12 + len("role-x") + 1 + sf.STANZA_BYTES
    with pytest.raises(sf.SealError):
        sf.open_sealed(_tampered(sealed, pos_chunk), sk, None)
    # wrapped key
    with pytest.raises(sf.SealError, match="cannot be unwrapped"):
        sf.open_sealed(_tampered(sealed, 12 + 6 + 1 + 20), sk, None)
    # key id
    with pytest.raises(sf.SealError, match="not sealed"):
        sf.open_sealed(_tampered(sealed, 12 + 6 + 1), sk, None)
    # header MAC itself
    with pytest.raises(sf.SealError, match="header authentication"):
        sf.open_sealed(_tampered(sealed, info.header_size - 1), sk, None)
    # payload chunks: first, middle, last
    for pos in (info.header_size + 3, info.header_size + 2000, len(sealed) - 1):
        with pytest.raises(sf.SealError, match="payload authentication"):
            sf.open_sealed(_tampered(sealed, pos), sk, None)


def test_truncation_and_trailing_data() -> None:
    sk, pk = _keys()
    sealed = sf.seal(os.urandom(4000), "r", [pk], chunk_size=sf.MIN_CHUNK)
    cchunk = sf.MIN_CHUNK + sf.ABYTES
    info = sf.inspect(sealed)
    # drop the final chunk: the stream has no FINAL tag
    whole = info.header_size + 3 * cchunk
    with pytest.raises(sf.SealError, match="no final chunk"):
        sf.open_sealed(sealed[:whole], sk, None)
    with pytest.raises(sf.SealError):
        sf.open_sealed(sealed[:-5], sk, None)
    with pytest.raises(sf.SealError, match="trailing data|authentication"):
        sf.open_sealed(sealed + sealed[-40:], sk, None)


def test_bad_layouts() -> None:
    sk, pk = _keys()
    sealed = sf.seal(b"x", "r", [pk])
    for bad, why in (
        (b"nope", "bad magic"),
        (sf.MAGIC + b"\x02\x00", "unknown suite"),
        (sf.MAGIC + b"\x01\x00", "truncated header"),
        (sf.MAGIC + b"\x01\x00" + struct.pack("<H", 5000), "bad role length"),
        (sf.MAGIC + b"\x01\x00\x01\x00r\x00", "bad recipient count"),
        (sf.MAGIC + b"\x01\x00\x01\x00r\x01", "truncated header"),
        (sealed[: sf.inspect(sealed).header_size], "truncated payload"),
        (sf.MAGIC + b"\x01\x00\x01\x00\xff\x01" + bytes(200), "UTF-8"),
    ):
        with pytest.raises(sf.SealError, match=why):
            sf.inspect(bad)
    b = bytearray(sealed)
    pos = 12 + 1 + 1 + sf.STANZA_BYTES
    b[pos : pos + 4] = struct.pack("<I", 10)
    with pytest.raises(sf.SealError, match="bad chunk size"):
        sf.inspect(bytes(b))
    with pytest.raises(sf.SealError):
        sf.open_sealed(b"junk", sk, None)


def test_seal_argument_checks() -> None:
    _, pk = _keys()
    with pytest.raises(sf.SealError, match="recipients"):
        sf.seal(b"x", "r", [])
    with pytest.raises(sf.SealError, match="recipients"):
        sf.seal(b"x", "r", [pk] * 17)
    with pytest.raises(sf.SealError, match="role too long"):
        sf.seal(b"x", "r" * 2000, [pk])
    with pytest.raises(sf.SealError, match="chunk"):
        sf.seal(b"x", "r", [pk], chunk_size=10)


def test_kdf_is_libsodium_blake2b_salt_personal() -> None:
    master = bytes(range(32))
    ours = sf._kdf(master, 7, b"abcdefgh")  # noqa: SLF001
    ref = nb.crypto_generichash_blake2b_salt_personal(
        b"",
        digest_size=32,
        key=master,
        salt=struct.pack("<Q", 7) + bytes(8),
        person=b"abcdefgh" + bytes(8),
    )
    assert ours == ref


def test_key_files(tmp_path: Path) -> None:
    sk, pk = _keys()
    kpath = tmp_path / "op.key"
    sf.write_private_file(kpath, sf.format_secret_key(sk).encode())
    assert (kpath.stat().st_mode & 0o777) == 0o600
    assert sf.load_secret_key_file(kpath) == sk
    ppath = tmp_path / "op.pub"
    ppath.write_text(sf.format_public_key(pk))
    assert sf.load_public_key_file(ppath) == pk
    assert sf.key_id(pk) in ppath.read_text()
    with pytest.raises(FileExistsError):
        sf.write_private_file(kpath, b"x")

    os.chmod(kpath, 0o640)
    with pytest.raises(sf.SealError, match="permission"):
        sf.load_secret_key_file(kpath)
    os.chmod(kpath, 0o600)

    link = tmp_path / "link.key"
    link.symlink_to(kpath)
    with pytest.raises(sf.SealError, match="symlink"):
        sf.load_secret_key_file(link)
    with pytest.raises(sf.SealError, match="cannot open"):
        sf.load_secret_key_file(tmp_path / "missing.key")
    with pytest.raises(sf.SealError, match="not a regular file"):
        sf.load_public_key_file(tmp_path)
    big = tmp_path / "big.pub"
    big.write_text("x" * 5000)
    with pytest.raises(sf.SealError, match="too large"):
        sf.load_public_key_file(big)


def test_key_parsing() -> None:
    with pytest.raises(sf.SealError, match="no 'gtseal-sk1:' line"):
        sf.parse_secret_key("hello\n")
    with pytest.raises(sf.SealError, match="malformed"):
        sf.parse_secret_key("gtseal-sk1:!!!!\n")
    with pytest.raises(sf.SealError, match="malformed"):
        sf.parse_public_key("gtseal-pk1:AAAA\n")


def test_key_file_owner(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    sk, _ = _keys()
    kpath = tmp_path / "op.key"
    sf.write_private_file(kpath, sf.format_secret_key(sk).encode())
    monkeypatch.setattr(os, "geteuid", lambda: 12345)
    with pytest.raises(sf.SealError, match="owned by uid"):
        sf.load_secret_key_file(kpath)


def test_default_role_and_read_maybe_sealed(tmp_path: Path) -> None:
    assert sf.default_role("case/delta.json") == "planning:delta.json"
    assert sf.default_role("case/delta.json.gtseal") == "planning:delta.json"
    assert (
        sf.default_role("in/ReserveMarket/offers.parquet")
        == "table:ReserveMarket/offers.parquet"
    )
    sk, pk = _keys()
    plain = tmp_path / "a.csv"
    plain.write_bytes(b"a,b\n1,2\n")
    assert sf.read_maybe_sealed(plain, None) == b"a,b\n1,2\n"
    sealed = tmp_path / "b.csv.gtseal"
    sealed.write_bytes(sf.seal(b"x,y\n", "output:b.csv", [pk]))
    assert sf.read_maybe_sealed(sealed, sk) == b"x,y\n"
    with pytest.raises(sf.SealError, match="decrypt key"):
        sf.read_maybe_sealed(sealed, None)


def test_cli_end_to_end(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    prefix = tmp_path / "operator"
    assert seal_cli.main(["keygen", "--out", str(prefix)]) == 0
    key = tmp_path / "operator.key"
    pub = tmp_path / "operator.pub"
    assert (key.stat().st_mode & 0o777) == 0o600
    assert seal_cli.main(["keygen", "--out", str(prefix)]) == 1

    assert seal_cli.main(["pubkey", "--key", str(key)]) == 0
    assert sf.PUBLIC_PREFIX in capsys.readouterr().out

    book = tmp_path / "ReserveMarket" / "offers.parquet"
    book.parent.mkdir()
    book.write_bytes(b"PAR1" + SENTINEL + b"PAR1")
    assert seal_cli.main(["encrypt", "--to", str(pub), str(book)]) == 0
    sealed = Path(str(book) + ".gtseal")
    assert SENTINEL not in sealed.read_bytes()
    assert seal_cli.main(["encrypt", "--to", str(pub), str(book)]) == 1
    assert seal_cli.main(["encrypt", "--to", str(pub), "--force", str(book)]) == 0
    assert (
        seal_cli.main(["encrypt", "--to", str(pub), "-o", "x", str(book), str(book)])
        == 2
    )
    capsys.readouterr()

    assert seal_cli.main(["inspect", str(sealed)]) == 0
    out = capsys.readouterr().out
    assert "table:ReserveMarket/offers.parquet" in out
    assert SENTINEL.decode() not in out
    assert seal_cli.main(["inspect", "--json", str(sealed)]) == 0
    rows = json.loads(capsys.readouterr().out)
    assert rows[0]["role"] == "table:ReserveMarket/offers.parquet"

    book.unlink()
    assert seal_cli.main(["decrypt", "--key", str(key), str(sealed)]) == 0
    assert book.read_bytes() == b"PAR1" + SENTINEL + b"PAR1"
    assert (book.stat().st_mode & 0o777) == 0o600
    assert seal_cli.main(["decrypt", "--key", str(key), str(sealed)]) == 1
    out_file = tmp_path / "plain.bin"
    assert (
        seal_cli.main(["decrypt", "--key", str(key), "-o", str(out_file), str(sealed)])
        == 0
    )
    assert out_file.read_bytes() == book.read_bytes()
    assert (
        seal_cli.main(
            ["decrypt", "--key", str(key), "-o", "y", str(sealed), str(sealed)]
        )
        == 2
    )
    assert (
        seal_cli.main(["decrypt", "--key", str(key), "--role", "other", str(sealed)])
        == 1
    )
    capsys.readouterr()
    assert seal_cli.main(["decrypt", "--key", str(key), "--stdout", str(sealed)]) == 0

    # a sealed file without the .gtseal suffix decrypts to <name>.plain
    other = tmp_path / "blob"
    other.write_bytes(sealed.read_bytes())
    assert seal_cli.main(["decrypt", "--key", str(key), str(other)]) == 0
    assert (tmp_path / "blob.plain").exists()

    # wrong key
    assert seal_cli.main(["keygen", "--out", str(tmp_path / "other")]) == 0
    assert (
        seal_cli.main(
            ["decrypt", "--key", str(tmp_path / "other.key"), "--stdout", str(sealed)]
        )
        == 1
    )


def test_cli_bidder_signatures(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    from gtopt_check_fingerprint import _minisign as ms  # noqa: PLC0415

    op = tmp_path / "op"
    bidder = tmp_path / "bidder"
    assert seal_cli.main(["keygen", "--out", str(op)]) == 0
    assert seal_cli.main(["signkey", "--out", str(bidder)]) == 0
    assert seal_cli.main(["signkey", "--out", str(bidder)]) == 1  # no overwrite
    src = tmp_path / "offers.csv"
    src.write_text("config_id,service,hour,mw,price\nA,UP,0,1,2\n")
    key = f"{bidder}.minisign.key"
    assert seal_cli.main(["encrypt", "--to", f"{op}.pub", "--sign", key, str(src)]) == 0
    assert "signed by" in capsys.readouterr().out
    sealed = Path(str(src) + ".gtseal")
    sig = Path(str(sealed) + ".minisig")
    keys = ms.parse_public_keys(
        Path(f"{bidder}.minisign.pub").read_text(encoding="ascii")
    )
    ok = ms.verify(
        sealed.read_bytes(), ms.parse_signature(sig.read_text(encoding="ascii")), keys
    )
    assert ok.key_id == keys[0].key_id_hex
    # re-sign with `sign`, then tamper: verification fails
    sig.unlink()
    assert seal_cli.main(["sign", "--key", key, str(sealed)]) == 0
    data = bytearray(sealed.read_bytes())
    data[-3] ^= 1
    with pytest.raises(ms.MinisignError):
        ms.verify(
            bytes(data), ms.parse_signature(sig.read_text(encoding="ascii")), keys
        )
    # a bad signing key is reported, not raised
    bad = tmp_path / "bad.key"
    bad.write_text("not a key\n")
    assert seal_cli.main(["sign", "--key", str(bad), str(sealed)]) == 1
