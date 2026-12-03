# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fetch day D's CEN programming inputs (``gtopt-daily fetch``).

Sources (details and terms in docs/scripts/gtopt_daily.md):

* **PCP** (daily PLEXOS UC base + solution) — only on the Programa de
  Operación portal (``programa.coordinador.cl``), whose API needs the
  portal key in ``$GTOPT_CEN_PORTAL_KEY``.  Without it the PCP step
  stops with a message (``--pcp-from`` imports a local copy instead).
* **PLP** — (a) the IPLP bundle in force on D from the same portal (key);
  (b) without a key, the public monthly programme
  ``PLP<YYYYMM>_mensual.zip`` (IPLP inputs + OPLP results) linked from
  the coordinador.cl "Programación mensual" pages: the latest month not
  after D's month.

Layout under ``--root`` (default ``~/data/fuentes/cen``)::

    pcp/<YYYY-MM-DD>/DATOS<d>.zip[.xz], RES<d>.zip[.xz]
    plp/<YYYY-MM>/PLP<YYYYMM>_mensual.zip           (public monthly)
    plp_portal/<YYYY-MM-DD>/IPLP<...>.zip           (portal, in force on D)
    daily/<YYYY-MM-DD>/SOURCES.txt, manifest.json

Every download first lands in a fresh private temporary directory next
to its destination and is moved in place once complete; nothing
downloaded is ever executed.  Extraction (``--extract``) uses
:mod:`gtopt_shared.safe_archive`.
"""

from __future__ import annotations

import hashlib
import json
import logging
import re
import shutil
import tempfile
import zipfile
from collections.abc import Callable
from dataclasses import asdict, dataclass, field
from datetime import date, datetime, timezone
from pathlib import Path
from typing import Any

import requests
from gtopt_shared import safe_archive

_LOG = logging.getLogger("gtopt_daily.fetch")

MONTHLY_INDEX_URL = (
    "https://www.coordinador.cl/operacion/documentos/"
    "estudios-de-la-programacion-de-la-operacion/programacion-mensual/"
    "{year}-programacion-mensual/"
)
PCP_PAGE = "https://programa.coordinador.cl/operacion/pcp/bases-modelo"
TERMS = (
    "Coordinador Electrico Nacional (CEN), Chile: public publication, no open "
    "licence stated, CEN keeps all rights; use for analysis, cite the CEN, do "
    "not redistribute (link instead)"
)
USER_AGENT = "gtopt-daily-fetch (+https://github.com/gtopt-community/gtopt)"

_PLP_MONTHLY_RX = re.compile(
    r"https://www\.coordinador\.cl/wp-content/uploads/(\d{4})/(\d{2})/"
    r"PLP(\d{6})_mensual\.zip",
    re.IGNORECASE,
)

#: Index-page HTTP timeout [s] (an admin probe, not a compute step).
INDEX_TIMEOUT_S = 60


@dataclass
class SourceRecord:
    """One fetched file, as written to SOURCES.txt / manifest.json."""

    path: str
    description: str
    url: str
    sha256: str
    bytes: int
    retrieved: str
    terms: str = TERMS
    published: str | None = None


@dataclass
class FetchResult:
    """Outcome of one ``fetch`` run."""

    day: str
    records: list[SourceRecord] = field(default_factory=list)
    problems: list[str] = field(default_factory=list)


def sha256_of(path: Path) -> str:
    """Hex SHA-256 of a file."""
    h = hashlib.sha256()
    with path.open("rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_monthly_links(html: str) -> dict[str, str]:
    """``{YYYYMM: url}`` of the PLP monthly bundles linked from a page."""
    out: dict[str, str] = {}
    for m in _PLP_MONTHLY_RX.finditer(html):
        out[m.group(3)] = m.group(0)
    return out


def pick_monthly(links: dict[str, str], day: date) -> tuple[str, str] | None:
    """Latest monthly bundle whose PLP month is not after D's month."""
    limit = f"{day.year:04d}{day.month:02d}"
    cands = sorted(k for k in links if k <= limit)
    if not cands:
        return None
    return cands[-1], links[cands[-1]]


Getter = Callable[..., Any]


def monthly_links(day: date, get: Getter = requests.get) -> dict[str, str]:
    """Links of D's year page plus the previous year's (January runs)."""
    links: dict[str, str] = {}
    for year in (day.year - 1, day.year):
        url = MONTHLY_INDEX_URL.format(year=year)
        resp = get(url, headers={"User-Agent": USER_AGENT}, timeout=INDEX_TIMEOUT_S)
        if resp.status_code == 404:
            continue
        resp.raise_for_status()
        links.update(parse_monthly_links(resp.text))
    return links


def download(url: str, dest: Path, get: Getter = requests.get) -> Path:
    """Stream *url* into *dest* through a fresh private temporary dir."""
    dest.parent.mkdir(parents=True, exist_ok=True)
    tmpdir = Path(tempfile.mkdtemp(prefix=".dl-", dir=dest.parent))
    try:
        part = tmpdir / dest.name
        # no timeout on the body transfer: large bundles over slow links
        with get(url, headers={"User-Agent": USER_AGENT}, stream=True) as r:
            r.raise_for_status()
            with part.open("wb") as fh:
                for chunk in r.iter_content(chunk_size=1 << 20):
                    if chunk:
                        fh.write(chunk)
        part.replace(dest)
    finally:
        shutil.rmtree(tmpdir, ignore_errors=True)
    return dest


