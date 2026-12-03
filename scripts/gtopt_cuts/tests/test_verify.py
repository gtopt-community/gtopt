# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``verify_cut_file``: every outcome of the manifest / payload / signature checks.

Covers the paths a strict consumer must reject: no manifest, a broken
manifest, an edited payload, an edited (re-written) manifest under a valid
signature, an unsigned file, a signature by an untrusted key, a garbage
signature, and a signature with no trusted key configured.
"""

from __future__ import annotations

from pathlib import Path

import pytest

from gtopt_cuts.canonical import read_cut_csv
from gtopt_cuts.emit import write_cut_file
from gtopt_cuts.manifest import (
    manifest_path_for,
    new_manifest,
    signature_path_for,
    state_entry,
)
from gtopt_cuts.signing import (
    PublicKey,
    SecretKey,
    generate_keypair,
    parse_public_keys,
    public_key_text,
)
from gtopt_cuts.verify import verify_cut_file


def _pub(key: SecretKey) -> list[PublicKey]:
    return parse_public_keys(public_key_text(key))


@pytest.fixture(name="key")
def signing_key() -> SecretKey:
    return generate_keypair()


@pytest.fixture(name="signed")
def signed_cut_file(tmp_path: Path, fixtures: Path, key: SecretKey) -> Path:
    """A signed cut file (CSV + manifest + .minisig) of the basic fixture."""
    table = read_cut_csv(fixtures / "basic.csv")
    m = new_manifest(
        origin="plp",
        case_hash="case-A",
        states=[state_entry("Reservoir:rsv1", "Reservoir", "rsv1", uid=1)],
    )
    path = tmp_path / "cuts.csv"
    write_cut_file(table, m, path, sign_key=key)
    assert signature_path_for(path).is_file()
    return path


def test_verified_and_case_hash_notes(signed: Path, key: SecretKey) -> None:
    r = verify_cut_file(signed, _pub(key))
    assert r.trusted and r.signature_state == "verified"
    assert r.has_manifest and r.payload_ok and r.has_signature
    assert not r.problems and not r.notes
    assert r.manifest is not None and r.manifest["origin"] == "plp"
    assert len(r.manifest_sha256) == 64 and len(r.payload_sha256) == 64
    assert len(r.key_id) == 16 and r.key_id == r.key_id.upper()

    same = verify_cut_file(signed, _pub(key), case_hash="case-A")
    assert same.trusted and not same.notes
    other = verify_cut_file(signed, _pub(key), case_hash="case-B")
    assert other.trusted  # a foreign case is a note, never a rejection
    assert len(other.notes) == 1 and "another case" in other.notes[0]


def test_missing_and_malformed_csv(tmp_path: Path) -> None:
    r = verify_cut_file(tmp_path / "absent.csv", [])
    assert not r.trusted and r.signature_state == "no-manifest"
    assert len(r.problems) == 1 and r.payload_sha256 == ""

    bad = tmp_path / "bad.csv"
    bad.write_text("not,a,cut,file\n1,2\n", encoding="utf-8")
    r = verify_cut_file(bad, [])
    assert not r.trusted and r.problems and not r.has_manifest


def test_no_manifest(signed: Path, key: SecretKey) -> None:
    manifest_path_for(signed).unlink()
    r = verify_cut_file(signed, _pub(key))
    assert not r.trusted and r.signature_state == "no-manifest"
    assert r.payload_sha256  # the payload itself was readable
    assert r.problems == [
        f"no provenance manifest ({manifest_path_for(signed)}): the file is unaudited"
    ]


def test_malformed_manifest(signed: Path, key: SecretKey) -> None:
    manifest_path_for(signed).write_text("{ not json", encoding="utf-8")
    r = verify_cut_file(signed, _pub(key))
    assert r.has_manifest and r.manifest is None and not r.trusted
    assert len(r.problems) == 1 and "malformed manifest JSON" in r.problems[0]
    assert r.signature_state == "unsigned"  # never got to the signature


def test_tampered_payload(signed: Path, key: SecretKey) -> None:
    text = signed.read_text(encoding="utf-8")
    signed.write_text(text.replace("-5000.5", "-5000.25"), encoding="utf-8")
    r = verify_cut_file(signed, _pub(key))
    # the manifest signature is still good, the payload no longer matches it
    assert r.signature_ok and not r.payload_ok and not r.trusted
    assert any("payload hash mismatch" in p for p in r.problems)


def test_tampered_manifest(signed: Path, key: SecretKey) -> None:
    mpath = manifest_path_for(signed)
    mpath.write_text(
        mpath.read_text(encoding="utf-8").replace('"plp"', '"gtopt"'),
        encoding="utf-8",
    )
    r = verify_cut_file(signed, _pub(key))
    assert r.payload_ok and r.has_signature and not r.signature_ok
    assert r.signature_state == "invalid" and not r.trusted
    assert any(p.startswith("manifest signature:") for p in r.problems)


def test_unsigned(signed: Path, key: SecretKey) -> None:
    signature_path_for(signed).unlink()
    r = verify_cut_file(signed, _pub(key))
    assert r.payload_ok and not r.has_signature and not r.trusted
    assert r.signature_state == "unsigned"
    assert r.problems == [f"unsigned: no signature {signature_path_for(signed)}"]


def test_untrusted_key(signed: Path) -> None:
    stranger = generate_keypair()
    r = verify_cut_file(signed, _pub(stranger))
    assert r.has_signature and not r.signature_ok and not r.trusted
    assert r.signature_state == "invalid" and r.key_id
    assert any(p.startswith("manifest signature:") for p in r.problems)


def test_no_trusted_key_configured(signed: Path) -> None:
    r = verify_cut_file(signed, [])
    assert r.has_signature and not r.signature_ok
    assert r.problems == [
        f"signed by key {r.key_id} but no trusted cut key is configured"
    ]


def test_garbage_signature(signed: Path, key: SecretKey) -> None:
    signature_path_for(signed).write_text("garbage\n", encoding="utf-8")
    r = verify_cut_file(signed, _pub(key))
    assert r.has_signature and not r.signature_ok and r.key_id == ""
    assert r.signature_state == "invalid"
    assert any(p.startswith("manifest signature:") for p in r.problems)
