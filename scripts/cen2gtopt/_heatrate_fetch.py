# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fetch CEN specific-consumption letters from the Infotécnica API.

Public REST API, no login: ``https://api-infotecnica.coordinador.cl/v1``

* ``/unidades-generadoras/`` -- every generating unit (``id, nombre,
  central_nombre, tipo_tecnologia_nombre, id_combustible, ...``);
* ``/unidades-generadoras/{id}/fichas-tecnicas/general/`` -- technical
  sheet rows; row ``11.1.41 Curva de consumo especifico de las unidades
  generadoras`` names the CEN letter in force (``DE06230-22``, a file
  name, or ``PENDIENTE``);
* ``/unidades-generadoras/{id}/documentos/`` and
  ``.../documentos/{doc_id}/`` -- the unit's annexes and their download.

Every request goes through an on-disk cache with a pause between
requests (``dlr2gtopt._towers.PoliteCache``) and a generic User-Agent.
Nothing downloaded is meant for the repository.
"""

from __future__ import annotations

import json
import logging
import re
import urllib.request
import zipfile
from collections.abc import Callable
from pathlib import Path
from typing import Any

from dlr2gtopt._towers import PoliteCache

from cen2gtopt._heatrate_cen import ascii_fold, normalize_letter_ref

logger = logging.getLogger("cen2gtopt.heat_rate")

INFOTECNICA_API = "https://api-infotecnica.coordinador.cl/v1"
USER_AGENT = "gtopt-cen2gtopt/1.0"
FIELD_CEN_CURVE = "11.1.41"
DEFAULT_TECH_REGEX = r"^Termoel|^Cogeneraci"

HttpGet = Callable[[str], bytes]


def http_get(url: str, timeout: float = 300.0) -> bytes:
    """Plain HTTPS GET with a generic User-Agent."""
    req = urllib.request.Request(  # noqa: S310 - callers pass https URLs
        url, headers={"User-Agent": USER_AGENT}
    )
    with urllib.request.urlopen(req, timeout=timeout) as r:  # noqa: S310
        return bytes(r.read())


# Annex names that may carry an establishment letter / CEN table, and
# names that are known not to (test reports, minimum-load letters ...).
_CANDIDATE = re.compile(
    r"\bDE[\s_-]*\d{3,5}\s*-\s*\d{2}|consumo.?espec|curva.?cen|\bcen\b|"
    r"establec|aceptaci|actualizaci",
    re.IGNORECASE,
)
_EXCLUDE = re.compile(
    r"informe|minimo.?tecnico|arranque|potencia.?maxima|impacto.?ambiental|"
    r"diagrama|manual|protecci|unilineal|justificaci|curvas?.?generador",
    re.IGNORECASE,
)


def _alnum(text: str) -> str:
    return re.sub(r"[^a-z0-9]", "", ascii_fold(text).lower())


def matches_field_ref(name: str, ref: str | None) -> bool:
    """True when an annex is the one named by field 11.1.41: same
    ``DE nnnnn-yy`` reference, or the field's file name (without
    extension / ``Anexo (...)`` wrapper) contained in the annex name."""
    if not ref:
        return False
    rref = normalize_letter_ref(ascii_fold(ref))
    if rref is not None:
        return normalize_letter_ref(ascii_fold(name)) == rref
    base = re.sub(r"^\s*anexo\s*\(|\)\s*$", "", ascii_fold(ref), flags=re.I)
    base = _alnum(re.sub(r"\.\w{2,4}\s*$", "", base.strip()))
    return len(base) >= 6 and base in _alnum(name)


def is_candidate_doc(name: str, ref: str | None = None) -> bool:
    """True when an annex name looks like a CEN establishment letter.

    The document named by field 11.1.41 (``ref``) is always a
    candidate."""
    if matches_field_ref(name, ref):
        return True
    folded = ascii_fold(name)
    if _EXCLUDE.search(folded):
        return False
    return bool(_CANDIDATE.search(folded))


def cen_curve_field(ficha: Any) -> dict[str, Any] | None:
    """The ``11.1.41`` row of a technical sheet (dict or list of rows)."""
    rows = ficha.values() if isinstance(ficha, dict) else ficha or []
    for r in rows:
        if not isinstance(r, dict):
            continue
        label = str(r.get("nombre_concepto") or r.get("rotulo_fila") or "")
        if label.strip().startswith(FIELD_CEN_CURVE):
            return {
                "valor_texto": r.get("valor_texto"),
                "estado": r.get("estado_certificacion_nombre"),
                "fecha_modificacion": r.get("fecha_modificacion"),
            }
    return None


class InfotecnicaUnits:
    """Read-only cached client for generating units and their annexes."""

    def __init__(self, cache: PoliteCache, api: str = INFOTECNICA_API) -> None:
        self.cache = cache
        self.api = api.rstrip("/")

    def _json(self, key: str, path: str) -> Any:
        return json.loads(self.cache.fetch(key, f"{self.api}/{path}"))

    def units(self) -> list[dict[str, Any]]:
        """Every generating unit."""
        data = self._json("unidades_generadoras.json", "unidades-generadoras/")
        return list(data.get("results", data) if isinstance(data, dict) else data)

    def ficha(self, unit_id: int) -> Any:
        """General technical sheet of a unit."""
        return self._json(
            f"ft_{unit_id}.json",
            f"unidades-generadoras/{unit_id}/fichas-tecnicas/general/",
        )

    def documents(self, unit_id: int) -> list[dict[str, Any]]:
        """Annex list of a unit."""
        return list(
            self._json(
                f"docs_{unit_id}.json", f"unidades-generadoras/{unit_id}/documentos/"
            )
        )

    def download(self, unit_id: int, doc: dict[str, Any]) -> Path:
        """Download (or reuse) one annex; returns its cached path."""
        ext = str(doc.get("extension") or "").lower()
        key = f"files/doc_{doc['id']}{ext}"
        self.cache.fetch(
            key, f"{self.api}/unidades-generadoras/{unit_id}/documentos/{doc['id']}/"
        )
        return self.cache.cache_dir / key


def select_units(
    units: list[dict[str, Any]],
    name_regex: str | None = None,
    central_regex: str | None = None,
    tech_regex: str | None = DEFAULT_TECH_REGEX,
) -> list[dict[str, Any]]:
    """Units whose ``nombre`` / ``central_nombre`` / technology match
    (case- and accent-insensitive; ``None`` = no filter)."""

    def ok(rx: str | None, value: Any) -> bool:
        if not rx:
            return True
        return re.search(ascii_fold(rx), ascii_fold(str(value or "")), re.I) is not None

    return [
        u
        for u in units
        if ok(name_regex, u.get("nombre"))
        and ok(central_regex, u.get("central_nombre"))
        and ok(tech_regex, u.get("tipo_tecnologia_nombre"))
    ]


def fetch_units(
    client: InfotecnicaUnits,
    units: list[dict[str, Any]],
    max_doc_mb: float = 25.0,
) -> list[dict[str, Any]]:
    """Field 11.1.41 and the candidate letters of every unit.

    Returns one manifest entry per unit: ``unit_id, unit, central,
    technology, field_11_1_41, docs`` where ``docs`` lists the candidate
    annexes (newest first) with ``path`` (downloaded) or ``skipped``.
    """
    out: list[dict[str, Any]] = []
    for u in units:
        uid = int(u["id"])
        field = cen_curve_field(client.ficha(uid))
        ref = (field or {}).get("valor_texto") or None
        docs = []
        for d in sorted(
            client.documents(uid),
            key=lambda d: str(d.get("fecha_modificacion") or ""),
            reverse=True,
        ):
            name = str(d.get("nombre") or d.get("filename") or "")
            if not is_candidate_doc(name, ref):
                continue
            entry = {
                "doc_id": int(d["id"]),
                "doc_name": name,
                "extension": str(d.get("extension") or "").lower(),
                "filesize_kb": d.get("filesize"),
                "fecha_modificacion": d.get("fecha_modificacion"),
                "is_field_ref": matches_field_ref(name, ref),
            }
            size_kb = float(d.get("filesize") or 0.0)
            if size_kb > max_doc_mb * 1024.0:
                entry["skipped"] = f"larger than {max_doc_mb:g} MB"
            elif entry["extension"] not in (".pdf", ".zip"):
                entry["skipped"] = f"extension {entry['extension']!r}"
            else:
                try:
                    entry["path"] = str(client.download(uid, d))
                except OSError as e:
                    entry["skipped"] = f"download failed: {e}"
            docs.append(entry)
        out.append(
            {
                "unit_id": uid,
                "unit": u.get("nombre"),
                "central": u.get("central_nombre"),
                "technology": u.get("tipo_tecnologia_nombre"),
                "field_11_1_41": field,
                "docs": docs,
            }
        )
        logger.info(
            "unit %s %s: 11.1.41=%r, %d candidate docs",
            uid,
            u.get("nombre"),
            ref,
            len(docs),
        )
    return out


_ZIP_MEMBER_EXCLUDE = re.compile(r"informe", re.IGNORECASE)


def pdf_members(path: Path, max_member_mb: float = 25.0) -> list[tuple[str, bytes]]:
    """``[(member name, bytes)]`` of the PDFs inside a zip annex (test
    reports and oversized members skipped).  Members are read in memory,
    never extracted to disk paths taken from the archive."""
    out: list[tuple[str, bytes]] = []
    with zipfile.ZipFile(path) as zf:
        for info in zf.infolist():
            name = info.filename
            if info.is_dir() or not name.lower().endswith(".pdf"):
                continue
            if _ZIP_MEMBER_EXCLUDE.search(ascii_fold(name)):
                logger.info("%s: skip zip member %s (report)", path.name, name)
                continue
            if info.file_size > max_member_mb * 1024 * 1024:
                logger.info("%s: skip zip member %s (size)", path.name, name)
                continue
            with zf.open(info) as fh:
                out.append((name, fh.read()))
    return out
