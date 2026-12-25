# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``cen2gtopt heat-rate`` -- CEN net specific-consumption curves for gtopt.

Opt-in tool; no other converter default changes.  Four steps::

    cen2gtopt heat-rate fetch --cache DIR [--name RX] [--central RX] [--tech RX]
    cen2gtopt heat-rate parse --cache DIR --out OUT
    cen2gtopt heat-rate emit  --out OUT [--name-map CSV] [--heat-unit GJ]
    cen2gtopt heat-rate apply --patch OUT/heat_rate_patch.json \\
                              --case case.json --output new.json

* **fetch** lists the generating units of the CEN Infotécnica API
  (default: thermal technologies), reads field ``11.1.41`` of each
  technical sheet and downloads the candidate establishment letters to
  the cache (``fetch_manifest.json``).
* **parse** reads every letter (``pdftotext -layout``; zip annexes are
  opened in memory) into ``cen_points.csv`` (one row per test point),
  ``cen_tables.csv`` (one row per table, with its status),
  ``cen_docs.csv`` and ``cen_units.csv``.  Scanned letters are reported
  ``no_text_needs_ocr``; nothing is guessed.
* **emit** keeps, per (unit, configuration, fuel), the table of the
  latest letter, builds the convex fuel curve (see
  :mod:`cen2gtopt._heatrate_cen`) and writes ``heat_rate_summary.csv``,
  ``heat_rate_segments.csv`` and ``heat_rate_patch.json``.
* **apply** merges the patch into a gtopt planning JSON: it sets
  ``pmax_segments`` / ``heat_rate_segments`` on the mapped generators
  (dropping a scalar ``heat_rate``) and ``noload_fuel`` on their
  Commitment.

Sources: Infotécnica API https://api-infotecnica.coordinador.cl/v1 ;
CNE Anexo Técnico "Determinación de Consumos Específicos de Unidades
Generadoras".
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import json
import logging
import shutil
import subprocess
import sys
import tempfile
import zipfile
from collections.abc import Callable, Iterable
from pathlib import Path
from typing import Any

from gtopt_shared.case_csv import add_compress_csv_argument
from gtopt_shared.case_csv import configure as configure_compress_csv
from gtopt_shared.case_csv import store_csv
from gtopt_shared.committed_csv import read_csv_dicts
from gtopt_shared.arg_types import finite_float
from gtopt_shared.check_options import parse_args_checked

from cen2gtopt._heatrate_cen import (
    FuelCurve,
    build_fuel_curve,
    curve_status,
    heat_unit_factor,
    parse_letter,
    unit_key,
    with_incremental,
)

logger = logging.getLogger("cen2gtopt.heat_rate")

MANIFEST = "fetch_manifest.json"
POINT_COLUMNS = [
    "unit_key",
    "cen_unit",
    "configuration",
    "fuel",
    "fa_fuel",
    "kind",
    "point_index",
    "p_net_mw",
    "cen_kcal_kwh",
    "letter_ref",
    "letter_date",
    "vigencia_date",
    "doc_id",
    "doc_name",
    "zip_member",
    "api_unit_ids",
    "api_units",
    "central",
    "table_index",
    "table_title",
]
TABLE_COLUMNS = [
    "unit_key",
    "cen_unit",
    "configuration",
    "fuel",
    "fa_fuel",
    "kind",
    "status",
    "n_points",
    "notes",
    "letter_ref",
    "letter_date",
    "vigencia_date",
    "doc_id",
    "doc_name",
    "zip_member",
    "api_unit_ids",
    "table_index",
    "table_title",
]
CURVE_OK = ("ok", "non_convex")
CurveMap = dict[
    tuple[str, str, str], tuple[list[tuple[float, float]], list[dict[str, str]]]
]

PdfText = Callable[[bytes], str]


# ---------------------------------------------------------------------------
# helpers
# ---------------------------------------------------------------------------


