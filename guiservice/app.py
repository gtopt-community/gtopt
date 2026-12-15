"""
GTOpt GUI Service - Web application for creating, editing, and visualizing
GTOpt optimization cases.

This module provides the Flask application with REST API endpoints for
case management and a browser-based GUI for interactive case creation.
"""

import hmac
import io
import json
import logging
import os
import re
import signal
import sys
import tempfile
import threading
import uuid
import zipfile
from base64 import b64decode
from collections import deque
from typing import Any, cast
from urllib.parse import urlsplit

import pandas as pd
import requests as http_requests
from flask import (
    Flask,
    jsonify,
    redirect,
    render_template,
    request,
    send_file,
    session,
)

# Optional: gtopt_diagram may not be installed; guiservice works without it
# but the /api/diagram/topology endpoint will return a 503.
# The module-level import with try/except is preferred over deferred imports
# so that the optional dependency is resolved once at startup.
try:
    _scripts_dir = os.path.join(os.path.dirname(os.path.dirname(__file__)), "scripts")
    if _scripts_dir not in sys.path:
        sys.path.insert(0, _scripts_dir)
    from gtopt_diagram import FilterOptions as _FilterOptions
    from gtopt_diagram import TopologyBuilder as _TopologyBuilder
    from gtopt_diagram import model_to_reactflow as _model_to_reactflow
    from gtopt_diagram import model_to_visjs as _model_to_visjs

    _DIAGRAM_AVAILABLE = True
except ImportError:
    _FilterOptions = None
    _TopologyBuilder = None
    _model_to_visjs = None
    _model_to_reactflow = None
    _DIAGRAM_AVAILABLE = False

# ── Module split: schemas + zip helpers live in sibling modules ────────────
# Re-exported here so existing call sites (`from guiservice.app import
# OPTIONS_SCHEMA`, `from guiservice.app import _build_case_json`, …)
# keep working unchanged.
#
# We support TWO call patterns:
#   1. ``from guiservice.app import …`` (tests, ``gtopt_results_summary``)
#      — ``guiservice/`` is a package on ``sys.path``'s parent;
#      ``guiservice._schemas`` resolves cleanly.
#   2. ``python -u app.py`` from ``cwd=guiservice/`` (the
#      ``gtopt_gui`` launcher path) — only the script's own directory
#      is on ``sys.path``, so ``guiservice._schemas`` is NOT
#      discoverable.  Fall back to the bare module names which DO
#      resolve in that mode.
# pylint: disable=unused-import,wrong-import-position
try:
    from guiservice import _job_keys as job_keys
    from guiservice import _security as security
    from guiservice._schemas import (  # noqa: F401
        ELEMENT_SCHEMAS,
        ELEMENT_TO_ARRAY_KEY,
        OPTIONS_SCHEMA,
    )
    from guiservice import _geo as geo
    from guiservice._map_routes import bp as map_blueprint
    from guiservice._zip_helpers import (  # noqa: F401
        NoCaseJsonError,
        UploadLimitError,
        _build_case_json,
        _build_zip,
        _df_to_rows,
        _parse_results_zip,
        _parse_uploaded_zip,
        _sanitize_value,
        unmapped_system_arrays,
    )
except ImportError:
    # Script-mode import (cwd inside guiservice/ — gtopt_gui launcher).
    import _job_keys as job_keys  # type: ignore[no-redef]
    import _security as security  # type: ignore[no-redef]
    from _schemas import (  # type: ignore[no-redef]  # noqa: F401
        ELEMENT_SCHEMAS,
        ELEMENT_TO_ARRAY_KEY,
        OPTIONS_SCHEMA,
    )
    import _geo as geo  # type: ignore[no-redef]
    from _map_routes import bp as map_blueprint  # type: ignore[no-redef]
    from _zip_helpers import (  # type: ignore[no-redef]  # noqa: F401
        NoCaseJsonError,
        UploadLimitError,
        _build_case_json,
        _build_zip,
        _df_to_rows,
        _parse_results_zip,
        _parse_uploaded_zip,
        _sanitize_value,
        unmapped_system_arrays,
    )
# pylint: enable=unused-import,wrong-import-position

app = Flask(__name__)
app.register_blueprint(map_blueprint)
app.config["MAX_CONTENT_LENGTH"] = 100 * 1024 * 1024  # 100 MB
# Session cookie only carries the "authenticated" marker (see _security).
app.secret_key = security.secret_key()
app.config.update(
    SESSION_COOKIE_NAME="gtopt_gui_session",
    SESSION_COOKIE_HTTPONLY=True,
    SESSION_COOKIE_SAMESITE="Strict",
    SESSION_COOKIE_SECURE=security.cookie_secure(),
)
#: app.config key holding the access token resolved by main() (None = open).
AUTH_TOKEN_CONFIG = "GTOPT_GUI_AUTH_TOKEN_RESOLVED"  # noqa: S105 - config key

MAX_LOG_ENTRIES = 500
DEFAULT_LOG_LINES = 200
_recent_logs: deque[str] = deque(maxlen=MAX_LOG_ENTRIES)


class _RecentLogHandler(logging.Handler):
    """Keep recent logs in memory for GUI log viewer.

    Tracebacks are deliberately left out: ``/api/logs`` serves these lines
    to the browser, so exception details stay in the server-side log file
    (correlated through the ``error_id`` included in the message).
    """

    def emit(self, record):
        saved = (record.exc_info, record.exc_text, record.stack_info)
        record.exc_info, record.exc_text, record.stack_info = None, None, None
        try:
            # Served to the browser: never echo tokens / keys.
            _recent_logs.append(security.redact(self.format(record), _configured_secrets()))
        finally:
            record.exc_info, record.exc_text, record.stack_info = saved


def _configured_secrets() -> list[str]:
    """Secret values that must never appear in logs served to clients."""
    values = [
        os.environ.get(name, "")
        for name in (
            security.AUTH_TOKEN_ENV,
            "GTOPT_GUI_SHUTDOWN_TOKEN",
            "GTOPT_WEBSERVICE_API_TOKEN",
        )
    ]
    resolved = app.config.get(AUTH_TOKEN_CONFIG)
    if resolved:
        values.append(resolved)
    return [v for v in values if v]


def default_log_file() -> str:
    """Per-user log file: ``$XDG_STATE_HOME/gtopt/guiservice.log``.

    (default ``~/.local/state/gtopt/guiservice.log``; never a shared
    ``/tmp`` path).  ``GTOPT_GUI_LOG_FILE`` overrides it.
    """
    base = os.environ.get("XDG_STATE_HOME") or os.path.join(
        os.path.expanduser("~"), ".local", "state"
    )
    return os.path.join(base, "gtopt", "guiservice.log")


def _configure_logging():
    """Configure guiservice logging for file + in-memory viewing."""
    log_file = os.environ.get("GTOPT_GUI_LOG_FILE") or default_log_file()
    os.makedirs(os.path.dirname(log_file) or ".", mode=0o700, exist_ok=True)
    formatter = logging.Formatter("%(asctime)s [%(levelname)s] %(name)s: %(message)s")
    app.logger.setLevel(logging.INFO)

    if not any(isinstance(h, _RecentLogHandler) for h in app.logger.handlers):
        recent_handler = _RecentLogHandler()
        recent_handler.setFormatter(formatter)
        app.logger.addHandler(recent_handler)

    if not any(isinstance(h, logging.FileHandler) for h in app.logger.handlers):
        file_handler = logging.FileHandler(log_file)
        file_handler.setFormatter(formatter)
        app.logger.addHandler(file_handler)

    app.logger.info("guiservice logging initialized (log_file=%s)", log_file)


_configure_logging()


def _new_error_id() -> str:
    """Return a short random id correlating a client error with the server log."""
    return uuid.uuid4().hex[:12]


def _internal_error_response(
    log_message: str,
    *log_args: Any,
    public_message: str = "Unexpected internal error",
    status: int = 500,
):
    """Log the active exception server-side and return a generic JSON error.

    Must be called from inside an ``except`` block.  The client only gets
    ``public_message`` plus an ``error_id``; the exception text and the
    traceback go to the server log (never to the HTTP response), so internal
    details such as paths, hosts or stack traces are not exposed.
    """
    error_id = _new_error_id()
    app.logger.exception(log_message + " [error_id=%s]", *log_args, error_id)
    return (
        jsonify(
            {
                "error": f"{public_message} (error id: {error_id}; see server log)",
                "error_id": error_id,
            }
        ),
        status,
    )


def _check_failure(check: str) -> dict[str, str]:
    """Log a failed ``/api/check_server`` sub-check and return a generic entry."""
    error_id = _new_error_id()
    app.logger.warning(
        "check_server: %s check failed [error_id=%s]", check, error_id, exc_info=True
    )
    return {
        "status": "error",
        "error": f"{check} check failed (error id: {error_id}; see server log)",
        "error_id": error_id,
    }


