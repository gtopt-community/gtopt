# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parquet cut files and format auto-detection (part 2).

Two Parquet layouts carry cuts:

* the CERTIFIED layout (``gtopt-cuts-parquet/1``): the logical cut table of
  the text form, one column per metadata field and per state, with the
  manifest and its signature in the key-value metadata
  (``gtopt.cut_manifest`` / ``gtopt.cut_manifest.minisig``, exact bytes);
* the INTERNAL SDDP layout (typed coefficient schema v4: ``type``,
  ``phase``, ``scene``, ``iteration``, ``extra``, ``rhs``,
  ``coeffs list<struct<cls, var, uid, val>>``), whose logical payload is
  derived through the manifest state table.

Both hash to the same canonical payload as the text CSV, see
``docs/cut-auditing.md`` ("Parquet cut files").
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.atomic_write import atomic_path

from .canonical import CutFormatError, CutRow, CutTable, read_cut_csv
from .manifest import ManifestError, manifest_path_for, parse_manifest
from .manifest import signature_path_for

PARQUET_MAGIC = b"PAR1"
PARQUET_FORMAT = "gtopt-cuts-parquet/1"
KEY_FORMAT = b"gtopt.cut_format"
KEY_MANIFEST = b"gtopt.cut_manifest"
KEY_SIGNATURE = b"gtopt.cut_manifest.minisig"
_INT_META = ("phase", "iteration", "scene")
#: CutType::Optimality on the C++ side
OPTIMALITY = 0
ALPHA_CLASS = "Sddp"
ALPHA_VAR = "alpha"


def detect_format(path: str | Path) -> str:
    """``parquet`` when the file starts with ``PAR1``, else ``text``."""
    with open(path, "rb") as fh:
        head = fh.read(len(PARQUET_MAGIC))
    return "parquet" if head == PARQUET_MAGIC else "text"


def _kv(schema: pa.Schema) -> dict[bytes, bytes]:
    return dict(schema.metadata or {})


def _int_column(col: pa.ChunkedArray, name: str, path: Path) -> list[int | None]:
    # Any Arrow integer width is accepted (gtopt writes int32 and casts
    # every integer input column to int32 at the read boundary).
    if not pa.types.is_integer(col.type):
        raise CutFormatError(
            f"{path}: column '{name}' must be an integer type, got {col.type}"
        )
    return [None if v is None else int(v) for v in col.to_pylist()]


def _float_column(col: pa.ChunkedArray, name: str, path: Path) -> list[float]:
    if not pa.types.is_float64(col.type):
        raise CutFormatError(f"{path}: column '{name}' must be float64, got {col.type}")
    out: list[float] = []
    for v in col.to_pylist():
        if v is None:
            raise CutFormatError(f"{path}: column '{name}' has a null value")
        if not math.isfinite(v):
            raise CutFormatError(f"{path}: column '{name}': '{v}' is not finite")
        out.append(float(v))
    return out


def is_internal_schema(schema: pa.Schema) -> bool:
    """True for the internal SDDP layout (a ``coeffs`` list column)."""
    return "coeffs" in schema.names


def table_from_certified(tbl: pa.Table, path: Path) -> CutTable:
    """The logical table of a certified-layout Arrow table."""
    names = list(tbl.schema.names)
    if "rhs" not in names:
        raise CutFormatError(f"{path}: certified cut Parquet without an 'rhs' column")
    nmeta = names.index("rhs") + 1
    meta = names[: nmeta - 1]
    for i, name in enumerate(meta):
        if name not in _INT_META or meta.index(name) != i:
            raise CutFormatError(
                f"{path}: unexpected column '{name}' before 'rhs' "
                "(expected [phase,][iteration,][scene,]rhs)"
            )
    order = [n for n in _INT_META if n in meta]
    if order != meta:
        raise CutFormatError(
            f"{path}: metadata columns out of order (expected phase, iteration, scene)"
        )
    states = names[nmeta:]
    for h in states:
        if not h or "\t" in h or "\n" in h:
            raise CutFormatError(f"{path}: bad state column header '{h}'")
    if len(set(states)) != len(states):
        raise CutFormatError(f"{path}: duplicate state column")
    ints = {n: _int_column(tbl.column(n), n, path) for n in meta}
    rhs = _float_column(tbl.column("rhs"), "rhs", path)
    cols = [_float_column(tbl.column(h), h, path) for h in states]
    t = CutTable(
        states=list(states),
        has_phase="phase" in meta,
        has_iteration="iteration" in meta,
        has_scene="scene" in meta,
    )
    for r in range(tbl.num_rows):
        t.rows.append(
            CutRow(
                phase=ints["phase"][r] if "phase" in ints else None,
                iteration=ints["iteration"][r] if "iteration" in ints else None,
                scene=ints["scene"][r] if "scene" in ints else None,
                rhs=rhs[r],
                coeffs=[c[r] for c in cols],
            )
        )
    return t