def pdf_bytes_to_text(data: bytes) -> str:
    """``pdftotext -layout`` (poppler-utils) of PDF bytes."""
    exe = shutil.which("pdftotext")
    if exe is None:
        raise RuntimeError("pdftotext (poppler-utils) is required to read PDFs")
    with tempfile.TemporaryDirectory() as tmp:
        pdf = Path(tmp) / "doc.pdf"
        pdf.write_bytes(data)
        out = subprocess.run(  # noqa: S603 - argument list, no shell
            [exe, "-layout", str(pdf), "-"], check=True, capture_output=True
        )
    return out.stdout.decode("utf-8", errors="replace")


def _write_csv(path: Path, rows: Iterable[dict[str, Any]], columns: list[str]) -> int:
    path.parent.mkdir(parents=True, exist_ok=True)
    n = 0
    with path.open("w", newline="", encoding="utf-8") as fh:
        w = csv.DictWriter(fh, fieldnames=columns, extrasaction="ignore")
        w.writeheader()
        for r in rows:
            w.writerow(r)
            n += 1
    store_csv(path)  # --compress-csv: >= 4 KiB -> .csv.zst
    return n


def _read_csv(path: Path) -> list[dict[str, str]]:
    """Rows of *path* (``x.csv`` or the ``x.csv.zst`` written for it)."""
    return read_csv_dicts(path)


# ---------------------------------------------------------------------------
# fetch
# ---------------------------------------------------------------------------


def cmd_fetch(args: argparse.Namespace) -> int:
    from dlr2gtopt._towers import PoliteCache  # noqa: PLC0415

    from cen2gtopt._heatrate_fetch import (  # noqa: PLC0415
        InfotecnicaUnits,
        fetch_units,
        http_get,
        select_units,
    )

    cache_dir: Path = args.cache
    cache = PoliteCache(
        cache_dir, get=args.http_get or http_get, pause=args.pause, retries=2
    )
    client = InfotecnicaUnits(cache)
    units = select_units(
        client.units(),
        name_regex=args.name,
        central_regex=args.central,
        tech_regex=args.tech or None,
    )
    if not units:
        logger.error("no unit matches the filters")
        return 3
    logger.info("%d units selected", len(units))
    manifest = fetch_units(client, units, max_doc_mb=args.max_doc_mb)
    (cache_dir / MANIFEST).write_text(
        json.dumps(
            {"api": client.api, "units": manifest}, indent=2, ensure_ascii=False
        ),
        encoding="utf-8",
    )
    n_docs = sum(1 for u in manifest for d in u["docs"] if "path" in d)
    print(
        f"fetch: {len(manifest)} units, {n_docs} letters cached in {cache_dir} "
        f"({cache.requests} HTTP requests)"
    )
    return 0


# ---------------------------------------------------------------------------
# parse
# ---------------------------------------------------------------------------


def _doc_texts(
    path: Path, pdf_text: PdfText, max_member_mb: float
) -> list[tuple[str, str]]:
    """``[(zip member or "", text)]`` of one cached annex."""
    from cen2gtopt._heatrate_fetch import pdf_members  # noqa: PLC0415

    if path.suffix.lower() == ".zip":
        return [
            (name, pdf_text(data))
            for name, data in pdf_members(path, max_member_mb=max_member_mb)
        ]
    return [("", pdf_text(path.read_bytes()))]


