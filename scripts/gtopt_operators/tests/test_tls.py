# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for :mod:`gtopt_operators.tls`."""

from __future__ import annotations

import argparse
import os
import ssl
from pathlib import Path
from urllib.error import URLError

import certifi
import pytest

from gtopt_operators import tls


def test_default_verifies() -> None:
    assert tls.tls_verify({}) is True


def test_ca_bundle_env_used(tmp_path: Path) -> None:
    ca = tmp_path / "custom.pem"
    ca.write_text("PEM", encoding="ascii")
    assert tls.tls_verify({tls.ENV_CA_BUNDLE: f" {ca} "}) == str(ca)


def test_ca_bundle_directory_accepted(tmp_path: Path) -> None:
    assert tls.tls_verify({tls.ENV_CA_BUNDLE: str(tmp_path)}) == str(tmp_path)


def test_missing_ca_bundle_fails_loudly(tmp_path: Path) -> None:
    missing = tmp_path / "nope.pem"
    with pytest.raises(tls.TlsConfigError, match="does not exist"):
        tls.tls_verify({tls.ENV_CA_BUNDLE: str(missing)})


def test_explicit_ca_bundle_beats_env(tmp_path: Path) -> None:
    a = tmp_path / "a.pem"
    b = tmp_path / "b.pem"
    a.write_text("A", encoding="ascii")
    b.write_text("B", encoding="ascii")
    env = {tls.ENV_CA_BUNDLE: str(a)}
    assert tls.tls_verify(env, ca_bundle=b) == str(b)
    # Blank explicit value falls through to the environment.
    assert tls.tls_verify(env, ca_bundle="  ") == str(a)


@pytest.mark.parametrize("value", ["1", "true", "YES", " on "])
def test_insecure_env_is_refused(value: str, tmp_path: Path) -> None:
    ca = tmp_path / "ca.pem"
    ca.write_text("PEM", encoding="ascii")
    env = {tls.ENV_INSECURE: value, tls.ENV_CA_BUNDLE: str(ca)}
    with pytest.raises(tls.TlsConfigError, match="no longer supported"):
        tls.tls_verify(env)


@pytest.mark.parametrize("value", ["", "0", "no", "false"])
def test_insecure_env_other_values_keep_verification(value: str) -> None:
    assert tls.tls_verify({tls.ENV_INSECURE: value}) is True


def test_require_verification() -> None:
    assert tls.require_verification(True) is True
    assert tls.require_verification("/x.pem") == "/x.pem"
    with pytest.raises(tls.TlsConfigError, match="CA_BUNDLE"):
        tls.require_verification(False)


