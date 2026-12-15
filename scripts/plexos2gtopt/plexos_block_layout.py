"""Load PLEXOS's ``t_phase_3`` interval→block layout from a solution
``.accdb`` (or its containing ``RES*.zip[.xz]`` archive).

PLEXOS's CEN PCP daily MT Schedule clusters 168 hourly intervals into
111 representative blocks (24 hourly + 87 aggregated for the days-2-to-7
look-ahead).  The interval→block mapping lives in the solution
database's ``t_phase_3`` table, written when PLEXOS finishes the MT
step.  Reading it lets the gtopt converter reproduce PLEXOS's exact
block distribution instead of reconstructing it heuristically.

Two entry points:

* :func:`load_block_layout_from_accdb` — read ``t_phase_3`` directly
  via ``mdb-export``.  Requires the ``mdbtools`` system package.
* :func:`load_block_layout_from_res_zip` — auto-extract the nested
  ``.accdb`` from a ``RES*.zip[.xz]`` bundle and call the first.

Returns a tuple of tuples: ``layout[k] = (interval_id_1, interval_id_2,
…)`` for each block ``k``, in ``period_id`` order.  Empty tuple when
the source can't be read (caller falls back to uniform aggregation).
"""

from __future__ import annotations

import collections
import csv
import dataclasses
import hashlib
import logging
import lzma
import re
import shutil
import subprocess
import tempfile
import zipfile
from datetime import datetime
from collections.abc import Callable, Iterable
from pathlib import Path
from gtopt_shared import safe_archive

from ._scratch import make_private_dirs, scratch_path

from ._plexos_versions import (
    canonical_property_map,
    canonicalize_keys,
    find_solution_db,
)

logger = logging.getLogger(__name__)


def _have_mdb_tools() -> bool:
    return shutil.which("mdb-export") is not None


def load_block_layout_from_accdb(
    accdb_path: Path,
) -> tuple[tuple[int, ...], ...]:
    """Read ``t_phase_3`` and return ``(block_intervals_1, …)``.

    Each ``block_intervals_k`` is a tuple of 1-indexed hourly interval
    ids that PLEXOS grouped into block ``k`` (= ``period_id == k`` in
    the table).  The outer tuple is sorted by ``period_id`` (= block
    id) ascending so the writer can emit them in that order.

    Returns an empty tuple when ``mdb-export`` is unavailable, the
    accdb can't be read, or ``t_phase_3`` is missing / empty.  The
    caller is expected to fall back to uniform hourly aggregation in
    that case.
    """
    if not _have_mdb_tools():
        logger.warning(
            "mdb-export not found on PATH; cannot read t_phase_3 from %s. "
            "Falling back to uniform hourly aggregation.",
            accdb_path,
        )
        return ()
    if not accdb_path.exists():
        logger.warning("accdb not found: %s", accdb_path)
        return ()
    try:
        result = subprocess.run(  # noqa: S603 - argument list, no shell
            ["mdb-export", "--", str(accdb_path), "t_phase_3"],  # noqa: S607 - tool resolved on PATH
            capture_output=True,
            text=True,
            check=True,
            timeout=60,
        )
    except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
        logger.warning("mdb-export t_phase_3 failed on %s: %s", accdb_path, exc)
        return ()

    block_intervals: dict[int, list[int]] = collections.defaultdict(list)
    reader = csv.reader(result.stdout.splitlines())
    try:
        header = next(reader)
    except StopIteration:
        return ()
    # Expect: interval_id, period_id  (case-insensitive match in case
    # PLEXOS versions differ slightly).
    lower = [h.strip().lower() for h in header]
    try:
        iv_idx = lower.index("interval_id")
        pe_idx = lower.index("period_id")
    except ValueError:
        logger.warning("t_phase_3 header missing interval_id/period_id: %s", header)
        return ()

    for row in reader:
        if len(row) <= max(iv_idx, pe_idx):
            continue
        iv_str = row[iv_idx].strip()
        pe_str = row[pe_idx].strip()
        if not iv_str or not pe_str:
            continue
        try:
            iv = int(iv_str)
            pe = int(pe_str)
        except ValueError:
            continue
        block_intervals[pe].append(iv)

    if not block_intervals:
        return ()

    # Sort blocks by period_id; within each block, sort intervals.
    layout = tuple(
        tuple(sorted(block_intervals[blk])) for blk in sorted(block_intervals)
    )
    logger.info(
        "Loaded PLEXOS block layout from %s: %d blocks across %d intervals",
        accdb_path.name,
        len(layout),
        sum(len(b) for b in layout),
    )
    return layout


def infer_horizon_days_from_input(xml_path: Path) -> int | None:
    """Infer the solve horizon length (days) from the PLEXOS INPUT.

    Used for the uniform-hourly fallback when no solution ``.accdb`` is
    available: the per-period block grid is then uniform 1-hour, but we
    still want the right NUMBER of blocks (``days × 24``).

    The CEN PCP input encodes the horizon ONLY in the ``Horizon`` object's
    NAME (e.g. ``Coordinador_diario_1H_7d`` → 7 days); the explicit length
    properties ship as ``0`` and the per-class CSVs carry a *superset* of
    days, so the name is the authoritative signal.  Parses the first
    ``<digits>d`` token in the Horizon object name.

    Returns the inferred day count (1..366), or ``None`` when no Horizon
    object / no parseable ``Nd`` token is found.
    """
    if not xml_path.is_file():
        return None
    try:
        text = xml_path.read_text(encoding="latin1", errors="ignore")
    except OSError:
        return None
    # Horizon class id (from the <t_class> table).
    horizon_cls: str | None = None
    for m in re.finditer(r"<t_class>(.*?)</t_class>", text, re.DOTALL):
        blk = m.group(1)
        nm = re.search(r"<name>([^<]+)</name>", blk)
        cid = re.search(r"<class_id>(\d+)</class_id>", blk)
        if nm and cid and nm.group(1) == "Horizon":
            horizon_cls = cid.group(1)
            break
    if horizon_cls is None:
        return None
    # First Horizon-class object name with an ``Nd`` token.
    for m in re.finditer(r"<t_object>(.*?)</t_object>", text, re.DOTALL):
        blk = m.group(1)
        cid = re.search(r"<class_id>(\d+)</class_id>", blk)
        nm = re.search(r"<name>([^<]+)</name>", blk)
        if not (cid and nm and cid.group(1) == horizon_cls):
            continue
        day_tok = re.search(r"(\d+)\s*[dD]\b", nm.group(1))
        if day_tok:
            days = int(day_tok.group(1))
            if 1 <= days <= 366:
                logger.info(
                    "inferred horizon = %d days from Horizon name %r",
                    days,
                    nm.group(1),
                )
                return days
    return None


