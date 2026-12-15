"""Authentication, security headers, host check and log redaction of web services.

Shared by the gtopt GUI service (``guiservice/_security.py`` is an alias of
this module) and gtopt-stability's web service: one implementation.

Authentication
--------------
The GUI has a single shared access token (no user accounts):

* ``GTOPT_GUI_AUTH`` = ``auto`` (default) | ``on`` | ``off``.

  - ``auto``: authentication is required when the service listens on a
    non-loopback address (``GTOPT_GUI_HOST``) or when a token is set;
    a loopback-only service (the default ``127.0.0.1``) stays open, as
    before, for single-user local use.
  - ``on``: always required (e.g. on a shared multi-user host).
  - ``off``: never required (only behind an authenticating reverse proxy).

* ``GTOPT_GUI_AUTH_TOKEN``: the token.  When authentication is required
  and no token is set, :func:`resolve_auth_token` generates a random one
  at start-up and the launcher prints a login URL (``/?token=...``),
  like Jupyter.

A browser logs in once with ``/?token=<token>``: the token is checked,
an ``HttpOnly`` / ``SameSite=Strict`` session cookie is set and the
browser is redirected to the same page without the token.  Scripted
clients send ``Authorization: Bearer <token>`` (or ``X-GTOpt-Auth``).

CSRF: every state-changing request must also carry the ``X-GTOpt-GUI``
header (see ``app._request_guards``); browsers cannot add it cross-origin
without a CORS preflight, which this service never grants.
``GTOPT_GUI_CSRF`` = ``on`` (default) | ``off``.

Non-loopback binds: :func:`bind_policy_error` refuses to start a service
on a non-loopback address with authentication or CSRF protection turned
off, unless ``GTOPT_GUI_ALLOW_INSECURE=1`` (e.g. a trusted, authenticating
reverse proxy on another host).

Security headers
----------------
:func:`apply_security_headers` adds a Content-Security-Policy (scripts
only from this origin -- every library is vendored; images also from
the configured map tile servers; ``connect-src 'self'``; no framing), ``X-Content-Type-Options``,
``X-Frame-Options``, ``Referrer-Policy`` and ``Cache-Control: no-store``
on API responses.

Log redaction
-------------
:func:`redact` scrubs bearer tokens, ``token=`` / ``user_key=`` style
values and the configured secrets from log lines served by ``/api/logs``.
"""

from __future__ import annotations

import hashlib
import hmac
import ipaddress
import os
import re
import secrets
from collections.abc import Iterable, Mapping
from typing import Any
from urllib.parse import urlencode, urlsplit

AUTH_MODE_ENV = "GTOPT_GUI_AUTH"
AUTH_TOKEN_ENV = "GTOPT_GUI_AUTH_TOKEN"  # noqa: S105 - env var name
SECRET_KEY_ENV = "GTOPT_GUI_SECRET_KEY"  # noqa: S105 - env var name
COOKIE_SECURE_ENV = "GTOPT_GUI_COOKIE_SECURE"
CSRF_ENV = "GTOPT_GUI_CSRF"
ALLOW_INSECURE_ENV = "GTOPT_GUI_ALLOW_INSECURE"
AUTH_HEADER = "X-GTOpt-Auth"
SESSION_KEY = "gtopt_auth"

_AUTH_MODES = frozenset({"auto", "on", "off"})
_TRUE = frozenset({"1", "true", "yes", "on"})


#: The bundled UI uses inline event handlers (``onclick=``), so scripts
#: keep ``'unsafe-inline'``; the policy still blocks scripts from any
#: other origin (every library is vendored under ``static/vendor``),
#: plugins, framing and requests to other hosts.  Images may also come
#: from the configured map tile servers (:func:`content_security_policy`).
def content_security_policy(img_origins: Iterable[str] = ()) -> str:
    """The CSP header value; *img_origins* are extra ``img-src`` origins
    (the base-map tile servers of the map view)."""
    img = " ".join(["'self'", "data:", "blob:", *img_origins])
    return "; ".join(
        [
            "default-src 'self'",
            "script-src 'self' 'unsafe-inline'",
            "style-src 'self' 'unsafe-inline'",
            f"img-src {img}",
            "font-src 'self' data:",
            "connect-src 'self'",
            "object-src 'none'",
            "base-uri 'self'",
            "form-action 'self'",
            "frame-ancestors 'none'",
        ]
    )