# ---------------------------------------------------------------------------
# Security helpers
# ---------------------------------------------------------------------------

#: Default bind address of the GUI service (loopback only).
DEFAULT_HOST = "127.0.0.1"

#: Comma-separated extra hosts (``host`` or ``host:port``) that
#: ``POST /api/solve/config`` may point the webservice URL at.
ALLOWED_WEBSERVICE_HOSTS_ENV = "GTOPT_GUI_ALLOWED_WEBSERVICE_HOSTS"

#: Shared secret that authorises ``POST /api/shutdown`` from any client.
SHUTDOWN_TOKEN_ENV = "GTOPT_GUI_SHUTDOWN_TOKEN"  # noqa: S105 - env var name

#: Header the bundled UI sends with state-changing requests.  Browsers
#: cannot add it cross-origin without a CORS preflight (which this service
#: never grants), so it doubles as a CSRF guard.
GUI_REQUEST_HEADER = "X-GTOpt-GUI"

#: Token forwarded to the webservice (``Authorization: Bearer``).
WEBSERVICE_API_TOKEN_ENV = "GTOPT_WEBSERVICE_API_TOKEN"  # noqa: S105 - env var name

#: Comma-separated extra values (``host`` or ``host:port``) accepted in the
#: ``Host`` header besides loopback names (DNS-rebinding guard).
ALLOWED_HOSTS_ENV = "GTOPT_GUI_ALLOWED_HOSTS"

#: Port the GUI listens on; loopback ``Host`` headers must carry this port.
GUI_PORT_ENV = "GTOPT_GUI_PORT"

#: Default webservice URL when ``GTOPT_WEBSERVICE_URL`` is unset.
DEFAULT_WEBSERVICE_URL = "http://localhost:3000"

# Current webservice URL (env default, can be changed via the config API)
_webservice_url = os.environ.get("GTOPT_WEBSERVICE_URL", DEFAULT_WEBSERVICE_URL)

#: Methods that never change state and therefore skip the CSRF header check.
_SAFE_METHODS = frozenset({"GET", "HEAD", "OPTIONS"})


# Job tokens are opaque path segments: never allow '/', '..', '?', '#', '%'.
_JOB_TOKEN_RE = re.compile(r"^[A-Za-z0-9_-]{1,128}$")


is_loopback_host = security.is_loopback_host


def _allowed_webservice_hosts() -> set[str]:
    """Hosts (``host`` / ``host:port``, lower-case) allowed besides loopback.

    Includes the host of the operator-provided ``GTOPT_WEBSERVICE_URL`` so
    the UI can always switch back to the configured default.
    """
    allowed = {
        item.strip().lower()
        for item in os.environ.get(ALLOWED_WEBSERVICE_HOSTS_ENV, "").split(",")
        if item.strip()
    }
    env_url = os.environ.get("GTOPT_WEBSERVICE_URL", "")
    if env_url:
        try:
            parts = urlsplit(env_url)
            if parts.hostname:
                allowed.add(parts.hostname.lower())
        except ValueError:
            pass
    return allowed


def _effective_port(scheme: str, port: int | None) -> int:
    """Return *port*, or the scheme default (443 for https, else 80)."""
    if port is not None:
        return port
    return 443 if scheme == "https" else 80


def _allowed_loopback_webservice_ports() -> set[int] | None:
    """Ports a loopback webservice URL may use; ``None`` means any port.

    Always the port of ``GTOPT_WEBSERVICE_URL`` (default
    ``http://localhost:3000``), plus the port of every loopback
    ``host:port`` entry of ``GTOPT_GUI_ALLOWED_WEBSERVICE_HOSTS``.  A bare
    loopback host in that list is an explicit operator opt-in to any port.
    Pinning the port stops another local user from redirecting the GUI
    (and the bearer token it forwards) to a listener of their own.
    """
    ports: set[int] = set()
    env_url = os.environ.get("GTOPT_WEBSERVICE_URL", "") or DEFAULT_WEBSERVICE_URL
    try:
        parts = urlsplit(env_url)
        ports.add(_effective_port(parts.scheme, parts.port))
    except ValueError:
        pass
    for item in os.environ.get(ALLOWED_WEBSERVICE_HOSTS_ENV, "").split(","):
        item = item.strip().lower()
        if not item:
            continue
        try:
            parts = urlsplit(f"//{item}")
            port = parts.port
        except ValueError:
            continue
        if not is_loopback_host(parts.hostname):
            continue
        if port is None:
            return None
        ports.add(port)
    return ports


def validate_webservice_url(raw: Any) -> tuple[str | None, str | None]:  # pylint: disable=too-many-return-statements
    """Validate a client-supplied webservice URL (SSRF guard).

    Only ``http``/``https`` URLs without credentials, query or fragment are
    accepted, and the host must be loopback or listed in
    ``GTOPT_GUI_ALLOWED_WEBSERVICE_HOSTS`` (as ``host`` or ``host:port``).
    Loopback URLs are further limited to the configured webservice port
    (see :func:`_allowed_loopback_webservice_ports`).

    Returns ``(normalized_url, None)`` on success or ``(None, error)``.
    """
    if not isinstance(raw, str):
        return None, "webservice_url must be a string"
    url = raw.strip().rstrip("/")
    if not url:
        return None, "webservice_url cannot be empty"
    try:
        parts = urlsplit(url)
        port = parts.port
    except ValueError:
        return None, "webservice_url is not a valid URL"
    if parts.scheme not in ("http", "https"):
        return None, "webservice_url must use http or https"
    if not parts.hostname:
        return None, "webservice_url must include a host"
    if parts.username is not None or parts.password is not None:
        return None, "webservice_url must not include credentials"
    if parts.query or parts.fragment:
        return None, "webservice_url must not include a query or fragment"
    host = parts.hostname.lower()
    if is_loopback_host(host):
        ports = _allowed_loopback_webservice_ports()
        if ports is not None and _effective_port(parts.scheme, port) not in ports:
            return None, (
                f"loopback webservice port {_effective_port(parts.scheme, port)} is "
                f"not allowed; use the configured webservice port or list "
                f"'localhost:<port>' in {ALLOWED_WEBSERVICE_HOSTS_ENV}"
            )
    else:
        allowed = _allowed_webservice_hosts()
        host_port = f"{host}:{port}" if port is not None else host
        if host not in allowed and host_port not in allowed:
            return None, (
                f"webservice host '{host}' is not allowed; only loopback hosts "
                f"or hosts listed in {ALLOWED_WEBSERVICE_HOSTS_ENV} are accepted"
            )
    return f"{parts.scheme}://{parts.netloc}{parts.path}".rstrip("/"), None


_job_key_stores: dict[str | None, Any] = {}


def job_key_store():
    """The :class:`_job_keys.JobKeyStore` for ``$GTOPT_GUI_JOB_KEYS_FILE``."""
    path = job_keys.default_keys_file()
    if path not in _job_key_stores:
        _job_key_stores[path] = job_keys.JobKeyStore(path)
    return _job_key_stores[path]


def _ws_headers(job_token: str | None = None, all_jobs: bool = False) -> dict[str, str]:
    """Headers for requests to the webservice.

    The API token when configured, plus the per-job key(s) the GUI holds:
    the key of *job_token*, or (``all_jobs``) the newest keys for the job
    list.  No key header when the webservice issued no keys.
    """
    token = os.environ.get(WEBSERVICE_API_TOKEN_ENV, "")
    headers = {"Authorization": f"Bearer {token}"} if token else {}
    keys: list[str] = []
    if job_token is not None:
        key = job_key_store().get(job_token)
        keys = [key] if key else []
    elif all_jobs:
        keys = job_key_store().recent()
    if keys:
        headers[job_keys.JOB_KEY_HEADER] = ",".join(keys)
    return headers


def _remember_job_key(payload: Any) -> Any:
    """Keep the ``jobKey`` of a submit response server side; drop it from *payload*."""
    if isinstance(payload, dict) and "jobKey" in payload:
        key = payload.pop("jobKey")
        if not job_key_store().put(str(payload.get("token", "")), key):
            app.logger.warning("Webservice returned a malformed job key; not stored")
    return payload


def _bad_job_token(token: str):
    """Return a 400 response when *token* is not a safe path segment."""
    if _JOB_TOKEN_RE.fullmatch(token):
        return None
    return jsonify({"error": "Invalid job token"}), 400


def _presented_shutdown_token() -> str:
    token = request.headers.get("X-GTOpt-Shutdown-Token", "")
    if token:
        return token
    auth = request.headers.get("Authorization", "")
    if auth.lower().startswith("bearer "):
        return auth[7:].strip()
    return ""