def parse_manifest(
    manifest: dict[str, Any],
    pdf_text: PdfText = pdf_bytes_to_text,
    max_member_mb: float = 25.0,
) -> tuple[list[dict[str, Any]], ...]:
    """Parse every downloaded letter of a fetch manifest.

    Returns ``(points, tables, docs, units)`` record lists.  A letter
    attached to several API units (TG and TV of one combined cycle) is
    parsed once; its records list every unit id."""
    by_sha: dict[str, dict[str, Any]] = {}
    unit_docs: dict[int, list[dict[str, Any]]] = {}
    for u in manifest.get("units", []):
        for d in u.get("docs", []):
            if "path" not in d:
                continue
            path = Path(d["path"])
            sha = hashlib.sha256(path.read_bytes()).hexdigest()
            ent = by_sha.setdefault(
                sha,
                {
                    "doc": d,
                    "path": path,
                    "unit_ids": [],
                    "units": [],
                    "central": u.get("central"),
                },
            )
            if u["unit_id"] not in ent["unit_ids"]:
                ent["unit_ids"].append(u["unit_id"])
                ent["units"].append(str(u.get("unit")))
            unit_docs.setdefault(u["unit_id"], []).append({"sha": sha, **d})

    points: list[dict[str, Any]] = []
    tables: list[dict[str, Any]] = []
    docs: list[dict[str, Any]] = []
    status_by_sha: dict[str, list[str]] = {}
    for sha, ent in by_sha.items():
        d = ent["doc"]
        src = {
            "doc_id": d["doc_id"],
            "doc_name": d["doc_name"],
            "api_unit_ids": " ".join(str(i) for i in ent["unit_ids"]),
            "api_units": "; ".join(ent["units"]),
            "central": ent["central"],
        }
        try:
            texts = _doc_texts(ent["path"], pdf_text, max_member_mb)
        except (
            OSError,
            RuntimeError,
            ValueError,
            zipfile.BadZipFile,
            subprocess.CalledProcessError,
        ) as e:
            texts = []
            docs.append({**src, "zip_member": "", "status": f"error: {e}"})
            status_by_sha[sha] = ["error"]
            continue
        if not texts:
            docs.append({**src, "zip_member": "", "status": "zip_without_letter"})
            status_by_sha[sha] = ["zip_without_letter"]
        for member, text in texts:
            msrc = {**src, "zip_member": member}
            status, pts, tabs = parse_letter(text, msrc)
            points.extend(pts)
            tables.extend(tabs)
            docs.append(
                {
                    **msrc,
                    "status": status,
                    "n_tables": len(tabs),
                    "n_ok_tables": sum(
                        1 for t in tabs if t["status"] in ("ok", "single_point")
                    ),
                    "letter_ref": tabs[0]["letter_ref"] if tabs else "",
                    "letter_date": tabs[0]["letter_date"] if tabs else "",
                }
            )
            status_by_sha.setdefault(sha, []).append(status)

    units: list[dict[str, Any]] = []
    for u in manifest.get("units", []):
        uds = unit_docs.get(u["unit_id"], [])
        statuses = [s for d in uds for s in status_by_sha.get(d["sha"], [])]
        field = u.get("field_11_1_41") or {}
        units.append(
            {
                "unit_id": u["unit_id"],
                "unit": u.get("unit"),
                "central": u.get("central"),
                "field_11_1_41": field.get("valor_texto"),
                "field_ref_attached": any(
                    d.get("is_field_ref") for d in u.get("docs", [])
                ),
                "n_candidate_docs": len(u.get("docs", [])),
                "n_downloaded": len(uds),
                "n_ok_letters": statuses.count("ok"),
                "doc_statuses": " ".join(sorted(set(statuses))),
                "status": "ok" if "ok" in statuses else _unit_status(u, statuses),
            }
        )
    return points, tables, docs, units


def _unit_status(unit: dict[str, Any], statuses: list[str]) -> str:
    if not unit.get("docs"):
        ref = str((unit.get("field_11_1_41") or {}).get("valor_texto") or "")
        return "no_letter" + (f" (11.1.41={ref})" if ref else "")
    if "no_text_needs_ocr" in statuses:
        return "needs_ocr_or_manual"
    if not statuses:
        return "not_downloaded"
    return "no_cen_table_manual"


