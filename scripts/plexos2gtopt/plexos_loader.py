"""Bundle locator + extractor for CEN PCP PLEXOS archives.

A CEN PCP "bundle" can arrive in any of these shapes:

* a directory already containing ``DBSEN_PRGDIARIO.xml`` + ``*.csv``;
* a ``DATOS{date}.zip`` archive (inner zip of the outer wrapper);
* a ``DATOS{date}.zip.xz`` (the on-disk form vendored under
  ``$GTOPT_CASES_DIR/chile/daily_scheduling/pcp_2026-04-22/source/``);
* a ``PLEXOS{date}.zip`` outer wrapper (auto-unwrapped to its two
  inner zips);
* a bare PLEXOS MasterDataSet ``*.xml`` file of any name, or its
  ``*.xml.xz`` form (e.g. the NREL plexos-coad test databases).  Such
  XML-only inputs ship no per-class CSV schedules, so every extractor
  falls back to the static ``t_data`` properties in the XML.

This loader normalises all of them to an extracted directory and
exposes a :class:`PlexosBundle` view with stable accessor methods.

The companion to ``sddp2gtopt.psrclasses_loader`` for the PLEXOS
dialect. Symmetric design: open-with, ``.first(...)`` /
``.count(...)`` semantics, no implicit caching.
"""

from __future__ import annotations

import logging
import lzma
import re
import tempfile
import zipfile
from dataclasses import dataclass, field
from datetime import date
from pathlib import Path
from typing import Any
from gtopt_shared import safe_archive

from ._scratch import scratch_root
from .plexos_csv import densify_dated_csv


logger = logging.getLogger(__name__)


#: Top-level XML object database shipped inside ``DATOS{date}.zip``.
DBSEN_FILENAME = "DBSEN_PRGDIARIO.xml"

#: Optional run-parameters XML in the same zip.
PLEXOS_PARAM_FILENAME = "PLEXOS_Param.xml"

#: Match CEN's outer wrapper convention.
_OUTER_RE = re.compile(r"^PLEXOS(\d{8})\.zip$", re.IGNORECASE)
_INNER_DATOS_RE = re.compile(r"^DATOS(\d{8})\.zip$", re.IGNORECASE)