def shutdown_allowed() -> tuple[bool, str]:
    """Decide whether the current request may shut the service down.

    Allowed when either:

    * it carries the token configured in ``GTOPT_GUI_SHUTDOWN_TOKEN``
      (``X-GTOpt-Shutdown-Token`` or ``Authorization: Bearer``), compared
      in constant time; or
    * it comes straight from a loopback client (no ``X-Forwarded-For`` /
      ``Forwarded`` header, i.e. not relayed by a reverse proxy) and carries
      the ``X-GTOpt-GUI`` header the bundled UI sends (CSRF guard).
    """
    expected = os.environ.get(SHUTDOWN_TOKEN_ENV, "")
    presented = _presented_shutdown_token()
    if expected and presented:
        if hmac.compare_digest(presented.encode(), expected.encode()):
            return True, "token"
        return False, "invalid shutdown token"
    proxied = "X-Forwarded-For" in request.headers or "Forwarded" in request.headers
    if not is_loopback_host(request.remote_addr) or proxied:
        return False, "shutdown is only allowed from loopback clients or with a token"
    if not request.headers.get(GUI_REQUEST_HEADER):
        return False, f"missing {GUI_REQUEST_HEADER} header"
    return True, "loopback"


def _configured_gui_port() -> int | None:
    """Port the GUI serves on (``app.config`` first, then the env var)."""
    raw = app.config.get(GUI_PORT_ENV) or os.environ.get(GUI_PORT_ENV, "")
    try:
        return int(raw) if raw else None
    except (TypeError, ValueError):
        return None


def host_header_allowed(host_header: str | None) -> bool:
    """Return True when *host_header* names this service (DNS-rebinding guard).

    Accepted: ``localhost`` / ``127.0.0.1`` / ``[::1]`` with no port or the
    configured GUI port (any port when none is configured); the bind
    address in ``GTOPT_GUI_HOST`` when it is a concrete address; and every
    ``host`` / ``host:port`` listed in ``GTOPT_GUI_ALLOWED_HOSTS``.
    """
    return security.host_allowed(
        host_header,
        service_port=_configured_gui_port(),
        allowed_hosts=os.environ.get(ALLOWED_HOSTS_ENV, ""),
        bind_host=os.environ.get("GTOPT_GUI_HOST", ""),
    )


_generated_token: list[str] = []


def current_auth_token() -> str | None:
    """Access token in force, or ``None`` when the GUI is open.

    ``main()`` resolves it from the bind host (see :mod:`_security`); under
    another WSGI server the environment decides: ``GTOPT_GUI_AUTH_TOKEN``,
    or a per-process random token (logged once) with ``GTOPT_GUI_AUTH=on``.
    """
    if AUTH_TOKEN_CONFIG in app.config:
        return app.config[AUTH_TOKEN_CONFIG]
    mode = security.auth_mode()
    if mode == "off":
        return None
    token = os.environ.get(security.AUTH_TOKEN_ENV, "").strip()
    if token:
        return token
    if mode == "on":
        if not _generated_token:
            _generated_token.append(security.resolve_auth_token("", {})[0] or "")
            app.logger.warning(
                "%s=on without %s: generated a per-process access token (see the server console)",
                security.AUTH_MODE_ENV,
                security.AUTH_TOKEN_ENV,
            )
            print(f"gtopt GUI access token: {_generated_token[0]}", file=sys.stderr)
        return _generated_token[0]
    return None


def _shutdown_token_valid() -> bool:
    expected = os.environ.get(SHUTDOWN_TOKEN_ENV, "")
    return bool(expected) and security.token_matches(_presented_shutdown_token(), expected)


def _request_authenticated(token: str) -> bool:
    """Session cookie, bearer header or (for shutdown) the shutdown token."""
    if session.get(security.SESSION_KEY) == security.token_digest(token):
        return True
    if security.token_matches(security.presented_bearer(request.headers), token):
        return True
    return request.path == "/api/shutdown" and _shutdown_token_valid()


def _auth_guard():
    """Require the access token (session cookie, bearer header or login link)."""
    token = current_auth_token()
    if not token or request.path.startswith("/static/") or _request_authenticated(token):
        return None
    if request.method == "GET" and security.token_matches(request.args.get("token"), token):
        session.clear()
        session[security.SESSION_KEY] = security.token_digest(token)
        # A "//host" (or "/\\host") path would become a protocol-relative
        # redirect to another site: keep the target a local absolute path.
        safe_path = "/" + request.path.lstrip("/\\")
        return redirect(security.without_token_query(safe_path, request.args.items(multi=True)))
    if request.path.startswith("/api/"):
        return jsonify({"error": "authentication required"}), 401
    return (
        "gtopt GUI: authentication required.  Open the login link printed by "
        "the server (http://<host>:<port>/?token=...).",
        401,
        {"Content-Type": "text/plain; charset=utf-8"},
    )


def _csrf_required() -> bool:
    """``GTOPT_GUI_CSRF`` (an invalid value keeps the protection on)."""
    try:
        return security.csrf_required()
    except ValueError:
        return True


@app.before_request
def _request_guards():
    """Reject foreign ``Host`` headers and state changes without the GUI header.

    * ``Host`` allowlist: a page on another domain that re-resolves to
      127.0.0.1 (DNS rebinding) still sends its own name in ``Host``.
    * ``X-GTOpt-GUI`` on every non-GET/HEAD/OPTIONS request: browsers can
      only add a custom header cross-origin after a CORS preflight, which
      this service never grants.  ``POST /api/shutdown`` with a shutdown
      token is left to :func:`shutdown_allowed` (scripted clients).
    """
    if not host_header_allowed(request.host):
        app.logger.warning("Rejected request with Host header %r", request.host)
        return jsonify(
            {
                "error": "Host not allowed; add it to "
                f"{ALLOWED_HOSTS_ENV} if this is a trusted name for this service"
            }
        ), 403
    denied = _auth_guard()
    if denied is not None:
        return denied
    if request.method in _SAFE_METHODS or not _csrf_required():
        return None
    if request.headers.get(GUI_REQUEST_HEADER):
        return None
    if request.path == "/api/shutdown" and _presented_shutdown_token():
        return None
    return jsonify({"error": f"missing {GUI_REQUEST_HEADER} header"}), 403


@app.errorhandler(UploadLimitError)
def _upload_too_large(exc: UploadLimitError):
    """An uploaded archive expands past the configured limits."""
    app.logger.warning("Rejected upload: %s", exc)
    return jsonify({"error": str(exc)}), 413


@app.errorhandler(NoCaseJsonError)
def _no_case_json(exc: NoCaseJsonError):
    """An uploaded case ZIP without a planning JSON."""
    return jsonify({"error": str(exc)}), 400


@app.errorhandler(zipfile.BadZipFile)
def _bad_zip(_exc: zipfile.BadZipFile):
    """The uploaded file is not a valid ZIP archive."""
    return jsonify({"error": "The uploaded file is not a valid ZIP archive"}), 400


@app.after_request
def _security_headers(response):
    """CSP, anti-framing, nosniff, no-referrer; no-store on API responses.

    Pages may load images from the configured map tile servers.
    """
    origins = geo.tile_origins(geo.tile_layers()) if request.path == "/" else ()
    return security.apply_security_headers(response, request.path, origins)


# ---------------------------------------------------------------------------
# Routes
# ---------------------------------------------------------------------------


@app.route("/")
def index():
    """Serve the main GUI page."""
    return render_template("index.html")


@app.route("/api/schemas", methods=["GET"])
def get_schemas():
    """Return the element schemas for use by the GUI."""
    app.logger.debug("Serving schemas")
    return jsonify(ELEMENT_SCHEMAS)


@app.route("/api/options_schema", methods=["GET"])
def get_options_schema():
    """Return the options schema for use by the GUI."""
    app.logger.debug("Serving options schema")
    return jsonify(OPTIONS_SCHEMA)


@app.route("/api/logs", methods=["GET"])
def get_logs():
    """Return recent backend logs for GUI diagnostics."""
    lines = request.args.get("lines", default=DEFAULT_LOG_LINES, type=int)
    lines = max(1, min(lines, MAX_LOG_ENTRIES))
    return jsonify({"logs": list(_recent_logs)[-lines:]})


@app.route("/api/case/download", methods=["POST"])
def download_case():
    """Generate and download a ZIP file of the case configuration."""
    case_data = request.get_json()
    if not case_data:
        return jsonify({"error": "No case data provided"}), 400

    buf = _build_zip(case_data)
    case_name = case_data.get("case_name", "case")
    return send_file(
        buf,
        mimetype="application/zip",
        as_attachment=True,
        download_name=f"{case_name}.zip",
    )


@app.route("/api/case/upload", methods=["POST"])
def upload_case():
    """Upload a case ZIP file for editing."""
    if "file" not in request.files:
        return jsonify({"error": "No file uploaded"}), 400

    f = request.files["file"]
    if not f.filename:
        return jsonify({"error": "No file selected"}), 400

    if not f.filename.lower().endswith(".zip"):
        return jsonify({"error": "Only ZIP files are accepted"}), 400

    case_data = _parse_uploaded_zip(f.read())
    return jsonify(case_data)