def cmd_parse(args: argparse.Namespace) -> int:
    manifest_path: Path = args.manifest or (args.cache / MANIFEST)
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    points, tables, docs, units = parse_manifest(
        manifest, pdf_text=args.pdf_text or pdf_bytes_to_text
    )
    out: Path = args.out
    _write_csv(out / "cen_points.csv", points, POINT_COLUMNS)
    _write_csv(out / "cen_tables.csv", tables, TABLE_COLUMNS)
    _write_csv(
        out / "cen_docs.csv",
        docs,
        [
            "doc_id",
            "doc_name",
            "zip_member",
            "status",
            "n_tables",
            "n_ok_tables",
            "letter_ref",
            "letter_date",
            "api_unit_ids",
            "api_units",
            "central",
        ],
    )
    _write_csv(
        out / "cen_units.csv",
        units,
        [
            "unit_id",
            "unit",
            "central",
            "field_11_1_41",
            "field_ref_attached",
            "n_candidate_docs",
            "n_downloaded",
            "n_ok_letters",
            "doc_statuses",
            "status",
        ],
    )
    print(
        f"parse: {len(docs)} letters, {len(tables)} tables, {len(points)} points "
        f"-> {out}"
    )
    return 0


# ---------------------------------------------------------------------------
# emit
# ---------------------------------------------------------------------------

_BASE_PREFERENCE = ("CC", "unit")


def latest_tables(
    points: list[dict[str, str]],
) -> dict[tuple[str, ...], list[dict[str, str]]]:
    """Points of the latest letter per ``(unit_key, configuration, fuel,
    fa_fuel, kind)``; order key: letter date, entry-into-force date,
    document id."""
    groups: dict[tuple[str, ...], dict[tuple[str, ...], list[dict[str, str]]]] = {}
    for r in points:
        key = (r["unit_key"], r["configuration"], r["fuel"], r["fa_fuel"], r["kind"])
        tab = (
            r["letter_date"] or "",
            r["vigencia_date"] or "",
            f"{int(r['doc_id']):012d}",
            r["zip_member"],
            r["table_index"],
        )
        groups.setdefault(key, {}).setdefault(tab, []).append(r)
    return {key: tabs[max(tabs)] for key, tabs in groups.items()}


def _strict(bps: list[float], slopes: list[float]) -> tuple[list[float], list[float]]:
    """Merge segments whose rounded slopes are not strictly increasing."""
    out_b: list[float] = []
    out_s: list[float] = []
    for b, s in zip(bps, slopes, strict=True):
        if out_s and s <= out_s[-1]:
            out_b[-1] = b
            continue
        out_b.append(b)
        out_s.append(s)
    return out_b, out_s


def _base_for_fa(
    curves: CurveMap, ukey: str, configuration: str, fuel: str
) -> str | None:
    """Base configuration of a duct-firing block: the one named by the
    table, else CC, else the unit curve, else any curve of that fuel."""
    base = configuration.replace("+FA", "")
    order = [base] if base != "unit" else []
    order += [c for c in _BASE_PREFERENCE if c not in order]
    order += sorted(
        c for (u, c, f) in curves if u == ukey and f == fuel and c not in order
    )
    return next((c for c in order if (ukey, c, fuel) in curves), None)


def _points(rows: list[dict[str, str]]) -> list[tuple[float, float]]:
    return [(float(r["p_net_mw"]), float(r["cen_kcal_kwh"])) for r in rows]


