# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Per-unit census rows, hand review merge, writers and the model ranking.

The automatic pass (:func:`auto_row`) reads the unit's sheets and the
text of its control annexes; the hand review (``review.csv``, one row per
unit, every non-empty cell wins) records what a reader saw in the block
diagrams.  Output: ``census.csv`` + ``census.parquet`` (csv / pyarrow,
never hand formatted) and ``ranking.csv`` (models by unit count and MW).
"""

from __future__ import annotations

import csv
import json
import logging
from collections import defaultdict
from collections.abc import Iterable
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.atomic_write import write_text_atomic

from cen_controles._catalog import (
    Guess,
    technology_governor,
    EXC,
    GOV,
    KINDS,
    PSS,
    Evidence,
    analyse_text,
    doc_kinds,
    guess,
)
from cen_controles._docs import page_of, pdf_files, pdf_text
from cen_controles._fetch import UnitRaw
from cen_controles._params import parse_param_rows, standardise
from cen_controles._sheets import to_float

logger = logging.getLogger(__name__)

DOC_URL = "https://api-infotecnica.coordinador.cl/v1/unidades-generadoras/{uid}/documentos/{doc}/"
NOT_PUBLISHED = "not published"

COLUMNS = (
    "unit_name", "infotecnica_id", "plant", "technology", "mw",
    "exciter_model", "exciter_std", "governor_model", "governor_std",
    "pss_model", "pss_std", "ibr_models",
    "avr_sheet_declared", "pss_sheet_declared", "gov_sheet_declared",
    "gov_brand", "droop_pct", "vendors", "params_available", "params_file",
    "source_pdf", "source_url", "source_page", "confidence", "how", "notes",
    "dgs_name", "dgs_method", "dgs_confidence", "dgs_mva", "dgs_note",
)  # fmt: skip

REVIEW_COLUMNS = (
    "infotecnica_id", "unit_name", "exciter_model", "exciter_std",
    "governor_model", "governor_std", "pss_model", "pss_std", "source_pdf",
    "source_page", "confidence", "notes",
)  # fmt: skip

_KIND_COL = {EXC: "exciter", GOV: "governor", PSS: "pss"}


@dataclass
class DocText:
    """Text of one control annex (or zip member)."""

    doc_id: int
    name: str
    text: str


def unit_texts(raw: UnitRaw, txt_root: Path) -> list[DocText]:
    """Texts of the downloaded control annexes of a unit."""
    names = {
        int(d["id"]): str(d.get("nombre") or d.get("filename") or "")
        for d in raw.documents
    }
    out = []
    for doc_id, path in sorted(raw.files.items()):
        if not path.exists():
            continue
        for label, pdf in pdf_files(path):
            name = names.get(doc_id, label)
            try:
                text = pdf_text(pdf, txt_root / str(raw.uid))
            except (OSError, FileNotFoundError) as e:
                logger.warning("%s: %s", pdf, e)
                continue
            out.append(
                DocText(
                    doc_id, name if label == path.name else f"{name} [{label}]", text
                )
            )
    return out


def _source(
    raw: UnitRaw, texts: list[DocText], needles: Iterable[str]
) -> tuple[str, str, int]:
    """``(annex name, URL, page)`` of the first annex holding a needle."""
    for model in needles:
        needle = model.split(" [", 1)[0]
        if not needle:
            continue
        for t in texts:
            page = page_of(t.text, needle)
            if page:
                return t.name, DOC_URL.format(uid=raw.uid, doc=t.doc_id), page
    return "", "", 0


def auto_row(
    raw: UnitRaw, mw: float, txt_root: Path
) -> tuple[dict[str, Any], list[dict[str, Any]]]:
    """Census row of a unit from its sheets and annex texts, plus the
    text parameter rows found (``[{kind, raw, value, ...}]``)."""
    s = raw.sheets
    u = raw.unit
    texts = unit_texts(raw, txt_root)
    ev = Evidence()
    for t in texts:
        ev.merge(analyse_text(t.text, doc_kinds(t.name)))
    guesses = {k: guess(ev, k) for k in KINDS}
    g = guesses[GOV]
    if not g.found or "custom" in g.how:
        std, rule = technology_governor(
            str(u.get("tipo_tecnologia_nombre", "")),
            s.get("gov_type"),
            str(u.get("nombre", "")),
            " ".join(ev.texts[GOV]),
        )
        if std and not g.found:
            guesses[GOV] = Guess("", std, f"sheet: {rule}")
        elif std:
            how = g.how.split(", closest")[0]
            guesses[GOV] = Guess(g.model, std, f"{how}, closest by {rule}")
    row: dict[str, Any] = dict.fromkeys(COLUMNS, "")
    row.update(
        unit_name=u.get("nombre", ""),
        infotecnica_id=raw.uid,
        plant=u.get("central_nombre", ""),
        technology=u.get("tipo_tecnologia_nombre", ""),
        mw=round(mw, 3),
        avr_sheet_declared=s.declares("avr_diagram"),
        pss_sheet_declared=s.declares("pss_diagram"),
        gov_sheet_declared=s.declares("gov_diagram") or s.declares("turbine_diagram"),
        gov_brand=" / ".join(v for v in (s.get("gov_maker"), s.get("gov_brand")) if v),
        droop_pct=to_float(s.get("droop")) if s.get("droop") else "",
        vendors=";".join(sorted(ev.vendors)),
        ibr_models=";".join(m for m, _ in ev.ibr.most_common()),
    )
    hows = []
    for k, g in guesses.items():
        col = _KIND_COL[k]
        row[f"{col}_model"] = g.model
        row[f"{col}_std"] = g.standard
        if g.how:
            hows.append(f"{col}: {g.how}")
    row["how"] = "; ".join(hows)
    name, url, page = _source(raw, texts, (g.model for g in guesses.values()))
    row.update(source_pdf=name, source_url=url, source_page=page or "")
    params: list[dict[str, Any]] = []
    for t in texts:
        kinds = doc_kinds(t.name)
        rows = parse_param_rows(t.text)
        if not rows:
            continue
        kind = kinds[0]
        std = guesses[kind].standard
        for r in standardise(rows, std):
            params.append(
                {"kind": kind, "model": guesses[kind].model, "doc": t.name, **r}
            )
    for key, value in s.gov_params().items():
        params.append(
            {"kind": GOV, "model": guesses[GOV].model, "doc": "sheet", "raw": key,
             "value": value, "unit": "s" if key in ("TW", "TR") else "pu",
             "desc": "Infotécnica sheet (14.x / 12.1.1)", "page": "",
             "std": key}
        )  # fmt: skip
    found = [g for g in guesses.values() if g.found and not g.how.startswith("sheet")]
    if ev.ibr:
        found.append(Guess(row["ibr_models"], "", "ibr"))
    if not texts:
        row["confidence"] = "none"
        row["notes"] = NOT_PUBLISHED if not raw.errors else "; ".join(raw.errors)
    elif not found:
        row["confidence"] = "low"
        row["notes"] = "annexes without a model name (diagram images?)"
    elif any(g.how == "frame: standard" for g in found):
        row["confidence"] = "high"
    else:
        row["confidence"] = "medium"
    row["params_available"] = bool(params)
    return row, params


def fill_from_siblings(
    rows: list[dict[str, Any]], tol: float = 0.15, keep: frozenset[int] = frozenset()
) -> int:
    """Give a unit without evidence for a controller the model of a
    sister unit: same plant, same technology, size within ``tol``.  The
    ``how`` names the sister; units in ``keep`` (hand reviewed) are only
    sources.  Returns the number of fills."""
    n = 0
    for r in rows:
        if r["infotecnica_id"] in keep:
            continue
        for col in ("exciter", "governor", "pss"):
            if r[f"{col}_model"] or (r[f"{col}_std"] and col != "governor"):
                continue
            for o in rows:
                if (
                    o is not r
                    and o["plant"] == r["plant"]
                    and o["technology"] == r["technology"]
                    and o[f"{col}_model"]
                    and abs(float(o["mw"] or 0) - float(r["mw"] or 0))
                    <= tol * max(float(o["mw"] or 0), 1.0)
                ):
                    r[f"{col}_model"] = o[f"{col}_model"]
                    r[f"{col}_std"] = o[f"{col}_std"]
                    r["how"] = (
                        f"{r['how']}; {col}: inferred from sister unit {o['unit_name']}".lstrip(
                            "; "
                        )
                    )
                    if r["confidence"] in ("low", "none"):
                        r["confidence"] = "low"
                    n += 1
                    break
    return n


def read_review(path: Path) -> dict[int, dict[str, str]]:
    """Hand review rows keyed by Infotécnica id (empty when no file)."""
    if not path.exists():
        return {}
    with path.open(newline="", encoding="utf-8") as fh:
        return {
            int(r["infotecnica_id"]): {k: (v or "").strip() for k, v in r.items() if k}
            for r in csv.DictReader(fh)
            if (r.get("infotecnica_id") or "").strip().isdigit()
        }


def apply_review(row: dict[str, Any], review: dict[str, str]) -> dict[str, Any]:
    """Overlay a hand review row: every non-empty review cell wins."""
    out = dict(row)
    touched = False
    for k in REVIEW_COLUMNS:
        if k in ("infotecnica_id", "unit_name"):
            continue
        v = review.get(k, "")
        if v:
            out[k] = v
            touched = True
    if touched:
        out["how"] = ("reviewed; " + str(out.get("how") or "")).rstrip("; ")
    return out


def write_params(
    path: Path, unit: dict[str, Any], params: list[dict[str, Any]]
) -> None:
    """``<unit>.params.json`` of the text parameter tables (json library)."""
    by_kind: dict[str, list[dict[str, Any]]] = defaultdict(list)
    for p in params:
        by_kind[p["kind"]].append({k: v for k, v in p.items() if k != "kind"})
    doc = {
        "unit_name": unit.get("unit_name"),
        "infotecnica_id": unit.get("infotecnica_id"),
        "extraction": "text layer (automatic); raw names kept, std when the model is standard",
        "controllers": by_kind,
    }
    path.parent.mkdir(parents=True, exist_ok=True)
    write_text_atomic(path, json.dumps(doc, ensure_ascii=False, indent=1))


def write_table(
    rows: list[dict[str, Any]], csv_path: Path, columns: Iterable[str] = COLUMNS
) -> None:
    """CSV (csv module) and Parquet (pyarrow, all columns as strings)."""
    cols = list(columns)
    csv_path.parent.mkdir(parents=True, exist_ok=True)
    with csv_path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=cols, extrasaction="ignore")
        w.writeheader()
        w.writerows(rows)
    table = pa.table(
        {
            c: pa.array(
                ["" if r.get(c) is None else str(r.get(c)) for r in rows], pa.string()
            )
            for c in cols
        }
    )
    pq.write_table(table, csv_path.with_suffix(".parquet"))


def ranking(rows: list[dict[str, Any]]) -> list[dict[str, Any]]:
    """Models by unit count and MW: ``[{kind, standard, units, mw, mw_pct}]``.

    Units without a model of a kind count under ``(none)``; the MW share
    is of the MW of the rows given."""
    total = sum(float(r.get("mw") or 0) for r in rows) or 1.0
    acc: dict[tuple[str, str], list[float]] = defaultdict(lambda: [0, 0.0])
    for r in rows:
        for k in KINDS:
            std = str(r.get(f"{_KIND_COL[k]}_std") or "") or "(none)"
            a = acc[(k, std)]
            a[0] += 1
            a[1] += float(r.get("mw") or 0)
    out = [
        {
            "kind": k,
            "standard": s,
            "units": int(n),
            "mw": round(mw, 1),
            "mw_pct": round(100 * mw / total, 1),
        }
        for (k, s), (n, mw) in acc.items()
    ]
    return sorted(out, key=lambda d: (KINDS.index(d["kind"]), -d["mw"]))