def _record(
    path: Path, root: Path, desc: str, url: str, published: str | None = None
) -> SourceRecord:
    return SourceRecord(
        path=str(path.relative_to(root)),
        description=desc,
        url=url,
        sha256=sha256_of(path),
        bytes=path.stat().st_size,
        # timezone.utc, not datetime.UTC: mypy targets Python 3.10.
        retrieved=datetime.now(timezone.utc).date().isoformat(),  # noqa: UP017
        published=published,
    )


def fetch_plp_monthly(
    day: date, root: Path, get: Getter = requests.get, month: str | None = None
) -> SourceRecord:
    """Public monthly PLP bundle in force on *day* (no key needed)."""
    links = monthly_links(day, get)
    if month is not None:
        if month not in links:
            raise FileNotFoundError(f"PLP{month}_mensual.zip is not linked")
        pick: tuple[str, str] | None = (month, links[month])
    else:
        pick = pick_monthly(links, day)
    if pick is None:
        raise FileNotFoundError(f"no public monthly PLP bundle on or before {day}")
    yyyymm, url = pick
    dest = root / "plp" / f"{yyyymm[:4]}-{yyyymm[4:]}" / f"PLP{yyyymm}_mensual.zip"
    if not dest.exists():
        download(url, dest, get)
    return _record(
        dest,
        root,
        f"Programacion mensual PLP {yyyymm} (IPLP inputs + OPLP results)",
        url,
    )


def fetch_portal(day: date, root: Path) -> list[SourceRecord]:
    """PCP of *day* and the IPLP in force from the portal (needs the key)."""
    # Imported lazily: the portal client is only needed with a key.
    from cen2gtopt import pcp_archive  # pylint: disable=import-outside-toplevel

    iso = day.isoformat()
    files = pcp_archive.fetch_index()
    pcp_dir = root / "pcp" / iso
    datos, res = pcp_archive.fetch_pcp_day(iso, pcp_dir, files=files)
    recs = [_record(datos, root, f"PCP {iso} PLEXOS inputs", PCP_PAGE)]
    if res is not None:
        recs.append(_record(res, root, f"PCP {iso} PLEXOS solution", PCP_PAGE))
    plp = pcp_archive.select_plp_bundle(files, iso)
    if plp is not None:
        got = pcp_archive.download_one(plp, output_dir=root / "plp_portal" / iso)
        recs.append(
            _record(got, root, f"PLP inputs in force on {iso}: {plp.nombre}", PCP_PAGE)
        )
    return recs


def import_local(src: Path, day: date, root: Path, kind: str = "pcp") -> SourceRecord:
    """Copy a local bundle (e.g. an earlier download) into the layout."""
    dest = root / kind / day.isoformat() / src.name
    dest.parent.mkdir(parents=True, exist_ok=True)
    if not dest.exists():
        shutil.copyfile(src, dest)
    return _record(
        dest, root, f"{kind.upper()} {day} local copy of {src.name}", "local"
    )


def extract_zip(bundle: Path, dest: Path) -> list[str]:
    """Safe extraction of a zip bundle into a fresh directory *dest*."""
    if dest.exists() and any(dest.iterdir()):
        raise FileExistsError(f"{dest} is not empty")
    dest.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(bundle) as zf:
        safe_archive.extractall_zip(zf, dest)
        return zf.namelist()


def write_sources(result: FetchResult, root: Path) -> Path:
    """``daily/<D>/SOURCES.txt`` + ``manifest.json``; returns the dir."""
    out = root / "daily" / result.day
    out.mkdir(parents=True, exist_ok=True)
    lines = [
        f"{r.path} | {r.description} | CEN | {r.published or '-'} | {r.url} | "
        f"retrieved {r.retrieved} | sha256 {r.sha256} | terms: {r.terms}"
        for r in result.records
    ]
    lines += [f"# problem: {p}" for p in result.problems]
    (out / "SOURCES.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    (out / "manifest.json").write_text(
        json.dumps(
            {
                "day": result.day,
                "records": [asdict(r) for r in result.records],
                "problems": result.problems,
            },
            indent=1,
        ),
        encoding="utf-8",
    )
    return out


def fetch_day(
    day: date,
    root: Path,
    *,
    pcp_from: list[Path] | None = None,
    plp_month: str | None = None,
    use_portal: bool = True,
    get: Getter = requests.get,
) -> FetchResult:
    """Fetch everything for *day*; never raises for a missing key."""
    from gtopt_operators.auth import (  # pylint: disable=import-outside-toplevel
        MissingCredentialError,
    )

    result = FetchResult(day=day.isoformat())
    if pcp_from:
        result.records += [import_local(p, day, root) for p in pcp_from]
    elif use_portal:
        try:
            result.records += fetch_portal(day, root)
        except MissingCredentialError as exc:
            result.problems.append(
                f"PCP / portal PLP not fetched: {exc}. The PCP base is only "
                f"published on {PCP_PAGE} (portal key required); export the "
                "key or pass --pcp-from with a local copy."
            )
        except (requests.RequestException, FileNotFoundError) as exc:
            result.problems.append(f"portal fetch failed: {exc}")
    try:
        result.records.append(fetch_plp_monthly(day, root, get, plp_month))
    except (requests.RequestException, FileNotFoundError) as exc:
        result.problems.append(f"public monthly PLP not fetched: {exc}")
    write_sources(result, root)
    return result