def build_curves(
    points: list[dict[str, str]],
    no_load_mode: str = "commitment",
) -> list[dict[str, Any]]:
    """One curve record per (unit, configuration, fuel) from the latest
    tables; a duct-firing block extends its base curve as one more test
    point (``<base>+FA``)."""
    latest = latest_tables(points)
    curves: CurveMap = {}
    records: list[dict[str, Any]] = []
    for (ukey, cfg, fuel, _fa, kind), rows in sorted(latest.items()):
        if kind != "curve":
            continue
        pts = _points(rows)
        rec = _record(rows, cfg, fuel, pts)
        if len({p for p, _ in pts}) < 2:
            rec["status"] = "single_point"
        else:
            curves[(ukey, cfg, fuel)] = (pts, rows)
            rec.update(_curve_fields(build_fuel_curve(pts, no_load_mode)))
        records.append(rec)
    for (ukey, cfg, fuel, fa_fuel, kind), rows in sorted(latest.items()):
        if kind != "incremental":
            continue
        label_fuel = fuel if fa_fuel in (fuel, "") else f"{fuel}+{fa_fuel}"
        base_cfg = _base_for_fa(curves, ukey, cfg, fuel)
        if base_cfg is None:
            rec = _record(rows, cfg, label_fuel, _points(rows))
            rec["status"] = "fa_without_base"
            records.append(rec)
            continue
        base_pts, base_rows = curves[(ukey, base_cfg, fuel)]
        delta, cen = _points(rows)[0]
        pts = with_incremental(base_pts, delta, cen)
        rec = _record(rows, f"{base_cfg}+FA", label_fuel, pts)
        rec.update(_curve_fields(build_fuel_curve(pts, no_load_mode)))
        rec["fa_delta_mw"] = delta
        rec["fa_cen_kcal_kwh"] = cen
        rec["base_letter_ref"] = base_rows[0]["letter_ref"]
        if label_fuel != fuel:
            rec["status"] = "mixed_fuel"
        records.append(rec)
    return records


def _record(
    rows: list[dict[str, str]],
    cfg: str,
    fuel: str,
    pts: list[tuple[float, float]],
) -> dict[str, Any]:
    r0 = rows[0]
    return {
        "cen_unit": r0["cen_unit"],
        "unit_key": r0["unit_key"],
        "configuration": cfg,
        "fuel": fuel,
        "letter_ref": r0["letter_ref"],
        "letter_date": r0["letter_date"],
        "vigencia_date": r0["vigencia_date"],
        "doc_id": r0["doc_id"],
        "doc_name": r0["doc_name"],
        "api_unit_ids": r0["api_unit_ids"],
        "n_points": len(pts),
        "points": [list(p) for p in pts],
    }


def _curve_fields(curve: FuelCurve) -> dict[str, Any]:
    return {
        "status": curve_status(curve),
        "curve": curve,
        "test_pmin_mw": curve.pmin,
        "test_pmax_mw": curve.breakpoints[-1],
        "n_segments": len(curve.slopes),
        "hull_points": curve.hull_points,
        "max_dev_pct": round(curve.max_dev_pct, 4),
        "max_dev_kcal_kwh": round(curve.max_dev_kcal_kwh, 3),
    }


def _parse_kv(items: list[str] | None, what: str) -> dict[str, float]:
    out: dict[str, float] = {}
    for item in items or []:
        key, sep, val = item.partition("=")
        if not sep:
            msg = f"{what}: expected FUEL=VALUE, got {item!r}"
            raise ValueError(msg)
        out[key.strip().lower()] = float(val)
    return out


def load_name_map(path: Path | None) -> dict[tuple[str, str, str], str]:
    """CSV ``cen_unit,configuration,fuel,generator`` -> mapping keyed by
    ``(unit_key, configuration, fuel)``; ``configuration`` / ``fuel``
    may be ``*``."""
    if path is None:
        return {}
    out: dict[tuple[str, str, str], str] = {}
    for r in _read_csv(path):
        key = (
            unit_key(r["cen_unit"]),
            (r.get("configuration") or "*").strip(),
            (r.get("fuel") or "*").strip(),
        )
        out[key] = r["generator"].strip()
    return out


def _mapped(
    name_map: dict[tuple[str, str, str], str], rec: dict[str, Any]
) -> str | None:
    for key in (
        (rec["unit_key"], rec["configuration"], rec["fuel"]),
        (rec["unit_key"], rec["configuration"], "*"),
        (rec["unit_key"], "*", rec["fuel"]),
        (rec["unit_key"], "*", "*"),
    ):
        if key in name_map:
            return name_map[key]
    return None


