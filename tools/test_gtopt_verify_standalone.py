# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cross-check the published certification test vectors.

Three independent verifiers must agree with ``expected.json`` on every
vector, tampered ones included:

* ``tools/gtopt_verify_standalone.py`` (stdlib + PyNaCl/cryptography),
* gtopt's own Python verifier (``gtopt-case verify``),
* the stock tools ``sha256sum -c`` and ``minisign -V`` (when installed;
  skipped cleanly otherwise).

The vectors are also regenerated and compared byte for byte, so the
committed fixtures always match ``tools/make_certification_vectors.py``.
"""

from __future__ import annotations

import importlib.util
import json
import shutil
import subprocess
import sys
from pathlib import Path
from types import ModuleType
from typing import Any

import pytest

ROOT = Path(__file__).resolve().parents[1]
FIXTURES = ROOT / "test" / "fixtures" / "certification"


def _load(name: str) -> ModuleType:
    spec = importlib.util.spec_from_file_location(name, ROOT / "tools" / f"{name}.py")
    assert spec and spec.loader
    mod = importlib.util.module_from_spec(spec)
    sys.modules[name] = mod
    spec.loader.exec_module(mod)
    return mod


standalone = _load("gtopt_verify_standalone")
EXPECTED: dict[str, Any] = json.loads(
    (FIXTURES / "expected.json").read_text(encoding="utf-8")
)
VECTORS = sorted(EXPECTED["vectors"])


def _vector_path(name: str) -> Path:
    base = FIXTURES / "vectors" / name
    return base / "output" if EXPECTED["vectors"][name]["kind"] == "output" else base


@pytest.mark.parametrize("name", VECTORS)
def test_standalone_matches_expected(name: str) -> None:
    exp = EXPECTED["vectors"][name]
    r = standalone.verify(_vector_path(name), FIXTURES / "trust", None, EXPECTED["now"])
    assert r["kind"] == exp["kind"]
    assert (r["integrity_ok"], r["trusted"]) == (exp["integrity_ok"], exp["trusted"]), (
        name,
        r["problems"],
        r["signature"],
    )


@pytest.mark.parametrize("name", VECTORS)
def test_gtopt_verifier_matches_expected(name: str) -> None:
    from gtopt_check_fingerprint import _case  # pylint: disable=import-outside-toplevel

    exp = EXPECTED["vectors"][name]
    trust = _case.load_trust(FIXTURES / "trust", "UNUSED", "/nonexistent")
    path = _vector_path(name)
    if exp["kind"] == "case":
        r = _case.verify_credential(
            _case.resolve_credential_path(path), trust, now=EXPECTED["now"]
        )
        got = (r.integrity_ok, r.trusted)
        why = r.all_problems
    elif exp["kind"] == "install":
        from gtopt_check_fingerprint import _install  # pylint: disable=import-outside-toplevel

        ir = _install.verify_install(path, trust)
        got = (ir.integrity_ok, ir.trusted)
        why = ir.problems + [ir.sig.problem]
    else:
        o = _case.verify_output(path, trust)
        got = (o.integrity_ok, o.trusted)
        why = o.problems + o.signature_problems
    assert got == (exp["integrity_ok"], exp["trusted"]), (name, why)


def test_standalone_cli(capsys: Any) -> None:
    trust = str(FIXTURES / "trust")
    now = ["--now", EXPECTED["now"]]
    ok = _vector_path("case_signed")
    assert standalone.main([str(ok), "--trust-dir", trust, "--strict", *now]) == 0
    assert "OK:" in capsys.readouterr().out
    run = _vector_path("output_run_key")
    assert standalone.main([str(run), "--trust-dir", trust, *now]) == 0
    assert standalone.main([str(run), "--trust-dir", trust, "--strict", *now]) == 1
    bad = _vector_path("case_tampered_table")
    assert standalone.main([str(bad), "--trust-dir", trust, "--json", *now]) == 1
    capsys.readouterr()
    assert standalone.main([str(FIXTURES / "keys")]) == 2
    assert "ERROR" in capsys.readouterr().out


def test_standalone_jcs_and_numbers() -> None:
    from gtopt_shared import jcs  # pylint: disable=import-outside-toplevel

    doc = {
        "€": 1,
        "\U0001f600": 2.5,
        "דּ": [True, None, "a\nb\u0001"],
        "1": 1e21,
        "x": 1e-7,
        "y": 0.000001,
    }
    assert standalone.jcs(doc).encode() == jcs.canonicalize(doc)
    for v in (0.0, -0.0, 1.0, 0.1, 1e20, 1e21, 5e-324, 333333333.3333333):
        assert standalone.es_number(v) == jcs.es_number(v)


def test_vectors_reproducible(tmp_path: Path) -> None:
    gen = _load("make_certification_vectors")
    gen.generate(tmp_path / "v")
    for f in sorted((tmp_path / "v").rglob("*")):
        if f.is_file():
            rel = f.relative_to(tmp_path / "v")
            committed = FIXTURES / rel
            assert committed.is_file(), f"{rel} missing: rerun the generator"
            assert committed.read_bytes() == f.read_bytes(), f"{rel} differs"


@pytest.mark.skipif(shutil.which("sha256sum") is None, reason="no sha256sum")
@pytest.mark.parametrize(
    "name",
    [
        "case_signed",
        "output_signed",
        "case_tampered_table",
        "install_signed",
        "install_tampered_plugin",
    ],
)
def test_stock_sha256sum(name: str) -> None:
    path = _vector_path(name)
    install = EXPECTED["vectors"][name]["kind"] == "install"
    res = subprocess.run(
        [
            "sha256sum",
            "--quiet",
            "-c",
            "share/gtopt/install-SHA256SUMS" if install else "SHA256SUMS",
        ],
        cwd=path,
        capture_output=True,
        text=True,
        check=False,
    )
    assert (res.returncode == 0) == EXPECTED["vectors"][name]["integrity_ok"], (
        res.stdout
    )


@pytest.mark.skipif(shutil.which("minisign") is None, reason="no minisign")
@pytest.mark.parametrize(
    "name,file",
    [
        ("case_signed", "gtopt_case.cred.json"),
        ("case_signed", "SHA256SUMS"),
        ("output_signed", "gtopt_output.cert.json"),
        ("install_signed", "share/gtopt/install-manifest.json"),
        ("case_tampered_credential", "gtopt_case.cred.json"),
    ],
)
def test_stock_minisign(name: str, file: str) -> None:
    res = subprocess.run(
        [
            "minisign",
            "-V",
            "-q",
            "-p",
            str(FIXTURES / "trust" / "org.pub"),
            "-m",
            str(_vector_path(name) / file),
        ],
        capture_output=True,
        text=True,
        check=False,
    )
    tampered = name == "case_tampered_credential"
    assert (res.returncode == 0) == (not tampered), res.stdout + res.stderr