def compute_day_ending_blocks(
    block_layout: tuple[tuple[int, ...], ...],
) -> tuple[int, ...]:
    """For each calendar day in the horizon, return the 1-indexed block
    whose intervals END inside (or AT the end of) that day.

    Used by the Gas_MaxOpDay consolidator (and any other per-day daily-sum
    constraint with PLEXOS-side per-day RHS profile) to map gtopt's
    daily-row index ``d`` onto the block where gtopt's UC LP flushes
    that day's accumulator — see
    ``source/user_constraint_lp.cpp:1027`` for the lookup site
    (``m_rhs_.optval(stage.uid(), day_end_block)``).

    The returned tuple has length ``ceil(max_hour / 24)`` ≈ horizon_days,
    with entry ``[d]`` = the block_id whose ``max(intervals) ≥ (d+1)*24``
    is smallest (the LAST block whose hours fall on day ``d``).

    For a uniform 168-block hourly layout, this yields
    ``(24, 48, 72, 96, 120, 144, 168)``.  For the CEN PCP 111-block
    PLEXOS layout, the day boundaries fall at the specific block_ids
    that PLEXOS itself ends each 24h day on (block intervals are
    chronological and may have non-uniform durations).

    Returns ``()`` when ``block_layout`` is empty (caller is expected to
    fall back to uniform hourly day-ending blocks `24*(d+1)`).
    """
    if not block_layout:
        return ()
    # block_id is 1-indexed by load_block_layout_from_accdb contract.
    max_hour_per_block: list[int] = [
        max(intervals) if intervals else 0 for intervals in block_layout
    ]
    horizon_last_hour = max(max_hour_per_block) if max_hour_per_block else 0
    n_days = (horizon_last_hour + 23) // 24
    out: list[int] = []
    for d in range(n_days):
        cutoff = (d + 1) * 24
        # Largest block_id whose max(intervals) is <= cutoff.
        last_block_id = 0
        for block_zero_idx, mh in enumerate(max_hour_per_block):
            if mh <= cutoff:
                last_block_id = block_zero_idx + 1  # 1-indexed
        if last_block_id > 0:
            out.append(last_block_id)
    return tuple(out)


def parse_user_block_layout(spec: str) -> tuple[tuple[int, ...], ...]:
    """Build the interval→block grouping from a USER block-layout spec.

    Lets the user define the block structure WITHOUT a PLEXOS solution
    ``.accdb``.  ``spec`` is either:

    * **a path to a CSV file** with a header and a ``duration`` (or
      ``hours`` / ``dur``) column — one row per block, in chronological
      order.  An optional ``block_uid`` (or ``block`` / ``uid``) column
      sets the order explicitly; otherwise row order is used.  Example::

          block_uid,duration
          1,1
          2,4
          3,2

    * **an inline mapping string** ``"{1:1,2:4,3:2}"`` (``block_uid:duration``)
      or a bare comma list ``"1,4,2"`` (durations in block order).

    ``duration`` is the number of consecutive 1-hour intervals the block
    spans.  Returns the chronological interval grouping (1-indexed hour
    ids) in the same shape as :func:`load_block_layout_from_accdb`:
    block ``k`` covers the next ``duration[k]`` hours, and
    ``sum(durations)`` is the horizon length in hours.

    Raises ``ValueError`` when no positive durations can be parsed.
    """
    durations: list[float] = []
    path = Path(spec)
    try:
        is_file = path.is_file()
    except OSError:  # e.g. ENAMETOOLONG for a long inline "1,1,...,1" list
        is_file = False
    if is_file:
        with path.open("r", encoding="utf-8", newline="") as fh:
            reader = csv.DictReader(fh)
            cols = {(c or "").strip().lower(): c for c in (reader.fieldnames or [])}
            dur_col = next(
                (cols[k] for k in ("duration", "hours", "dur") if k in cols), None
            )
            blk_col = next(
                (cols[k] for k in ("block_uid", "block", "uid") if k in cols), None
            )
            if dur_col is None:
                raise ValueError(
                    f"block-layout CSV {spec!r} needs a 'duration' column "
                    f"(got {reader.fieldnames})"
                )
            rows: list[tuple[float, float]] = []
            for i, row in enumerate(reader):
                try:
                    dur = float(row[dur_col])
                except (TypeError, ValueError):
                    continue
                order = float(row[blk_col]) if blk_col and row.get(blk_col) else i
                rows.append((order, dur))
            durations = [d for _, d in sorted(rows)]
    else:
        # Inline string: dict form "{1:1,2:4}" or bare list "1,4,2".
        body = spec.strip().lstrip("{").rstrip("}")
        pairs: list[tuple[float, float]] = []
        for idx, tok in enumerate(body.split(",")):
            tok = tok.strip()
            if not tok:
                continue
            if ":" in tok:
                key, val = tok.split(":", 1)
                pairs.append((float(key), float(val)))
            else:
                pairs.append((float(idx), float(tok)))
        durations = [d for _, d in sorted(pairs)]

    layout: list[tuple[int, ...]] = []
    hour = 1
    for dur in durations:
        n = int(round(dur))
        if n <= 0:
            continue
        layout.append(tuple(range(hour, hour + n)))
        hour += n
    if not layout:
        raise ValueError(f"block-layout spec {spec!r} yielded no positive durations")
    logger.info(
        "Loaded USER block layout from %s: %d blocks across %d hours",
        "CSV" if is_file else "inline spec",
        len(layout),
        sum(len(b) for b in layout),
    )
    return tuple(layout)


#: Prefix of the in-progress staging dirs inside a cache root; a staging
#: dir is renamed onto its final key only after the extraction succeeded.
_STAGING_PREFIX = ".staging-"