def emit(
    records: list[dict[str, Any]],
    heat_unit: str = "Mcal",
    pcs: dict[str, float] | None = None,
    name_map: dict[tuple[str, str, str], str] | None = None,
    digits: int = 6,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]], dict[str, Any]]:
    """``(summary rows, segment rows, patch)`` from curve records."""
    pcs = pcs or {}
    name_map = name_map or {}
    summary: list[dict[str, Any]] = []
    segments: list[dict[str, Any]] = []
    entries: list[dict[str, Any]] = []
    for rec in records:
        row = {k: v for k, v in rec.items() if k not in ("curve", "points")}
        row["generator"] = _mapped(name_map, rec)
        row["heat_unit"] = heat_unit
        curve: FuelCurve | None = rec.get("curve")
        if row.get("status") not in (*CURVE_OK, "mixed_fuel"):
            curve = None
        if curve is not None:
            try:
                factor = heat_unit_factor(heat_unit, pcs.get(rec["fuel"]))
            except ValueError as e:
                row["status"] = "no_pcs"
                row["notes"] = str(e)
                curve = None
        entry = {
            "key": f"{rec['cen_unit']}|{rec['configuration']}|{rec['fuel']}",
            **{
                k: row.get(k)
                for k in (
                    "generator",
                    "cen_unit",
                    "configuration",
                    "fuel",
                    "status",
                    "letter_ref",
                    "letter_date",
                    "vigencia_date",
                    "doc_id",
                    "api_unit_ids",
                )
            },
            "test_points": rec["points"],
        }
        if curve is not None:
            bps, slopes = _strict(
                [round(b, digits) for b in curve.breakpoints],
                [round(s * factor, digits) for s in curve.slopes],
            )
            noload = round(curve.noload * factor, digits)
            row["noload_fuel"] = noload
            row["heat_rate_segments"] = " ".join(f"{s:g}" for s in slopes)
            row["pmax_segments"] = " ".join(f"{b:g}" for b in bps)
            entry.update(
                {
                    "pmax_segments": bps,
                    "heat_rate_segments": slopes,
                    "noload_fuel": noload,
                    "heat_unit": f"{heat_unit}/MWh",
                    "test_pmin_mw": curve.pmin,
                    "test_pmax_mw": curve.breakpoints[-1],
                    "max_dev_pct": row["max_dev_pct"],
                }
            )
            prev = curve.pmin
            for k, (b, s) in enumerate(zip(bps, slopes, strict=True)):
                segments.append(
                    {
                        "cen_unit": rec["cen_unit"],
                        "configuration": rec["configuration"],
                        "fuel": rec["fuel"],
                        "generator": row["generator"],
                        "segment": k,
                        "p_from_mw": prev,
                        "p_to_mw": b,
                        "heat_rate": s,
                        "heat_unit": f"{heat_unit}/MWh",
                        "noload_fuel": noload if k == 0 else "",
                    }
                )
                prev = b
        summary.append(row)
        entries.append(entry)
    patch = {
        "producer": "cen2gtopt heat-rate",
        "heat_unit": f"{heat_unit}/MWh",
        "noload_unit": f"{heat_unit}/h",
        "note": (
            "Fuel burn F(P) = noload_fuel*u + h1*P + sum_k (h_{k+1}-h_k)*"
            "max(0, P - pmax_segments[k]); noload_fuel needs a Commitment "
            "(and its cost belongs in Commitment.noload_cost)."
        ),
        "entries": entries,
    }
    return summary, segments, patch


