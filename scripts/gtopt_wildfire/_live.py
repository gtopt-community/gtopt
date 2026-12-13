# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Cache of LIVE (dated) downloads.

A live product changes with every forecast issue, so the cache key holds
the issue tag (e.g. ``2026-12-04T08`` for the 08:00 DMC run): a new issue
is downloaded once, an old one is reused.  ``offline=True`` never touches
the network and returns the most recent cached issue of the product.

The cache lives under ``<cache_root>/<source>/cache/``, through
:class:`dlr2gtopt._towers.PoliteCache` (pause between requests, retries
with backoff on transient failures, atomic writes).  Only the network
request carries a timeout; nothing else is time-limited.
"""

from __future__ import annotations

import json
from dataclasses import asdict, dataclass
from datetime import datetime, timezone
from pathlib import Path

from dlr2gtopt._towers import HttpGet, PoliteCache

DEFAULT_CACHE_ROOT = Path.home() / ".cache" / "gtopt" / "wildfire"


class OfflineMiss(LookupError):
    """``--offline`` and nothing cached for the product."""


@dataclass(frozen=True)
class Fetched:
    """A cached live body and when / what it was."""

    body: bytes
    key: str
    url: str
    issue: str
    fetched_at: str


class LiveCache:
    """Issue-keyed cache of one live source."""

    def __init__(
        self,
        cache_root: Path,
        source: str,
        *,
        offline: bool = False,
        get: HttpGet | None = None,
        pause: float = 2.0,
        retries: int = 2,
    ) -> None:
        self.source = source
        self.offline = offline
        self.dir = cache_root / source / "cache"
        self.cache = PoliteCache(self.dir, get=get, pause=pause, retries=retries)

    def _meta_path(self, key: str) -> Path:
        return self.dir / (key + ".meta.json")

    def fetch(self, product: str, issue: str, url: str, ext: str) -> Fetched:
        """Body of ``product`` for forecast ``issue`` (download once)."""
        key = f"{product}__{issue}{ext}"
        if self.offline:
            return self.latest(product, ext)
        path = self.cache.path_of(key)
        fresh = not path.exists()
        body = self.cache.fetch(key, url)
        meta = self._meta_path(key)
        if fresh or not meta.exists():
            now = datetime.now(timezone.utc).isoformat(timespec="seconds")
            meta.write_text(
                json.dumps(
                    {
                        "url": url,
                        "issue": issue,
                        "fetched_at": now,
                        "source": self.source,
                    }
                ),
                encoding="utf-8",
            )
        info = json.loads(meta.read_text(encoding="utf-8"))
        return Fetched(body, key, url, issue, str(info["fetched_at"]))

    def latest(self, product: str, ext: str) -> Fetched:
        """Most recent cached issue of ``product`` (``--offline``)."""
        hits = sorted(
            p
            for p in self.dir.glob(f"{product}__*{ext}")
            if not p.name.endswith(".meta.json")
        )
        if not hits:
            raise OfflineMiss(
                f"{self.source}: nothing cached for {product} in {self.dir}"
            )
        path = hits[-1]
        key = path.name
        meta = self._meta_path(key)
        info = (
            json.loads(meta.read_text(encoding="utf-8"))
            if meta.exists()
            else {"url": "", "fetched_at": ""}
        )
        issue = key[len(product) + 2 : len(key) - len(ext)]
        return Fetched(
            path.read_bytes(), key, str(info["url"]), issue, str(info["fetched_at"])
        )


@dataclass(frozen=True)
class Provenance:
    """Source, issue and fetch time of one live product (recorded in outputs)."""

    source: str
    product: str
    issue: str
    fetched_at: str
    url: str
    attribution: str

    def to_json(self) -> dict[str, str]:
        """Plain dict."""
        return asdict(self)
