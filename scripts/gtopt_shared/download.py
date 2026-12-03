# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Download cache helpers shared by the converters.

Several converters fetch public data on first use (Sienna bundles,
OpenDSS feeders, the CUC workbooks, NREL-118 and RTS-GMLC CSVs) and keep
it in a per-converter cache directory.  They used to carry their own
copies of the same three functions:

* :func:`user_cache_dir` -- ``$<ENV_VAR>`` when set (stripped,
  ``~``-expanded), else ``$XDG_CACHE_HOME/gtopt/<name>``, else
  ``~/.cache/gtopt/<name>``;
* :func:`offline` -- ``GTOPT_OFFLINE`` set to anything but ``""`` / ``"0"``
  forbids network access;
* :func:`fetch_bytes` / :func:`download_to` -- an http(s)-only GET
  (:func:`gtopt_shared.net.require_http_url`), the latter written
  atomically through a ``.part`` file so an interrupted download never
  leaves a truncated cache entry.

The network call goes through ``urllib.request.urlopen`` looked up at call
time, so tests that patch ``urllib.request.urlopen`` keep working.
"""

from __future__ import annotations

import os
import urllib.request
from pathlib import Path

from gtopt_shared.net import require_http_url

#: Default socket timeout of :func:`fetch_bytes` [s].
DEFAULT_TIMEOUT_S = 60.0


def user_cache_dir(name: str, env_var: str | None = None) -> Path:
    """Cache directory ``gtopt/<name>`` of a converter.

    ``env_var`` (when given and set to a non-blank value) overrides the
    location; otherwise ``$XDG_CACHE_HOME`` (or ``~/.cache``) is the base.
    """
    if env_var:
        env = os.environ.get(env_var, "").strip()
        if env:
            return Path(env).expanduser()
    xdg = os.environ.get("XDG_CACHE_HOME", "").strip()
    base = Path(xdg).expanduser() if xdg else Path.home() / ".cache"
    return base / "gtopt" / name


def offline() -> bool:
    """True when ``GTOPT_OFFLINE`` forbids network access."""
    return os.environ.get("GTOPT_OFFLINE", "").strip() not in ("", "0")


def fetch_bytes(url: str, timeout: float = DEFAULT_TIMEOUT_S) -> bytes:
    """GET an http(s) ``url`` and return the body."""
    checked = require_http_url(url)
    with urllib.request.urlopen(checked, timeout=timeout) as resp:  # noqa: S310
        return bytes(resp.read())


def download_to(url: str, dest: Path, timeout: float = DEFAULT_TIMEOUT_S) -> Path:
    """Download ``url`` to ``dest`` atomically (parents created); returns ``dest``."""
    payload = fetch_bytes(url, timeout=timeout)
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmp = dest.with_name(dest.name + ".part")
    tmp.write_bytes(payload)
    tmp.replace(dest)
    return dest