def default_res_accdb_cache_root() -> Path:
    """``~/tmp/gtopt/plexos_layout``: the default RES extraction cache.

    Never under ``/tmp`` / :func:`tempfile.gettempdir`: on hosts where
    ``/tmp`` is a tmpfs the extracted solution database (~270 MB per
    bundle) is charged to the user's memory cgroup.
    """
    return scratch_path("plexos_layout")


def res_accdb_cache_key(res_zip_path: Path) -> str:
    """Deterministic cache key of a RES bundle: resolved path + size + mtime."""
    resolved = res_zip_path.resolve()
    st = resolved.stat()
    ident = f"{resolved}\0{st.st_size}\0{st.st_mtime_ns}"
    return hashlib.sha256(ident.encode("utf-8")).hexdigest()[:32]


def _cached_solution_db(entry: Path) -> Path | None:
    """The solution database inside a finished cache entry, if any."""
    if not entry.is_dir():
        return None
    names = [p.relative_to(entry).as_posix() for p in entry.rglob("*") if p.is_file()]
    db_name = find_solution_db(names)
    return entry / db_name if db_name is not None else None


def materialize_res_accdb(res_zip_path: Path, cache_root: Path | None = None) -> Path:
    """Extract the solution ``.accdb`` / ``.mdb`` of a RES bundle into a cache.

    The cache entry is ``<cache_root>/<key>/`` with ``key`` from
    :func:`res_accdb_cache_key`; ``cache_root`` defaults to
    :func:`default_res_accdb_cache_root`.  A second call on the same
    (unchanged) bundle returns the cached file without re-extracting.

    The extraction runs in a ``.staging-*`` dir inside ``cache_root``
    (the ``.xz`` layer is decompressed there too and dropped afterwards)
    and is renamed onto the key only when complete, so a crash or a
    failure never leaves a partial entry; the staging dir is removed on
    every failure.  The returned path stays valid until the user prunes
    the cache.

    Raises:
        FileNotFoundError: bundle missing, or no solution db inside.
        lzma.LZMAError, zipfile.BadZipFile, OSError: unreadable bundle.
        safe_archive.ArchiveLimitError: a ``safe_archive`` cap was hit.
    """
    if not res_zip_path.exists():
        raise FileNotFoundError(f"RES bundle not found: {res_zip_path}")
    root = cache_root if cache_root is not None else default_res_accdb_cache_root()
    entry = root / res_accdb_cache_key(res_zip_path)
    cached = _cached_solution_db(entry)
    if cached is not None:
        logger.debug("reusing cached solution db %s", cached)
        return cached
    if entry.exists():
        # Leftover without a solution db (hand-edited cache): rebuild it.
        shutil.rmtree(entry)

    make_private_dirs(root)
    staging = Path(tempfile.mkdtemp(prefix=_STAGING_PREFIX, dir=root))
    try:
        plain_zip = res_zip_path
        if res_zip_path.suffix == ".xz":
            plain_zip = staging / f"{_STAGING_PREFIX}bundle.zip"
            with lzma.open(res_zip_path, "rb") as src:
                safe_archive.copy_file_limited(src, plain_zip, what=str(res_zip_path))
        with zipfile.ZipFile(plain_zip) as zf:
            # PLEXOS >= 9 writes .accdb, 8.x an Access 2000 .mdb.
            db_name = find_solution_db(zf.namelist())
            if db_name is None:
                raise FileNotFoundError(f"no .accdb / .mdb inside {res_zip_path}")
            safe_archive.extract_zip_member(zf, db_name, staging)
        if plain_zip != res_zip_path:
            plain_zip.unlink()
        try:
            staging.rename(entry)
        except OSError:
            # A concurrent run published the same key first: use theirs.
            cached = _cached_solution_db(entry)
            if cached is None:
                raise
            shutil.rmtree(staging, ignore_errors=True)
            return cached
    except BaseException:
        shutil.rmtree(staging, ignore_errors=True)
        raise
    return entry / db_name


def extract_accdb_from_res_zip(
    res_zip_path: Path, cache_root: Path | None = None
) -> Path | None:
    """Unpack the nested ``.accdb`` from a ``RES*.zip[.xz]`` bundle.

    Cached via :func:`materialize_res_accdb` (``cache_root`` = an
    explicit caller dir, else ``~/tmp/gtopt/plexos_layout``).
    Returns the path on success or ``None`` on any failure (and logs the
    reason at WARNING); a failure leaves no partial file behind.
    """
    try:
        return materialize_res_accdb(res_zip_path, cache_root)
    except FileNotFoundError as exc:
        logger.warning("%s", exc)
    except (lzma.LZMAError, safe_archive.ArchiveLimitError) as exc:
        logger.warning("could not decompress %s: %s", res_zip_path, exc)
    except (zipfile.BadZipFile, OSError) as exc:
        logger.warning("could not open %s: %s", res_zip_path, exc)
    return None


def load_block_layout_from_res_zip(
    res_zip_path: Path,
    cache_root: Path | None = None,
) -> tuple[tuple[int, ...], ...]:
    """Auto-extract the nested ``.accdb`` from a ``RES*.zip[.xz]`` and
    delegate to :func:`load_block_layout_from_accdb`.

    CEN PCP RES bundles ship the .accdb at:
        ``Model <name> Solution/Model <name> Solution.accdb``
    inside the outer zip, optionally wrapped in a .xz layer.
    """
    accdb_path = extract_accdb_from_res_zip(res_zip_path, cache_root)
    if accdb_path is None:
        return ()
    return load_block_layout_from_accdb(accdb_path)


#: PLEXOS solution-database tables that the layout / category readers
#: (this module and :mod:`parsers`) would otherwise re-read via
#: ``mdb-export`` shell-out — slow (each pass costs ~1-3 s of CSV
#: serialization).  When plexos2gtopt extracts the .accdb anyway to
#: read t_phase_3, we mirror these tables as zstd-compressed CSVs
#: into ``<output_dir>/plexos_cache/`` so later reads use the cache
#: directly without re-invoking ``mdb-export``.  The
#: cache key is the .accdb path; if the user re-downloads a fresh
#: solution the cache is silently invalidated by the new path.
_CACHED_PLEXOS_TABLES = (
    "t_key",
    "t_data_0",
    "t_membership",
    "t_object",
    "t_property",
    "t_category",
    "t_class",
    "t_phase_3",
    "t_period_0",
    "t_unit",
    # name-based property ids (version-stable lookups) + version stamp
    "t_collection",
    "t_config",
)