def test_ca_bundle_argument_and_apply(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    # setenv (not delenv) so monkeypatch restores what apply_ca_bundle sets.
    monkeypatch.setenv(tls.ENV_CA_BUNDLE, "")
    parser = argparse.ArgumentParser()
    tls.add_ca_bundle_argument(parser)
    assert parser.parse_args([]).ca_bundle is None
    tls.apply_ca_bundle(None)
    tls.apply_ca_bundle(" ")
    assert not os.environ[tls.ENV_CA_BUNDLE]
    ca = tmp_path / "ca.pem"
    ca.write_text("PEM", encoding="ascii")
    args = parser.parse_args(["--ca-bundle", str(ca)])
    tls.apply_ca_bundle(args.ca_bundle)
    assert os.environ[tls.ENV_CA_BUNDLE] == str(ca)
    assert tls.tls_verify() == str(ca)
    with pytest.raises(tls.TlsConfigError, match="--ca-bundle"):
        tls.apply_ca_bundle(tmp_path / "missing.pem")


def test_extra_intermediates_build_cached_bundle(tmp_path: Path) -> None:
    pem = tmp_path / "inter.pem"
    pem.write_bytes(b"-----BEGIN CERTIFICATE-----\nAAAA\n-----END CERTIFICATE-----\n")
    env = {"XDG_CACHE_HOME": str(tmp_path / "cache")}
    out = tls.tls_verify(env, extra_intermediates=[pem])
    assert isinstance(out, str)
    path = Path(out)
    assert path.parent == tmp_path / "cache" / "gtopt" / "tls"
    blob = path.read_bytes()
    assert blob.startswith(Path(certifi.where()).read_bytes())
    assert blob.endswith(pem.read_bytes())
    mtime = path.stat().st_mtime_ns
    # Same content -> same file, not rewritten.
    assert tls.tls_verify(env, extra_intermediates=[pem]) == out
    assert path.stat().st_mtime_ns == mtime
    # No temp leftovers.
    assert [p.name for p in path.parent.iterdir()] == [path.name]


def test_bundle_rewritten_when_corrupted(tmp_path: Path) -> None:
    pem = tmp_path / "inter.pem"
    pem.write_bytes(b"PEM")
    env = {"XDG_CACHE_HOME": str(tmp_path)}
    out = Path(tls.bundle_with_intermediates([pem], env))
    out.write_bytes(b"garbage")
    assert Path(tls.bundle_with_intermediates([pem], env)) == out
    assert out.read_bytes().endswith(b"PEM")


def test_bundle_default_cache_dir_uses_home(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    monkeypatch.setenv("HOME", str(tmp_path))
    monkeypatch.delenv("XDG_CACHE_HOME", raising=False)
    pem = tmp_path / "inter.pem"
    pem.write_bytes(b"PEM")
    out = Path(tls.bundle_with_intermediates([pem]))
    assert out.parent == tmp_path / ".cache" / "gtopt" / "tls"


def test_bundle_write_failure_cleans_temp(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    pem = tmp_path / "inter.pem"
    pem.write_bytes(b"PEM")

    def _boom(_src: str, _dst: object) -> None:
        raise OSError("disk full")

    monkeypatch.setattr(tls.os, "replace", _boom)
    env = {"XDG_CACHE_HOME": str(tmp_path / "c")}
    with pytest.raises(OSError, match="disk full"):
        tls.bundle_with_intermediates([pem], env)
    assert not list((tmp_path / "c" / "gtopt" / "tls").iterdir())


def test_shipped_cen_intermediate_is_a_pem_certificate() -> None:
    from gtopt_shared.resources import package_data_file

    pem = package_data_file(
        "gtopt_operators", "cen", "certs", "rapidssl_tls_rsa_ca_g1.pem"
    )
    text = pem.read_text(encoding="ascii")
    assert text.startswith("-----BEGIN CERTIFICATE-----")
    assert text.rstrip().endswith("-----END CERTIFICATE-----")


# ---------------------------------------------------------------------------
# ssl_context / raise_if_tls_failure (urllib clients)
# ---------------------------------------------------------------------------


def test_ssl_context_default_adds_certifi_to_system_store() -> None:
    ctx = tls.ssl_context({})
    assert ctx.verify_mode == ssl.CERT_REQUIRED and ctx.check_hostname
    n_certifi = len(ssl.create_default_context(cafile=certifi.where()).get_ca_certs())
    assert len(ctx.get_ca_certs()) >= n_certifi > 0


def test_ssl_context_bundle_file_and_dir(tmp_path: Path) -> None:
    pem = Path(certifi.where())
    ctx = tls.ssl_context({tls.ENV_CA_BUNDLE: str(pem)})
    assert ctx.verify_mode == ssl.CERT_REQUIRED
    assert len(ctx.get_ca_certs()) > 0
    ctx = tls.ssl_context({}, ca_bundle=tmp_path)  # c_rehash directory
    assert ctx.verify_mode == ssl.CERT_REQUIRED
    with pytest.raises(tls.TlsConfigError, match="does not exist"):
        tls.ssl_context({}, ca_bundle=tmp_path / "missing.pem")
    with pytest.raises(tls.TlsConfigError):
        tls.ssl_context({tls.ENV_INSECURE: "1"})


def test_raise_if_tls_failure_finds_wrapped_cause() -> None:
    inner = ssl.SSLCertVerificationError(1, "unable to get local issuer")
    # urllib: URLError(reason=SSLError)
    with pytest.raises(tls.TlsVerificationError, match="api.example") as ei:
        tls.raise_if_tls_failure(
            URLError(inner), "https://api.example/x?user_key=SECRET"
        )
    assert "SECRET" not in str(ei.value) and tls.ENV_CA_BUNDLE in str(ei.value)

    # urllib3 / requests style: reason and args nesting, plus a chain.
    class Wrapper(Exception):
        def __init__(self, reason: BaseException) -> None:
            super().__init__("wrapped")
            self.reason = reason

    outer = ConnectionError(Wrapper(OSError(inner)))
    with pytest.raises(tls.TlsVerificationError):
        tls.raise_if_tls_failure(outer, "https://h/")
    try:
        try:
            raise inner
        except ssl.SSLError as exc:
            raise RuntimeError("boom") from exc
    except RuntimeError as chained:
        with pytest.raises(tls.TlsVerificationError, match="for h:"):
            tls.raise_if_tls_failure(chained, "https://h/")


def test_raise_if_tls_failure_ignores_other_errors() -> None:
    loop = OSError("refused")
    loop.__context__ = OSError(loop)  # self-referencing chain terminates
    tls.raise_if_tls_failure(loop, "https://h/")
    tls.raise_if_tls_failure(URLError("timed out"), "not a url")


def test_raise_if_tls_failure_plain_ssl_error_without_reason() -> None:
    with pytest.raises(tls.TlsVerificationError, match="for \\?:"):
        tls.raise_if_tls_failure(ssl.SSLError(), "")
