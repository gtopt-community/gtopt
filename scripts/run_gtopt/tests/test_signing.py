# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``run_gtopt --sign-run`` / ``--sign-key``: key handling and verification."""

from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import os
import shutil
import stat
import subprocess
from pathlib import Path
from typing import Any

import pytest

from run_gtopt import _signing
from run_gtopt.main import _signed_run

_ROOT = Path(__file__).resolve().parents[3]


def _vectors(tmp_path: Path) -> Path:
    path = _ROOT / "tools" / "make_certification_vectors.py"
    spec = importlib.util.spec_from_file_location("mcv", path)
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    mod.generate(tmp_path / "v")
    return tmp_path / "v"


def test_ephemeral_key_private_and_removed() -> None:
    with _signing.RunSigner(sign_run=True) as s:
        args = s.gtopt_args()
        assert args[:2] == ["--output-cert", "on"]
        key = Path(args[3].split("=", 1)[1])
        text = key.read_text(encoding="utf-8")
        assert "untrusted comment" in text
        # the key material is never on argv (only the path is)
        assert all(text.splitlines()[1] not in a for a in args)
        if os.name == "posix":
            assert stat.S_IMODE(key.stat().st_mode) == 0o600
            assert stat.S_IMODE(key.parent.stat().st_mode) == 0o700
    assert not key.exists() and not key.parent.exists()
    s.cleanup()  # idempotent


def test_inactive_and_long_term_key(tmp_path: Path) -> None:
    assert not _signing.RunSigner().gtopt_args()
    with pytest.raises(ValueError, match="keygen"):
        _signing.check_key_permissions(tmp_path / "missing.key")
    key = tmp_path / "k.key"
    key.write_text("x", encoding="utf-8")
    if os.name == "posix":
        key.chmod(0o644)
        with pytest.raises(ValueError, match="chmod 600"):
            _signing.check_key_permissions(key)
        key.chmod(0o600)
    with _signing.RunSigner(sign_key=str(key)) as s:
        assert s.gtopt_args()[-1].endswith(f"={key}")
    assert key.exists()  # a long-term key is never removed


def test_verify_run(tmp_path: Path, capsys: Any) -> None:
    v = _vectors(tmp_path)
    out = v / "vectors" / "output_run_key" / "output"
    ok, rep = _signing.verify_run(out)
    assert ok and rep["signature"] == "run-key"
    assert (out / _signing.VERIFY_FILE).is_file()
    assert "certificate OK" in capsys.readouterr().out
    bad = v / "vectors" / "output_tampered_output" / "output"
    ok, rep = _signing.verify_run(bad, write_json=False)
    assert not ok and rep["problems"]
    ok, rep = _signing.verify_run(tmp_path / "nowhere")
    assert not ok
    assert "FAIL" in capsys.readouterr().out


def test_signed_run_wrapper(tmp_path: Path, capsys: Any) -> None:
    v = _vectors(tmp_path)
    out = v / "vectors" / "output_run_key" / "output"
    seen: list[list[str]] = []

    def launch(extra: list[str]) -> int:
        seen.append(extra)
        return 0

    plain = argparse.Namespace(sign_run=False, sign_key=None)
    assert _signed_run(plain, out, launch) == 0 and seen[-1] == []
    signed = argparse.Namespace(sign_run=True, sign_key=None)
    assert _signed_run(signed, out, launch) == 0
    assert "--output-cert" in seen[-1]
    # a run whose certificate does not verify exits 1
    assert _signed_run(signed, tmp_path / "empty", launch) == 1
    # a failing run keeps its own exit code
    assert _signed_run(signed, out, lambda extra: 3) == 3
    bad_key = argparse.Namespace(sign_run=False, sign_key=str(tmp_path / "nokey"))
    assert _signed_run(bad_key, out, launch) == 2
    capsys.readouterr()


