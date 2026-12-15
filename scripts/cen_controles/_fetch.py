# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Polite, resumable fetch of the unit sheets and control annexes.

Every JSON request goes through :class:`gtopt_shared.infotecnica.
InfotecnicaClient` (one cache file per URL, pause between requests,
retries with backoff); annexes go through a second
:class:`~gtopt_shared.infotecnica.PoliteCache` rooted at the PDF
directory (``<unit id>/<doc id><ext>``), so an interrupted run resumes
and a rerun costs no request.
"""

from __future__ import annotations

import logging
import re
from collections.abc import Callable, Iterable
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Protocol

from cen_controles._sheets import (
    IBR_TECH,
    TURBINE_SHEETS,
    UnitSheets,
    fold,
    parse_sheets,
)

logger = logging.getLogger(__name__)

UNIT_LIST = "/unidades-generadoras/"
UNIT_ELEMENT = "unidades-generadoras"

#: Annex names that carry controller models / their validation.
CONTROL_DOC = re.compile(
    r"\bdct[_ -]|\bdpss[_ -]|\blse[_ -]|\bavr\b|\bpss|excita|regulador|"
    r"gobernador|governor|velocidad|homolog|modelos?\s*(?:matem|dinam)|"
    r"validaci|diagrama\s*de\s*control|sustento\s*controlador|"
    r"implementaci\w*\s*(?:de\s*)?modelo|diagrama\s*de\s*bloque|"
    r"controlador|control\s*de\s*(?:tension|potencia|frecuencia)|"
    r"ppc|plant\s*controller|modelo\s*(?:dinamico|rms)|parametros\s*(?:del\s*)?modelo",
)
#: Annexes never worth downloading for the census.
SKIP_DOC = re.compile(
    r"proteccion|unilineal|manual|placa|plano|layout|caldera|boiler|"
    r"consumo\s*espec|partida|arranque|impacto\s*ambiental|^(?:cm|pq|limexc)_|"
    r"capabilidad|performance|rendimiento|hidrolog|curva\s*de\s*embalse",
)
DOC_EXT = frozenset({".pdf", ".zip", ".rar", ".7z"})


class Client(Protocol):
    """What the fetcher needs from :class:`InfotecnicaClient`."""

    def list_all(self, path: str, page_size: int = 1000) -> list[dict[str, Any]]:
        """Every record of a list endpoint."""

    def ficha(self, element: str, ident: int, slug: str = "general") -> Any:
        """One technical sheet."""

    def get(self, path: str) -> Any:
        """JSON of an API path."""

    def key(self, path: str) -> str:
        """Cache key of an API path."""

    @property
    def cache(self) -> Any:
        """The :class:`PoliteCache` behind the client."""


class Downloader(Protocol):
    """What the fetcher needs from the annex cache."""

    cache_dir: Path

    def fetch(self, key: str, url: str) -> bytes:
        """Body of ``url``, cached under ``key``."""


@dataclass
class UnitRaw:
    """One unit: list record, parsed sheets, annex list, local annexes."""

    unit: dict[str, Any]
    sheets: UnitSheets = field(default_factory=UnitSheets)
    documents: list[dict[str, Any]] = field(default_factory=list)
    #: doc id -> local file of the downloaded control annexes.
    files: dict[int, Path] = field(default_factory=dict)
    errors: list[str] = field(default_factory=list)

    @property
    def uid(self) -> int:
        """Infotécnica unit id."""
        return int(self.unit["id"])

    @property
    def tech(self) -> int:
        """Technology id."""
        return int(self.unit.get("id_tipo_tecnologia") or 0)

    @property
    def is_ibr(self) -> bool:
        """True for PV / wind / PV + storage units."""
        return self.tech in IBR_TECH


def _alnum(text: str) -> str:
    return re.sub(r"[^a-z0-9]", "", fold(text))


def _strip_ext(name: str) -> str:
    return re.sub(
        r"\.(?:pdf|zip|docx?|xlsx?|dwg)\s*$", "", name.strip(" '\""), flags=re.I
    )


def doc_matches_ref(doc_name: str, ref: str) -> bool:
    """True when an annex is the one a sheet field names."""
    a, b = _alnum(_strip_ext(doc_name)), _alnum(_strip_ext(ref))
    return len(b) >= 5 and (a == b or (len(a) >= 8 and (b in a or a in b)))


def select_documents(
    documents: Iterable[dict[str, Any]],
    refs: Iterable[str] = (),
    max_kb: float = 80_000.0,
) -> list[dict[str, Any]]:
    """Control annexes worth downloading, newest copy of each name first.

    An annex is kept when a sheet field names it or its name looks like a
    controller / model-validation document; drawings, protections and
    oversized files are dropped.  Re-uploads of one name collapse to the
    newest."""
    refs = list(refs)
    newest: dict[str, dict[str, Any]] = {}
    for d in documents:
        ext = str(d.get("extension") or "").lower()
        if ext not in DOC_EXT:
            continue
        name = str(d.get("nombre") or d.get("filename") or "")
        named = any(doc_matches_ref(name, r) for r in refs)
        folded = fold(name)
        if SKIP_DOC.search(folded) or not (named or CONTROL_DOC.search(folded)):
            continue
        if float(d.get("filesize") or 0) > max_kb:
            logger.info("skip %s (%s kB)", name, d.get("filesize"))
            continue
        key = _alnum(name) + ext
        old = newest.get(key)
        if old is None or str(d.get("fecha_modificacion")) > str(
            old.get("fecha_modificacion")
        ):
            newest[key] = d
    return sorted(
        newest.values(), key=lambda d: str(d.get("fecha_modificacion")), reverse=True
    )


def unit_sheets(client: Client, unit: dict[str, Any]) -> list[Any]:
    """The general, generator and prime-mover sheets of a unit.

    A sheet the API does not have (404) leaves a ``.404`` marker in the
    cache, so reruns do not ask for it again."""
    uid = int(unit["id"])
    tech = int(unit.get("id_tipo_tecnologia") or 0)
    slugs = ("general", "generadores", *TURBINE_SHEETS.get(tech, ()))
    out = []
    for slug in slugs:
        path = f"/{UNIT_ELEMENT}/{uid}/fichas-tecnicas/{slug}/"
        marker = client.cache.path_of(client.key(path) + ".404")
        if marker.exists():
            continue
        sheet = client.ficha(UNIT_ELEMENT, uid, slug)
        if sheet:
            out.append(sheet)
        elif not client.cache.path_of(client.key(path)).exists():
            marker.parent.mkdir(parents=True, exist_ok=True)
            marker.touch()
    return out


def fetch_unit(
    client: Client,
    unit: dict[str, Any],
    downloader: Downloader | None = None,
    api: str = "",
    max_kb: float = 80_000.0,
) -> UnitRaw:
    """Sheets, annex list and (with ``downloader``) control annexes."""
    raw = UnitRaw(unit=unit)
    try:
        raw.sheets = parse_sheets(unit_sheets(client, unit))
        docs = client.get(f"/{UNIT_ELEMENT}/{raw.uid}/documentos/")
        raw.documents = list(docs if isinstance(docs, list) else [])
    except OSError as e:
        raw.errors.append(f"sheets: {e}")
        return raw
    if downloader is None:
        return raw
    for d in select_documents(raw.documents, raw.sheets.doc_refs, max_kb):
        ext = str(d.get("extension") or "").lower()
        key = f"{raw.uid}/{d['id']}{ext}"
        url = f"{api}/{UNIT_ELEMENT}/{raw.uid}/documentos/{d['id']}/"
        try:
            downloader.fetch(key, url)
            raw.files[int(d["id"])] = downloader.cache_dir / key
        except OSError as e:
            raw.errors.append(f"doc {d['id']}: {e}")
    return raw


def rank_units(
    units: list[dict[str, Any]],
    mw_of: Callable[[dict[str, Any]], float],
    group: str = "sync",
) -> list[dict[str, Any]]:
    """Units of a group (``sync``, ``ibr`` or ``all``), largest MW first."""
    if group == "sync":
        sel = [
            u for u in units if int(u.get("id_tipo_tecnologia") or 0) not in IBR_TECH
        ]
    elif group == "ibr":
        sel = [u for u in units if int(u.get("id_tipo_tecnologia") or 0) in IBR_TECH]
    else:
        sel = list(units)
    return sorted(sel, key=lambda u: (-mw_of(u), int(u["id"])))
