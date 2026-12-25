# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fetch and cache MATPOWER 8.1 ``case300.m`` (pinned commit + SHA-256)."""

from __future__ import annotations

import hashlib
from pathlib import Path

from gtopt_shared.atomic_write import write_bytes_atomic
from gtopt_shared.download import fetch_bytes, offline, user_cache_dir

UPSTREAM_REPO = "MATPOWER/matpower"
UPSTREAM_COMMIT = "1a828c7af590714499284e36ee9c81273388c594"
RAW_URL = f"https://raw.githubusercontent.com/{UPSTREAM_REPO}/{UPSTREAM_COMMIT}/data/case300.m"
CASE300_SHA256 = "69a90280e999ef533d94656e0fbc08311f1347c962dd2753ff2005ff5e3f9ac5"
_DOWNLOAD_TIMEOUT_S = 60.0


class DataUnavailableError(RuntimeError):
    """``case300.m`` is neither supplied nor cached nor downloadable."""


def cache_dir() -> Path:
    """Directory holding the cached MATPOWER file (``$GTOPT_SC300_DIR``)."""
    return user_cache_dir("sc300", "GTOPT_SC300_DIR")


def fetch_case300(directory: Path | None = None, *, force: bool = False) -> Path:
    """Return the cached, SHA-256-verified path of MATPOWER ``case300.m``."""
    dest = (directory or cache_dir()) / "case300.m"
    if dest.exists() and not force:
        digest = hashlib.sha256(dest.read_bytes()).hexdigest()
        if digest != CASE300_SHA256:
            raise ValueError(
                f"SHA-256 mismatch for cached {dest}: expected {CASE300_SHA256}, "
                f"got {digest} (delete it to re-download)"
            )
        return dest
    if offline():
        raise DataUnavailableError(
            f"case300.m not cached at {dest} and GTOPT_OFFLINE is set; "
            "pass --matpower PATH"
        )
    try:
        data = fetch_bytes(RAW_URL, timeout=_DOWNLOAD_TIMEOUT_S)
    except OSError as exc:
        raise DataUnavailableError(f"cannot download {RAW_URL}: {exc}") from exc
    digest = hashlib.sha256(data).hexdigest()
    if digest != CASE300_SHA256:
        raise ValueError(
            f"SHA-256 mismatch for {RAW_URL}: expected {CASE300_SHA256}, got {digest}"
        )
    return write_bytes_atomic(dest, data)
