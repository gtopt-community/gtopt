# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Where the tables of an OSE2000 case are.

Two layouts exist:

* **case map** (2010s onwards): ``OseCasDat.csv`` at the root has one row
  per case (``PNCP Opt Reduccion``, ``PNCP Ope Manual``, ...) and one
  column per input table; a table that comes in several files repeats
  its column (``SisBarDat`` once per subsystem).  ``*`` = no file.
  Paths are Windows-relative to the root (``Dat\\SIC\\Bar\\...``).
* **flat** (2000s): ``Bar/``, ``Lin/``, ``Cen/...`` folders whose files
  come in an ``Ope`` (full operation network) and an ``Opt``
  (optimisation network) variant, e.g. ``BarDatParOpe.csv``; files
  without a variant are shared.

Both are resolved to the same logical table keys (``bars``, ``lines``,
``thermal``, ...).

**SEN layout** (2018 onwards): the case map points the network tables
(bars, lines, thermal and hydro units, demand) to outputs of OSE2000's
network-reduction run (``Sal\\<case>\\sisrdc\\...``), which the published
bases do not include.  The full-network sources are in
``Dat/{SIC,SING,SIX}/...``; a table whose case-map files are all missing
is assembled from them (:data:`SEN_SOURCES`), with one WARNING per table.
That is the full ``Ope`` network, not the reduced one OSE2000 optimised
on.  An element listed in more than one subsystem file is kept once (the
first: SIC, SING, SIX order) and reported in :attr:`Catalog.duplicates`.
"""

from __future__ import annotations

import logging
from collections.abc import Iterable
from fnmatch import fnmatch
from dataclasses import dataclass, field
from pathlib import Path

from ose2gtopt.reader import OseTable, fold, read_table

__all__ = ["CASE_MAP_KEYS", "Catalog", "CatalogError", "list_cases"]

logger = logging.getLogger(__name__)


class CatalogError(ValueError):
    """The directory is not an OSE2000 database or the case is unknown."""


#: ``OseCasDat`` column -> logical table key.
CASE_MAP_KEYS: dict[str, str] = {
    "calpardat": "params",
    "sistmpdat": "stage_months",
    "sisblodat": "blocks",
    "sissecsimhid": "hydro_sequences",
    "siseledat": "systems",
    "sisbardat": "bars",
    "sisdemind": "dem_ind",
    "sisbloind": "dem_ind_blocks",
    "sisdemveg": "dem_veg",
    "sisbarveg": "dem_veg_bars",
    "sisbloveg": "dem_veg_blocks",
    "sislindat": "lines",
    "sislinman": "line_maint",
    "siscenterpar": "thermal",
    "siscenterman": "thermal_maint",
    "siscentereta": "thermal_profiles",
    "siscenpaspar": "ror",
    "siscenpasman": "ror_maint",
    "siscenembpar": "res_plants",
    "siscenembman": "res_plant_maint",
    "siscenserpar": "series",
    "siscenserman": "series_maint",
    "siscenvirpar": "virtual",
    "siscenvireta": "virtual_profiles",
    "siscenfal": "failure",
    "sisembdat": "reservoirs",
    "sisembeta": "reservoir_profiles",
    "sisembcnv": "reservoir_curves",
    "sisafldat": "inflows",
}

#: Logical key -> flat-layout file stems (relative, ``{v}`` = Ope / Opt).
FLAT_FILES: dict[str, tuple[str, ...]] = {
    "params": ("Par/CalDatParBlo{v}",),
    "stage_months": ("Eta/EtaDatTmpMen",),
    "blocks": ("Eta/EtaBloDatMen",),
    "hydro_sequences": ("Eta/SecSimHidMen",),
    "systems": ("Sis/SisEleDat",),
    "bars": ("Bar/BarDatPar{v}",),
    "dem_ind": ("Dem/Industrial/DemIndDat{v}",),
    "dem_ind_blocks": ("Dem/Industrial/DemIndBlo{v}",),
    "dem_veg": ("Dem/Vegetativa/DemVegDat{v}",),
    "dem_veg_bars": ("Dem/Vegetativa/DemVegBar{v}",),
    "dem_veg_blocks": ("Dem/Vegetativa/DemVegBlo{v}",),
    "lines": ("Lin/LinDatPar{v}",),
    "line_maint": ("Lin/LinDatMan{v}",),
    "thermal": ("Cen/Termica/CenTerPar{v}",),
    "thermal_maint": ("Cen/Termica/CenTerMan",),
    "thermal_profiles": ("Cen/Termica/CenTerEta",),
    "ror": ("Cen/Pasada/CenPasPar{v}",),
    "ror_maint": ("Cen/Pasada/CenPasMan",),
    "res_plants": ("Cen/Embalse/CenEmbPar{v}",),
    "res_plant_maint": ("Cen/Embalse/CenEmbMan",),
    "series": ("Cen/Serie/CenSerPar{v}",),
    "series_maint": ("Cen/Serie/CenSerMan",),
    "virtual": ("Cen/Virtual/CenVirPar",),
    "virtual_profiles": ("Cen/Virtual/CenVirEta",),
    "failure": ("Cen/Falla/CenFalPar",),
    "reservoirs": ("Emb/EmbDatPar",),
    "reservoir_profiles": ("Emb/EmbDatEta",),
    "reservoir_curves": ("Emb/EmbDatCnv",),
    "inflows": ("Afl/*",),
}


#: SEN layout: logical key -> ``fnmatch`` patterns (folded, relative to
#: ``Dat/<subsystem>/``) of the full-network source files.
SEN_SOURCES: dict[str, tuple[str, ...]] = {
    "bars": ("bar/bardatpar*",),
    "lines": ("lin/lindatparope*",),
    "line_maint": ("lin/lindatmanope*",),
    "thermal": ("cen/termica/*centerpar*",),
    "thermal_maint": ("cen/termica/*centerman*",),
    "ror": ("cen/pasada/*cenpaspar*",),
    "ror_maint": ("cen/pasada/*cenpasman*",),
    "res_plants": ("cen/embalse/cenembpar*",),
    "res_plant_maint": ("cen/embalse/cenembman*",),
    "series": ("cen/serie/censerpar*",),
    "series_maint": ("cen/serie/censerman*",),
    "dem_ind": ("dem/industrial/*demindbarope*",),
    "dem_ind_blocks": ("dem/industrial/*demindblo*",),
    "dem_veg": ("dem/vegetativa/*demvegdat*",),
    "dem_veg_bars": ("dem/vegetativa/*demvegbarope*",),
    "dem_veg_blocks": ("dem/vegetativa/*demvegblo*",),
    "bess_plants": ("cen/embalse/cenembparacu*",),
    "bess_storage": ("emb/embdatacu*",),
}

#: SEN source files that belong to another key (BESS plants are listed
#: next to the reservoir plants).
SEN_EXCLUDE: dict[str, tuple[str, ...]] = {
    "res_plants": SEN_SOURCES["bess_plants"],
}

#: Tables read from ``Dat/<subsystem>/`` whatever the case map says: the
#: published cases never list the BESS tables (``SisEmbAcu = *``) and run
#: the batteries as fixed profiles instead.
DIRECT_KEYS: tuple[str, ...] = ("bess_plants", "bess_storage")

#: SEN subsystem folders, in duplicate-resolution order.
SEN_SUBSYSTEMS: tuple[str, ...] = ("sic", "sing", "six")

#: Tables with one row per element: logical key -> name column.
NAMED_KEYS: dict[str, str] = {
    "bars": "barnom",
    "lines": "linnom",
    "thermal": "cennom",
    "ror": "cennom",
    "res_plants": "cennom",
    "series": "cennom",
}


def _sen_sources(index: dict[str, Path], key: str) -> list[Path]:
    """Full-network files of ``key`` under ``Dat/<subsystem>/``."""
    out: list[Path] = []
    for system in SEN_SUBSYSTEMS:
        prefix = f"dat/{system}/"
        for rel, path in sorted(index.items()):
            sub = rel[len(prefix) :]
            if (
                rel.startswith(prefix)
                and any(fnmatch(sub, pat) for pat in SEN_SOURCES[key])
                and not any(fnmatch(sub, pat) for pat in SEN_EXCLUDE.get(key, ()))
            ):
                out.append(path)
    return out


def _index_files(root: Path) -> dict[str, Path]:
    """Case-insensitive relative path (``/``-separated, no ``.csv``) -> file."""
    out: dict[str, Path] = {}
    for path in root.rglob("*"):
        if path.is_file() and path.suffix.lower() == ".csv":
            rel = path.relative_to(root).with_suffix("").as_posix()
            out[fold(rel)] = path
    return out


def _find_root(base: Path) -> tuple[Path, str]:
    """The database root and its layout (``case_map`` or ``flat``)."""
    for cand in (base, *sorted(p for p in base.iterdir() if p.is_dir())):
        if any(fold(p.name) == "osecasdat.csv" for p in cand.iterdir()):
            return cand, "case_map"
    for cand in (base, *sorted(p for p in base.rglob("*") if p.is_dir())):
        names = {fold(p.name) for p in cand.iterdir() if p.is_dir()}
        if {"bar", "lin", "cen"} <= names:
            return cand, "flat"
    raise CatalogError(f"{base}: no OseCasDat.csv and no Bar/Lin/Cen folders")


def list_cases(base: str | Path) -> list[str]:
    """Case names of a case-map database (``[]`` for the flat layout)."""
    root, layout = _find_root(Path(base))
    if layout != "case_map":
        return []
    table = read_table(_case_map_path(root))
    return [row.get("casnom", "") for row in table.rows]


def _case_map_path(root: Path) -> Path:
    return next(p for p in root.iterdir() if fold(p.name) == "osecasdat.csv")


@dataclass
class Catalog:
    """Logical table key -> the files of one case."""

    root: Path
    layout: str
    case: str
    files: dict[str, list[Path]] = field(default_factory=dict)
    missing: list[str] = field(default_factory=list)
    #: Tables assembled from the SEN full-network sources.
    assembled: list[str] = field(default_factory=list)
    #: (key, element name) listed in more than one subsystem file.
    duplicates: list[tuple[str, str]] = field(default_factory=list)
    _cache: dict[str, list[OseTable]] = field(default_factory=dict, repr=False)

    @classmethod
    def open(
        cls, base: str | Path, *, case: str | None = None, variant: str = "ope"
    ) -> Catalog:
        """Resolve the tables of ``case`` (case map) or ``variant`` (flat)."""
        root, layout = _find_root(Path(base))
        index = _index_files(root)
        if layout == "case_map":
            cat = cls._from_case_map(root, index, case)
        else:
            cat = cls._from_flat(root, index, variant)
        for key in DIRECT_KEYS:
            if key not in cat.files:
                paths = _sen_sources(index, key)
                if paths:
                    cat.files[key] = paths
        return cat

    @classmethod
    def _from_case_map(
        cls, root: Path, index: dict[str, Path], case: str | None
    ) -> Catalog:
        table = read_table(_case_map_path(root))
        if not table.rows:
            raise CatalogError(f"{root}: OseCasDat.csv has no cases")
        row = _select_case(table, case)
        name = row.get("casnom", "")
        cat = cls(root=root, layout="case_map", case=name)
        missing_keys: set[str] = set()
        for col in table.columns:
            key = CASE_MAP_KEYS.get(col.split("#")[0])
            value = row.get(col, "").strip()
            if key is None or value in ("", "*"):
                continue
            rel = fold(value.replace("\\", "/"))
            rel = rel[:-4] if rel.endswith(".csv") else rel
            path = index.get(rel)
            if path is None:
                cat.missing.append(value)
                missing_keys.add(key)
                continue
            cat.files.setdefault(key, []).append(path)
        for key in sorted(missing_keys - set(cat.files)):
            if key not in SEN_SOURCES:
                continue
            paths = _sen_sources(index, key)
            if not paths:
                continue
            cat.files[key] = paths
            cat.assembled.append(key)
            logger.warning(
                "table %r: the case map points to missing OSE2000 outputs; "
                "assembled from the full-network sources %s",
                key,
                ", ".join(p.relative_to(root).as_posix() for p in paths),
            )
        return cat

    @classmethod
    def _from_flat(cls, root: Path, index: dict[str, Path], variant: str) -> Catalog:
        var = fold(variant)
        if var not in ("ope", "opt"):
            raise CatalogError(f"variant must be ope or opt, not {variant!r}")
        cat = cls(root=root, layout="flat", case=f"flat-{var}")
        for key, stems in FLAT_FILES.items():
            for stem in stems:
                for path in _flat_matches(index, fold(stem), var):
                    cat.files.setdefault(key, []).append(path)
        return cat

    def tables(self, key: str) -> list[OseTable]:
        """The tables of a logical key (read once)."""
        if key not in self._cache:
            self._cache[key] = [read_table(p) for p in self.files.get(key, [])]
        return self._cache[key]

    def rows(self, key: str) -> Iterable[dict[str, str]]:
        """All rows of a logical key.

        In an assembled one-row-per-element table, an element already seen
        in an earlier file is skipped and recorded in :attr:`duplicates`.
        """
        col = NAMED_KEYS.get(key) if key in self.assembled else None
        seen: set[str] = set()
        for table in self.tables(key):
            for row in table.rows:
                if col is not None:
                    name = fold(row.get(col, ""))
                    if name in seen:
                        if (key, row.get(col, "")) not in self.duplicates:
                            self.duplicates.append((key, row.get(col, "")))
                            logger.warning(
                                "%s: %r is listed in more than one subsystem "
                                "file; the first one is kept",
                                key,
                                row.get(col, ""),
                            )
                        continue
                    seen.add(name)
                yield row


def _select_case(table: OseTable, case: str | None) -> dict[str, str]:
    rows = table.rows
    if case is None:
        return rows[-1]
    if case.isdigit():
        for row in rows:
            if row.get("casinum", "") == case:
                return row
    for row in rows:
        if fold(row.get("casnom", "")) == fold(case):
            return row
    names = ", ".join(r.get("casnom", "") for r in rows)
    raise CatalogError(f"case {case!r} not found; cases: {names}")


def _flat_matches(index: dict[str, Path], stem: str, var: str) -> list[Path]:
    if stem.endswith("/*"):
        folder = stem[:-1]
        return [p for k, p in sorted(index.items()) if k.startswith(folder)]
    if "{v}" in stem:
        hit = index.get(stem.replace("{v}", var))
        if hit is not None:
            return [hit]
        stem = stem.replace("{v}", "")
    hit = index.get(stem)
    return [hit] if hit is not None else []