def cache_plexos_tables(
    accdb_path: Path,
    output_dir: Path,
    *,
    tables: tuple[str, ...] = _CACHED_PLEXOS_TABLES,
) -> Path | None:
    """Dump key PLEXOS solution tables to a zstd-compressed CSV
    cache for fast re-reads by downstream tools.

    Writes one ``<table>.csv.zst`` per requested table to
    ``output_dir / "plexos_cache"``.  Returns the cache dir path
    on success, ``None`` on any failure (mdb-tools missing, accdb
    unreadable, output dir not writable, etc).

    Skips tables that are already present in the cache dir AND
    newer than the source .accdb — incremental re-cache is a no-op
    on warm runs.
    """
    if not _have_mdb_tools():
        logger.warning(
            "mdb-export not found; skipping plexos_cache dump for %s",
            accdb_path,
        )
        return None
    if not accdb_path.exists():
        return None

    cache_dir = output_dir / "plexos_cache"
    try:
        cache_dir.mkdir(parents=True, exist_ok=True)
    except OSError as exc:
        logger.warning("cannot create %s: %s", cache_dir, exc)
        return None

    src_mtime = accdb_path.stat().st_mtime
    for table in tables:
        out_path = cache_dir / f"{table}.csv.zst"
        if out_path.exists() and out_path.stat().st_mtime >= src_mtime:
            # Cache is fresh; skip re-extraction.
            continue
        try:
            result = subprocess.run(  # noqa: S603 - argument list, no shell
                ["mdb-export", "--", str(accdb_path), table],  # noqa: S607 - tool resolved on PATH
                capture_output=True,
                text=False,
                check=True,
                timeout=300,
            )
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            logger.warning("mdb-export %s failed: %s", table, exc)
            continue
        # zstd-compress the CSV bytes via subprocess to avoid a hard
        # Python-side zstandard dep (the project already ships zstd
        # CLI as a system dependency — ``apt install zstd``).
        # Level 3 (fast), NOT 19: this is a transient re-run cache, and
        # ``-19`` on the multi-hundred-MB ``t_data_0`` solution table took
        # >120 s and timed out into a half-written, undecompressable file.
        try:
            proc = subprocess.run(  # noqa: S603 - argument list, no shell
                ["zstd", "-q", "-f", "-3", "-o", str(out_path)],  # noqa: S607 - tool resolved on PATH
                input=result.stdout,
                capture_output=True,
                check=True,
                timeout=120,
            )
            _ = proc  # silence "unused" lint
        except (subprocess.CalledProcessError, subprocess.TimeoutExpired) as exc:
            logger.warning("zstd compress %s failed: %s", table, exc)
            continue

    logger.info("wrote PLEXOS cache to %s (%d tables)", cache_dir, len(tables))
    return cache_dir


def _read_cached_csv(cache_dir: Path, table: str) -> list[dict[str, str]] | None:
    """Read a zstd-compressed cache file written by ``cache_plexos_tables``.

    Returns ``None`` when the file is missing or unreadable; otherwise
    returns the parsed CSV as a list-of-dicts (one per row).
    """
    import io

    path = cache_dir / f"{table}.csv.zst"
    if not path.is_file():
        return None
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            ["zstd", "-dc", str(path)],  # noqa: S607 - tool resolved on PATH
            capture_output=True,
            text=True,
            check=True,
            timeout=60,
        )
    except (
        subprocess.CalledProcessError,
        subprocess.TimeoutExpired,
        FileNotFoundError,
    ) as exc:
        logger.warning("zstd -dc %s failed: %s", path, exc)
        return None
    rows = list(csv.DictReader(io.StringIO(proc.stdout)))
    if table == "t_key":
        return canonicalize_keys(rows, _cached_property_id_map(cache_dir))
    return rows


def _cached_property_id_map(cache_dir: Path) -> dict[str, str]:
    """Version-canonical property-id map of a cached solution DB.

    The readers below look properties up by their PLEXOS 10.000 id
    (``646`` End Volume, ``2`` Generation, ``7`` Units Generating);
    an 8.100 solution stores them as 343 / 1 / 4.  Resolved by name from
    the cached ``t_class`` / ``t_collection`` / ``t_property``; an older
    cache without ``t_collection`` keeps the raw ids.
    """
    tables = [
        _read_cached_csv(cache_dir, t)
        for t in ("t_class", "t_collection", "t_property")
    ]
    if any(t is None for t in tables):
        return {}
    cls, coll, prop = (t or [] for t in tables)
    return canonical_property_map(cls, coll, prop)


