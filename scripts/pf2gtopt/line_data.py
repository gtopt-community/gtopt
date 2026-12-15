# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Proposed ``--line-data`` rows from Infotécnica (CEN) line sections.

Lines whose DGS export has no impedance (no line type) are matched by
name to the cached Infotécnica ``secciones-tramos`` (``infotec2gtopt
fetch`` fills the cache): same nominal voltage (within ``kv_tol``), the
same circuit number when both names give one, and a word-overlap score
(Jaccard, voltage and filler words left out) of at least ``min_score``.
The section's technical sheet gives R, X, B per km (concepts 494, 262,
263) and the summer thermal limit (concept 1081, kA).

The output is a proposal: the ``match`` column shows the score, the
Infotécnica name and the length ratio (DGS / Infotécnica), so a person
can drop wrong rows before passing the file to ``pf2gtopt
--line-data``.  Each row's ``source`` cites the section's API URL.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import re
import unicodedata
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from gtopt_shared.atomic_write import write_text_atomic
from gtopt_shared.compressed_open import read_text
from gtopt_shared.infotecnica import cache_key

from .dgs_reader import DgsFile, read_dgs
from .inertia import number
from .network import ConvertOptions, Network, extract_network

API = "https://api-infotecnica.coordinador.cl/v1/secciones-tramos"
R_KM, X_KM, B_KM, I_SUMMER, LENGTH = 494, 262, 263, 1081, 123
FILLER = frozenset(
    "kv c s e se de del la las los el tap est lt x eq n no tramo y".split()
)
FIELDS = ["name", "line", "r_ohm_km", "x_ohm_km", "b_us_km", "i_ka", "source", "match"]


def words(text: str) -> frozenset[str]:
    """Name words without accents, voltages, circuit tags and fillers."""
    t = unicodedata.normalize("NFKD", text).encode("ascii", "ignore").decode()
    t = re.sub(r"\d+(?:[.,]\d+)?\s*kv", " ", t.lower())
    t = re.sub(r"\bc\s*\d\b", " ", t)
    return frozenset(w for w in re.findall(r"[a-z]+|\d+", t) if w not in FILLER)


def circuit(text: str) -> int | None:
    """Circuit number of a line name (``C2``, trailing ``II``), if any."""
    m = re.search(r"\bC\s*(\d)\b", text, re.IGNORECASE)
    if m:
        return int(m.group(1))
    m = re.search(r"\b(I{1,3})\b(?!.*\b[IV]+\b)", text)
    return len(m.group(1)) if m else None


@dataclass(frozen=True)
class Section:
    """One Infotécnica line section."""

    ident: int
    name: str
    kv: float
    circuit: int | None
    words: frozenset[str]


def _load(cache_dir: Path, path: str) -> Any:
    f = cache_dir / cache_key(path)
    return json.loads(read_text(f)) if f.exists() else None


def load_sections(cache_dir: Path) -> list[Section]:
    """The cached section list."""
    data = _load(cache_dir, "/secciones-tramos/extended/")
    if isinstance(data, dict):
        data = data.get("results", [])
    out: list[Section] = []
    for s in data or []:
        name = str(s.get("nombre") or "")
        kv = number(s.get("tension_nominal"))
        if kv is None:
            continue
        circ = circuit(str(s.get("circuito") or "")) or circuit(name)
        out.append(Section(int(s["id"]), name, kv, circ, words(name)))
    return out


def sheet(cache_dir: Path, ident: int) -> dict[int, float]:
    """Numeric values of a section's general sheet, by concept id."""
    data = _load(cache_dir, f"/secciones-tramos/{ident}/fichas-tecnicas/general/")
    rows = data.values() if isinstance(data, dict) else data or []
    out: dict[int, float] = {}
    for r in rows:
        if isinstance(r, dict) and r.get("id_concepto") is not None:
            v = r.get("valor_numerico")
            x = number(v if v is not None else r.get("valor_texto"))
            if x is not None:
                out[int(r["id_concepto"])] = x
    return out


def best_match(
    name: str, kv: float, sections: Sequence[Section], kv_tol: float
) -> list[tuple[float, Section]]:
    """Candidate sections, best score first."""
    w, circ = words(name), circuit(name)
    if not w:
        return []
    out: list[tuple[float, Section]] = []
    for s in sections:
        if abs(s.kv - kv) > kv_tol * kv:
            continue
        if circ is not None and s.circuit is not None and circ != s.circuit:
            continue
        both = w | s.words
        out.append((len(w & s.words) / len(both), s))
    out.sort(key=lambda t: (-t[0], t[1].ident))
    return out


def propose(
    net: Network,
    dgs: DgsFile,
    cache_dir: Path,
    *,
    min_score: float = 0.5,
    kv_tol: float = 0.07,
) -> tuple[list[dict[str, str]], list[str]]:
    """``--line-data`` rows for the tie lines of ``net`` and the names left."""
    sections = load_sections(cache_dir)
    rows: list[dict[str, str]] = []
    left: list[str] = []
    for br in net.branches:
        if br.pf_class != "ElmLne" or not br.note.startswith("tie"):
            continue
        row = None
        for score, sec in best_match(br.name, br.kv, sections, kv_tol):
            if score < min_score:
                break
            vals = sheet(cache_dir, sec.ident)
            if X_KM not in vals:
                continue
            obj = dgs.get(br.pf_id)
            length = obj.real("dline", 0.0) if obj is not None else 0.0
            ratio = (
                f"{length / vals[LENGTH]:.3g}"
                if LENGTH in vals and length > 0.0
                else "?"
            )
            i_ka = vals.get(I_SUMMER)
            row = {
                "name": br.pf_id,
                "line": br.name,
                "r_ohm_km": f"{vals.get(R_KM, 0.0):.6g}",
                "x_ohm_km": f"{vals[X_KM]:.6g}",
                "b_us_km": f"{vals.get(B_KM, 0.0):.6g}",
                "i_ka": f"{i_ka:.6g}" if i_ka else "",
                "source": f"Infotécnica section {sec.ident} '{sec.name}', "
                f"{API}/{sec.ident}/fichas-tecnicas/general/",
                "match": f"score {score:.2f}, length ratio {ratio}",
            }
            break
        if row is None:
            left.append(br.name)
        else:
            rows.append(row)
    return rows, left


def to_csv(rows: Sequence[dict[str, str]]) -> str:
    """The ``--line-data`` CSV text."""
    buf = io.StringIO()
    w = csv.DictWriter(buf, fieldnames=FIELDS, lineterminator="\n")
    w.writeheader()
    w.writerows(rows)
    return buf.getvalue()


def main(argv: Sequence[str] | None = None) -> int:
    """CLI: ``python -m pf2gtopt.line_data CASE.dgs --cache-dir C -o lines.csv``."""
    ap = argparse.ArgumentParser(prog="pf2gtopt-line-data", description=__doc__)
    ap.add_argument("dgs", type=Path)
    ap.add_argument("--cache-dir", required=True, type=Path)
    ap.add_argument("-o", "--output", required=True, type=Path)
    ap.add_argument("--min-score", type=float, default=0.5)
    ap.add_argument("--kv-tol", type=float, default=0.07)
    a = ap.parse_args(argv)
    dgs = read_dgs(a.dgs)
    net = extract_network(dgs, ConvertOptions(missing_impedance="tie"))
    rows, left = propose(net, dgs, a.cache_dir, min_score=a.min_score, kv_tol=a.kv_tol)
    write_text_atomic(a.output, to_csv(rows))
    print(json.dumps({"rows": len(rows), "left": left}, ensure_ascii=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
