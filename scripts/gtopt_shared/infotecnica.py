# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Shared, polite client of the CEN Infotécnica public REST API.

Infotécnica (Coordinador Eléctrico Nacional, Chile) publishes the
technical data of every SEN installation at
``https://api-infotecnica.coordinador.cl/v1`` (JSON, no login; spec at
``https://api-infotecnica.coordinador.cl/?format=openapi``).  The data
belong to the CEN: tools fetch them on demand into a local cache and
never embed or redistribute them.

Used by ``dlr2gtopt`` (tower lists), ``re2gtopt`` (plant inventory) and
``infotec2gtopt`` (AC network).  The pieces:

:class:`PoliteCache`
    file cache in front of an HTTP getter: a pause between requests
    (rate limit), retries with exponential backoff on transient errors,
    one file per URL so an interrupted bulk fetch resumes where it
    stopped.
:class:`InfotecnicaClient`
    JSON GET of an API path through the cache, transparent pagination
    of the ``{count, next, results}`` envelope, technical sheets
    (``/{element}/{id}/fichas-tecnicas/{slug}/``).

The User-Agent names the tool only (generic client name, project URL);
never a person.
"""

from __future__ import annotations

import json
import logging
import math
import re
import time
import unicodedata
import urllib.parse
import urllib.request
from collections.abc import Callable
from pathlib import Path
from typing import Any

from gtopt_shared.net import require_http_url

logger = logging.getLogger(__name__)

INFOTECNICA_API = "https://api-infotecnica.coordinador.cl/v1"
USER_AGENT = "gtopt-infotecnica/1.0 (+https://github.com/gtopt-community/gtopt)"

HttpGet = Callable[[str], bytes]


def urllib_get(
    url: str,
    timeout: float = 120.0,
    user_agent: str = USER_AGENT,
    accept: str = "application/json",
) -> bytes:
    """HTTPS GET with a generic User-Agent and verified certificates.

    ``accept`` is the ``Accept`` header: JSON for the API, ``*/*`` for
    document downloads (PDF / zip annexes).

    The scheme is checked (:func:`gtopt_shared.net.require_http_url`) and
    trust comes from :func:`gtopt_operators.tls.ssl_context` (system store
    plus certifi, or ``$GTOPT_CA_BUNDLE``); a certificate failure raises
    :class:`gtopt_operators.tls.TlsVerificationError` naming the fix.
    """
    # Imported here: gtopt_operators itself imports gtopt_shared.
    from gtopt_operators.tls import (  # pylint: disable=import-outside-toplevel
        raise_if_tls_failure,
        ssl_context,
    )

    req = urllib.request.Request(  # noqa: S310 - scheme checked
        require_http_url(url),
        headers={"User-Agent": user_agent, "Accept": accept},
    )
    try:
        with urllib.request.urlopen(  # noqa: S310
            req, timeout=timeout, context=ssl_context()
        ) as r:
            return bytes(r.read())
    except OSError as exc:
        raise_if_tls_failure(exc, url)
        raise


class PoliteCache:
    """File cache in front of an HTTP getter, with a pause between requests."""

    def __init__(
        self,
        cache_dir: Path,
        get: HttpGet | None = None,
        pause: float = 3.0,
        sleep: Callable[[float], None] = time.sleep,
        retries: int = 0,
        backoff: float = 30.0,
    ) -> None:
        self.cache_dir = cache_dir
        self.get = get or urllib_get
        self.pause = pause
        self.sleep = sleep
        self.retries = retries
        self.backoff = backoff
        self._last = -math.inf
        self.requests = 0
        self.hits = 0

    def path_of(self, key: str) -> Path:
        """Cache file of ``key``."""
        return self.cache_dir / key

    def fetch(self, key: str, url: str) -> bytes:
        """Return the cached body for ``key`` or GET ``url`` and cache it.

        Transient failures (dropped connections, timeouts, HTTP 429/5xx) are
        retried ``retries`` times, waiting ``backoff * 2**k`` seconds; other
        HTTP errors (4xx) are raised at once.  The body is written to a
        temporary file and renamed, so a killed run never leaves a
        truncated cache entry."""
        path = self.path_of(key)
        if path.exists():
            self.hits += 1
            return path.read_bytes()
        body = b""
        for attempt in range(self.retries + 1):
            wait = self._last + self.pause - time.monotonic()
            if wait > 0:
                self.sleep(wait)
            try:
                body = self.get(url)
                break
            except OSError as e:
                self._last = time.monotonic()
                code = getattr(e, "code", None)
                permanent = isinstance(code, int) and code < 500 and code != 429
                if permanent or attempt == self.retries:
                    raise
                logger.warning("retry %d/%d after %s", attempt + 1, self.retries, e)
                self.sleep(self.backoff * 2**attempt)
        self._last = time.monotonic()
        self.requests += 1
        path.parent.mkdir(parents=True, exist_ok=True)
        tmp = path.with_name(path.name + ".part")
        tmp.write_bytes(body)
        tmp.replace(path)
        return body

    def forget(self, key: str) -> bool:
        """Drop one cache entry (to refresh it); True when it existed."""
        path = self.path_of(key)
        if path.exists():
            path.unlink()
            return True
        return False


def cache_key(path: str) -> str:
    """Cache file name of an API path (``/barras/?id=1`` -> ``barrasid1``)."""
    t = unicodedata.normalize("NFKD", str(path)).encode("ascii", "ignore").decode()
    return "infotecnica/" + re.sub(r"[^a-z0-9]", "", t.lower()) + ".json"


class InfotecnicaClient:
    """Read-only JSON client of the Infotécnica API (cached, polite)."""

    def __init__(self, cache: PoliteCache, base: str = INFOTECNICA_API) -> None:
        self.cache = cache
        self.base = base.rstrip("/")

    def key(self, path: str) -> str:
        """Cache key of an API path."""
        return cache_key(path)

    def get(self, path: str) -> Any:
        """JSON of an API path (``/barras/``), cached."""
        return json.loads(self.cache.fetch(self.key(path), self.base + path))

    def list_all(self, path: str, page_size: int = 1000) -> list[dict[str, Any]]:
        """Every record of a list endpoint.

        Plain JSON lists are returned as they are; the paginated envelope
        ``{count, next, results}`` is followed page by page (each page
        cached on its own, so an interrupted listing resumes)."""
        data = self.get(path)
        if isinstance(data, list):
            return data
        if not isinstance(data, dict) or "results" not in data:
            return []
        if data.get("next") is None:
            return list(data["results"])
        out: list[dict[str, Any]] = []
        sep = "&" if "?" in path else "?"
        page = 1
        while True:
            body = self.get(f"{path}{sep}page={page}&page_size={page_size}")
            out.extend(body.get("results", []))
            if not body.get("next"):
                return out
            page += 1

    def ficha(self, element: str, ident: int, slug: str = "general") -> Any:
        """A technical sheet: dict of rows keyed by row id (``{}`` if absent)."""
        try:
            return self.get(f"/{element}/{ident}/fichas-tecnicas/{slug}/")
        except OSError as e:
            if getattr(e, "code", None) == 404:
                return {}
            raise

    def forget(self, path: str) -> bool:
        """Drop the cached copy of one path (forces a refetch)."""
        return self.cache.forget(self.key(path))

    @staticmethod
    def quote(text: str) -> str:
        """URL-quote a query value."""
        return urllib.parse.quote(text)
