# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Sealed (``*.gtseal``) outputs of a confidential-market run.

gtopt seals the price-revealing outputs of a run with sealed inputs
(confidential market mode: every reduced cost, every dual except the bus
and line duals, the clearing price and the payments), or every output
with ``integrity_options.encrypt_outputs`` -- see
``docs/security/encrypted-inputs.md`` §5 / §6.  This module lets
gtopt_check_output work on such runs:

* with the operator key file (``--decrypt-key-file`` /
  ``$GTOPT_DECRYPT_KEY_FILE``) every sealed table is decrypted IN MEMORY
  (role ``output:<path relative to the output directory>``) and parsed
  from a buffer; no plaintext temp file is ever written;
* without it, every check that needs a sealed (or omitted) file is
  reported as SKIPPED, with the files and the reason;
* in confidential mode, a check that read a decrypted price-revealing
  file has its printed values redacted (only the checks known to use such
  a file as a yes / no signal keep their text), and the JSON summary is
  sealed to the run's recipients when every output is sealed.

The reader context (:func:`current`) is installed for one analysis with
:func:`using`; outside it the readers behave exactly as before
(plaintext only).  It is a :class:`contextvars.ContextVar`, so each
worker thread of a parallel run installs its own per-step child
(:meth:`SealedContext.child`) and the parent folds the children back in
step order (:meth:`SealedContext.merge_child`).  The key bytes stay in
this process: process workers get the context without the key
(:meth:`SealedContext.without_key`) and are only used when there is no
key.
"""

from __future__ import annotations

import contextlib
import contextvars
import csv
import io
import json
import logging
import os
from collections.abc import Iterator
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.csv as pacsv
import pyarrow.dataset as pads
import pyarrow.parquet as pq

from gtopt_shared import output_reader
from gtopt_shared import sealed_file as sf

log = logging.getLogger(__name__)

#: Environment variable naming the operator key FILE (never the key).
KEY_FILE_ENV = "GTOPT_DECRYPT_KEY_FILE"
SEALED_SUFFIX = sf.FILE_SUFFIX
REASON_NO_KEY = "sealed, no --decrypt-key-file"
REASON_OMITTED = "omitted in confidential mode"
#: Check id of the SKIPPED / redaction findings.
CHECK_ID = "sealed_outputs"
#: Files listed per SKIPPED line.
MAX_FILES_LISTED = 5

_CSV_EXTS = (".csv", ".csv.zst", ".csv.gz")
_CODEC = {".zst": "zstd", ".gz": "gzip"}

#: Steps that use a sealed price-revealing stream only as a yes / no
#: signal (a requirement binds, a limit binds) and never print or store a
#: value read from it: their text is kept in confidential mode.
VALUE_FREE_USE: dict[str, tuple[str, ...]] = {
    "negative_duals": (
        "ReserveZone/",
        "ReserveProvision/range_lower_dual",
        "UserConstraint/constraint_dual",
        "Flowgate/flow_dual",
        "Line/flow_cost",
    ),
}

#: ``encrypt_outputs`` (every output sealed, design decision 2026-12):
#: no dual value at all in plaintext -- the Bus and Line duals included
#: -- except in the steps that then print averages, counts and shares
#: only (``aggregate_only``) or use a dual as a yes / no signal.
AGGREGATE_ONLY_USE: dict[str, tuple[str, ...]] = {
    "negative_duals": ("Bus/balance_dual", "Line/"),
    "lmp_stats": ("Bus/balance_dual",),
}


def is_dual_value(stem: str) -> bool:
    """A dual or reduced-cost stream (``*_dual`` / ``*_cost``)."""
    return stem.endswith(("_dual", "_cost"))


class KeyFileError(ValueError):
    """The decrypt key file cannot be used (message has no key material)."""


# ── classification (Python twin of confidential_mode.cpp) ───────────


def price_revealing(stem: str, publish_requirement_dual: bool = False) -> bool:
    """True when gtopt seals the output ``<Class>/<field>_<kind>`` in
    confidential mode (``price_revealing_output``): every reduced cost,
    every dual but the Bus / Line duals, the ReserveMarket clearing price
    and payments."""
    cls, _, field_stem = stem.rpartition("/")
    cls = cls.rsplit("/", 1)[-1]
    fld, sep, kind = field_stem.rpartition("_")
    if not sep:
        return False
    if kind == "cost":
        return True
    if kind == "dual":
        if cls in ("Bus", "Line"):
            return False
        return not (
            publish_requirement_dual
            and cls == "ReserveZone"
            and fld in ("urequirement", "drequirement")
        )
    if kind == "sol" and cls == "ReserveMarket":
        if fld in ("payment", "payment_total"):
            return True
        return fld == "clearing_price" and not publish_requirement_dual
    return False


# ── run state ────────────────────────────────────────────────────────


@dataclass
class ConfidentialInfo:
    """Confidential-mode facts of a run, detected from its output."""

    confidential: bool = False
    encrypt_outputs: bool = False
    audit_omit: bool = False
    publish_requirement_dual: bool = False
    evidence: str = ""


@dataclass
class Unavailable:
    """A stream a check needed but could not read."""

    reason: str
    files: list[str] = field(default_factory=list)
    steps: set[str] = field(default_factory=set)


@dataclass
class SealedContext:
    """Reader state of one analysis (key, confidential facts, bookkeeping)."""

    results_dir: Path | None = None
    key: bytes | None = field(default=None, repr=False)
    info: ConfidentialInfo = field(default_factory=ConfidentialInfo)
    step: str = ""
    unavailable: dict[str, Unavailable] = field(default_factory=dict)
    #: step -> stems decrypted while it ran.
    decrypted: dict[str, set[str]] = field(default_factory=dict)
    #: Shared reader of the output set (:class:`._store.StreamStore`),
    #: set for one ``run_all_checks`` call; never sent to a process.
    store: Any = field(default=None, repr=False)

    @contextlib.contextmanager
    def in_step(self, name: str) -> Iterator[None]:
        """Attribute the reads made inside the block to step *name*."""
        prev, self.step = self.step, name
        try:
            yield
        finally:
            self.step = prev

    def note_unavailable(self, stem: str, reason: str, files: list[str]) -> None:
        entry = self.unavailable.setdefault(stem, Unavailable(reason, list(files)))
        if self.step:
            entry.steps.add(self.step)

    def note_decrypted(self, stem: str) -> None:
        self.decrypted.setdefault(self.step, set()).add(stem)

    def child(self, step: str) -> SealedContext:
        """Fresh bookkeeping for one step run in a worker: same results
        dir, key and confidential facts, empty records, step set."""
        return SealedContext(
            results_dir=self.results_dir,
            key=self.key,
            info=self.info,
            step=step,
            store=self.store,
        )

    def without_key(self) -> SealedContext:
        """Picklable copy for a process worker: never the key bytes."""
        return SealedContext(
            results_dir=self.results_dir, key=None, info=self.info, step=self.step
        )

    def merge_child(self, child: SealedContext) -> None:
        """Fold *child*'s records into this context as if its reads had
        been made here, in call order (the first record of a stem keeps
        its reason and files, as :meth:`note_unavailable` does)."""
        for stem, entry in child.unavailable.items():
            mine = self.unavailable.setdefault(
                stem, Unavailable(entry.reason, list(entry.files))
            )
            mine.steps.update(entry.steps)
        for step, stems in child.decrypted.items():
            self.decrypted.setdefault(step, set()).update(stems)

    def unavailable_reason(self, stem: str) -> str | None:
        entry = self.unavailable.get(stem)
        return entry.reason if entry is not None else None

    def tainted(self, step: str) -> list[str]:
        """Decrypted stems whose VALUES *step* may show and must not
        (confidential mode only; empty when nothing must be redacted):
        the price-revealing ones, and with ``encrypt_outputs`` every dual
        and reduced cost (the Bus / Line duals too) except in the
        aggregate-only steps."""
        if not self.info.confidential:
            return []
        allowed = VALUE_FREE_USE.get(step, ())
        if self.info.encrypt_outputs:
            allowed = allowed + AGGREGATE_ONLY_USE.get(step, ())
        return sorted(
            s
            for s in self.decrypted.get(step, set())
            if (
                price_revealing(s, self.info.publish_requirement_dual)
                or (self.info.encrypt_outputs and is_dual_value(s))
            )
            and not any(s.startswith(a) for a in allowed)
        )


_DEFAULT = SealedContext()
_CURRENT: contextvars.ContextVar[SealedContext] = contextvars.ContextVar(
    "gtopt_check_output_sealed_ctx"
)


def current() -> SealedContext:
    """The active reader context of this thread (a plaintext-only one
    by default)."""
    return _CURRENT.get(_DEFAULT)


@contextlib.contextmanager
def using(ctx: SealedContext) -> Iterator[SealedContext]:
    """Install *ctx* as the reader context for the block."""
    token = _CURRENT.set(ctx)
    try:
        yield ctx
    finally:
        _CURRENT.reset(token)


# ── keys ─────────────────────────────────────────────────────────────


def key_file_from(arg: str | Path | None) -> str | None:
    """``--decrypt-key-file`` value, else ``$GTOPT_DECRYPT_KEY_FILE``."""
    if arg:
        return str(arg)
    env = os.environ.get(KEY_FILE_ENV, "").strip()
    return env or None


def load_key(path: str | Path) -> bytes:
    """Operator secret key of *path* (0600, owner-only, no symlink)."""
    try:
        return sf.load_secret_key_file(path)
    except sf.SealError as exc:
        raise KeyFileError(str(exc)) from None


def key_id_of(key: bytes) -> str:
    """Key id (hex) of the public half of *key*."""
    return sf.key_id(sf.public_key_of(key))


# ── the one reader of an output file ─────────────────────────────────


def strip_sealed(name: str) -> str:
    """*name* without the ``.gtseal`` suffix."""
    return name[: -len(SEALED_SUFFIX)] if name.endswith(SEALED_SUFFIX) else name


def output_role(path: Path, root: Path | None) -> str:
    """``output:<path relative to root>`` of a (sealed) output file."""
    plain = path.with_name(strip_sealed(path.name))
    rel: Path = plain
    if root is not None:
        try:
            rel = plain.resolve().relative_to(root.resolve())
        except ValueError:
            rel = Path(plain.name)
    return f"output:{rel.as_posix()}"


def _parse_table(name: str, data: bytes) -> pa.Table:
    """Parse Parquet / CSV (optionally zstd / gzip) bytes of file *name*."""
    buf = pa.BufferReader(data)
    if name.endswith(".parquet"):
        return pq.read_table(buf)
    for ext, codec in _CODEC.items():
        if name.endswith(ext):
            return pacsv.read_csv(pa.CompressedInputStream(buf, codec))
    return pacsv.read_csv(buf)


def read_output_file(
    path: Path, *, root: Path | None = None, key: bytes | None = None
) -> pa.Table:
    """Arrow table of one output file, plaintext or sealed.

    A sealed file (``*.gtseal`` or gtseal content) is decrypted in memory
    with *key*, its role checked against ``output:<path relative to
    root>``, and parsed from the buffer (``pyarrow.BufferReader``).
    Raises :class:`gtopt_shared.sealed_file.SealError` without a key or
    when the file cannot be opened (wrong key, role, tampering); the
    message never holds plaintext.
    """
    data = path.read_bytes()
    name = strip_sealed(path.name)
    if not sf.is_sealed(data):
        return _parse_table(name, data)
    if key is None:
        raise sf.SealError(f"{path} is sealed: {REASON_NO_KEY}")
    plain = sf.open_sealed(data, key, output_role(path, root))
    try:
        return _parse_table(name, plain)
    except (pa.ArrowInvalid, OSError, ValueError) as exc:
        # Arrow messages can quote a CSV row: name the error class only.
        raise sf.SealError(
            f"{path}: decrypted content is not a valid table ({type(exc).__name__})"
        ) from None


# ── stream discovery and the in-memory dataset ──────────────────────


def _first_file(directory: Path) -> Path | None:
    """First regular file under *directory* (stops at the first hit)."""
    for root, dirs, files in os.walk(directory):
        dirs.sort()
        for name in sorted(files):
            if not name.startswith((".", "_")):
                return Path(root) / name
    return None


def _all_files(directory: Path) -> list[Path]:
    out: list[Path] = []
    for root, dirs, files in os.walk(directory):
        dirs.sort()
        out.extend(
            Path(root) / n for n in sorted(files) if not n.startswith((".", "_"))
        )
    return out


def stream_files(directory: Path, stem: str) -> list[Path] | None:
    """Sealed files of stream *stem*, or ``None`` when it has none.

    A sealed stream is all sealed (gtopt's policy is per stream), so a
    Parquet dataset directory is probed with its first file only."""
    pq_path = directory / (stem + ".parquet")
    if pq_path.is_dir():
        first = _first_file(pq_path)
        if first is None or not first.name.endswith(SEALED_SUFFIX):
            return None
        return _all_files(pq_path)
    single = directory / (stem + ".parquet" + SEALED_SUFFIX)
    if single.is_file():
        return [single]
    parent = directory / Path(stem).parent
    name = Path(stem).name
    for ext in _CSV_EXTS:
        shards = sorted(
            p
            for p in parent.glob(f"{name}_s*{ext}{SEALED_SUFFIX}")
            if _is_sealed_shard_of(p, name, ext)
        )
        if shards:
            return shards
        whole = directory / (stem + ext + SEALED_SUFFIX)
        if whole.is_file():
            return [whole]
    return None


def _is_sealed_shard_of(path: Path, name: str, ext: str) -> bool:
    """True for ``<name>_s<S>[_p<P>]<ext>.gtseal`` (either layout)."""
    split = output_reader.strip_csv_ext(path.name.removesuffix(SEALED_SUFFIX))
    if split is None or split[1] != ext:
        return False
    stem, scene, _ = output_reader.split_shard(split[0])
    return stem == name and scene is not None


def stream_present(directory: Path, stem: str) -> bool:
    """True when *stem* was written sealed (any layout)."""
    return stream_files(directory, stem) is not None


def _hive_parts(path: Path, base: Path) -> dict[str, int]:
    out: dict[str, int] = {}
    try:
        rel = path.relative_to(base)
    except ValueError:
        # CSV shard: scene / phase from ``_s<S>[_p<P>]`` in the name.
        _, scene, phase = output_reader.split_shard(
            path.name.removesuffix(SEALED_SUFFIX)
        )
        if scene is not None:
            out["scene"] = scene
        if phase is not None:
            out["phase"] = phase
        return out
    for part in rel.parts[:-1]:
        key, sep, value = part.partition("=")
        if sep and value.lstrip("-").isdigit():
            out[key] = int(value)
    return out


class MemFragment:
    """One decrypted file, with the API the checks use of a fragment."""

    def __init__(
        self, path: str, table: pa.Table, parts: dict[str, int], schema: pa.Schema
    ) -> None:
        self.path = path
        self._table = table
        self._parts = parts
        self._schema = schema
        self.physical_schema = table.schema
        expr: Any = None
        for key, value in parts.items():
            term = pads.field(key) == pa.scalar(value, pa.int32())
            expr = term if expr is None else expr & term
        self.partition_expression = expr if expr is not None else pads.scalar(True)

    def to_table(self, columns: list[str] | None = None) -> pa.Table:
        names = columns if columns is not None else self._schema.names
        arrays = []
        for name in names:
            if name in self._parts:
                arrays.append(
                    pa.array([self._parts[name]] * self._table.num_rows, pa.int32())
                )
            elif name in self._table.column_names:
                arrays.append(self._table[name])
            else:
                arrays.append(
                    pa.nulls(self._table.num_rows, self._schema.field(name).type)
                )
        return pa.table(arrays, names=list(names))

    def to_batches(self, columns: list[str] | None = None) -> list[pa.RecordBatch]:
        return self.to_table(columns).to_batches()

    @property
    def num_rows(self) -> int:
        """Rows of the file."""
        return int(self._table.num_rows)


class _MemScanner:  # pylint: disable=too-few-public-methods
    def __init__(self, dataset: MemDataset, columns: list[str] | None) -> None:
        self._dataset = dataset
        self._columns = columns

    def to_batches(self) -> Iterator[pa.RecordBatch]:
        for frag in self._dataset.get_fragments():
            yield from frag.to_batches(self._columns)

    def to_table(self) -> pa.Table:
        return self._dataset.to_table(self._columns)


class MemDataset:
    """Decrypted stream, duck-typed as a ``pyarrow.dataset.Dataset``
    (``schema``, ``get_fragments``, ``scanner``, ``to_table``,
    ``to_batches``); the partition columns are ``int32`` as in a hive
    dataset, and a missing column reads as nulls."""

    def __init__(self, fragments: list[tuple[str, pa.Table, dict[str, int]]]) -> None:
        part_names: list[str] = []
        for _, _, parts in fragments:
            part_names.extend(p for p in parts if p not in part_names)
        unified = pa.unify_schemas(
            [t.schema for _, t, _ in fragments], promote_options="permissive"
        )
        fields = [f for f in unified if f.name not in part_names]
        fields += [pa.field(p, pa.int32()) for p in part_names]
        self.schema = pa.schema(fields)
        self._fragments = [MemFragment(p, t, d, self.schema) for p, t, d in fragments]

    def get_fragments(self) -> list[MemFragment]:
        return list(self._fragments)

    def scanner(self, columns: list[str] | None = None) -> _MemScanner:
        return _MemScanner(self, columns)

    def to_table(
        self,
        columns: list[str] | None = None,
        filter: Any = None,  # noqa: A002  # pylint: disable=redefined-builtin
    ) -> pa.Table:
        """The rows of every fragment; *filter* (an expression over any
        column of the dataset) is applied before the column selection, as
        ``pyarrow.dataset`` does."""
        wanted = columns if filter is None else None
        tables = [f.to_table(wanted) for f in self._fragments]
        table = pa.concat_tables(tables, promote_options="permissive")
        if filter is not None:
            table = table.filter(filter)
            if columns is not None:
                table = table.select(columns)
        return table

    def count_rows(self) -> int:
        """Rows of every fragment."""
        return sum(f.num_rows for f in self._fragments)

    def to_batches(self, columns: list[str] | None = None) -> list[pa.RecordBatch]:
        return self.to_table(columns).to_batches()


def open_sealed_stream(directory: Path, stem: str, files: list[Path]) -> Any:
    """Decrypted :class:`MemDataset` of a sealed stream, or ``None`` after
    recording why it is unavailable (no key, wrong key, bad file)."""
    ctx = current()
    root = ctx.results_dir or directory
    rel = [_rel(f, root) for f in files]
    if ctx.key is None:
        ctx.note_unavailable(stem, REASON_NO_KEY, rel)
        return None
    base = directory / (stem + ".parquet")
    fragments = []
    for path in files:
        try:
            table = read_output_file(path, root=root, key=ctx.key)
        except (sf.SealError, OSError) as exc:
            reason = (
                f"cannot decrypt: {exc}"
                if isinstance(exc, sf.SealError)
                else (f"cannot read: {type(exc).__name__}")
            )
            ctx.note_unavailable(stem, reason, rel)
            log.warning("%s: %s", stem, reason)
            return None
        fragments.append((str(path), table, _hive_parts(path, base)))
    ctx.note_decrypted(stem)
    return MemDataset(fragments)


def note_missing(stem: str) -> None:
    """Record an absent price-revealing *stem* as omitted when the run is
    confidential with ``confidential_audit: omit``."""
    ctx = current()
    info = ctx.info
    if (
        info.confidential
        and info.audit_omit
        and not info.encrypt_outputs
        and price_revealing(stem, info.publish_requirement_dual)
    ):
        ctx.note_unavailable(stem, REASON_OMITTED, [])


def _rel(path: Path, root: Path) -> str:
    try:
        return path.relative_to(root).as_posix()
    except ValueError:
        return path.name


# ── confidential-mode detection ──────────────────────────────────────


def _options(planning: dict) -> dict:
    opts = planning.get("options") if isinstance(planning, dict) else None
    return opts if isinstance(opts, dict) else {}


def _obj_value_blanked(solution_csv: Path) -> bool:
    """``solution.csv`` with an ``obj_value`` column empty on every row:
    gtopt blanks it in confidential mode only."""
    try:
        with solution_csv.open(newline="", encoding="utf-8") as fh:
            rows = list(csv.DictReader(fh))
    except (OSError, csv.Error, UnicodeDecodeError):
        return False
    if not rows or "obj_value" not in rows[0]:
        return False
    return all(not (r.get("obj_value") or "").strip() for r in rows)


def _manifest_sealed(results_dir: Path) -> bool:
    for name in ("gtopt_manifest.json", "manifest.json"):
        path = results_dir / name
        try:
            if path.is_file() and "+gtseal:" in path.read_text(encoding="utf-8"):
                return True
        except (OSError, UnicodeDecodeError):
            continue
    return False


def detect_confidential(results_dir: Path, planning: dict) -> ConfidentialInfo:
    """Confidential facts of the run in *results_dir* (cheap probes only).

    Confidential market mode (doc §5) starts with the first sealed input
    and leaves these marks: a sealed file at the top of the output
    (``solution_full.csv.gtseal``, ``planning.json.gtseal``, …), a
    ``solution.csv`` whose ``obj_value`` is blanked, a run manifest whose
    input variants read ``…+gtseal:<key id>``, or a sealed public stream
    (``Bus/balance_dual``).  ``encrypt_outputs`` comes from
    ``integrity_options`` or from a sealed public stream;
    ``confidential_audit`` and ``publish_requirement_dual`` from the
    planning options.
    """
    opts = _options(planning)
    integ = opts.get("integrity_options") or {}
    rm_opts = opts.get("reserve_market_options") or {}
    info = ConfidentialInfo(
        audit_omit=str(integ.get("confidential_audit", "sealed")) == "omit",
        publish_requirement_dual=bool(rm_opts.get("publish_requirement_dual")),
    )
    public_sealed = any(
        stream_present(results_dir, s)
        for s in ("Bus/balance_dual", "Generator/generation_sol")
    )
    evidence = []
    if results_dir.is_dir() and any(results_dir.glob("*" + SEALED_SUFFIX)):
        evidence.append("sealed run files")
    if _obj_value_blanked(results_dir / "solution.csv"):
        evidence.append("solution.csv obj_value blanked")
    if _manifest_sealed(results_dir):
        evidence.append("manifest lists sealed inputs")
    if public_sealed:
        evidence.append("sealed public streams")
    info.confidential = bool(evidence)
    info.encrypt_outputs = info.confidential and (
        bool(integ.get("encrypt_outputs")) or public_sealed
    )
    info.evidence = ", ".join(evidence)
    return info


def first_sealed_output(results_dir: Path) -> Path | None:
    """A sealed file of the run (top level first), for its header."""
    top = sorted(results_dir.glob("*" + SEALED_SUFFIX))
    if top:
        return top[0]
    for root, dirs, files in os.walk(results_dir):
        dirs.sort()
        for name in sorted(files):
            if name.endswith(SEALED_SUFFIX):
                return Path(root) / name
    return None


def check_key_matches(results_dir: Path, key: bytes) -> str | None:
    """Error text when *key* is not a recipient of the run's sealed
    outputs (header only, no decryption), else ``None``."""
    sample = first_sealed_output(results_dir)
    if sample is None:
        return None
    try:
        header = sf.inspect(sample.read_bytes())
    except (sf.SealError, OSError) as exc:
        return f"{sample}: {exc}"
    mine = key_id_of(key)
    if mine in header.key_ids:
        return None
    return (
        f"the decrypt key (key id {mine}) is not a recipient of the sealed "
        f"outputs ({sample.name} is sealed to {', '.join(header.key_ids)})"
    )


# ── planning file (maybe sealed) ─────────────────────────────────────


def load_planning_file(path: Path, results_dir: Path | None, key: bytes | None) -> dict:
    """Planning dict of *path* (or ``<path>.gtseal``), plaintext or sealed.

    The role is ``output:<rel>`` inside the output directory, else
    ``planning:<name>.json`` (an input).  Raises ``SealError`` (sealed
    without a key, wrong key, role), ``OSError`` or ``JSONDecodeError``.
    """
    if not path.is_file():
        alt = path.with_name(path.name + SEALED_SUFFIX)
        if alt.is_file():
            path = alt
    data = path.read_bytes()
    if sf.is_sealed(data):
        if key is None:
            raise sf.SealError(f"{path} is sealed: {REASON_NO_KEY}")
        inside = False
        if results_dir is not None:
            try:
                path.resolve().relative_to(results_dir.resolve())
                inside = True
            except ValueError:
                inside = False
        role = output_role(path, results_dir) if inside else sf.default_role(path)
        data = sf.open_sealed(data, key, role)
    return json.loads(data.decode("utf-8"))


# ── summary JSON ─────────────────────────────────────────────────────


def _recipient_candidates(
    key: bytes, planning: dict, search_dirs: list[Path]
) -> dict[str, bytes]:
    pks = [sf.public_key_of(key)]
    integ = _options(planning).get("integrity_options") or {}
    for entry in integ.get("seal_recipients") or []:
        raw = Path(str(entry))
        tries = [raw] if raw.is_absolute() else [d / raw for d in search_dirs]
        for cand in tries:
            if cand.is_file():
                try:
                    pks.append(sf.load_public_key_file(cand))
                except sf.SealError as exc:
                    log.warning("seal_recipients %s: %s", raw, exc)
                break
    return {sf.key_id(pk): pk for pk in pks}


def summary_recipients(
    results_dir: Path, key: bytes, planning: dict, search_dirs: list[Path]
) -> list[bytes] | None:
    """Public keys the run sealed its outputs to, or ``None`` when one of
    them cannot be resolved.

    The header of a sealed output lists the recipients' key ids only; the
    keys are the operator key (the public half of *key*) and
    ``integrity_options.seal_recipients`` (public key files).  The summary
    is sealed to exactly the header's recipients, or not at all."""
    sample = first_sealed_output(results_dir)
    if sample is None:
        return None
    try:
        ids = sf.inspect(sample.read_bytes()).key_ids
    except (sf.SealError, OSError):
        return None
    cands = _recipient_candidates(key, planning, search_dirs)
    if not ids or any(k not in cands for k in ids):
        return None
    return [cands[k] for k in ids]


def write_sealed_json(
    path: Path, text: str, role: str, recipients: list[bytes]
) -> Path:
    """Write *text* sealed to *recipients* as ``<path>.gtseal`` (0600)."""
    target = path.with_name(path.name + SEALED_SUFFIX)
    target.unlink(missing_ok=True)
    sf.write_private_file(target, sf.seal(text.encode("utf-8"), role, recipients))
    return target


def to_json_text(data: dict) -> str:
    """Pretty JSON text of *data* (trailing newline)."""
    buf = io.StringIO()
    json.dump(data, buf, indent=2)
    buf.write("\n")
    return buf.getvalue()