@app.route("/api/case/preview", methods=["POST"])
def preview_case():
    """Preview the JSON that would be generated for the case."""
    case_data = request.get_json()
    if not case_data:
        return jsonify({"error": "No case data provided"}), 400

    case_json = _build_case_json(case_data)
    return jsonify(case_json)


@app.route("/api/results/upload", methods=["POST"])
def upload_results():
    """Upload results ZIP for visualization."""
    if "file" not in request.files:
        return jsonify({"error": "No file uploaded"}), 400

    f = request.files["file"]
    if not f.filename:
        return jsonify({"error": "No file selected"}), 400

    results = _parse_results_zip(f.read())
    return jsonify(results)


# ---------------------------------------------------------------------------
# Webservice integration routes
# ---------------------------------------------------------------------------


@app.route("/api/solve/config", methods=["GET"])
def get_solve_config():
    """Return the current webservice URL configuration."""
    return jsonify({"webservice_url": _webservice_url})


@app.route("/api/solve/config", methods=["POST"])
def set_solve_config():
    """Update the webservice URL at runtime."""
    global _webservice_url
    data = request.get_json(silent=True)
    if not isinstance(data, dict) or "webservice_url" not in data:
        return jsonify({"error": "webservice_url is required"}), 400
    url, error = validate_webservice_url(data["webservice_url"])
    if error is not None or url is None:
        app.logger.warning("Rejected webservice_url %r: %s", data["webservice_url"], error)
        return jsonify({"error": error}), 400
    _webservice_url = url
    return jsonify({"webservice_url": _webservice_url})


@app.route("/api/solve/submit", methods=["POST"])
def submit_solve():
    """Submit a case to the gtopt webservice for solving.

    When the case was loaded via ``/api/case/upload``, the original ZIP
    is forwarded unchanged (passthrough).  Otherwise a new ZIP is built
    from the JSON case data.

    The webservice expects POST /api/jobs with multipart form data:
      - file: the ZIP archive
      - systemFile: name of the system JSON inside the archive
    It returns {"token": "...", "status": "pending", "message": "..."}.
    """
    case_data = request.get_json()
    if not case_data:
        return jsonify({"error": "No case data provided"}), 400

    case_name = case_data.get("case_name", "case")

    # Prefer the original uploaded ZIP (passthrough, no modifications)
    uploaded_zip_b64 = case_data.get("_uploaded_zip_b64")
    if uploaded_zip_b64:
        zip_buf = io.BytesIO(b64decode(uploaded_zip_b64))
        system_file = case_data.get("_system_file", f"{case_name}.json")
    else:
        zip_buf = _build_zip(case_data)
        system_file = f"{case_name}.json"

    # Forward to webservice POST /api/jobs
    try:
        resp = http_requests.post(
            f"{_webservice_url}/api/jobs",
            headers=_ws_headers(),
            files={"file": (f"{case_name}.zip", zip_buf, "application/zip")},
            data={"systemFile": system_file},
            timeout=60,
        )
        resp.raise_for_status()
        return jsonify(_remember_job_key(resp.json()))
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on submit: %s", _webservice_url)
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on submit")
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        body = ""
        status: int | str = "no response"
        if e.response is not None:
            status = e.response.status_code
            try:
                body = e.response.json().get("error", e.response.text)
            except Exception:
                body = e.response.text
        app.logger.warning("Webservice HTTP error on submit: %s", body)
        return (
            jsonify({"error": f"Webservice error ({status}): {body}"}),
            502,
        )
    except Exception:
        return _internal_error_response("Unexpected error on submit")


# ---------------------------------------------------------------------------
# Stopping a running job (gtopt graceful signal handling)
# ---------------------------------------------------------------------------
#
# gtopt treats SIGTERM as a request, not a kill: the 1st one is a graceful
# "save and stop" (SDDP saves cuts and writes its outputs, a MIP writes
# its incumbent; exit 4, or 5 when outputs are incomplete), the 2nd a fast
# stop (optional outputs skipped; exit 5), the 3rd an immediate exit
# (exit 6).  The webservice sends one SIGTERM per ``mode=force`` call, so
# every stop request of the GUI becomes exactly one SIGTERM, and nothing
# is ever timed out: a graceful stop may take minutes.  Only an explicit
# ``mode=force`` request *after* the immediate-exit request asks the
# webservice for ``mode=kill`` (SIGKILL, last resort).

#: Stop stages, one per SIGTERM, then the explicit SIGKILL.
STOP_STAGES = ("graceful", "fast", "immediate")
STOP_STAGE_KILL = "kill"

_STOP_STAGE_MESSAGES = {
    "graceful": (
        "Graceful stop requested (SIGTERM): gtopt finishes the current step, "
        "saves cuts and writes its outputs, then stops. This may take a while; "
        "stop again for a fast stop."
    ),
    "fast": (
        "Fast stop requested (2nd SIGTERM): optional outputs are skipped; "
        "cuts and status are still saved. Stop again to exit immediately."
    ),
    "immediate": (
        "Immediate exit requested (3rd SIGTERM): outputs will be incomplete. "
        "Use Force Stop to kill the process if it does not exit."
    ),
    STOP_STAGE_KILL: "SIGKILL requested: the process is killed, outputs are incomplete.",
}

#: gtopt exit codes of a run stopped on request -> ``stop_outcome``.
STOP_EXIT_OUTCOMES = {4: "complete", 5: "incomplete", 6: "immediate"}
_STOP_OUTCOME_MESSAGES = {
    "complete": "Stopped on request: outputs complete",
    "incomplete": "Stopped on request: outputs incomplete (cuts and status saved)",
    "immediate": "Stopped immediately on request: outputs incomplete",
}
_EXIT_CODE_RE = re.compile(r"exited with code (\d+)")


class StopEscalation:
    """Per-job count of the stop requests sent (thread-safe)."""

    def __init__(self) -> None:
        self._levels: dict[str, int] = {}
        self._lock = threading.Lock()

    def level(self, token: str) -> int:
        with self._lock:
            return self._levels.get(token, 0)

    def next_action(self, token: str, force: bool) -> tuple[str | None, str]:
        """``(webservice mode, stage)`` of the next stop request.

        Each request raises the stage by one SIGTERM (``mode=force`` at the
        webservice); past the immediate-exit stage only an explicit *force*
        sends ``mode=kill``, otherwise nothing is sent (mode ``None``).
        """
        with self._lock:
            level = self._levels.get(token, 0)
            if level < len(STOP_STAGES):
                self._levels[token] = level + 1
                return "force", STOP_STAGES[level]
            if force:
                return "kill", STOP_STAGE_KILL
            return None, STOP_STAGES[-1]

    def undo(self, token: str) -> None:
        """The last request reached no process: do not count it."""
        with self._lock:
            level = self._levels.get(token, 0)
            if level <= 1:
                self._levels.pop(token, None)
            else:
                self._levels[token] = level - 1

    def forget(self, token: str) -> None:
        with self._lock:
            self._levels.pop(token, None)

    def reset(self) -> None:
        """Forget every job (tests; a restarted service starts empty too)."""
        with self._lock:
            self._levels.clear()


_stop_escalation = StopEscalation()


def annotate_stopped_job(data: Any) -> Any:
    """Mark a job that ended because it was asked to stop.

    The webservice reports any non-zero exit as ``failed`` with
    ``"gtopt exited with code N"``; exit 4 / 5 / 6 is a stop on request,
    not a failure.  ``status`` is left unchanged (API compatibility);
    ``stopped_on_request``, ``stop_outcome`` (``complete`` /
    ``incomplete`` / ``immediate``) and ``stop_message`` are added.
    """
    if not isinstance(data, dict) or data.get("status") != "failed":
        return data
    match = _EXIT_CODE_RE.search(str(data.get("error") or ""))
    outcome = STOP_EXIT_OUTCOMES.get(int(match.group(1))) if match else None
    if outcome is not None:
        data["stopped_on_request"] = True
        data["stop_outcome"] = outcome
        data["stop_message"] = _STOP_OUTCOME_MESSAGES[outcome]
    return data


@app.route("/api/solve/status/<token>", methods=["GET"])
def get_solve_status(token):
    """Poll the webservice for the status of a submitted job.

    Proxies to GET /api/jobs/:token which returns:
    {"token", "status", "createdAt", "completedAt", "systemFile", "error"}
    where status is one of: pending, running, completed, failed.
    """
    bad = _bad_job_token(token)
    if bad is not None:
        return bad
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/jobs/{token}",
            headers=_ws_headers(token),
            timeout=30,
        )
        resp.raise_for_status()
        data = annotate_stopped_job(resp.json())
        if isinstance(data, dict) and data.get("status") in ("completed", "failed"):
            _stop_escalation.forget(token)
        return jsonify(data)
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on status token=%s", token)
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on status token=%s", token)
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on status token=%s status=%s", token, status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on status token=%s", token)