def extract_storage_solution_efin(
    cache_dir: Path,
) -> dict[str, float] | None:
    """Read PLEXOS End Volume (property 646) at the LAST horizon period
    for every Storage object in the solution ``.accdb`` cache.

    Returns a mapping ``{storage_name: last_period_end_volume_CMD}`` so
    callers can pin gtopt's ``Reservoir.efin`` to the value PLEXOS
    actually achieved (instead of the loose operational floor from
    ``Hydro_MinVolume.csv``).  Volumes are in CMD = cumec·day (PLEXOS
    ``t_unit`` id 24).

    Returns ``None`` when the cache is missing any of the required
    tables (``t_object``, ``t_class``, ``t_membership``, ``t_key``,
    ``t_data_0``).  Reservoirs absent from the solution are silently
    omitted; callers should fall back to the CSV-derived floor for
    those.
    """
    objects = _read_cached_csv(cache_dir, "t_object")
    classes = _read_cached_csv(cache_dir, "t_class")
    members = _read_cached_csv(cache_dir, "t_membership")
    keys = _read_cached_csv(cache_dir, "t_key")
    data0 = _read_cached_csv(cache_dir, "t_data_0")
    if (
        objects is None
        or classes is None
        or members is None
        or keys is None
        or data0 is None
    ):
        return None

    storage_cls_id = next(
        (c["class_id"] for c in classes if c["name"] == "Storage"),
        None,
    )
    if storage_cls_id is None:
        return None

    storage_oids: dict[str, str] = {  # oid → name
        o["object_id"]: o["name"]
        for o in objects
        if o.get("class_id") == storage_cls_id
    }
    if not storage_oids:
        return None

    # All memberships whose CHILD is one of our Storage objects (any
    # collection — PLEXOS exposes End Volume on multiple Storage
    # memberships, the prop_id 646 lookup below filters to the right
    # ones).
    oid_by_mid: dict[str, str] = {}
    for m in members:
        cid = m.get("child_object_id", "")
        if cid in storage_oids:
            oid_by_mid[m["membership_id"]] = cid

    # Keys for property_id 646 (End Volume).
    ev_kid_to_oid: dict[str, str] = {}
    for k in keys:
        if k.get("property_id") == "646" and k.get("membership_id") in oid_by_mid:
            ev_kid_to_oid[k["key_id"]] = oid_by_mid[k["membership_id"]]
    if not ev_kid_to_oid:
        return {}

    # Walk t_data and keep the LAST-period value per storage.
    last_period: dict[str, int] = {}
    last_value: dict[str, float] = {}
    for d in data0:
        kid = d.get("key_id", "")
        oid = ev_kid_to_oid.get(kid)
        if oid is None:
            continue
        try:
            p = int(d.get("period_id", "0"))
            v = float(d.get("value", "0"))
        except (TypeError, ValueError):
            continue
        if p > last_period.get(oid, -1):
            last_period[oid] = p
            last_value[oid] = v

    return {storage_oids[oid]: v for oid, v in last_value.items()}


def extract_storage_volume_trajectory(
    cache_dir: Path,
) -> dict[str, dict[int, float]] | None:
    """Read PLEXOS per-period ``End Volume`` (pid 646) for every Storage.

    Returns ``{storage_name: {period_id: volume_CMD}}``.  Unlike
    :func:`extract_storage_solution_efin` which keeps only the LAST
    period's value, this returns the full per-period trajectory so
    callers can pin gtopt's reservoir volume to PLEXOS's solved
    storage curve at every block (forcing drain TIMING to match, not
    just the integrated total).

    Returns ``None`` if any required table is missing.
    """
    objects = _read_cached_csv(cache_dir, "t_object")
    classes = _read_cached_csv(cache_dir, "t_class")
    members = _read_cached_csv(cache_dir, "t_membership")
    keys = _read_cached_csv(cache_dir, "t_key")
    data0 = _read_cached_csv(cache_dir, "t_data_0")
    if (
        objects is None
        or classes is None
        or members is None
        or keys is None
        or data0 is None
    ):
        return None

    sto_cls_id = next((c["class_id"] for c in classes if c["name"] == "Storage"), None)
    if sto_cls_id is None:
        return None

    sto_oids = {
        o["object_id"]: o["name"] for o in objects if o.get("class_id") == sto_cls_id
    }

    mid_to_oid: dict[str, str] = {}
    for m in members:
        cid = m.get("child_object_id", "")
        if cid in sto_oids:
            mid_to_oid[m["membership_id"]] = cid

    # Property 646 = End Volume (CMD per period)
    ev_kid_to_oid: dict[str, str] = {}
    for k in keys:
        if k.get("property_id") == "646" and k.get("membership_id") in mid_to_oid:
            ev_kid_to_oid[k["key_id"]] = mid_to_oid[k["membership_id"]]

    out: dict[str, dict[int, float]] = {}
    for d in data0:
        kid = d.get("key_id", "")
        oid = ev_kid_to_oid.get(kid)
        if oid is None:
            continue
        try:
            p = int(d.get("period_id", "0"))
            v = float(d.get("value", "0"))
        except (TypeError, ValueError):
            continue
        out.setdefault(sto_oids[oid], {})[p] = v

    return out


def extract_generator_generation_per_period(
    cache_dir: Path,
) -> dict[str, dict[int, float]] | None:
    """Read PLEXOS per-period ``Generation`` (pid 2) for every Generator.

    Returns ``{generator_name: {period_id: MW_dispatched}}``.  This is
    the actual per-period MW PLEXOS dispatched in its solution — the
    tightest possible curve-fit envelope.  Callers can use this as a
    hard per-block pmax cap on hydro generators to force gtopt's LP
    to match PLEXOS dispatch exactly (sub-MIP equivalent without
    running MIP).
    """
    objects = _read_cached_csv(cache_dir, "t_object")
    classes = _read_cached_csv(cache_dir, "t_class")
    members = _read_cached_csv(cache_dir, "t_membership")
    keys = _read_cached_csv(cache_dir, "t_key")
    data0 = _read_cached_csv(cache_dir, "t_data_0")
    if (
        objects is None
        or classes is None
        or members is None
        or keys is None
        or data0 is None
    ):
        return None

    gen_cls_id = next(
        (c["class_id"] for c in classes if c["name"] == "Generator"), None
    )
    if gen_cls_id is None:
        return None

    gen_oids = {
        o["object_id"]: o["name"] for o in objects if o.get("class_id") == gen_cls_id
    }

    mid_to_oid: dict[str, str] = {}
    for m in members:
        cid = m.get("child_object_id", "")
        if cid in gen_oids:
            mid_to_oid[m["membership_id"]] = cid

    # Property 2 = Generation (MW per period)
    gen_kid_to_oid: dict[str, str] = {}
    for k in keys:
        if k.get("property_id") == "2" and k.get("membership_id") in mid_to_oid:
            gen_kid_to_oid[k["key_id"]] = mid_to_oid[k["membership_id"]]

    out: dict[str, dict[int, float]] = {}
    for d in data0:
        kid = d.get("key_id", "")
        oid = gen_kid_to_oid.get(kid)
        if oid is None:
            continue
        try:
            p = int(d.get("period_id", "0"))
            v = float(d.get("value", "0"))
        except (TypeError, ValueError):
            continue
        out.setdefault(gen_oids[oid], {})[p] = v

    return out


