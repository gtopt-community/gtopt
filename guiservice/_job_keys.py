"""Per-job access keys the GUI keeps for the jobs it submits.

When the webservice runs in job-key mode (``GTOPT_WEBSERVICE_JOB_KEYS``,
on by default for a non-loopback webservice) ``POST /api/jobs`` returns
a ``jobKey`` and every later request for that job must carry it in
``X-GTOpt-Job-Key``.  The GUI keeps the keys server side (the browser
never sees them) and adds the header to every request it proxies.

* ``GTOPT_GUI_JOB_KEYS_FILE``: where the keys are kept, so they survive
  a restart and are shared by several worker processes.  Default
  ``$XDG_STATE_HOME/gtopt/gui_job_keys.json`` (``~/.local/state/...``),
  written with mode ``0600``; ``none`` keeps them in memory only.

Without job-key mode the webservice returns no key, nothing is stored
and no header is sent: the loopback single-user setup is unchanged.
"""

from __future__ import annotations

import json
import os
import re
import tempfile
import threading
from collections.abc import Mapping

JOB_KEYS_FILE_ENV = "GTOPT_GUI_JOB_KEYS_FILE"
JOB_KEY_HEADER = "X-GTOpt-Job-Key"
#: Keys sent with ``GET /api/jobs`` (newest first): bounds the header size.
MAX_LISTED_KEYS = 200
#: Keys kept at most (oldest dropped first).
MAX_STORED_KEYS = 5000

_KEY_RE = re.compile(r"^[A-Za-z0-9_-]{16,128}$")
_TOKEN_RE = re.compile(r"^[A-Za-z0-9_-]{1,128}$")


def default_keys_file(environ: Mapping[str, str] | None = None) -> str | None:
    """Path of the key file (``None``: memory only)."""
    env = os.environ if environ is None else environ
    raw = env.get(JOB_KEYS_FILE_ENV, "").strip()
    if raw.lower() == "none":
        return None
    if raw:
        return raw
    base = env.get("XDG_STATE_HOME") or os.path.join(os.path.expanduser("~"), ".local", "state")
    return os.path.join(base, "gtopt", "gui_job_keys.json")


class JobKeyStore:
    """Thread-safe ``token -> key`` map, optionally mirrored to a file."""

    def __init__(self, path: str | None) -> None:
        self.path = path
        self._lock = threading.Lock()
        self._keys: dict[str, str] = {}
        self._reload()

    def _reload(self) -> None:
        if not self.path:
            return
        try:
            with open(self.path, encoding="utf-8") as fh:
                data = json.load(fh)
        except (OSError, ValueError):
            return
        if isinstance(data, dict):
            for token, key in data.items():
                if valid_token(token) and valid_key(key):
                    self._keys.setdefault(token, key)

    def _save(self) -> None:
        if not self.path:
            return
        directory = os.path.dirname(self.path) or "."
        os.makedirs(directory, mode=0o700, exist_ok=True)
        fd, tmp = tempfile.mkstemp(dir=directory, prefix=".job_keys-")
        try:
            with os.fdopen(fd, "w", encoding="utf-8") as fh:
                json.dump(self._keys, fh)
            os.chmod(tmp, 0o600)
            os.replace(tmp, self.path)
        except OSError:
            if os.path.exists(tmp):
                os.unlink(tmp)
            raise

    def put(self, token: str, key: str) -> bool:
        """Remember *key* for *token*; False when either is malformed."""
        if not (valid_token(token) and valid_key(key)):
            return False
        with self._lock:
            self._reload()
            self._keys.pop(token, None)
            self._keys[token] = key
            while len(self._keys) > MAX_STORED_KEYS:
                self._keys.pop(next(iter(self._keys)))
            self._save()
        return True

    def get(self, token: str) -> str | None:
        """Key of *token* (re-reading the file once on a miss)."""
        with self._lock:
            key = self._keys.get(token)
            if key is None:
                self._reload()
                key = self._keys.get(token)
        return key

    def recent(self, limit: int = MAX_LISTED_KEYS) -> list[str]:
        """The newest *limit* keys."""
        with self._lock:
            self._reload()
            return list(self._keys.values())[-limit:][::-1]


def valid_key(key: object) -> bool:
    return isinstance(key, str) and bool(_KEY_RE.fullmatch(key))


def valid_token(token: object) -> bool:
    return isinstance(token, str) and bool(_TOKEN_RE.fullmatch(token))