@app.route("/api/solve/results/<token>", methods=["GET"])
def get_solve_results(token):
    """Retrieve and parse results from the webservice for a completed job.

    Proxies to GET /api/jobs/:token/download which returns a ZIP containing:
      - output/  (solver output CSV/Parquet files)
      - stdout.log, stderr.log, job.json
    """
    bad = _bad_job_token(token)
    if bad is not None:
        return bad
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/jobs/{token}/download",
            headers=_ws_headers(token),
            timeout=120,
        )
        resp.raise_for_status()

        # The webservice returns a ZIP with results
        results = _parse_results_zip(resp.content)
        return jsonify(results)
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on results token=%s", token)
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on results token=%s", token)
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on results token=%s status=%s", token, status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on results token=%s", token)


@app.route("/api/solve/jobs", methods=["GET"])
def list_solve_jobs():
    """List all jobs from the webservice.

    Proxies to GET /api/jobs which returns {"jobs": [...]}.
    """
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/jobs",
            headers=_ws_headers(all_jobs=True),
            timeout=30,
        )
        resp.raise_for_status()
        return jsonify(resp.json())
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on jobs list")
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on jobs list")
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on jobs list status=%s", status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on jobs list")


@app.route("/api/solve/ping", methods=["GET"])
def ping_webservice():
    """Ping the webservice to check connectivity and retrieve gtopt version.

    Proxies to GET /api/ping which returns service status and gtopt version info.
    """
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/ping",
            headers=_ws_headers(),
            timeout=10,
        )
        resp.raise_for_status()
        return jsonify(resp.json())
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on ping")
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on ping")
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on ping status=%s", status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on ping")


@app.route("/api/solve/logs", methods=["GET"])
def get_webservice_logs():
    """Retrieve logs from the webservice.

    Proxies to GET /api/logs on the webservice to retrieve its log content.
    """
    lines = request.args.get("lines", default=DEFAULT_LOG_LINES, type=int)
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/logs",
            headers=_ws_headers(),
            params={"lines": lines},
            timeout=10,
        )
        resp.raise_for_status()
        return jsonify(resp.json())
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on logs")
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on logs")
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on logs status=%s", status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on logs")


@app.route("/api/solve/job_logs/<token>", methods=["GET"])
def get_job_logs(token):
    """Retrieve terminal output (stdout/stderr) for a specific job.

    Proxies to GET /api/jobs/:token/logs on the webservice.
    """
    bad = _bad_job_token(token)
    if bad is not None:
        return bad
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/jobs/{token}/logs",
            headers=_ws_headers(token),
            timeout=30,
        )
        resp.raise_for_status()
        return jsonify(resp.json())
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on job_logs token=%s", token)
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on job_logs token=%s", token)
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on job_logs token=%s status=%s", token, status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on job_logs token=%s", token)


@app.route("/api/solve/monitor/<token>", methods=["GET"])
def get_solve_monitor(token):
    """Poll the solver monitor status for a running job.

    Proxies to GET /api/jobs/:token/monitor on the webservice which reads
    the solver JSON status file (solver_status.json)
    written by the gtopt binary.
    Returns the parsed JSON or {"available": false} if not yet written.
    """
    bad = _bad_job_token(token)
    if bad is not None:
        return bad
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/jobs/{token}/monitor",
            headers=_ws_headers(token),
            timeout=10,
        )
        resp.raise_for_status()
        return jsonify(resp.json())
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on monitor token=%s", token)
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on monitor token=%s", token)
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on monitor token=%s status=%s", token, status)
        return jsonify({"error": f"Webservice error: {status}"}), 502
    except Exception:
        return _internal_error_response("Unexpected error on monitor token=%s", token)


@app.route("/api/solve/stop/<token>", methods=["POST"])
def stop_solve(token):
    """Stop a running solver job: one escalation step per request.

    Proxies to POST /api/jobs/:token/stop on the webservice.  gtopt
    handles SIGTERM gracefully, so (see ``StopEscalation``):

      1st request  — SIGTERM: graceful stop; gtopt saves cuts and writes
                     its outputs, then exits 4 (outputs complete) or 5.
      2nd request  — 2nd SIGTERM: fast stop (optional outputs skipped).
      3rd request  — 3rd SIGTERM: immediate exit (6).
      later        — only with ``mode=force``: SIGKILL (webservice
                     ``mode=kill``), the last resort; a plain request
                     sends nothing more.

    Query parameters:
      mode=soft  (default) — next escalation step, never SIGKILL.
      mode=force — next escalation step; SIGKILL once the immediate exit
                   was already requested.

    The webservice answer is returned with ``stage`` (``graceful`` /
    ``fast`` / ``immediate`` / ``kill``), ``stop_requests`` (SIGTERMs sent
    so far) and a stage ``message`` added.  Poll /api/solve/status: a job
    stopped on request carries ``stopped_on_request``.
    """
    bad = _bad_job_token(token)
    if bad is not None:
        return bad
    mode = request.args.get("mode", "soft")
    if mode not in ("soft", "force"):
        return jsonify({"error": f'Invalid mode "{mode}". Accepted values: "soft", "force"'}), 400
    ws_mode, stage = _stop_escalation.next_action(token, force=mode == "force")
    if ws_mode is None:
        return jsonify(
            {
                "mode": mode,
                "stage": stage,
                "stop_requests": _stop_escalation.level(token),
                "message": _STOP_STAGE_MESSAGES[stage],
                "stopped": False,
            }
        )
    return _forward_stop(token, ws_mode, stage)


def _forward_stop(token: str, ws_mode: str, stage: str):
    """Send one stop step (``ws_mode``) to the webservice; see stop_solve."""
    try:
        resp = http_requests.post(
            f"{_webservice_url}/api/jobs/{token}/stop",
            headers=_ws_headers(token),
            params={"mode": ws_mode},
            timeout=10,
        )
        resp.raise_for_status()
        data = resp.json()
        if not isinstance(data, dict):
            data = {"result": data}
        if data.get("stopped"):
            data["message"] = _STOP_STAGE_MESSAGES[stage]
        elif ws_mode == "force":
            _stop_escalation.undo(token)  # nothing was signalled
        data["stage"] = stage
        data["stop_requests"] = _stop_escalation.level(token)
        return jsonify(data)
    except http_requests.ConnectionError:
        app.logger.warning("Webservice connection error on stop token=%s", token)
        if ws_mode == "force":
            _stop_escalation.undo(token)  # nothing was signalled
        return (
            jsonify(
                {
                    "error": f"Cannot connect to webservice at {_webservice_url}. Is the webservice running?"
                }
            ),
            502,
        )
    except http_requests.Timeout:
        app.logger.warning("Webservice timeout on stop token=%s", token)
        return jsonify({"error": "Webservice request timed out"}), 504
    except http_requests.HTTPError as e:
        status = e.response.status_code if e.response is not None else 502
        app.logger.warning("Webservice HTTP error on stop token=%s status=%s", token, status)
        if ws_mode == "force":
            _stop_escalation.undo(token)
        error = f"Webservice error: {status}"
        if ws_mode == "kill" and status == 400:
            error += " (this webservice cannot SIGKILL a job: mode=kill unsupported)"
        return jsonify({"error": error}), status
    except Exception:
        return _internal_error_response("Unexpected error on stop token=%s", token)


@app.route("/api/shutdown", methods=["POST"])
def shutdown_service():
    """Shut down the guiservice (and its parent gtopt_gui launcher).

    Sends SIGTERM to the current process so that the gtopt_gui cleanup handler
    can terminate both the guiservice and the webservice.
    """
    allowed, reason = shutdown_allowed()
    if not allowed:
        app.logger.warning("Rejected /api/shutdown from %s: %s", request.remote_addr, reason)
        return jsonify({"error": f"Forbidden: {reason}"}), 403
    app.logger.info("Shutdown requested via /api/shutdown (%s)", reason)
    func = request.environ.get("werkzeug.server.shutdown")
    if func is not None:
        func()
        return jsonify({"status": "shutting_down"})
    # For newer Werkzeug / production servers, kill the process
    os.kill(os.getpid(), signal.SIGTERM)
    return jsonify({"status": "shutting_down"})


