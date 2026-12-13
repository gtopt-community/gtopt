# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CNE reference: projects declared under construction (Art. 72-17 LGSE).

Reads the monthly tables workbook published by the CNE (e.g.
``https://www.cne.cl/wp-content/uploads/2026/12/Tablas-Declaracion-
Construccion-noviembre-2026.xlsx``, Res. Ex. 689/2026), sheets
``PMGD``, ``P.Generación`` and ``BESS``: project, net / installed MW,
storage MWh, associated plant, Dx/Tx and the point of connection.  The
workbook is a local file (``~/data/fuentes/cne/...``); nothing is
downloaded here.
"""

from __future__ import annotations

import functools
import re
from collections import defaultdict
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_check_system._names import ARTICLES, ROMAN, nrm

SHEETS = ("PMGD", "P.Generación", "BESS")
CNE_GENERIC = {
    "PMGD", "PMG", "FV", "PFV", "PE", "PARQUE", "PLANTA", "FOTOVOLTAICA", "FOTOVOLTAICO",
    "SOLAR", "EOLICO", "BESS", "PROYECTO", "CENTRAL", "AMPLIACION", "EX",
}  # fmt: skip


@dataclass
class CneProject:
    sheet: str
    project: str
    technology: str
    mw_net: float | None
    mw_installed: float | None
    mwh: float | None
    associated: str
    system: str  # Dx / Tx (BESS sheet)
    region: str
    connection: str
    date: str


def _f(v: Any) -> float | None:
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return float(v)
    if isinstance(v, str):
        try:
            return float(v.replace(".", "").replace(",", ".")) if "," in v else float(v)
        except ValueError:
            return None
    return None


def _header_map(row: tuple[Any, ...]) -> dict[str, int]:
    out = {}
    for i, h in enumerate(row):
        k = nrm(h or "")
        for key, pat in (
            ("project", r"^PROYECTO$"), ("technology", r"^TIPO DE TECNOLOGIA"),
            ("mw_net", r"^POTENCIA NETA MW$"), ("mw_installed", r"^CAPACIDAD INSTALADA"),
            ("mwh", r"^CAPACIDAD DE ALMACENAMIENTO"), ("associated", r"^CENTRAL ASOCIADA"),
            ("system", r"^SISTEMA DE CONEXION"), ("region", r"^UBICACION"),
            ("connection", r"^PUNTO DE CONEXION"), ("date", r"^FECHA ESTIMADA"),
        ):  # fmt: skip
            if key not in out and re.search(pat, k):
                out[key] = i
    return out


def _cell(row: tuple[Any, ...], cols: dict[str, int], key: str) -> Any:
    i = cols.get(key)
    return row[i] if i is not None and i < len(row) else None


def read_cne(path: str | Path) -> list[CneProject]:
    """The generation / BESS projects of one CNE workbook."""
    # pylint: disable-next=import-outside-toplevel
    import openpyxl

    wb = openpyxl.load_workbook(Path(path), read_only=True, data_only=True)
    out: list[CneProject] = []
    for sheet in SHEETS:
        if sheet not in wb.sheetnames:
            continue
        cols: dict[str, int] = {}
        for row in wb[sheet].iter_rows(values_only=True):
            if not cols:
                cols = _header_map(row) if "project" in _header_map(row) else {}
                continue

            g = functools.partial(_cell, row, cols)

            if not g("project"):
                continue
            out.append(
                CneProject(
                    sheet=sheet,
                    project=str(g("project")).strip(),
                    technology=str(g("technology") or ""),
                    mw_net=_f(g("mw_net")),
                    mw_installed=_f(g("mw_installed")),
                    mwh=_f(g("mwh")),
                    associated=str(g("associated") or ""),
                    system=str(g("system") or ""),
                    region=str(g("region") or ""),
                    connection=str(g("connection") or ""),
                    date=str(g("date") or ""),
                )
            )
    wb.close()
    return out


def cne_keys(name: str) -> list[str]:
    """Normalised keys of a CNE project name."""
    t = [ROMAN.get(x, x) for x in nrm(re.sub(r"\([^)]*\)", " ", name)).split()]
    t2 = [x for x in t if x not in CNE_GENERIC]
    t3 = [x for x in t2 if x not in ARTICLES]
    ks = [" ".join(t2), " ".join(t3)]
    return [k for k in dict.fromkeys(ks + [k.replace(" ", "") for k in ks]) if k]


class CneIndex:
    """Key -> projects (BESS also by associated plant, ``BESS:<key>``)."""

    def __init__(self, projects: list[CneProject]) -> None:
        self.projects = projects
        self.idx: dict[str, list[CneProject]] = defaultdict(list)
        for p in projects:
            for k in cne_keys(p.project):
                self.idx[k].append(p)
            if p.associated and p.sheet == "BESS":
                for k in cne_keys(p.associated):
                    self.idx["BESS:" + k].append(p)

    def lookup(self, keys: list[str], battery: bool) -> CneProject | None:
        """Unique project for the first key with hits (same connection)."""
        for k in keys:
            if len(k.replace(" ", "")) < 5:
                continue
            hits = self.idx.get(k, [])
            if battery:
                hits = self.idx.get("BESS:" + k, []) + [
                    p for p in hits if p.sheet == "BESS"
                ]
            else:
                hits = [p for p in hits if p.sheet != "BESS"] or hits
            if hits and len({p.connection for p in hits}) == 1:
                return hits[0]
        return None