SUMMARY_COLUMNS = [
    "cen_unit",
    "configuration",
    "fuel",
    "generator",
    "status",
    "n_points",
    "n_segments",
    "hull_points",
    "max_dev_pct",
    "max_dev_kcal_kwh",
    "test_pmin_mw",
    "test_pmax_mw",
    "noload_fuel",
    "pmax_segments",
    "heat_rate_segments",
    "heat_unit",
    "fa_delta_mw",
    "fa_cen_kcal_kwh",
    "letter_ref",
    "letter_date",
    "vigencia_date",
    "base_letter_ref",
    "doc_id",
    "doc_name",
    "api_unit_ids",
    "notes",
]
SEGMENT_COLUMNS = [
    "cen_unit",
    "configuration",
    "fuel",
    "generator",
    "segment",
    "p_from_mw",
    "p_to_mw",
    "heat_rate",
    "heat_unit",
    "noload_fuel",
]


def cmd_emit(args: argparse.Namespace) -> int:
    out: Path = args.out
    points_path: Path = args.points or (out / "cen_points.csv")
    points = _read_csv(points_path)
    try:
        pcs = _parse_kv(args.pcs, "--pcs")
        records = build_curves(points, no_load_mode=args.no_load)
        summary, segments, patch = emit(
            records,
            heat_unit=args.heat_unit,
            pcs=pcs,
            name_map=load_name_map(args.name_map),
        )
    except ValueError as e:
        logger.error("%s", e)
        return 3
    _write_csv(out / "heat_rate_summary.csv", summary, SUMMARY_COLUMNS)
    _write_csv(out / "heat_rate_segments.csv", segments, SEGMENT_COLUMNS)
    (out / "heat_rate_patch.json").write_text(
        json.dumps(patch, indent=2, ensure_ascii=False), encoding="utf-8"
    )
    n_ok = sum(1 for r in summary if r["status"] in CURVE_OK)
    print(f"emit: {len(summary)} curves ({n_ok} usable) -> {out}")
    return 0


# ---------------------------------------------------------------------------
# apply
# ---------------------------------------------------------------------------


def apply_patch(
    planning: dict[str, Any], patch: dict[str, Any], allow_non_convex: bool = True
) -> list[str]:
    """Set the patch curves on the mapped generators of ``planning`` in
    place; returns warnings.  Entries without ``generator`` or with an
    unusable status are skipped."""
    system = planning.get("system", planning)
    gens = {g.get("name"): g for g in system.get("generator_array", [])}
    cmts = system.get("commitment_array", [])
    warnings: list[str] = []
    seen: set[str] = set()
    ok_status = CURVE_OK if allow_non_convex else ("ok",)
    for e in patch.get("entries", []):
        name = e.get("generator")
        if not name:
            continue
        if e.get("status") not in ok_status:
            warnings.append(f"{e['key']}: status {e.get('status')}, skipped")
            continue
        if name in seen:
            msg = f"generator {name!r} mapped by more than one curve"
            raise ValueError(msg)
        seen.add(name)
        gen = gens.get(name)
        if gen is None:
            warnings.append(f"{e['key']}: generator {name!r} not in the case")
            continue
        gen.pop("heat_rate", None)
        gen["pmax_segments"] = e["pmax_segments"]
        gen["heat_rate_segments"] = e["heat_rate_segments"]
        noload = float(e.get("noload_fuel") or 0.0)
        if noload <= 0.0:
            continue
        cmt = next(
            (c for c in cmts if c.get("generator") in (name, gen.get("uid"))),
            None,
        )
        if cmt is None:
            warnings.append(
                f"{name}: no Commitment, no-load fuel {noload:g} not represented "
                "(fuel underestimated at low load)"
            )
            continue
        cmt["noload_fuel"] = noload
        if not cmt.get("noload_cost"):
            warnings.append(
                f"{name}: Commitment.noload_cost is unset; set it to "
                "noload_fuel x fuel price to cost the no-load burn"
            )
    return warnings


def cmd_apply(args: argparse.Namespace) -> int:
    patch = json.loads(args.patch.read_text(encoding="utf-8"))
    planning = json.loads(args.case.read_text(encoding="utf-8"))
    try:
        warnings = apply_patch(planning, patch, allow_non_convex=not args.strict_convex)
    except ValueError as e:
        logger.error("%s", e)
        return 3
    for w in warnings:
        logger.warning("%s", w)
    args.output.write_text(json.dumps(planning, indent=2), encoding="utf-8")
    print(f"apply: wrote {args.output} ({len(warnings)} warnings)")
    return 0