CONTENT_SECURITY_POLICY = content_security_policy()

SECURITY_HEADERS: dict[str, str] = {
    "Content-Security-Policy": CONTENT_SECURITY_POLICY,
    "X-Content-Type-Options": "nosniff",
    "X-Frame-Options": "DENY",
    "Referrer-Policy": "no-referrer",
}


def is_loopback_host(host: str | None) -> bool:
    """Return True when *host* (a hostname or IP literal) is loopback."""
    if not host:
        return False
    h = host.strip().lower()
    if h.startswith("[") and h.endswith("]"):
        h = h[1:-1]
    if h == "localhost":
        return True
    try:
        return ipaddress.ip_address(h).is_loopback
    except ValueError:
        return False


def auth_mode(environ: Mapping[str, str] | None = None) -> str:
    """Return the validated ``GTOPT_GUI_AUTH`` mode (``auto`` by default)."""
    env = os.environ if environ is None else environ
    mode = env.get(AUTH_MODE_ENV, "auto").strip().lower() or "auto"
    if mode not in _AUTH_MODES:
        raise ValueError(
            f"{AUTH_MODE_ENV}={mode!r} is invalid; use one of {sorted(_AUTH_MODES)}"
        )
    return mode


def csrf_required(environ: Mapping[str, str] | None = None) -> bool:
    """``GTOPT_GUI_CSRF``: ``on`` (default) or ``off``."""
    env = os.environ if environ is None else environ
    mode = env.get(CSRF_ENV, "on").strip().lower() or "on"
    if mode not in ("on", "off"):
        raise ValueError(f"{CSRF_ENV}={mode!r} is invalid; use 'on' or 'off'")
    return mode == "on"


def bind_policy_error(
    host: str, environ: Mapping[str, str] | None = None
) -> str | None:
    """Why a service on *host* must not start (``None``: it may).

    A non-loopback bind needs authentication and CSRF protection;
    ``GTOPT_GUI_ALLOW_INSECURE=1`` lifts the rule.
    """
    env = os.environ if environ is None else environ
    if (
        is_loopback_host(host)
        or env.get(ALLOW_INSECURE_ENV, "").strip().lower() in _TRUE
    ):
        return None
    off = []
    if auth_mode(env) == "off":
        off.append(f"{AUTH_MODE_ENV}=off")
    if not csrf_required(env):
        off.append(f"{CSRF_ENV}=off")
    if not off:
        return None
    return (
        f"refusing to serve non-loopback host '{host}' with {' and '.join(off)}: "
        f"bind to 127.0.0.1 behind the proxy, or set {ALLOW_INSECURE_ENV}=1 if "
        "a trusted reverse proxy authenticates every request"
    )


def resolve_auth_token(
    host: str, environ: Mapping[str, str] | None = None
) -> tuple[str | None, bool]:
    """Return ``(token, generated)`` for a service bound to *host*.

    ``token`` is ``None`` when no authentication is required.
    """
    env = os.environ if environ is None else environ
    mode = auth_mode(env)
    if mode == "off":
        return None, False
    token = env.get(AUTH_TOKEN_ENV, "").strip()
    if token:
        return token, False
    if mode == "on" or not is_loopback_host(host):
        return secrets.token_urlsafe(32), True
    return None, False


def token_digest(token: str) -> str:
    """Session marker for *token* (the token itself never goes in a cookie)."""
    return hashlib.sha256(b"gtopt-gui-session:" + token.encode()).hexdigest()


def token_matches(presented: str | None, expected: str) -> bool:
    """Constant-time token comparison."""
    if not presented:
        return False
    return hmac.compare_digest(presented.encode(), expected.encode())


def presented_bearer(headers: Any) -> str:
    """Token presented in ``X-GTOpt-Auth`` or ``Authorization: Bearer``."""
    token = headers.get(AUTH_HEADER, "")
    if token:
        return token.strip()
    auth = headers.get("Authorization", "")
    if auth.lower().startswith("bearer "):
        return auth[7:].strip()
    return ""


def login_url(host: str, port: int, token: str) -> str:
    """URL that logs a browser in (printed by the launcher)."""
    shown = "localhost" if host in ("", "0.0.0.0", "::") else host  # noqa: S104
    if ":" in shown and not shown.startswith("["):
        shown = f"[{shown}]"
    return f"http://{shown}:{port}/?{urlencode({'token': token})}"


