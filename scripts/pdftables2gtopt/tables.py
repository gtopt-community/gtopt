# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Parse the printed tables of DataGTT.pdf (IEEE DataPort 10.21227/zda8-j670).

The PDF has a real text layer, so ``pdftotext -layout`` (poppler-utils)
recovers the numbers exactly; no OCR is needed (unlike the raster
screenshots of the LEAP exercises read by ``leap2gtopt.pdf_tables``).
Every table is parsed into a typed record with a strict record count, so
a layout drift in a future revision of the PDF fails loudly instead of
silently producing a wrong case.
"""

from __future__ import annotations

import re
import shutil
import subprocess
import tempfile
import zipfile
from dataclasses import dataclass, field
from pathlib import Path

from gtopt_shared.safe_archive import extract_zip_member

__all__ = ["Tables", "extract_text", "parse_tables"]


#: Seconds ``pdftotext`` may take on the dataset PDF (a few pages).
PDFTOTEXT_TIMEOUT_S = 120


class TableParseError(ValueError):
    """A table section did not match the expected layout."""


@dataclass(frozen=True)
class DistLine:
    node_a: int
    node_b: int
    r_ohm: float
    x_ohm: float


@dataclass(frozen=True)
class DistLoad:
    node: int
    p_kw: float
    q_kvar: float
    value_per_kw: float


@dataclass(frozen=True)
class GasNode:
    node: int
    load_kcfh: float


@dataclass(frozen=True)
class GasPipe:
    pipe_id: int
    node_a: int
    node_b: int
    phi_kcfh_per_psig: float


@dataclass(frozen=True)
class GasSource:
    source_id: int
    node: int
    upper_kcfh: float
    lower_kcfh: float
    repair_min: int


@dataclass(frozen=True)
class GasGen:
    gen_id: int
    pmax_kw: float
    qmax_kvar: float
    dist_node: int
    gas_node: int


@dataclass(frozen=True)
class StorageMap:
    """The rows of Table 9 that the fixed-tank model needs."""

    dist_nodes: tuple[int, ...]
    gas_nodes: tuple[int, ...]
    transport_nodes: tuple[int, ...]


@dataclass(frozen=True)
class Compressor:
    comp_id: int
    node_in: int
    node_out: int
    ratio: float
    repair_min: int | None  # None = undamaged


@dataclass(frozen=True)
class RoadEdge:
    edge_id: int
    node_a: int
    node_b: int
    travel_min: int


@dataclass(frozen=True)
class Trailers:
    capacity_t: float
    rate_tph: float
    efficiency: float
    start_nodes: tuple[int, ...]


@dataclass
class Tables:
    dist_lines: list[DistLine] = field(default_factory=list)
    loads: list[DistLoad] = field(default_factory=list)
    damaged_lines: dict[tuple[int, int], int] = field(default_factory=dict)
    gas_nodes: list[GasNode] = field(default_factory=list)
    gas_pipes: list[GasPipe] = field(default_factory=list)
    gas_pipe_repairs: dict[tuple[int, int], int] = field(default_factory=dict)
    compressors: list[Compressor] = field(default_factory=list)
    gas_sources: list[GasSource] = field(default_factory=list)
    gas_gens: list[GasGen] = field(default_factory=list)
    storage: StorageMap | None = None
    road_edges: list[RoadEdge] = field(default_factory=list)
    trailers: Trailers | None = None
    pressure_min_psig: float = 105.0
    pressure_max_psig: float = 170.0


def extract_text(pdf_path: Path) -> str:
    """Run ``pdftotext -layout`` on *pdf_path* and return the text.

    *pdf_path* may be the ``DataGTT.zip`` archive itself (the dataset's
    on-disk form) or an extracted ``DataGTT.pdf``.
    """
    if not pdf_path.is_file():
        raise FileNotFoundError(f"{pdf_path}: no such file")
    if shutil.which("pdftotext") is None:
        raise TableParseError("pdftotext (poppler-utils) is required")
    if pdf_path.suffix.lower() == ".zip":
        try:
            with zipfile.ZipFile(pdf_path) as zf, tempfile.TemporaryDirectory() as td:
                members = [m for m in zf.namelist() if m.lower().endswith(".pdf")]
                if len(members) != 1:
                    raise TableParseError(
                        f"expected exactly one PDF in {pdf_path}, got {members}"
                    )
                # extract_zip_member checks the declared size against the
                # extraction budget (zip bomb) and returns the path zipfile
                # really wrote: it strips ``..`` / absolute components, so
                # ``td / name`` could point outside the temporary directory.
                extracted = Path(extract_zip_member(zf, members[0], td))
                if extracted.suffix.lower() != ".pdf":
                    raise TableParseError(f"unsafe PDF member {members[0]!r}")
                return extract_text(extracted)
        except (zipfile.BadZipFile, zipfile.LargeZipFile, EOFError) as exc:
            raise TableParseError(f"{pdf_path}: not a readable zip: {exc}") from exc
    try:
        proc = subprocess.run(  # noqa: S603 - argument list, no shell
            ["pdftotext", "-layout", str(pdf_path), "-"],  # noqa: S607 - tool on PATH
            check=True,
            capture_output=True,
            timeout=PDFTOTEXT_TIMEOUT_S,
        )
    except subprocess.CalledProcessError as exc:
        err = exc.stderr.decode("utf-8", "replace").strip().splitlines()[-1:] or [""]
        raise TableParseError(
            f"{pdf_path}: pdftotext failed (rc {exc.returncode}): {err[0]}"
        ) from exc
    except subprocess.TimeoutExpired as exc:
        raise TableParseError(
            f"{pdf_path}: pdftotext timed out after {PDFTOTEXT_TIMEOUT_S} s"
        ) from exc
    try:
        return proc.stdout.decode("utf-8")
    except UnicodeDecodeError as exc:
        raise TableParseError(
            f"{pdf_path}: pdftotext output is not UTF-8: {exc}"
        ) from exc


def _clean_lines(text: str) -> list[str]:
    """Drop page furniture (preprint footer, standalone page numbers)."""
    out = []
    for line in text.splitlines():
        if "Preprint submitted" in line:
            continue
        if re.fullmatch(r"\s*\d+\s*", line):
            continue
        out.append(line)
    return out


def _section(text: str, caption: str, end: str | None = None) -> list[str]:
    """Lines between *caption* and the next caption/section marker."""
    start = text.find(caption)
    if start < 0:
        raise TableParseError(f"caption not found: {caption!r}")
    start += len(caption)
    stop = len(text)
    if end is not None:
        nxt = text.find(end, start)
        if nxt >= 0:
            stop = nxt
    return _clean_lines(text[start:stop])


#: leading labels of the damage tables whose rows carry data numbers
_LABEL_PREFIX = re.compile(
    r"^\s*(?:Line|Pipeline|Compressor|Gas source node|Repaired time \(min\))\s*"
)


def _numbers(
    section: list[str],
    *,
    strip_labels: bool = False,
) -> list[float]:
    """Numeric tokens of the pure-numeric data rows, in reading order.

    Header and prose lines contain letters and are skipped, so their
    numbers (section cross-references, page numbers) never leak in.
    """
    vals: list[float] = []
    for line in section:
        if strip_labels:
            line = _LABEL_PREFIX.sub("", line)
        if re.search(r"[A-Za-z]", line):
            continue
        vals.extend(float(tok) for tok in re.findall(r"-?\d+\.?\d*", line))
    return vals


def _pairs(vals: list[float]) -> list[tuple[int, int]]:
    if len(vals) % 2 != 0:
        raise TableParseError(f"odd token count for line pairs: {vals}")
    return [(int(vals[i]), int(vals[i + 1])) for i in range(0, len(vals), 2)]


def parse_tables(text: str) -> Tables:
    """Parse the full DataGTT text into :class:`Tables`."""
    t = Tables()

    # --- Table 1: distribution lines (two records per row, 37 total) ----
    sec = _section(text, "Table 1: Parameters of distribution lines", "Table 2:")
    vals = _numbers(sec)
    if len(vals) != 37 * 4:
        raise TableParseError(f"Table 1: expected {37 * 4} tokens, got {len(vals)}")
    for i in range(0, len(vals), 4):
        t.dist_lines.append(
            DistLine(int(vals[i]), int(vals[i + 1]), vals[i + 2], vals[i + 3])
        )

    # --- Table 2: distribution loads (33 rows of 7 numbers) -------------
    sec = _section(text, "Table 2: Parameters of distribution nodes", "Table 3:")
    vals = _numbers(sec)
    if len(vals) != 33 * 7:
        raise TableParseError(f"Table 2: expected {33 * 7} tokens, got {len(vals)}")
    for i in range(0, len(vals), 7):
        t.loads.append(
            DistLoad(
                int(vals[i]),
                vals[i + 1],
                vals[i + 2],
                vals[i + 3],
            )
        )

    # --- Table 3: damaged distribution lines + repair times -------------
    sec = _section(
        text,
        "Table 3: Parameters of damaged distribution lines",
        "2. Parameters for the gas network",
    )
    vals = _numbers(sec, strip_labels=True)
    n_damaged = len(vals) // 3
    if len(vals) != n_damaged * 3 or n_damaged == 0:
        raise TableParseError(f"Table 3: unexpected token count {len(vals)}")
    pairs = _pairs(vals[: 2 * n_damaged])
    times = [int(v) for v in vals[2 * n_damaged :]]
    t.damaged_lines = dict(zip(pairs, times))

    # --- Table 4: gas nodes (two records per row, 20 total) -------------
    sec = _section(text, "Table 4: Parameters of gas nodes", "Table 5:")
    vals = _numbers(sec)
    if len(vals) != 20 * 4:
        raise TableParseError(f"Table 4: expected {20 * 4} tokens, got {len(vals)}")
    for i in range(0, len(vals), 4):
        t.gas_nodes.append(GasNode(int(vals[i]), vals[i + 1]))

    # --- Table 5: gas pipelines (17 records of 4) ------------------------
    sec = _section(text, "Table 5: Parameters of gas pipeline", "Table 6:")
    vals = _numbers(sec)
    if len(vals) != 17 * 4:
        raise TableParseError(f"Table 5: expected {17 * 4} tokens, got {len(vals)}")
    for i in range(0, len(vals), 4):
        t.gas_pipes.append(
            GasPipe(int(vals[i]), int(vals[i + 1]), int(vals[i + 2]), vals[i + 3])
        )

    # --- Table 6: compressors (exactly 2 records of 4) -------------------
    # NOTE: the PDF prints the second compression ratio as "1.1s" (a stray
    # letter); the row is recovered numerically and validated below.
    sec = _section(text, "Table 6: Parameters of gas compressor", "Table 7:")
    vals = [float(tok) for tok in re.findall(r"\d+\.?\d*", "\n".join(sec))]
    if len(vals) != 2 * 4:
        raise TableParseError(f"Table 6: expected {2 * 4} tokens, got {len(vals)}")
    for i in range(0, len(vals), 4):
        t.compressors.append(
            Compressor(
                int(vals[i]), int(vals[i + 1]), int(vals[i + 2]), vals[i + 3], None
            )
        )

    # --- Table 7: gas sources (records of 4) -----------------------------
    sec = _section(text, "Table 7: Parameters of gas sources", "Table 8:")
    vals = _numbers(sec)
    if len(vals) % 4 != 0 or not vals:
        raise TableParseError(f"Table 7: unexpected token count {len(vals)}")
    for i in range(0, len(vals), 4):
        t.gas_sources.append(
            GasSource(int(vals[i]), int(vals[i + 1]), vals[i + 2], vals[i + 3], 0)
        )

    # --- Table 8: gas-fired generators (records of 5) --------------------
    sec = _section(text, "Table 8: Parameters of gas-fired generators", "Table 9:")
    vals = _numbers(sec)
    if len(vals) % 5 != 0 or not vals:
        raise TableParseError(f"Table 8: unexpected token count {len(vals)}")
    for i in range(0, len(vals), 5):
        t.gas_gens.append(
            GasGen(
                int(vals[i]),
                vals[i + 1],
                vals[i + 2],
                int(vals[i + 3]),
                int(vals[i + 4]),
            )
        )

    # --- Table 9: storage stations; only the mapping rows are exact in ---
    # --- the text layer (the rate rows are garbled; they are unused by ---
    # --- the fixed-tank model — declared in the case README). ----------
    body = "\n".join(_section(text, "Table 9: Parameters of gas storage", "Table 10:"))
    m_dist = re.search(r"Distribution node\s+(\d+)\s+(\d+)\s+(\d+)", body)
    m_gas = re.search(r"Gas node\s+(\d+)\s+(\d+)\s+(\d+)", body)
    m_tr = re.search(r"Transportation node\s+(\d+)\s+(\d+)\s+(\d+)", body)
    if not (m_dist and m_gas and m_tr):
        raise TableParseError("Table 9: mapping rows not found")
    t.storage = StorageMap(
        tuple(int(v) for v in m_dist.groups()),
        tuple(int(v) for v in m_gas.groups()),
        tuple(int(v) for v in m_tr.groups()),
    )

    # --- Table 10: damaged gas pipelines + repair times ------------------
    sec = _section(
        text, "Table 10: Parameters of damaged gas pipeline lines", "Table 11:"
    )
    vals = _numbers(sec, strip_labels=True)
    n_damaged = len(vals) // 3
    if len(vals) != n_damaged * 3 or n_damaged == 0:
        raise TableParseError(f"Table 10: unexpected token count {len(vals)}")
    t.gas_pipe_repairs = dict(
        zip(_pairs(vals[: 2 * n_damaged]), (int(v) for v in vals[2 * n_damaged :]))
    )

    # --- Table 11: damaged compressors (one record) ----------------------
    sec = _section(text, "Table 11: Parameters of damaged gas compressors", "Table 12:")
    vals = _numbers(sec, strip_labels=True)
    if len(vals) != 3:
        raise TableParseError(f"Table 11: expected 3 tokens, got {len(vals)}")
    damaged_comp = {int(vals[0]), int(vals[1])}
    comp_repair = int(vals[2])
    # the PDF prints the pair as (a,b): match either orientation
    hits = [c for c in t.compressors if {c.node_in, c.node_out} == damaged_comp]
    if not hits:
        raise TableParseError(
            f"Table 11: damaged compressor {sorted(damaged_comp)} matches no compressor"
        )
    t.compressors = [
        Compressor(
            c.comp_id,
            c.node_in,
            c.node_out,
            c.ratio,
            comp_repair if c in hits else None,
        )
        for c in t.compressors
    ]

    # --- Table 12: damaged gas sources + repair times --------------------
    sec = _section(
        text,
        "Table 12: Parameters of damaged gas source",
        "3. Parameters for the transportation network",
    )
    vals = _numbers(sec, strip_labels=True)
    if len(vals) != 4:
        raise TableParseError(f"Table 12: expected 4 tokens, got {len(vals)}")
    for node, rep in zip((int(vals[0]), int(vals[1])), (int(vals[2]), int(vals[3]))):
        src = next((s for s in t.gas_sources if s.node == node), None)
        if src is None:
            raise TableParseError(f"Table 12: source at gas node {node} unknown")
        t.gas_sources = [
            GasSource(s.source_id, s.node, s.upper_kcfh, s.lower_kcfh, rep)
            if s is src
            else s
            for s in t.gas_sources
        ]

    # --- Table 13: transportation network (20 records of 4) --------------
    sec = _section(
        text,
        "Table 13: Parameters of the transportation network",
        "4. Parameters for trailers",
    )
    vals = _numbers(sec)
    if len(vals) != 20 * 4:
        raise TableParseError(f"Table 13: expected {20 * 4} tokens, got {len(vals)}")
    for i in range(0, len(vals), 4):
        t.road_edges.append(
            RoadEdge(int(vals[i]), int(vals[i + 1]), int(vals[i + 2]), int(vals[i + 3]))
        )

    # --- Section 4: the four identical trailers --------------------------
    body = "\n".join(_section(text, "4. Parameters for trailers"))
    m_cap = re.search(r"LNG capacity:\s*(\d+(?:\.\d+)?)\s*tons?", body)
    m_rate = re.search(
        r"Maximum charging/discharging rate.*?(\d+(?:\.\d+)?)\s*tons/h", body, re.S
    )
    m_eff = re.search(r"Charge/discharge efficiency.*?(\d+(?:\.\d+)?)", body, re.S)
    m_loc = re.search(
        r"initial locations are node\s*#?(\d+),#?(\d+),#?(\d+),#?(\d+)", body
    )
    if not (m_cap and m_rate and m_eff and m_loc):
        raise TableParseError("trailer parameters not found")
    t.trailers = Trailers(
        float(m_cap.group(1)),
        float(m_rate.group(1)),
        float(m_eff.group(1)),
        tuple(int(v) for v in m_loc.groups()),
    )

    return t