# ---------------------------------------------------------------------------
# CLI
# ---------------------------------------------------------------------------


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="cen2gtopt heat-rate",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument("-v", "--verbose", action="store_true")
    add_compress_csv_argument(p)
    sub = p.add_subparsers(dest="cmd", required=True)

    pf = sub.add_parser("fetch", help="Download CEN letters from Infotécnica")
    pf.add_argument("--cache", type=Path, required=True, help="Cache directory")
    pf.add_argument("--name", help="Regex on the unit name (nombre)")
    pf.add_argument("--central", help="Regex on the plant name (central_nombre)")
    pf.add_argument(
        "--tech",
        default=r"^Termoel|^Cogeneraci",
        help="Regex on tipo_tecnologia_nombre ('' = all; default thermal)",
    )
    pf.add_argument(
        "--pause",
        type=finite_float(minimum=0.0),
        default=2.0,
        help="Seconds between requests (>= 2)",
    )
    pf.add_argument(
        "--max-doc-mb", type=float, default=25.0, help="Skip larger annexes"
    )
    pf.set_defaults(func=cmd_fetch, http_get=None)

    pp = sub.add_parser("parse", help="Parse cached letters into CEN records")
    pp.add_argument("--cache", type=Path, required=True, help="Cache directory")
    pp.add_argument("--manifest", type=Path, help=f"Default: <cache>/{MANIFEST}")
    pp.add_argument("--out", type=Path, required=True, help="Output directory")
    pp.set_defaults(func=cmd_parse, pdf_text=None)

    pe = sub.add_parser("emit", help="Build gtopt heat-rate segments")
    pe.add_argument("--out", type=Path, required=True, help="Output directory")
    pe.add_argument("--points", type=Path, help="Default: <out>/cen_points.csv")
    pe.add_argument(
        "--name-map",
        type=Path,
        help="CSV cen_unit,configuration,fuel,generator (configuration/fuel may be *)",
    )
    pe.add_argument(
        "--heat-unit",
        default="Mcal",
        help="Mcal (= kcal/kWh, default), GJ, MMBtu, or a fuel unit (m3, kg, ...) "
        "with --pcs",
    )
    pe.add_argument(
        "--pcs",
        action="append",
        metavar="FUEL=KCAL",
        help="Higher heating value per heat unit, e.g. gas=9300 for m3 (repeatable)",
    )
    pe.add_argument(
        "--no-load",
        choices=("commitment", "origin"),
        default="commitment",
        help="commitment: intercept -> Commitment.noload_fuel (exact); origin: "
        "curve through (0,0) for units without Commitment",
    )
    pe.set_defaults(func=cmd_emit)

    pa = sub.add_parser("apply", help="Merge a patch into a planning JSON")
    pa.add_argument(
        "--patch", type=Path, required=True, help="Heat-rate patch written by emit"
    )
    pa.add_argument("--case", type=Path, required=True, help="Planning JSON")
    pa.add_argument("--output", type=Path, required=True, help="Output planning JSON")
    pa.add_argument(
        "--strict-convex",
        action="store_true",
        help="Skip curves whose declared points are not convex",
    )
    pa.set_defaults(func=cmd_apply)
    return p


def main(argv: list[str] | None = None) -> int:
    args = parse_args_checked(build_parser(), argv)
    configure_compress_csv(args)
    logging.basicConfig(
        level=logging.DEBUG if args.verbose else logging.INFO,
        format="%(levelname)s %(name)s: %(message)s",
    )
    if getattr(args, "pause", 2.0) < 2.0:
        logger.warning("--pause raised to 2 s (be polite to the CEN API)")
        args.pause = 2.0
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
