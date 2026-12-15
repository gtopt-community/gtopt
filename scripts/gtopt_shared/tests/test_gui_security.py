# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_shared.gui_security: auth, headers, host check, redaction.

The module is shared by guiservice (``guiservice/_security.py`` is an
alias of it) and gtopt-stability's web service; these tests cover it
without Flask.
"""

from __future__ import annotations

from typing import Any

import pytest

from gtopt_shared import gui_security as sec


class _Response:
    def __init__(self) -> None:
        self.headers: dict[str, str] = {"X-Frame-Options": "SAMEORIGIN"}


@pytest.mark.parametrize(
    ("host", "expected"),
    [
        (None, False),
        ("", False),
        ("localhost", True),
        (" LOCALHOST ", True),
        ("127.0.0.1", True),
        ("127.1.2.3", True),
        ("[::1]", True),
        ("::1", True),
        ("10.0.0.1", False),
        ("example.com", False),
    ],
)
def test_is_loopback_host(host: str | None, expected: bool) -> None:
    assert sec.is_loopback_host(host) is expected


def test_auth_mode_and_csrf() -> None:
    assert sec.auth_mode({}) == "auto"
    assert sec.auth_mode({sec.AUTH_MODE_ENV: " ON "}) == "on"
    assert sec.auth_mode({sec.AUTH_MODE_ENV: ""}) == "auto"
    with pytest.raises(ValueError, match="invalid"):
        sec.auth_mode({sec.AUTH_MODE_ENV: "maybe"})
    assert sec.csrf_required({}) is True
    assert sec.csrf_required({sec.CSRF_ENV: "off"}) is False
    assert sec.csrf_required({sec.CSRF_ENV: ""}) is True
    with pytest.raises(ValueError, match="invalid"):
        sec.csrf_required({sec.CSRF_ENV: "x"})


def test_env_defaults_from_os(monkeypatch: pytest.MonkeyPatch) -> None:
    for name in (
        sec.AUTH_MODE_ENV,
        sec.CSRF_ENV,
        sec.COOKIE_SECURE_ENV,
        sec.SECRET_KEY_ENV,
    ):
        monkeypatch.delenv(name, raising=False)
    monkeypatch.delenv(sec.AUTH_TOKEN_ENV, raising=False)
    monkeypatch.delenv(sec.ALLOW_INSECURE_ENV, raising=False)
    assert sec.auth_mode() == "auto"
    assert sec.csrf_required() is True
    assert sec.cookie_secure() is False
    assert len(sec.secret_key()) == 32
    assert sec.bind_policy_error("127.0.0.1") is None
    assert sec.resolve_auth_token("127.0.0.1") == (None, False)


def test_bind_policy_error() -> None:
    assert sec.bind_policy_error("127.0.0.1", {sec.AUTH_MODE_ENV: "off"}) is None
    assert sec.bind_policy_error("0.0.0.0", {}) is None
    msg = sec.bind_policy_error(
        "0.0.0.0", {sec.AUTH_MODE_ENV: "off", sec.CSRF_ENV: "off"}
    )
    assert msg is not None
    assert "GTOPT_GUI_AUTH=off and GTOPT_GUI_CSRF=off" in msg
    assert (
        sec.bind_policy_error(
            "0.0.0.0", {sec.CSRF_ENV: "off", sec.ALLOW_INSECURE_ENV: "yes"}
        )
        is None
    )


def test_resolve_auth_token() -> None:
    assert sec.resolve_auth_token("0.0.0.0", {sec.AUTH_MODE_ENV: "off"}) == (
        None,
        False,
    )
    assert sec.resolve_auth_token("0.0.0.0", {sec.AUTH_TOKEN_ENV: " t0k "}) == (
        "t0k",
        False,
    )
    token, generated = sec.resolve_auth_token("0.0.0.0", {})
    assert generated
    assert token
    token, generated = sec.resolve_auth_token("127.0.0.1", {sec.AUTH_MODE_ENV: "on"})
    assert generated
    assert token
    assert sec.resolve_auth_token("127.0.0.1", {}) == (None, False)


def test_tokens() -> None:
    assert sec.token_digest("a") == sec.token_digest("a") != sec.token_digest("b")
    assert sec.token_matches("abc", "abc")
    assert not sec.token_matches("abd", "abc")
    assert not sec.token_matches(None, "abc")
    assert not sec.token_matches("", "abc")
    assert sec.presented_bearer({sec.AUTH_HEADER: " x "}) == "x"
    assert sec.presented_bearer({"Authorization": "Bearer  y"}) == "y"
    assert sec.presented_bearer({"Authorization": "Basic z"}) == ""
    assert sec.presented_bearer({}) == ""


def test_urls() -> None:
    assert sec.login_url("0.0.0.0", 5001, "a b") == "http://localhost:5001/?token=a+b"
    assert sec.login_url("::1", 1, "t") == "http://[::1]:1/?token=t"
    assert sec.login_url("[::1]", 1, "t") == "http://[::1]:1/?token=t"
    assert sec.login_url("h", 2, "t") == "http://h:2/?token=t"
    assert sec.without_token_query("/p", [("token", "x"), ("a", "1")]) == "/p?a=1"
    assert (
        sec.without_token_query("//evil.example/", [("token", "x")]) == "/evil.example/"
    )
    assert sec.without_token_query("\\\\x", []) == "/x"


def test_cookie_and_secret() -> None:
    assert sec.cookie_secure({sec.COOKIE_SECURE_ENV: "TRUE"}) is True
    assert sec.cookie_secure({}) is False
    assert sec.secret_key({sec.SECRET_KEY_ENV: "k"}) == b"k"
    assert sec.secret_key({}) != sec.secret_key({})


def test_security_headers() -> None:
    r: Any = sec.apply_security_headers(_Response(), "/api/x")
    assert r.headers["X-Frame-Options"] == "SAMEORIGIN"  # kept
    assert r.headers["Cache-Control"] == "no-store"
    assert r.headers["Content-Security-Policy"] == sec.CONTENT_SECURITY_POLICY
    r = sec.apply_security_headers(_Response(), "/", ["https://tiles.example"])
    assert "Cache-Control" not in r.headers
    assert (
        "img-src 'self' data: blob: https://tiles.example"
        in r.headers["Content-Security-Policy"]
    )


def test_redact() -> None:
    text = "Authorization: Bearer abc.def token=xyz user_key: 1234 secretvalue"
    out = sec.redact(text, ["secretvalue", "abc"])
    assert "abc.def" not in out
    assert "xyz" not in out
    assert "1234" not in out
    assert "secretvalue" not in out
    assert sec.redact("keep abc", ["abc"]) == "keep abc"  # too short to scrub


@pytest.mark.parametrize(
    ("header", "kwargs", "expected"),
    [
        (None, {}, False),
        ("", {}, False),
        ("localhost", {}, True),
        ("localhost:5001", {"service_port": 5001}, True),
        ("localhost:5002", {"service_port": 5001}, False),
        ("127.0.0.1:9", {}, True),
        ("[::1]:5001", {"service_port": 5001}, True),
        ("evil.example", {}, False),
        ("evil.example", {"allowed_hosts": " Evil.Example , other"}, True),
        ("gui.lan:8080", {"allowed_hosts": "gui.lan:8080"}, True),
        ("gui.lan:8081", {"allowed_hosts": "gui.lan:8080"}, False),
        ("10.0.0.5:5001", {"bind_host": "10.0.0.5"}, True),
        ("10.0.0.5", {"bind_host": "0.0.0.0"}, False),
        ("[fe80::1]:1", {"allowed_hosts": "[fe80::1]"}, True),
        ("host:notaport", {}, False),
        (":5001", {}, False),
    ],
)
def test_host_allowed(
    header: str | None, kwargs: dict[str, Any], expected: bool
) -> None:
    assert sec.host_allowed(header, **kwargs) is expected


def test_guiservice_alias_is_the_same_module() -> None:
    gui = pytest.importorskip("guiservice._security")
    assert gui is sec