def _state_index(manifest: dict[str, Any]) -> dict[tuple[str, str, int], str]:
    out: dict[tuple[str, str, int], str] = {}
    for s in manifest.get("states", []):
        key = (
            str(s.get("class", "")),
            str(s.get("attribute", "efin")),
            int(s.get("uid", -1)),
        )
        out.setdefault(key, str(s.get("header", "")))
    return out


# pylint: disable-next=too-many-locals
def table_from_internal(
    tbl: pa.Table, manifest: dict[str, Any], path: Path
) -> CutTable:
    """The logical payload of an internal SDDP cut table (doc rule).

    Every optimality row with exactly one ``Sddp``/``alpha`` coefficient
    ``a != 0`` and every other coefficient in the manifest state table
    becomes ``rhs / a``, ``coef[header] += -val / a`` (file order).
    """
    for need in ("type", "phase", "rhs", "coeffs"):
        if need not in tbl.schema.names:
            raise CutFormatError(f"{path}: internal cut Parquet without '{need}'")
    index = _state_index(manifest)
    types = tbl.column("type").to_pylist()
    phases = tbl.column("phase").to_pylist()
    scenes = (
        tbl.column("scene").to_pylist()
        if "scene" in tbl.schema.names
        else [None] * tbl.num_rows
    )
    iters = (
        tbl.column("iteration").to_pylist()
        if "iteration" in tbl.schema.names
        else [None] * tbl.num_rows
    )
    rhs_col = tbl.column("rhs").to_pylist()
    coeffs = tbl.column("coeffs").to_pylist()
    t = CutTable(has_phase=True, has_iteration=True, has_scene=True)
    header_pos: dict[str, int] = {}
    pending: list[tuple[CutRow, list[tuple[int, float]]]] = []
    for r in range(tbl.num_rows):
        if types[r] != OPTIMALITY:
            continue
        cl = coeffs[r] or []
        alphas = [
            c["val"] for c in cl if c["cls"] == ALPHA_CLASS and c["var"] == ALPHA_VAR
        ]
        if len(alphas) != 1 or alphas[0] == 0.0:
            continue
        a = float(alphas[0])
        row_coeffs: list[tuple[int, float]] = []
        ok = True
        for c in cl:
            if c["cls"] == ALPHA_CLASS and c["var"] == ALPHA_VAR:
                continue
            h = index.get((c["cls"], c["var"], int(c["uid"])))
            if h is None:
                ok = False
                break
            pos = header_pos.setdefault(h, len(header_pos))
            row_coeffs.append((pos, -float(c["val"]) / a))
        if not ok:
            continue
        row = CutRow(
            phase=phases[r],
            iteration=iters[r],
            scene=scenes[r],
            rhs=float(rhs_col[r]) / a,
            coeffs=[],
        )
        pending.append((row, row_coeffs))
    t.states = [""] * len(header_pos)
    for h, i in header_pos.items():
        t.states[i] = h
    for row, rc in pending:
        row.coeffs = [0.0] * len(t.states)
        for i, v in rc:
            row.coeffs[i] += v
        t.rows.append(row)
    return t


@dataclass
class LoadedCuts:
    """A cut file of any format with its (raw) manifest and signature."""

    path: Path
    fmt: str  # text | parquet | internal
    table: CutTable | None
    manifest_raw: bytes | None = None
    signature_raw: bytes | None = None
    manifest_embedded: bool = False