def extract_generator_commit_per_period(
    cache_dir: Path,
) -> dict[str, dict[int, float]] | None:
    """Read PLEXOS per-period `Units Generating` (property id 7) for every
    Generator in the solution ``.accdb`` cache.

    Returns ``{generator_name: {period_id: units_generating}}``.  The
    inner value is the number of units PLEXOS committed at that period:
    0 means the generator was OFF, 1+ means N units committed (multi-
    unit Generator like RUCUE has 2 max).  Callers can use this to
    override gtopt's ``pmax_profile`` and force the LP to follow
    PLEXOS's commitment schedule (useful to remove
    cascade-compounding hydro over-dispatch caused by the LP-relax
    not making the OFF decisions PLEXOS's MIP made).

    Returns ``None`` when the cache is missing any required table.
    """
    objects = _read_cached_csv(cache_dir, "t_object")
    classes = _read_cached_csv(cache_dir, "t_class")
    members = _read_cached_csv(cache_dir, "t_membership")
    keys = _read_cached_csv(cache_dir, "t_key")
    data0 = _read_cached_csv(cache_dir, "t_data_0")
    if (
        objects is None
        or classes is None
        or members is None
        or keys is None
        or data0 is None
    ):
        return None

    gen_cls_id = next(
        (c["class_id"] for c in classes if c["name"] == "Generator"), None
    )
    if gen_cls_id is None:
        return None

    gen_oids: dict[str, str] = {  # oid → name
        o["object_id"]: o["name"] for o in objects if o.get("class_id") == gen_cls_id
    }
    if not gen_oids:
        return None

    mid_to_oid: dict[str, str] = {}
    for m in members:
        cid = m.get("child_object_id", "")
        if cid in gen_oids:
            mid_to_oid[m["membership_id"]] = cid

    # Property 7 = Units Generating (per-period commitment state)
    ug_kid_to_oid: dict[str, str] = {}
    for k in keys:
        if k.get("property_id") == "7" and k.get("membership_id") in mid_to_oid:
            ug_kid_to_oid[k["key_id"]] = mid_to_oid[k["membership_id"]]
    if not ug_kid_to_oid:
        return {}

    out: dict[str, dict[int, float]] = {}
    for d in data0:
        kid = d.get("key_id", "")
        oid = ug_kid_to_oid.get(kid)
        if oid is None:
            continue
        try:
            p = int(d.get("period_id", "0"))
            v = float(d.get("value", "0"))
        except (TypeError, ValueError):
            continue
        gen_name = gen_oids[oid]
        out.setdefault(gen_name, {})[p] = v

    return out


@dataclasses.dataclass(frozen=True)
class FuelOfftakeConstraint:
    """One PLEXOS ``FueMaxOffDay_*`` / ``FueMaxOffWeek_*`` solution row set.

    ``total`` is the horizon budget ``Σ_p dur_p · RHS_p`` [fuel units]:
    the per-period RHS PLEXOS publishes is a RATE (fuel units per hour:
    a weekly cap ``C`` ships as ``C / 168`` on every period), so each
    period contributes its duration in hours times the rate.  On a
    168 × 1 h layout this is the plain sum; on an aggregated layout
    (hourly first day + multi-hour later periods) the plain sum
    underestimates the cap.  ``day_totals[d]`` is the same weighted sum
    restricted to calendar day ``d`` of the horizon (a period belongs to
    the day its last interval falls in, the day-flush rule of gtopt's
    ``daily_sum``).  ``unweighted_total`` keeps the legacy ``Σ_p RHS_p``.
    """

    name: str
    fuel: str
    scope_hours: float
    total: float
    unweighted_total: float
    day_totals: tuple[float, ...] = ()


_TableGetter = Callable[[str], "list[dict[str, str]] | None"]


def _solution_period_hours(
    cache_dir: Path | _TableGetter,
) -> tuple[dict[int, float], dict[int, int]]:
    """``({period_id: hours}, {period_id: day_index})`` of the ST phase.

    Reads ``t_phase_3`` (interval → period) and ``t_period_0`` (interval
    datetimes, ``day_id``).  The interval length is the spacing of the
    first two ``t_period_0`` datetimes (1 h when unreadable).  Periods
    absent from ``t_phase_3`` (or a cache without it) are missing from
    both maps; callers treat them as one interval long, on the day of
    ``(period_id - 1) // 24``.
    """
    get = _cache_getter(cache_dir) if isinstance(cache_dir, Path) else cache_dir
    phase = get("t_phase_3") or []
    period0 = get("t_period_0") or []
    interval_h = 1.0
    stamps: list[datetime] = []
    for row in period0[:2]:
        raw = (row.get("datetime") or "").strip()
        for fmt in ("%m/%d/%y %H:%M:%S", "%Y-%m-%d %H:%M:%S", "%m/%d/%Y %H:%M:%S"):
            try:
                stamps.append(datetime.strptime(raw, fmt))
                break
            except ValueError:
                continue
    if len(stamps) == 2 and stamps[1] > stamps[0]:
        interval_h = (stamps[1] - stamps[0]).total_seconds() / 3600.0
    day_of_interval: dict[int, int] = {}
    day_ids: list[int] = []
    for row in period0:
        try:
            iv = int(row.get("interval_id", ""))
            day = int(row.get("day_id", ""))
        except ValueError:
            continue
        day_of_interval[iv] = day
        day_ids.append(day)
    first_day = min(day_ids) if day_ids else 1
    hours: dict[int, float] = {}
    last_iv: dict[int, int] = {}
    for row in phase:
        try:
            iv = int(row.get("interval_id", ""))
            per = int(row.get("period_id", ""))
        except ValueError:
            continue
        hours[per] = hours.get(per, 0.0) + interval_h
        last_iv[per] = max(last_iv.get(per, 0), iv)
    per_day: dict[int, int] = {}
    ivs_per_day = max(int(round(24.0 / interval_h)), 1) if interval_h > 0 else 24
    for per, iv in last_iv.items():
        if iv in day_of_interval:
            per_day[per] = day_of_interval[iv] - first_day
        else:
            per_day[per] = (iv - 1) // ivs_per_day
    return hours, per_day


def _cache_getter(cache_dir: Path) -> _TableGetter:
    """Table reader over a ``cache_plexos_tables`` directory."""
    return lambda table: _read_cached_csv(cache_dir, table)