@dataclass
class PlexosBundle:
    """An extracted PLEXOS bundle on disk.

    Attributes:
        root: Filesystem path that contains ``DBSEN_PRGDIARIO.xml``
            and the per-class CSVs.
        source: Original archive / directory path the bundle was
            located from (for diagnostics).
        _cleanup: Optional ``TemporaryDirectory`` whose lifetime owns
            the extracted files; ``None`` when the bundle was already
            a directory on disk.
    """

    root: Path
    source: Path
    _cleanup: tempfile.TemporaryDirectory[str] | None = None
    #: Basename of the MasterDataSet XML under :attr:`root`.  CEN PCP
    #: bundles always use ``DBSEN_PRGDIARIO.xml``; a bare ``*.xml`` /
    #: ``*.xml.xz`` input keeps its own name.
    xml_name: str = DBSEN_FILENAME
    # Horizon length in days for the converted simulation.  ``1``
    # (default) keeps the legacy day-1 PCP behaviour; ``7``
    # reconstructs the full CEN PCP forward-look week as 168 hourly
    # blocks in a single stage.  Extractors that read time-varying
    # CSVs (Nod_Load, Lin_Units, Lin_Max/MinRating, Gen_Rating,
    # Hydro_WaterFlows, …) honour this via :func:`plexos_csv.read_wide`
    # / :func:`read_long`'s ``n_days`` parameter.
    n_days: int = 1
    # Optional .accdb path (the PLEXOS solution database alongside
    # the input bundle).  When set, downstream extractors can read
    # solution-side data not present in the input XML — currently
    # ``FueMaxOff*`` Constraint RHS values (see
    # ``plexos_block_layout.extract_fuel_offtake_caps``).  Populated
    # by ``plexos2gtopt.convert_plexos_bundle`` after auto-discovery
    # of the sibling ``RES*.zip[.xz]``.
    accdb_path: Path | None = None
    # Optional path to the PLEXOS cache dir written by
    # ``cache_plexos_tables`` — when set, extractors can read the
    # zstd-compressed CSV mirrors of the .accdb tables directly,
    # avoiding repeat ``mdb-export`` calls.
    accdb_cache_dir: Path | None = None
    #: ``FueMaxOff*`` fuel-cap records read by the driver from the RES
    #: ``.accdb`` (only those caps; ``--[no-]plexos-fuel-caps-from-res``,
    #: default on).  ``None`` = not read (no RES, or switched off).
    fuel_offtake_records: list[Any] | None = None
    #: Name of the PLEXOS Model materialised into this bundle by
    #: :func:`plexos2gtopt.plexos_model.materialise_model` (``None`` for
    #: CEN PCP bundles and plain XML inputs).  Extractors use it to
    #: honour per-hour schedules that CEN bundles never vary
    #: (e.g. ``Gen_HeatRate.csv``).
    materialised_model: str | None = None
    #: ``{class: {object: [data file names]}}`` read by the materialised
    #: Model (:attr:`MaterialiseReport.object_data_files`); names the real
    #: source files in descriptions and provenance.
    model_object_data_files: dict[str, dict[str, list[str]]] = field(
        default_factory=dict
    )
    _extra_cleanup: list[tempfile.TemporaryDirectory[str]] = field(default_factory=list)
    #: ``{basename -> path}`` CSVs served instead of the bundle's own
    #: (see :meth:`normalize_dated_csvs`).
    csv_overrides: dict[str, Path] = field(default_factory=dict)
    #: First day of the conversion horizon: the dated Data Files are read
    #: by their calendar distance to it (:func:`plexos_csv.bundle_start`).
    #: Set by ``extract_case`` from the Horizon ``Date From`` (or by
    #: ``--plexos-start-date``); ``None`` = legacy file-order reading.
    horizon_start: date | None = None

    @property
    def xml_path(self) -> Path:
        """Path to the MasterDataSet XML inside this bundle.

        ``DBSEN_PRGDIARIO.xml`` for CEN PCP bundles; the input file's own
        name for a bare ``*.xml`` / ``*.xml.xz`` input.
        """
        return self.root / self.xml_name

    @property
    def param_xml_path(self) -> Path:
        """Path to ``PLEXOS_Param.xml`` inside this bundle."""
        return self.root / PLEXOS_PARAM_FILENAME

    def csv_paths(self) -> list[Path]:
        """All per-class CSV files at the bundle root.

        Sub-directories (``CFdata/CPF/...``) are intentionally excluded
        from this top-level listing — they are read by name on demand.
        """
        return sorted(p for p in self.root.iterdir() if p.suffix.lower() == ".csv")

    def csv(self, name: str) -> Path:
        """Resolve a CSV by basename; raises if absent.

        Args:
            name: Basename (e.g. ``"Gen_Rating.csv"``).
        """
        path = self.csv_overrides.get(name, self.root / name)
        if not path.is_file():
            raise FileNotFoundError(f"{name} not found in bundle {self.source}")
        return path

    def has(self, name: str) -> bool:
        """Return ``True`` when ``name`` exists at the bundle root."""
        return self.csv_overrides.get(name, self.root / name).is_file()

    def normalize_dated_csvs(self, start: date, n_days: int) -> list[str]:
        """Serve every dated top-level CSV densified onto the horizon.

        For bundles whose Data Files are PLEXOS change-point series that
        start before the horizon (PLEXOS 8.100 / CEN 2021, see
        :func:`plexos_csv.densify_dated_csv`).  The rewritten copies live
        in a private tempdir; the bundle's own files are not touched.
        Returns the basenames rewritten.
        """
        # released by close() with the bundle
        tmp = tempfile.TemporaryDirectory(  # pylint: disable=consider-using-with
            prefix="plexos_dense_", dir=scratch_root()
        )
        self._extra_cleanup.append(tmp)
        done = []
        for path in self.csv_paths():
            dst = Path(tmp.name) / path.name
            if densify_dated_csv(path, dst, start=start, n_days=n_days):
                self.csv_overrides[path.name] = dst
                done.append(path.name)
        return done

    def close(self) -> None:
        """Release the extraction tempdir (no-op for directory inputs)."""
        if self._cleanup is not None:
            self._cleanup.cleanup()
            self._cleanup = None
        while self._extra_cleanup:
            self._extra_cleanup.pop().cleanup()

    def __enter__(self) -> PlexosBundle:
        return self

    def __exit__(self, *_exc: object) -> None:
        self.close()


