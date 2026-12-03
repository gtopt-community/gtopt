# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bulk fetch of the Infotécnica elements and sheets an AC model needs.

Every request goes through the :class:`~gtopt_shared.infotecnica.
PoliteCache` (one file per URL), so a run that is interrupted resumes
where it stopped and a rerun costs no requests.  ``refresh="lists"``
refetches only the element lists (new or retired installations) and
keeps the cached sheets; ``refresh="all"`` refetches everything.
"""

from __future__ import annotations

import logging
from collections.abc import Callable
from dataclasses import dataclass, field
from typing import Any, Protocol

logger = logging.getLogger(__name__)

#: name -> API list path.
LISTS: dict[str, str] = {
    "subestaciones": "/subestaciones/",
    "barras": "/barras/",
    "panos": "/panos/",
    "conexiones": "/conexiones/",
    "taps": "/taps/",
    "secciones_tramos": "/secciones-tramos/extended/",
    "tramos": "/tramos/",
    "transformadores_2d": "/transformadores-2d/",
    "transformadores_3d": "/transformadores-3d/",
    "unidades": "/unidades-generadoras/",
    "reactores": "/reactores/",
    "bancos_condensadores": "/bancos-condensadores/",
    "condensadores_series": "/condensadores-series/",
    "condensadores_sincronos": "/condensadores-sincronos/",
    "cer": "/compensadores-estaticos-reactivos/",
    "compensadores_activos": "/compensadores-activos/",
}

#: list name -> (API element slug, sheet slugs).
FICHAS: dict[str, tuple[str, tuple[str, ...]]] = {
    "secciones_tramos": ("secciones-tramos", ("general",)),
    "transformadores_2d": ("transformadores-2d", ("general",)),
    "transformadores_3d": ("transformadores-3d", ("general",)),
    "unidades": ("unidades-generadoras", ("general", "generadores")),
    "reactores": ("reactores", ("general",)),
    "bancos_condensadores": ("bancos-condensadores", ("general",)),
    "condensadores_series": ("condensadores-series", ("general",)),
    "condensadores_sincronos": ("condensadores-sincronos", ("general",)),
    "cer": ("compensadores-estaticos-reactivos", ("general",)),
    "compensadores_activos": ("compensadores-activos", ("general",)),
}


class Client(Protocol):
    """What the fetcher needs from :class:`InfotecnicaClient`."""

    def list_all(self, path: str, page_size: int = 1000) -> list[dict[str, Any]]:
        """Every record of a list endpoint."""

    def ficha(self, element: str, ident: int, slug: str = "general") -> Any:
        """One technical sheet."""

    def forget(self, path: str) -> bool:
        """Drop one cached path."""


@dataclass
class RawData:
    """Element lists and sheets as returned by the API."""

    lists: dict[str, list[dict[str, Any]]] = field(default_factory=dict)
    fichas: dict[tuple[str, int, str], Any] = field(default_factory=dict)
    errors: list[str] = field(default_factory=list)

    def items(self, name: str) -> list[dict[str, Any]]:
        """Records of one list (empty when not fetched)."""
        return self.lists.get(name, [])

    def ficha(self, element: str, ident: Any, slug: str = "general") -> Any:
        """A cached sheet (``{}`` when absent)."""
        try:
            return self.fichas.get((element, int(ident), slug), {})
        except (TypeError, ValueError):
            return {}


def fetch(
    client: Client,
    lists: tuple[str, ...] | None = None,
    with_fichas: bool = True,
    refresh: str = "none",
    max_fichas: int | None = None,
    progress: Callable[[str, int, int], None] | None = None,
) -> RawData:
    """Fetch the lists (and their sheets) into a :class:`RawData`.

    ``max_fichas`` caps the sheets read per list (quick runs); errors on
    single sheets are recorded and skipped, never fatal."""
    names = lists or tuple(LISTS)
    raw = RawData()
    for name in names:
        path = LISTS[name]
        if refresh in ("lists", "all"):
            client.forget(path)
        raw.lists[name] = client.list_all(path)
        logger.info("%s: %d records", name, len(raw.lists[name]))
    if not with_fichas:
        return raw
    for name in names:
        if name not in FICHAS:
            continue
        element, slugs = FICHAS[name]
        recs = [r for r in raw.lists[name] if r.get("id") is not None]
        recs = recs[:max_fichas] if max_fichas else recs
        total = len(recs) * len(slugs)
        done = 0
        for rec in recs:
            ident = rec["id"]
            for slug in slugs:
                if refresh == "all":
                    client.forget(f"/{element}/{ident}/fichas-tecnicas/{slug}/")
                try:
                    raw.fichas[(element, int(ident), slug)] = client.ficha(
                        element, int(ident), slug
                    )
                except (OSError, ValueError) as e:
                    raw.errors.append(f"{element}/{ident}/{slug}: {e}")
                    logger.warning("%s/%s/%s: %s", element, ident, slug, e)
                done += 1
                if progress is not None and (done % 200 == 0 or done == total):
                    progress(name, done, total)
    return raw