@pytest.mark.integration
def test_e2e_sign_run(tmp_path: Path) -> None:
    gtopt_bin = os.environ.get("GTOPT_BIN") or str(
        _ROOT / "build" / "standalone" / "gtopt"
    )
    if not Path(gtopt_bin).exists():
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    case = tmp_path / "case"
    shutil.copytree(
        _ROOT / "cases" / "ieee_4b_ori", case, ignore=shutil.ignore_patterns("output")
    )
    res = subprocess.run(
        [
            "run_gtopt",
            str(case / "ieee_4b_ori.json"),
            "--sign-run",
            "--no-check",
            "--plain",
        ],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, "GTOPT_BIN": gtopt_bin},
    )
    assert res.returncode == 0, res.stdout + res.stderr
    assert "certificate OK" in res.stdout
    cert = next(case.rglob("gtopt_output.cert.json"))
    target = next(
        p
        for p in cert.parent.rglob("*")
        if p.is_file() and p.suffix in (".parquet", ".csv") and p.name != "solution.csv"
    )
    target.write_bytes(target.read_bytes() + b"x")
    ok, _ = _signing.verify_run(cert.parent, write_json=False)
    assert not ok


@pytest.mark.integration
def test_e2e_sign_run_certified_strict(tmp_path: Path) -> None:
    """A certified case passes ``input_verify=strict`` through run_gtopt.

    run_gtopt must hand gtopt the certified files unchanged (no sanitized
    copy), and its ``-t`` / ``--sign-run`` settings must stay outside the
    credential's model-options pin.
    """
    from gtopt_check_fingerprint import _case  # pylint: disable=import-outside-toplevel

    gtopt_bin = os.environ.get("GTOPT_BIN") or str(
        _ROOT / "build" / "standalone" / "gtopt"
    )
    if not Path(gtopt_bin).exists():
        pytest.skip("gtopt binary not found (set GTOPT_BIN)")
    case = tmp_path / "ieee_4b_ori"
    shutil.copytree(
        _ROOT / "cases" / "ieee_4b_ori", case, ignore=shutil.ignore_patterns("output")
    )
    keys = tmp_path / "keys"
    secret, public = _case.keygen("org", keys)
    trust = tmp_path / "trust"
    trust.mkdir()
    shutil.copy(public, trust / "org.pub")
    # trusted keys: owned by the user, not group/world-writable (umask 002)
    trust.chmod(0o755)
    (trust / "org.pub").chmod(0o644)
    cred = _case.certify(case / "ieee_4b_ori.json", secret, author="test")
    certified = {p: p.read_bytes() for p in case.rglob("*") if p.is_file()}

    res = subprocess.run(
        [
            "run_gtopt",
            str(case),
            "--sign-run",
            "--no-check",
            "--plain",
            "-t",
            "1",
            "--",
            "--set",
            "integrity_options.input_verify=strict",
        ],
        capture_output=True,
        text=True,
        check=False,
        env={**os.environ, "GTOPT_BIN": gtopt_bin, "GTOPT_CASE_TRUST_DIR": str(trust)},
    )
    out = res.stdout + res.stderr
    assert res.returncode == 0, out
    assert "certificate OK" in res.stdout
    assert "case_credential_violation" not in out
    # No sanitized copy, the certified files untouched.
    assert not list(case.glob("*_sanitized.json"))
    for path, data in certified.items():
        assert path.read_bytes() == data, path
    cert_path = next(case.rglob("gtopt_output.cert.json"))
    cert = json.loads(cert_path.read_text(encoding="utf-8"))["predicate"]
    assert (
        cert["inputs"]["case_credential_id"]
        == hashlib.sha256(cred.read_bytes()).hexdigest()
    )
    assert cert["run"]["options"]["solver_options"]["threads"] == 1
    report = _case.verify_output(cert_path.parent, _case.TrustStore(), case_dir=case)
    assert report.integrity_ok, report.problems