def extract_fuel_offtake_constraints(
    cache_dir: Path,
) -> list[FuelOfftakeConstraint] | None:
    """:func:`fuel_offtake_constraints_from` over a solution-table cache."""
    get = _cache_getter(cache_dir)
    return fuel_offtake_constraints_from(get, lambda _keys: get("t_data_0"))


def read_fuel_offtake_constraints_from_accdb(
    accdb_path: Path,
) -> list[FuelOfftakeConstraint] | None:
    """The ``FueMaxOff*`` caps straight from a solution ``.accdb``.

    Reads ONLY what the caps need: the small dictionary tables and the
    ``t_data_0`` rows of the caps' RHS keys (streamed from
    ``mdb-export`` and filtered on the fly — the rest of the solution is
    never stored).  ``None`` without ``mdb-export`` or on a read error.
    """
    if not _have_mdb_tools() or not Path(accdb_path).is_file():
        return None
    small: dict[str, list[dict[str, str]] | None] = {}

    def get(table: str) -> list[dict[str, str]] | None:
        if table not in small:
            small[table] = _mdb_table(Path(accdb_path), table)
        return small[table]

    def data0(keys: set[str]) -> list[dict[str, str]] | None:
        with subprocess.Popen(  # noqa: S603 - argument list, no shell
            ["mdb-export", "--", str(accdb_path), "t_data_0"],  # noqa: S607 - tool resolved on PATH
            stdout=subprocess.PIPE,
            text=True,
        ) as proc:
            assert proc.stdout is not None  # noqa: S101 - PIPE requested
            rows = [r for r in csv.DictReader(proc.stdout) if r.get("key_id") in keys]
        if proc.returncode != 0:
            logger.warning("mdb-export t_data_0 failed on %s", accdb_path)
            return None
        return rows

    return fuel_offtake_constraints_from(get, data0)


def fuel_offtake_constraints_from(  # noqa: C901 - one table walk
    get: _TableGetter,
    data0_for: Callable[[set[str]], "list[dict[str, str]] | None"],
) -> list[FuelOfftakeConstraint] | None:
    """Read every PLEXOS ``FueMaxOff*`` Constraint from the cached solution.

    PLEXOS creates ``FueMaxOffWeek_<fuel>`` and ``FueMaxOffDay_<fuel>``
    Constraint objects ONLY in the solution ``.accdb`` (synthesised at
    solve time from the Fuel ``Max Offtake Week`` / ``Max Offtake Day``
    properties).  They cap the fuel offtake ``Σ_g heat_rate_g · gen_g``
    over a week or a calendar day.

    Reads ``t_object`` / ``t_class`` / ``t_membership`` (Fuel →
    Constraints) / ``t_property`` / ``t_key`` / ``t_data_0`` for the
    per-period RHS (property ``RHS``), plus ``t_phase_3`` / ``t_period_0``
    for the period durations and days (see :class:`FuelOfftakeConstraint`).

    Returns one record per (constraint, fuel) with a positive budget,
    sorted by name; ``[]`` when the solution has none; ``None`` when a
    table can't be read.
    """
    objects = get("t_object")
    classes = get("t_class")
    members = get("t_membership")
    keys = get("t_key")
    props = get("t_property")
    if objects is None or classes is None or members is None:
        return None
    if keys is None or props is None:
        return None

    cls_id_constraint = next(
        (c["class_id"] for c in classes if c["name"] == "Constraint"), None
    )
    rhs_prop_ids = {p["property_id"] for p in props if p.get("name") == "RHS"}
    if cls_id_constraint is None or not rhs_prop_ids:
        return None

    obj_name = {o["object_id"]: o["name"] for o in objects}

    fue_constraints: dict[str, tuple[str, float]] = {}
    for o in objects:
        if o.get("class_id") != cls_id_constraint:
            continue
        name = o.get("name", "") or ""
        if not name.startswith(("FueMaxOffWeek_", "FueMaxOffDay_")):
            continue
        scope_hours = 168.0 if name.startswith("FueMaxOffWeek_") else 24.0
        fue_constraints[o["object_id"]] = (name, scope_hours)
    if not fue_constraints:
        return []

    # Fuel→Constraint memberships: parent=Fuel, child=Constraint.
    constraint_to_fuel: dict[str, str] = {}
    for m in members:
        if m.get("child_object_id") in fue_constraints:
            parent_name = obj_name.get(m.get("parent_object_id", ""))
            if parent_name:
                constraint_to_fuel[m["child_object_id"]] = parent_name

    # Memberships involving the constraint span several collections
    # (System→Constraints, Fuel→Constraints); accept either endpoint.
    constraint_mid: dict[str, set[str]] = {}
    for m in members:
        oid_p = m.get("parent_object_id", "")
        oid_c = m.get("child_object_id", "")
        mid = m.get("membership_id", "")
        if oid_p in fue_constraints:
            constraint_mid.setdefault(oid_p, set()).add(mid)
        if oid_c in fue_constraints:
            constraint_mid.setdefault(oid_c, set()).add(mid)

    rhs_key_to_constraint: dict[str, str] = {}
    for k in keys:
        if k.get("property_id") in rhs_prop_ids:
            mid = k.get("membership_id", "")
            for cid, mset in constraint_mid.items():
                if mid in mset:
                    rhs_key_to_constraint[k["key_id"]] = cid
                    break

    data0 = data0_for(set(rhs_key_to_constraint))
    if data0 is None:
        return None
    period_hours, period_day = _solution_period_hours(get)
    total: dict[str, float] = {}
    plain: dict[str, float] = {}
    by_day: dict[str, dict[int, float]] = {}
    for d in data0:
        kid = d.get("key_id", "")
        if kid not in rhs_key_to_constraint:
            continue
        try:
            v = float(d.get("value", "0"))
            p = int(d.get("period_id", "0"))
        except ValueError:
            continue
        cid = rhs_key_to_constraint[kid]
        dur = period_hours.get(p, 1.0)
        day = period_day.get(p, (p - 1) // 24)
        total[cid] = total.get(cid, 0.0) + dur * v
        plain[cid] = plain.get(cid, 0.0) + v
        per_day = by_day.setdefault(cid, {})
        per_day[day] = per_day.get(day, 0.0) + dur * v

    out: list[FuelOfftakeConstraint] = []
    for cid, (name, scope_h) in fue_constraints.items():
        fuel = constraint_to_fuel.get(cid)
        cap = total.get(cid)
        if not fuel or cap is None or cap <= 0.0:
            continue
        days = by_day.get(cid, {})
        n_days = max(days) + 1 if days else 0
        out.append(
            FuelOfftakeConstraint(
                name=name,
                fuel=fuel,
                scope_hours=scope_h,
                total=cap,
                unweighted_total=plain.get(cid, 0.0),
                day_totals=tuple(days.get(i, 0.0) for i in range(n_days)),
            )
        )
    out.sort(key=lambda c: c.name)
    return out


def extract_fuel_offtake_caps(
    cache_dir: Path,
    *,
    weighted: bool = True,
) -> dict[str, tuple[float, float]] | None:
    """``{fuel: (cap, scope_hours)}`` — the TIGHTER ``FueMaxOff*`` per fuel.

    The single-budget view of :func:`extract_fuel_offtake_constraints`:
    when a fuel has both a Day and a Week constraint, the one with the
    smaller per-hour rate (``cap / scope_hours``) wins.  ``cap`` is the
    duration-weighted horizon budget; ``weighted=False`` restores the
    legacy plain ``Σ_p RHS_p`` (``--plexos-fuel-day-caps legacy``).
    ``None`` when the cache can't be read.
    """
    records = extract_fuel_offtake_constraints(cache_dir)
    if records is None:
        return None
    return tightest_fuel_offtake_caps(records, weighted=weighted)


def tightest_fuel_offtake_caps(
    records: Iterable[FuelOfftakeConstraint], *, weighted: bool = True
) -> dict[str, tuple[float, float]]:
    """``{fuel: (cap, scope_hours)}`` of the smallest per-hour rate."""
    result: dict[str, tuple[float, float]] = {}
    for rec in records:
        cap = rec.total if weighted else rec.unweighted_total
        if cap <= 0.0:
            continue
        existing = result.get(rec.fuel)
        if existing is None or (cap / rec.scope_hours) < (existing[0] / existing[1]):
            result[rec.fuel] = (cap, rec.scope_hours)
    return result


def _mdb_table(accdb_path: Path, table: str) -> list[dict[str, str]] | None:
    """One small table of a solution ``.accdb`` via ``mdb-export``."""
    if not _have_mdb_tools() or not accdb_path.is_file():
        return None
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            ["mdb-export", "--", str(accdb_path), table],  # noqa: S607 - tool resolved on PATH
            capture_output=True,
            text=True,
            check=True,
        )
    except subprocess.CalledProcessError as exc:
        logger.warning("mdb-export %s failed on %s: %s", table, accdb_path, exc)
        return None
    return list(csv.DictReader(proc.stdout.splitlines()))