def without_token_query(path: str, args: Iterable[tuple[str, str]]) -> str:
    """*path* plus every query argument except ``token``.

    The result is always a same-origin, root-relative path: leading
    slashes and backslashes collapse to one ``/``, so a request path such
    as ``//evil.example/`` cannot turn the post-login redirect into a
    protocol-relative URL to another host (CodeQL py/url-redirection).
    """
    safe_path = "/" + path.lstrip("/\\")
    kept = [(k, v) for k, v in args if k != "token"]
    return f"{safe_path}?{urlencode(kept)}" if kept else safe_path


def cookie_secure(environ: Mapping[str, str] | None = None) -> bool:
    """``Secure`` session cookies (set when served over TLS)."""
    env = os.environ if environ is None else environ
    return env.get(COOKIE_SECURE_ENV, "").strip().lower() in _TRUE


def secret_key(environ: Mapping[str, str] | None = None) -> bytes:
    """Flask session key: ``GTOPT_GUI_SECRET_KEY`` or a random per-process key.

    Set the variable when several worker processes must accept the same
    session cookie.
    """
    env = os.environ if environ is None else environ
    raw = env.get(SECRET_KEY_ENV, "")
    return raw.encode() if raw else secrets.token_bytes(32)


def apply_security_headers(
    response: Any, path: str, img_origins: Iterable[str] = ()
) -> Any:
    """Add the security headers (and ``no-store`` on ``/api/``) to *response*.

    *img_origins* widen the CSP ``img-src`` (map tile servers).
    """
    headers = dict(SECURITY_HEADERS)
    origins = list(img_origins)
    if origins:
        headers["Content-Security-Policy"] = content_security_policy(origins)
    for name, value in headers.items():
        response.headers.setdefault(name, value)
    if path.startswith("/api/"):
        response.headers["Cache-Control"] = "no-store"
    return response


_SECRET_PATTERNS = (
    re.compile(r"(?i)(bearer\s+)[A-Za-z0-9._~+/=-]+"),
    re.compile(
        r"(?i)\b((?:auth_?)?token|user_key|api_key|apikey|password|secret)"
        r"(\s*[=:]\s*)[^\s&,;\"']+"
    ),
)


def redact(text: str, secrets_: Iterable[str] = ()) -> str:
    """Scrub credentials (and the literal *secrets_*) out of *text*."""
    for value in secrets_:
        if value and len(value) >= 4:
            text = text.replace(value, "***")
    text = _SECRET_PATTERNS[0].sub(r"\1***", text)
    return _SECRET_PATTERNS[1].sub(r"\1\2***", text)


# ---------------------------------------------------------------------------
# Host header (DNS-rebinding guard)
# ---------------------------------------------------------------------------

LOOPBACK_NAMES = frozenset({"localhost", "127.0.0.1", "::1"})
WILDCARD_BIND_HOSTS = frozenset({"", "0.0.0.0", "::"})  # noqa: S104 - detection only


def host_allowed(
    host_header: str | None,
    *,
    service_port: int | None = None,
    allowed_hosts: str = "",
    bind_host: str = "",
) -> bool:
    """Return True when *host_header* names this service (pure).

    Accepted: ``localhost`` / ``127.0.0.1`` / ``[::1]`` with no port or
    *service_port* (any port when it is None); *bind_host* when it is a
    concrete address; and every ``host`` / ``host:port`` of the
    comma-separated *allowed_hosts*.  Shared by the GUI service and
    gtopt-stability's web service.
    """
    if not host_header:
        return False
    try:
        parts = urlsplit(f"//{host_header.strip()}")
        host = (parts.hostname or "").lower()
        port = parts.port
    except ValueError:
        return False
    if not host:
        return False
    if host in LOOPBACK_NAMES:
        return port is None or service_port is None or port == service_port
    allowed = {
        item.strip().lower() for item in allowed_hosts.split(",") if item.strip()
    }
    bind = bind_host.strip().lower()
    if bind not in WILDCARD_BIND_HOSTS:
        allowed.add(bind)
    netloc_host = f"[{host}]" if ":" in host else host
    host_port = f"{netloc_host}:{port}" if port is not None else netloc_host
    return bool({host, netloc_host, host_port} & allowed)