def _unwrap_outer(zip_path: Path, dest: Path) -> Path:
    """Extract a ``PLEXOS*.zip`` outer wrapper; return the DATOS zip path."""
    with zipfile.ZipFile(zip_path) as zf:
        safe_archive.extractall_zip(zf, dest)
    inner_datos = sorted(dest.glob("DATOS*.zip"))
    if not inner_datos:
        raise ValueError(
            f"{zip_path}: outer wrapper missing the expected DATOS*.zip payload"
        )
    return inner_datos[0]


def _extract_xz_zip(xz_path: Path, dest_dir: Path) -> Path:
    """Decompress ``*.zip.xz`` to ``dest_dir`` and return the resulting zip path."""
    out_zip = dest_dir / xz_path.name.removesuffix(".xz")
    with lzma.open(xz_path, "rb") as src, out_zip.open("wb") as dst:
        # 1 MiB chunks keep peak memory bounded; the total is capped.
        safe_archive.copy_limited(src, dst, what=str(xz_path))
    return out_zip


def _is_xml_input(path: Path) -> bool:
    """True for a bare ``*.xml`` or ``*.xml.xz`` file (case-insensitive)."""
    lower = path.name.lower()
    return path.is_file() and (lower.endswith(".xml") or lower.endswith(".xml.xz"))


def _locate_xml_file(xml_input: Path) -> PlexosBundle:
    """Wrap a bare ``*.xml`` / ``*.xml.xz`` MasterDataSet as a bundle.

    A plain ``*.xml`` is used in place (``root`` = its directory, no
    cleanup); an ``*.xml.xz`` is decompressed into a private tempdir
    owned by the returned bundle.  Either way the bundle carries no
    per-class CSVs unless they happen to sit next to a plain ``*.xml``.
    """
    if xml_input.name.lower().endswith(".xml"):
        return PlexosBundle(
            root=xml_input.parent, source=xml_input, xml_name=xml_input.name
        )
    # Lifetime owned by the returned bundle (see ``locate_bundle``).
    # pylint: disable-next=consider-using-with
    tmp = tempfile.TemporaryDirectory(prefix="plexos2gtopt-", dir=scratch_root())
    xml_name = xml_input.name[: -len(".xz")]
    try:
        out_xml = Path(tmp.name) / xml_name
        with lzma.open(xml_input, "rb") as src, out_xml.open("wb") as dst:
            safe_archive.copy_limited(src, dst, what=str(xml_input))
    except (OSError, lzma.LZMAError, safe_archive.ArchiveLimitError):
        tmp.cleanup()
        raise
    logger.info("decompressed PLEXOS XML %s -> %s", xml_input, tmp.name)
    siblings = sorted(
        p.name
        for p in xml_input.parent.iterdir()
        if p.is_file() and ".csv" in p.name.lower()
    )
    if siblings:
        # The bundle root is the private tempdir: these per-class CSVs
        # (Nod_Load, Gen_Rating, Hydro_WaterFlows, ...) are NOT read, and
        # every optional CSV input falls back to the XML statics
        # .
        logger.warning(
            "PLEXOS XML %s is read from a compressed copy, so the %d CSV "
            "file(s) next to it are ignored (%s%s).  Decompress the XML in "
            "place (xz -dk) and pass the directory or the plain .xml to "
            "use them.",
            xml_input,
            len(siblings),
            ", ".join(siblings[:5]),
            ", ..." if len(siblings) > 5 else "",
        )
    return PlexosBundle(
        root=Path(tmp.name), source=xml_input, _cleanup=tmp, xml_name=xml_name
    )


def _extract_zip(zip_path: Path, dest_dir: Path) -> Path:
    """Extract a ``DATOS*.zip`` into ``dest_dir`` and return its path."""
    with zipfile.ZipFile(zip_path) as zf:
        safe_archive.extractall_zip(zf, dest_dir)
    return dest_dir