@app.route("/api/check_server", methods=["GET"])
def check_server():
    """Run comprehensive checks on the webservice and return aggregated results.

    Performs ping, log retrieval, and job listing against the configured
    webservice URL and returns all results in a single response.
    """
    results: dict[str, Any] = {
        "webservice_url": _webservice_url,
        "ping": None,
        "logs": None,
        "jobs": None,
    }

    # --- Ping ---
    try:
        resp = http_requests.get(f"{_webservice_url}/api/ping", headers=_ws_headers(), timeout=10)
        resp.raise_for_status()
        results["ping"] = {"status": "ok", "data": resp.json()}
    except Exception:
        results["ping"] = _check_failure("ping")

    # --- Logs ---
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/logs", headers=_ws_headers(), params={"lines": 20}, timeout=10
        )
        resp.raise_for_status()
        results["logs"] = {"status": "ok", "data": resp.json()}
    except Exception:
        results["logs"] = _check_failure("logs")

    # --- Jobs ---
    try:
        resp = http_requests.get(
            f"{_webservice_url}/api/jobs", headers=_ws_headers(all_jobs=True), timeout=10
        )
        resp.raise_for_status()
        results["jobs"] = {"status": "ok", "data": resp.json()}
    except Exception:
        results["jobs"] = _check_failure("jobs")

    return jsonify(results)


# ---------------------------------------------------------------------------
# Topology diagram API
# ---------------------------------------------------------------------------


@app.route("/api/diagram/topology", methods=["POST"])
def diagram_topology():
    """Generate a vis.js-compatible topology graph from case data.

    Accepts a JSON body with the same structure as ``/api/case/upload``
    (the GUI ``caseData`` object) and optional rendering parameters.

    Request body (JSON):
        caseData     (required) – the GUI case data object
        subsystem    (optional) – "full" | "electrical" | "hydro"  [default: "full"]
        aggregate    (optional) – "auto" | "none" | "bus" | "type" | "global"
        no_generators (optional) – true to hide all generator nodes
        compact      (optional) – true to suppress detail labels

    Response JSON:
        nodes  – list of vis.js node objects
        edges  – list of vis.js edge objects
        meta   – dict with aggregate, voltage_threshold, n_total, visible_buses
    """
    if (
        not _DIAGRAM_AVAILABLE
        or _FilterOptions is None
        or _TopologyBuilder is None
        or _model_to_visjs is None
        or _model_to_reactflow is None
    ):
        return jsonify({"error": "gtopt_diagram not available"}), 503

    body = request.get_json(silent=True) or {}
    case_data = body.get("caseData", body)
    subsystem = body.get("subsystem", "full")
    aggregate = body.get("aggregate", "auto")
    no_gen = bool(body.get("no_generators", False))
    compact = bool(body.get("compact", False))
    vthresh = float(body.get("voltage_threshold", 0.0))
    fmt = str(body.get("format", "visjs")).lower()

    # Build the gtopt planning JSON from GUI case data
    try:
        planning = _build_case_json(case_data)
    except Exception:
        return _internal_error_response(
            "Failed to build case JSON for topology",
            public_message="Failed to build case JSON from the case data",
            status=400,
        )

    opts = _FilterOptions(
        aggregate=aggregate,
        no_generators=no_gen,
        compact=compact,
        voltage_threshold=vthresh,
    )
    try:
        builder = _TopologyBuilder(planning, subsystem=subsystem, opts=opts)
        model = builder.build()
    except Exception:
        return _internal_error_response(
            "Topology builder error", public_message="Topology builder failed"
        )

    if fmt == "reactflow":
        graph = _model_to_reactflow(model)
    else:
        graph = _model_to_visjs(model)

    meta = {
        "aggregate": builder.eff_agg,
        "voltage_threshold": builder.eff_vthresh,
        "no_generators": no_gen,
        "n_nodes": len(graph["nodes"]),
        "n_edges": len(graph["edges"]),
        "format": fmt if fmt == "reactflow" else "visjs",
    }
    if builder.auto_info:
        meta["n_total"] = builder.auto_info[0]
        meta["auto_mode"] = True

    return jsonify({"nodes": graph["nodes"], "edges": graph["edges"], "meta": meta})


# ---------------------------------------------------------------------------
# GUI Plus: validation, templates, and results aggregation endpoints
# ---------------------------------------------------------------------------


# Templates shipped inside the repo.  Key = slug used in URLs, value = path
# relative to the repository root (two levels up from guiservice/app.py).
_REPO_ROOT = os.path.dirname(os.path.dirname(__file__))
_TEMPLATES_DIR = os.path.join(_REPO_ROOT, "cases")

# Curated list of templates; must be present on disk.  The `blank` template
# has a special in-memory definition below and therefore no file.
_CASE_TEMPLATES: list[dict[str, Any]] = [
    {
        "slug": "blank",
        "name": "Blank case",
        "description": "An empty case with a single block/stage/scenario scaffold.",
        "category": "starter",
    },
    {
        "slug": "c0",
        "name": "c0 — single-bus expansion",
        "description": "5-stage multi-stage capacity expansion of a single-bus case.",
        "category": "expansion",
        "path": os.path.join(_TEMPLATES_DIR, "c0", "system_c0.json"),
    },
    {
        "slug": "ieee_4b_ori",
        "name": "IEEE 4-bus",
        "description": "4-bus OPF test case with 2 thermal generators.",
        "category": "opf",
        "path": os.path.join(_TEMPLATES_DIR, "ieee_4b_ori", "ieee_4b_ori.json"),
    },
    {
        "slug": "ieee_9b_ori",
        "name": "IEEE 9-bus",
        "description": "Standard 9-bus OPF benchmark (single snapshot).",
        "category": "opf",
        "path": os.path.join(_TEMPLATES_DIR, "ieee_9b_ori", "ieee_9b_ori.json"),
    },
    {
        "slug": "ieee_14b_ori",
        "name": "IEEE 14-bus",
        "description": "Standard 14-bus OPF benchmark (24 hourly blocks).",
        "category": "opf",
        "path": os.path.join(_TEMPLATES_DIR, "ieee_14b_ori", "ieee_14b_ori.json"),
    },
]