def solution_constraint_names(
    cache_dir: Path | None, accdb_path: Path | None = None
) -> frozenset[str] | None:
    """Names of the ``Constraint`` objects PLEXOS kept in its solution.

    PLEXOS writes every constraint of the solved model to the solution
    ``t_object``; one it dropped from the schedule is absent.  Read from
    the solution-table cache, else straight from the ``.accdb`` (two small
    tables).  ``None`` when neither is readable (no evidence either way).
    """
    objects: list[dict[str, str]] | None = None
    classes: list[dict[str, str]] | None = None
    if cache_dir is not None and Path(cache_dir).is_dir():
        objects = _read_cached_csv(cache_dir, "t_object")
        classes = _read_cached_csv(cache_dir, "t_class")
    if (objects is None or classes is None) and accdb_path is not None:
        objects = _mdb_table(Path(accdb_path), "t_object")
        classes = _mdb_table(Path(accdb_path), "t_class")
    if objects is None or classes is None:
        return None
    cls = next((c["class_id"] for c in classes if c.get("name") == "Constraint"), None)
    if cls is None:
        return None
    return frozenset(o.get("name", "") for o in objects if o.get("class_id") == cls)


def auto_discover_res_zip(input_bundle: Path) -> Path | None:
    """Locate the ``RES*.zip[.xz]`` solution bundle for ``input_bundle``.

    CEN PCP daily bundles pair ``DATOS<DATE>.zip[.xz]`` with
    ``RES<DATE>.zip[.xz]``.  Two input shapes are supported:

    * ``input_bundle`` is a **directory** holding both files — scan the
      directory itself for ``RES*`` (preferring the date that matches a
      sibling ``DATOS*``).
    * ``input_bundle`` is the **DATOS file** — replace the leading
      ``DATOS`` with ``RES`` and check the sibling next to it.

    A symlinked DATOS file is looked up next to the link first, then next
    to its target (a ``DATOS`` linked into a scratch dir beside a ``RES``
    used to miss it, as only the target's directory was searched).

    Returns ``None`` when no matching ``RES`` archive is found.
    """
    given = Path(input_bundle)
    if given.name.startswith("DATOS") and not given.is_dir():
        sibling = given.parent / ("RES" + given.name[len("DATOS") :])
        if sibling.exists():
            return sibling
    input_bundle = given.resolve()
    if input_bundle.is_dir():
        # CEN PCP bundle dirs ship ``DATOS<DATE>.zip[.xz]`` next to
        # ``RES<DATE>.zip[.xz]`` INSIDE the dir, so scan the dir itself
        # (not its parent).  Prefer the RES whose date matches a sibling
        # DATOS when several are present.
        res = [
            p
            for p in input_bundle.iterdir()
            if p.name.startswith("RES") and (p.suffix in (".zip", ".xz"))
        ]
        if not res:
            return None
        datos = next(
            (p for p in input_bundle.iterdir() if p.name.startswith("DATOS")),
            None,
        )
        if datos is not None:
            date_tag = datos.name[len("DATOS") :].split(".")[0]
            for p in res:
                if date_tag and date_tag in p.name:
                    return p
        return res[0]
    # File case: replace DATOS prefix with RES.
    name = input_bundle.name
    if name.startswith("DATOS"):
        sibling = input_bundle.parent / ("RES" + name[len("DATOS") :])
        if sibling.exists():
            return sibling
    return None


__all__ = [
    "auto_discover_res_zip",
    "load_block_layout_from_accdb",
    "load_block_layout_from_res_zip",
]