def locate_bundle(input_path: Path) -> PlexosBundle:
    """Locate or extract a PLEXOS bundle at ``input_path``.

    Accepts:
      * a directory already containing ``DBSEN_PRGDIARIO.xml``;
      * a ``DATOS{date}.zip`` archive;
      * a ``DATOS{date}.zip.xz`` archive (auto-decompressed);
      * a ``PLEXOS{date}.zip`` outer wrapper (auto-unwrapped);
      * a bare MasterDataSet ``*.xml`` / ``*.xml.xz`` file of any name
        (XML-only input: extractors use the ``t_data`` fallbacks).

    Raises:
        FileNotFoundError: If ``input_path`` does not exist or does not
            contain the expected XML schema.
        ValueError: If the archive layout is not one of the supported
            shapes.
    """
    if not input_path.exists():
        raise FileNotFoundError(f"PLEXOS bundle path not found: {input_path}")

    if _is_xml_input(input_path):
        return _locate_xml_file(input_path)

    if input_path.is_dir():
        if (input_path / DBSEN_FILENAME).is_file():
            return PlexosBundle(root=input_path, source=input_path)
        # The directory may contain compressed archives rather than a
        # pre-extracted bundle.  Scan for DATOS*.zip.xz or DATOS*.zip
        # (the main bundle payload — RES*.zip.xz is a solution database
        # sibling, not the input schema) and relocate so the extraction
        # logic below handles it.
        datos_archives = sorted(
            p
            for p in input_path.iterdir()
            if p.name.upper().startswith("DATOS")
            and (
                p.suffix.lower() == ".zip"
                or (p.suffix.lower() == ".xz" and p.stem.lower().endswith(".zip"))
            )
        )
        if len(datos_archives) == 1:
            input_path = datos_archives[0]
            logger.info(
                "found archive %s inside %s; extracting…",
                input_path.name,
                input_path.parent,
            )
        else:
            hint = (
                f" ({len(datos_archives)} DATOS* archives found)"
                if datos_archives
                else " (no DATOS*.zip or DATOS*.zip.xz files found either)"
            )
            raise FileNotFoundError(
                f"{input_path}: directory does not contain {DBSEN_FILENAME}{hint}"
            )

    # The tempdir lifetime is owned by the returned PlexosBundle (released
    # via ``.close()`` / context-manager exit), so a ``with`` block here
    # would tear it down before the caller has a chance to read anything.
    # pylint: disable-next=consider-using-with
    tmp = tempfile.TemporaryDirectory(prefix="plexos2gtopt-", dir=scratch_root())
    work = Path(tmp.name)

    # Decompress .zip.xz first if applicable.
    if input_path.suffix.lower() == ".xz" and input_path.stem.lower().endswith(".zip"):
        zip_path = _extract_xz_zip(input_path, work)
    elif input_path.suffix.lower() == ".zip":
        zip_path = input_path
    else:
        tmp.cleanup()
        raise ValueError(
            f"{input_path}: unsupported archive type "
            "(expected .zip, .zip.xz, .xml or .xml.xz)"
        )

    # Unwrap PLEXOS outer wrapper to its DATOS inner zip when applicable.
    if _OUTER_RE.match(zip_path.name):
        unwrap_dir = work / "_outer"
        unwrap_dir.mkdir()
        inner_zip = _unwrap_outer(zip_path, unwrap_dir)
        extract_dir = work / "_inner"
        extract_dir.mkdir()
        _extract_zip(inner_zip, extract_dir)
    elif _INNER_DATOS_RE.match(zip_path.name):
        extract_dir = work / "_inner"
        extract_dir.mkdir()
        _extract_zip(zip_path, extract_dir)
    else:
        # Unknown name — still try to extract; reject if no XML lands.
        extract_dir = work / "_inner"
        extract_dir.mkdir()
        _extract_zip(zip_path, extract_dir)

    if not (extract_dir / DBSEN_FILENAME).is_file():
        tmp.cleanup()
        raise FileNotFoundError(
            f"{input_path}: extracted bundle missing {DBSEN_FILENAME}"
        )

    logger.info("extracted PLEXOS bundle %s -> %s", input_path, extract_dir)
    return PlexosBundle(root=extract_dir, source=input_path, _cleanup=tmp)