def _blank_template() -> dict[str, Any]:
    """Return a minimal blank gtopt case."""
    return {
        "options": {
            "input_directory": "case",
            "input_format": "csv",
            "output_directory": "output",
            "output_format": "csv",
            "model_options": {
                "use_single_bus": True,
                "scale_objective": 1000.0,
                "demand_fail_cost": 1000.0,
            },
        },
        "simulation": {
            "block_array": [{"uid": 1, "duration": 1}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1, "active": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": "blank",
            "bus_array": [{"uid": 1, "name": "b1"}],
        },
    }


def _planning_json_to_case_data(planning: dict[str, Any], name: str) -> dict[str, Any]:
    """Convert a raw planning JSON into the GUI case_data shape."""
    case_data: dict[str, Any] = {
        "case_name": name,
        "options": planning.get("options", {}),
        "simulation": planning.get("simulation", {}),
        "system": {},
        "data_files": {},
    }
    system_raw = planning.get("system", {})
    for elem_type, array_key in ELEMENT_TO_ARRAY_KEY.items():
        if array_key in system_raw:
            case_data["system"][elem_type] = system_raw[array_key]
    case_data["system_extra"] = unmapped_system_arrays(system_raw)
    return case_data


@app.route("/api/templates", methods=["GET"])
def list_templates():
    """Return the curated list of bundled case templates."""
    out = []
    for tpl in _CASE_TEMPLATES:
        entry = {
            "slug": tpl["slug"],
            "name": tpl["name"],
            "description": tpl["description"],
            "category": tpl["category"],
        }
        # Only advertise templates whose file exists (blank is always available).
        if tpl["slug"] == "blank" or os.path.isfile(tpl.get("path", "")):
            out.append(entry)
    return jsonify({"templates": out})


@app.route("/api/templates/<slug>", methods=["GET"])
def get_template(slug: str):
    """Return the full case JSON for a given template slug."""
    tpl = next((t for t in _CASE_TEMPLATES if t["slug"] == slug), None)
    if tpl is None:
        return jsonify({"error": f"Unknown template: {slug}"}), 404

    if tpl["slug"] == "blank":
        planning = _blank_template()
        return jsonify(_planning_json_to_case_data(planning, "blank"))

    path = tpl.get("path")
    if not path or not os.path.isfile(path):
        return jsonify({"error": f"Template file missing: {slug}"}), 404

    try:
        with open(path, "r", encoding="utf-8") as fh:
            planning = json.load(fh)
    except (OSError, json.JSONDecodeError):
        app.logger.exception("Failed to load template %s", slug)
        return jsonify({"error": "Failed to load template"}), 500

    return jsonify(_planning_json_to_case_data(planning, slug))


def _check_uids_and_names(
    system: dict[str, Any], errors: list[dict[str, Any]]
) -> tuple[dict[str, set[str]], dict[str, set[int]]]:
    """Duplicate uids / names and missing names; return the names and uids per type."""
    by_type_names: dict[str, set[str]] = {}
    by_type_uids: dict[str, set[int]] = {}
    for elem_type, items in system.items():
        if not isinstance(items, list):
            continue
        names: set[str] = set()
        uids: set[int] = set()
        for i, item in enumerate(items):
            if not isinstance(item, dict):
                continue
            uid = item.get("uid")
            if uid is not None:
                if uid in uids:
                    errors.append(
                        {
                            "type": "duplicate_uid",
                            "element_type": elem_type,
                            "index": i,
                            "uid": uid,
                            "message": (f"Duplicate uid={uid} in {elem_type}_array"),
                        }
                    )
                uids.add(uid)
            name = item.get("name")
            if name in (None, ""):
                errors.append(
                    {
                        "type": "missing_name",
                        "element_type": elem_type,
                        "index": i,
                        "message": f"{elem_type}[{i}] is missing a name",
                    }
                )
            else:
                if name in names:
                    errors.append(
                        {
                            "type": "duplicate_name",
                            "element_type": elem_type,
                            "index": i,
                            "name": name,
                            "message": (f"Duplicate name='{name}' in {elem_type}_array"),
                        }
                    )
                names.add(str(name))
        by_type_names[elem_type] = names
        by_type_uids[elem_type] = uids
    return by_type_names, by_type_uids


def _check_refs(
    system: dict[str, Any],
    by_type_names: dict[str, set[str]],
    by_type_uids: dict[str, set[int]],
    errors: list[dict[str, Any]],
) -> None:
    """Referential integrity: every field with a ``ref`` must resolve."""
    for elem_type, items in system.items():
        schema = ELEMENT_SCHEMAS.get(elem_type)
        if schema is None or not isinstance(items, list):
            continue
        fields = cast(list[dict[str, Any]], schema["fields"])
        for i, item in enumerate(items):
            if not isinstance(item, dict):
                continue
            for field in fields:
                ref = field.get("ref")
                if not ref:
                    continue
                fname = field["name"]
                val = item.get(fname)
                if val in (None, "", []):
                    if field.get("required"):
                        errors.append(
                            {
                                "type": "missing_required_ref",
                                "element_type": elem_type,
                                "index": i,
                                "field": fname,
                                "ref": ref,
                                "message": (f"{elem_type}[{i}].{fname} is required (ref={ref})"),
                            }
                        )
                    continue
                target_names = by_type_names.get(ref, set())
                target_uids = by_type_uids.get(ref, set())
                # The reference may be a name (string) or a uid (int).
                if isinstance(val, (int, float)):
                    ok = int(val) in target_uids
                else:
                    ok = str(val) in target_names
                if not ok:
                    errors.append(
                        {
                            "type": "dangling_ref",
                            "element_type": elem_type,
                            "index": i,
                            "field": fname,
                            "ref": ref,
                            "value": val,
                            "message": (
                                f"{elem_type}[{i}].{fname}={val!r} does not "
                                f"match any {ref}.name or {ref}.uid"
                            ),
                        }
                    )


def _check_isolated_buses(
    system: dict[str, Any], bus_names: set[str], warnings: list[dict[str, Any]]
) -> None:
    """Warn about buses with no connected element."""
    referenced_buses: set[str] = set()
    for elem_type, items in system.items():
        schema = ELEMENT_SCHEMAS.get(elem_type)
        if schema is None or not isinstance(items, list):
            continue
        fields = cast(list[dict[str, Any]], schema["fields"])
        bus_fields = [f["name"] for f in fields if f.get("ref") == "bus"]
        if not bus_fields:
            continue
        for item in items:
            if not isinstance(item, dict):
                continue
            for bf in bus_fields:
                val = item.get(bf)
                if val not in (None, "", []):
                    referenced_buses.add(str(val))

    for name in bus_names - referenced_buses:
        warnings.append(
            {
                "type": "isolated_bus",
                "element_type": "bus",
                "name": name,
                "message": f"Bus '{name}' has no connected element",
            }
        )


def _check_simulation_arrays(sim: dict[str, Any], warnings: list[dict[str, Any]]) -> None:
    """Warn about empty simulation arrays."""
    for key, label in (
        ("block_array", "blocks"),
        ("stage_array", "stages"),
        ("scenario_array", "scenarios"),
    ):
        arr = sim.get(key) or []
        if not arr:
            warnings.append(
                {
                    "type": "empty_simulation_array",
                    "array": key,
                    "message": f"No {label} defined (simulation.{key} is empty)",
                }
            )


def _validate_case(case_data: dict[str, Any]) -> dict[str, Any]:
    """Run structural checks and return a ``{errors, warnings}`` dict.

    Errors indicate that the case will fail to solve (duplicate UIDs,
    missing required refs).  Warnings indicate smells that do not
    necessarily cause a failure (buses with no connected element, empty
    arrays, etc.).
    """
    errors: list[dict[str, Any]] = []
    warnings: list[dict[str, Any]] = []

    system = case_data.get("system") or {}
    by_type_names, by_type_uids = _check_uids_and_names(system, errors)
    _check_refs(system, by_type_names, by_type_uids, errors)
    _check_isolated_buses(system, by_type_names.get("bus", set()), warnings)
    _check_simulation_arrays(case_data.get("simulation") or {}, warnings)

    return {
        "ok": not errors,
        "n_errors": len(errors),
        "n_warnings": len(warnings),
        "errors": errors,
        "warnings": warnings,
    }


@app.route("/api/case/validate", methods=["POST"])
def api_validate_case():
    """Validate a case structure; return errors and warnings."""
    case_data = request.get_json(silent=True) or {}
    return jsonify(_validate_case(case_data))


@app.route("/api/case/check_refs", methods=["POST"])
def api_check_refs():
    """Return only the cross-reference errors (subset of validate)."""
    case_data = request.get_json(silent=True) or {}
    full = _validate_case(case_data)
    ref_errors = [
        e for e in full["errors"] if e.get("type") in ("dangling_ref", "missing_required_ref")
    ]
    return jsonify(
        {
            "ok": not ref_errors,
            "n_errors": len(ref_errors),
            "errors": ref_errors,
        }
    )


def _is_scale_objective_mismatch(exc: BaseException) -> bool:
    """True for ``gtopt_shared.solution_csv.ScaleObjectiveMismatchError``.

    Matched by name so the GUI service does not import the scripts package
    eagerly; the error is a client mistake (wrong ``scale_objective`` for
    the uploaded results) and is reported as HTTP 400.
    """
    return type(exc).__name__ == "ScaleObjectiveMismatchError"


#: Fixed client message for ``ScaleObjectiveMismatchError`` (the exception
#: text itself is only logged).
_SCALE_OBJECTIVE_MISMATCH_MESSAGE = (
    "The given scale_objective does not match the one recorded in the "
    "results (solution.csv). Its obj_value is already in physical units; "
    "drop the scale_objective override (it is only needed for legacy outputs)."
)


def _scale_objective_mismatch_response(exc: BaseException):
    """Return the HTTP 400 response for a ``scale_objective`` mismatch."""
    app.logger.warning("scale_objective mismatch", exc_info=exc)
    return jsonify({"error": _SCALE_OBJECTIVE_MISMATCH_MESSAGE}), 400


@app.route("/api/results/summary", methods=["POST"])
def api_results_summary():
    """Compute KPI summary from a parsed results dict.

    Body JSON:
      results          — parsed results dict (same shape as /api/results/upload)
      scale_objective  — optional float; legacy outputs only (solution.csv
                         reports obj_value in physical units and records
                         its own scale_objective, which this must match)
      tech_map         — optional dict[uid_str, tech_str]
    """
    body = request.get_json(silent=True) or {}
    results = body.get("results") or {}
    scale_obj_raw = body.get("scale_objective")
    scale_obj = None if scale_obj_raw is None else float(scale_obj_raw)
    tech_map = body.get("tech_map")

    try:
        # Lazy import so guiservice still loads when scripts are not installed.
        # pylint: disable=import-outside-toplevel
        from gtopt_results_summary.summary import summarize_output_dict

        summary = summarize_output_dict(results, tech_map=tech_map, scale_objective=scale_obj)
    except ImportError:
        return (
            jsonify({"error": "gtopt_results_summary is not installed"}),
            503,
        )
    except Exception as exc:  # pylint: disable=broad-exception-caught
        if _is_scale_objective_mismatch(exc):
            return _scale_objective_mismatch_response(exc)
        app.logger.exception("Results summary error")
        return jsonify({"error": "Results summary failed"}), 500
    return jsonify(summary)


@app.route("/api/results/aggregate", methods=["POST"])
def api_results_aggregate():
    """Aggregate one output table along the (scenario, stage, block) dimensions.

    Body JSON:
      table            — {columns:[...], data:[[...]]} (required)
      group_by         — optional list of indexing columns to keep
                        (default: all of scenario/stage/block that exist)
      aggregation      — "sum" | "mean" | "max" | "min"  (default "sum")

    Response:
      rows             — aggregated rows in the same shape
      columns          — column order of the aggregated result
    """
    body = request.get_json(silent=True) or {}
    table = body.get("table") or {}
    cols = list(table.get("columns") or [])
    data = table.get("data") or []
    if not cols:
        return jsonify({"error": "Empty table"}), 400

    agg = str(body.get("aggregation", "sum")).lower()
    if agg not in ("sum", "mean", "max", "min"):
        return jsonify({"error": f"Unknown aggregation: {agg}"}), 400

    idx_candidates = [c for c in ("scenario", "stage", "block") if c in cols]
    group_by = body.get("group_by")
    if group_by is None:
        group_by = idx_candidates
    else:
        group_by = [c for c in group_by if c in cols]

    if not data:
        return jsonify({"rows": [], "columns": cols})

    try:
        df = pd.DataFrame(data, columns=cols)
        num_cols = [c for c in cols if c not in group_by]
        for c in num_cols:
            df[c] = pd.to_numeric(df[c], errors="coerce")
        if group_by:
            grouped = df.groupby(group_by, as_index=False)
            aggregated = getattr(grouped, agg)(numeric_only=True)
        else:
            aggregated = pd.DataFrame([getattr(df[num_cols], agg)(numeric_only=True).to_dict()])
    except Exception:  # pylint: disable=broad-exception-caught
        app.logger.exception("Aggregation failed")
        return jsonify({"error": "Aggregation failed"}), 500

    rows = [
        [_sanitize_value(x) for x in row] for row in aggregated.itertuples(index=False, name=None)
    ]
    return jsonify({"rows": rows, "columns": list(aggregated.columns)})


@app.route("/api/results/export/excel", methods=["POST"])
def api_results_export_excel():
    """Export a parsed results dict to a downloadable Excel workbook.

    Body JSON:
      results          — parsed results dict
      scale_objective  — optional float; legacy outputs only (solution.csv
                         reports obj_value in physical units and records
                         its own scale_objective, which this must match)
      tech_map         — optional per-uid technology mapping
      case_name        — optional download filename stem (default "results")
    """
    body = request.get_json(silent=True) or {}
    results = body.get("results") or {}
    scale_obj_raw = body.get("scale_objective")
    scale_obj = None if scale_obj_raw is None else float(scale_obj_raw)
    tech_map = body.get("tech_map")
    case_name = body.get("case_name") or "results"

    try:
        # pylint: disable=import-outside-toplevel
        from gtopt_timeseries_export.exporter import export_from_dict
    except ImportError:
        return (
            jsonify({"error": "gtopt_timeseries_export is not installed"}),
            503,
        )

    with tempfile.NamedTemporaryFile(suffix=".xlsx", delete=False) as tmp:
        dest = tmp.name
    try:
        export_from_dict(
            results,
            dest,
            scale_objective=scale_obj,
            tech_map=tech_map,
        )
    except Exception as exc:  # pylint: disable=broad-exception-caught
        # Best-effort cleanup
        try:
            os.unlink(dest)
        except OSError:
            pass
        if _is_scale_objective_mismatch(exc):
            return _scale_objective_mismatch_response(exc)
        app.logger.exception("Excel export error")
        return jsonify({"error": "Excel export failed"}), 500

    # Serve from memory so the temporary workbook never outlives the request.
    try:
        with open(dest, "rb") as fh:
            payload = io.BytesIO(fh.read())
    finally:
        try:
            os.unlink(dest)
        except OSError:
            pass
    return send_file(
        payload,
        mimetype=("application/vnd.openxmlformats-officedocument.spreadsheetml.sheet"),
        as_attachment=True,
        download_name=f"{case_name}.xlsx",
    )


def check_debug_host(host: str, debug: bool) -> str | None:
    """Return an error message when debug mode is requested on a non-loopback host.

    The Werkzeug debugger allows arbitrary code execution; it is strictly a
    local-development tool and must never be reachable from the network.
    """
    if debug and not is_loopback_host(host):
        return (
            f"Refusing to run in debug mode on non-loopback host '{host}': the "
            "Werkzeug debugger allows remote code execution.  Debug mode is for "
            f"local development only (bind to {DEFAULT_HOST})."
        )
    return None


#: ``GTOPT_GUI_SERVER``: ``auto`` (waitress when installed, else the
#: Werkzeug development server), ``waitress``, ``gunicorn`` or ``werkzeug``.
SERVER_ENV = "GTOPT_GUI_SERVER"
#: ``gunicorn`` worker processes / threads per worker.
WORKERS_ENV = "GTOPT_GUI_WORKERS"
THREADS_ENV = "GTOPT_GUI_THREADS"
_SERVERS = ("auto", "waitress", "gunicorn", "werkzeug")


def _positive_env(name: str, default: int) -> int:
    raw = os.environ.get(name, "").strip()
    return int(raw) if raw.isdigit() and int(raw) > 0 else default


def _serve_gunicorn(host: str, port: int) -> None:
    """Serve with gunicorn (pre-fork workers sharing the resolved token).

    The access token and the session key are resolved before the fork,
    so every worker accepts the same login; the job keys live in the
    shared ``$GTOPT_GUI_JOB_KEYS_FILE``.
    """
    try:
        # pylint: disable-next=import-outside-toplevel
        from gunicorn.app.base import BaseApplication
    except ImportError:
        print("Error: gunicorn is not installed (pip install gunicorn)", file=sys.stderr)
        sys.exit(2)

    bind = f"[{host}]:{port}" if ":" in host else f"{host}:{port}"
    options = {
        "bind": bind,
        "workers": _positive_env(WORKERS_ENV, 2),
        "threads": _positive_env(THREADS_ENV, 4),
        "worker_class": "gthread",
        "proc_name": "gtopt-gui",
        # Large uploads / result downloads are proxied synchronously.
        "timeout": 0,
    }

    class _GuiApplication(BaseApplication):  # pylint: disable=abstract-method
        def load_config(self):
            cfg = cast(Any, self.cfg)  # set up by BaseApplication.__init__
            for key, value in options.items():
                cfg.set(key, value)

        def load(self):
            return app

    app.logger.info("serving with gunicorn on %s", bind)
    _GuiApplication().run()


def _serve(host: str, port: int, debug: bool) -> None:
    """Run the WSGI app: waitress or gunicorn (production) or the Werkzeug dev server."""
    choice = os.environ.get(SERVER_ENV, "auto").strip().lower() or "auto"
    if choice not in _SERVERS:
        print(f"Error: {SERVER_ENV}={choice!r} is invalid; use one of {_SERVERS}", file=sys.stderr)
        sys.exit(2)
    if not debug and choice == "gunicorn":
        _serve_gunicorn(host, port)
        return
    if not debug and choice in ("auto", "waitress"):
        try:
            # pylint: disable-next=import-outside-toplevel
            from waitress import serve
        except ImportError:
            if choice == "waitress":
                print("Error: waitress is not installed", file=sys.stderr)
                sys.exit(2)
        else:
            app.logger.info("serving with waitress on %s:%s", host, port)
            serve(app, host=host, port=port, threads=8, ident="gtopt-gui")
            return
    if not is_loopback_host(host):
        app.logger.warning(
            "serving a non-loopback address with the Werkzeug development "
            "server; install waitress or gunicorn for production"
        )
    app.run(host=host, port=port, debug=debug)


def run_server(host: str, port: int, debug: bool = False) -> None:
    """Resolve the access token for *host*, print the login link and serve."""
    error = check_debug_host(host, debug)
    if error:
        print(f"Error: {error}", file=sys.stderr)
        sys.exit(2)
    try:
        security.csrf_required()  # validates GTOPT_GUI_CSRF
        policy_error = security.bind_policy_error(host)
        token, generated = security.resolve_auth_token(host)
    except ValueError as exc:
        print(f"Error: {exc}", file=sys.stderr)
        sys.exit(2)
    if policy_error:
        print(f"Error: {policy_error}", file=sys.stderr)
        sys.exit(2)
    app.config[GUI_PORT_ENV] = port
    app.config[AUTH_TOKEN_CONFIG] = token
    if token:
        how = "generated" if generated else f"from ${security.AUTH_TOKEN_ENV}"
        print(f"Access token required ({how}).  Log in with:", file=sys.stderr)
        print(f"    {security.login_url(host, port, token)}", file=sys.stderr)
    elif not is_loopback_host(host):
        print(
            f"Warning: authentication disabled ({security.AUTH_MODE_ENV}=off) on "
            f"non-loopback host '{host}'",
            file=sys.stderr,
        )
    _serve(host, port, debug)


def main():
    """Run the guiservice (loopback by default; token auth off-loopback)."""
    debug = os.environ.get("FLASK_DEBUG", "0") == "1"
    port = int(os.environ.get("GTOPT_GUI_PORT", "5001"))
    host = os.environ.get("GTOPT_GUI_HOST", DEFAULT_HOST)
    run_server(host, port, debug)


if __name__ == "__main__":
    main()