def _sidecars(path: Path) -> tuple[bytes | None, bytes | None]:
    mpath = manifest_path_for(path)
    spath = signature_path_for(path)
    return (
        mpath.read_bytes() if mpath.is_file() else None,
        spath.read_bytes() if spath.is_file() else None,
    )


def load_cut_file(path: str | Path) -> LoadedCuts:
    """Load a text / certified-Parquet / internal-Parquet cut file.

    The manifest and signature come from the Parquet key-value metadata
    first, then from the sidecars.  An internal file without a manifest
    has no logical table (``table is None``): its payload is undefined.
    """
    path = Path(path)
    if detect_format(path) == "text":
        mraw, sraw = _sidecars(path)
        return LoadedCuts(path, "text", read_cut_csv(path), mraw, sraw)
    try:
        # one file only (``read_table`` would also read a whole directory)
        tbl = pq.ParquetFile(path).read()
    except (pa.ArrowException, OSError) as exc:
        raise CutFormatError(f"{path}: unreadable Parquet ({exc})") from exc
    kv = _kv(tbl.schema)
    side_m, side_s = _sidecars(path)
    mraw = kv.get(KEY_MANIFEST, side_m)
    sraw = kv.get(KEY_SIGNATURE, side_s)
    embedded = KEY_MANIFEST in kv
    if is_internal_schema(tbl.schema):
        table = None
        if mraw is not None:
            try:
                manifest = parse_manifest(mraw.decode("utf-8"))
            except (ManifestError, UnicodeDecodeError):
                manifest = None
            if manifest is not None:
                table = table_from_internal(tbl, manifest, path)
        return LoadedCuts(path, "internal", table, mraw, sraw, embedded)
    fmt = kv.get(KEY_FORMAT, PARQUET_FORMAT.encode())
    if fmt != PARQUET_FORMAT.encode():
        raise CutFormatError(
            f"{path}: unsupported cut Parquet format '{fmt.decode(errors='replace')}'"
        )
    return LoadedCuts(
        path, "parquet", table_from_certified(tbl, path), mraw, sraw, embedded
    )


def read_cut_file(path: str | Path) -> CutTable:
    """The logical cut table of any cut file (auto-detected)."""
    loaded = load_cut_file(path)
    if loaded.table is None:
        raise CutFormatError(
            f"{path}: internal SDDP cut file without a manifest: its logical "
            "payload is undefined"
        )
    return loaded.table


def write_cut_parquet(
    path: str | Path,
    table: CutTable,
    manifest_raw: bytes | None = None,
    signature_raw: bytes | None = None,
) -> Path:
    """Write the certified layout (manifest / signature embedded verbatim)."""
    path = Path(path)
    fields: list[pa.Field] = []
    arrays: list[pa.Array] = []
    for has, name in (
        (table.has_phase, "phase"),
        (table.has_iteration, "iteration"),
        (table.has_scene, "scene"),
    ):
        if has:
            fields.append(pa.field(name, pa.int32(), nullable=True))
            arrays.append(
                pa.array([getattr(r, name) for r in table.rows], type=pa.int32())
            )
    fields.append(pa.field("rhs", pa.float64(), nullable=False))
    arrays.append(pa.array([r.rhs for r in table.rows], type=pa.float64()))
    for i, h in enumerate(table.states):
        fields.append(pa.field(h, pa.float64(), nullable=False))
        arrays.append(
            pa.array(
                [r.coeffs[i] if i < len(r.coeffs) else 0.0 for r in table.rows],
                type=pa.float64(),
            )
        )
    meta: dict[bytes, bytes] = {KEY_FORMAT: PARQUET_FORMAT.encode()}
    if manifest_raw is not None:
        meta[KEY_MANIFEST] = manifest_raw
    if signature_raw is not None:
        meta[KEY_SIGNATURE] = signature_raw
    schema = pa.schema(fields, metadata=meta)
    path.parent.mkdir(parents=True, exist_ok=True)
    with atomic_path(path) as tmp:
        pq.write_table(pa.Table.from_arrays(arrays, schema=schema), tmp)
    return path
