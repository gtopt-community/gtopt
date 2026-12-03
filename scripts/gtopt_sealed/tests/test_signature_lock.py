# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of gtopt_sealed._signature and gtopt_sealed._lock."""

from __future__ import annotations

import os
from pathlib import Path

import pytest

from gtopt_sealed import _lock
from gtopt_sealed._signature import (
    REVOKED_LIST,
    TrustError,
    check_manifest_signature,
    load_trusted_keys,
)
from gtopt_sealed.tests.conftest import MiniKey

MSG = b'{"manifest": 1}\n'


def _sig(tmp: Path, key: MiniKey, msg: bytes = MSG) -> Path:
    p = tmp / "m.json.minisig"
    p.write_text(key.sign(msg))
    return p


def test_load_trusted_keys(tmp_path: Path, trust: Path, key: MiniKey) -> None:
    keys, where = load_trusted_keys(trust)
    assert where == trust and [k.key_id for k in keys] == [key.key_id]
    # Missing dir: no keys.
    assert load_trusted_keys(tmp_path / "absent")[0] == []
    # Default from the environment.
    os.environ["GTOPT_RELEASE_TRUST_DIR"] = str(trust)
    try:
        assert load_trusted_keys()[1] == trust
    finally:
        del os.environ["GTOPT_RELEASE_TRUST_DIR"]
    # Revoked key is dropped.
    (trust / REVOKED_LIST).write_text(f"# revoked\n\n{key.key_id_hex} 2026-12-01\n")
    assert load_trusted_keys(trust)[0] == []


def test_unsafe_trust_dir(trust: Path) -> None:
    os.chmod(trust / "release.pub", 0o666)
    with pytest.raises(TrustError, match="writable"):
        load_trusted_keys(trust)
    os.chmod(trust / "release.pub", 0o644)
    os.chmod(trust, 0o777)
    with pytest.raises(TrustError, match="writable"):
        load_trusted_keys(trust)
    os.chmod(trust, 0o755)
    (trust / "bad.pub").write_text("garbage\n")
    os.chmod(trust / "bad.pub", 0o644)
    with pytest.raises(TrustError, match="bad.pub"):
        load_trusted_keys(trust)


def test_signature_states(tmp_path: Path, trust: Path, key: MiniKey) -> None:
    sig = _sig(tmp_path, key)
    ok = check_manifest_signature(MSG, sig, trust)
    assert ok.state == "verified" and ok.acceptable and key.key_id_hex in ok.detail
    # Modified manifest.
    bad = check_manifest_signature(MSG + b" ", sig, trust)
    assert bad.state == "invalid" and not bad.acceptable
    # Signed by another key.
    other = _sig(tmp_path, MiniKey())
    assert check_manifest_signature(MSG, other, trust).state == "invalid"
    # Garbage signature.
    sig.write_text("nonsense\n")
    assert check_manifest_signature(MSG, sig, trust).state == "invalid"
    # Keys present, no signature: refused.
    missing = tmp_path / "none.minisig"
    st = check_manifest_signature(MSG, missing, trust)
    assert st.state == "unsigned" and not st.acceptable


def test_signature_without_keys(tmp_path: Path, key: MiniKey) -> None:
    empty = tmp_path / "empty"
    empty.mkdir()
    os.chmod(empty, 0o755)
    sig = _sig(tmp_path, key)
    assert check_manifest_signature(MSG, sig, empty).state == "unverified"
    assert (
        check_manifest_signature(MSG, sig, empty, require=True).state == "unverifiable"
    )
    nosig = tmp_path / "x.minisig"
    st = check_manifest_signature(MSG, nosig, empty)
    assert st.state == "unverified" and st.acceptable
    st = check_manifest_signature(MSG, nosig, empty, require=True)
    assert st.state == "unverifiable" and not st.acceptable


def test_signature_unsafe_trust(tmp_path: Path, trust: Path, key: MiniKey) -> None:
    os.chmod(trust, 0o777)
    try:
        st = check_manifest_signature(MSG, _sig(tmp_path, key), trust)
        assert st.state == "invalid" and "writable" in st.detail
    finally:
        os.chmod(trust, 0o755)


LOCK = (
    """\
a-pkg==1.0 \\
    --hash=sha256:{a1} \\
    --hash=sha256:{a2}
    # via x
b_pkg==2.0 ; sys_platform == 'linux' \\
    --hash=sha256:{b1}
--index-url https://example.invalid
""".replace("{a1}", "1" * 64)
    .replace("{a2}", "2" * 64)
    .replace("{b1}", "3" * 64)
)


def test_parse_lock() -> None:
    pins = _lock.parse_lock(LOCK)
    assert set(pins) == {"a-pkg", "b-pkg"}
    assert pins["a-pkg"].version == "1.0" and len(pins["a-pkg"].hashes) == 2
    assert pins["b-pkg"].marker == "sys_platform == 'linux'"
    assert _lock.normalize("Foo_Bar.baz") == "foo-bar-baz"
    with pytest.raises(ValueError, match="hash without"):
        _lock.parse_lock("--hash=sha256:" + "1" * 64)
    with pytest.raises(ValueError, match="exact pin"):
        _lock.parse_lock("pkg>=1")
    with pytest.raises(ValueError, match="without --hash"):
        _lock.parse_lock("pkg==1")


def test_lock_problems() -> None:
    assert not _lock.lock_problems(LOCK, LOCK)
    sub = "a-pkg==1.0 --hash=sha256:" + "1" * 64 + "\n"
    assert not _lock.lock_problems(sub, LOCK)
    assert (
        "not in the main lock"
        in _lock.lock_problems("c==1 --hash=sha256:" + "4" * 64, LOCK)[0]
    )
    assert (
        "!= main lock"
        in _lock.lock_problems("a-pkg==1.1 --hash=sha256:" + "1" * 64, LOCK)[0]
    )
    assert (
        "hash(es) not in the main lock"
        in _lock.lock_problems("a-pkg==1.0 --hash=sha256:" + "9" * 64, LOCK)[0]
    )
    assert _lock.lock_problems("", LOCK) == ["the sealed lock pins nothing"]
    assert "exact pin" in _lock.lock_problems("x>=1", LOCK)[0]


def test_repository_sealed_lock_matches_main_lock() -> None:
    """scripts/requirements-sealed-lock.txt is a subset of the CI lock."""
    root = Path(__file__).resolve().parents[2]
    sealed = (root / "requirements-sealed-lock.txt").read_text()
    main = (root / "requirements-lock.txt").read_text()
    assert not _lock.lock_problems(sealed, main)
    names = set(_lock.parse_lock(sealed))
    # Runtime only: no development tool in the sealed install.
    assert not names & {"pytest", "pylint", "mypy", "ruff", "coverage"}
    assert {"pyarrow", "pandas", "numpy", "pynacl"} <= names
