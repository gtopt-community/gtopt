# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of the SEN controller census.

::

    cen_controles fetch  --data-dir DIR [--group sync|ibr|all] [--top N]
    cen_controles census --data-dir DIR [--group ...] [--top N] [--dgs FILE]
    cen_controles rank   --data-dir DIR

``DIR`` (default ``~/data/fuentes/cen_infotecnica/controles``) holds
``cache/`` (API JSON), ``pdf/`` (annexes), ``txt/`` (their text),
``census/`` (results and the hand ``review.csv``).  ``fetch`` is polite
(pause between requests, retries with backoff) and resumable; ``census``
works offline from the cache (``--offline`` is implied).
"""

from __future__ import annotations


import argparse
import json
import logging
import sys
from collections import Counter
from collections.abc import Sequence
from pathlib import Path
from typing import Any

from gtopt_shared.infotecnica import (
    INFOTECNICA_API,
    InfotecnicaClient,
    PoliteCache,
    urllib_get,
)
from gtopt_shared.check_options import parse_args_checked

from cen_controles._census import (
    COLUMNS,
    apply_review,
    auto_row,
    fill_from_siblings,
    ranking,
    read_review,
    write_params,
    write_table,
)
from cen_controles._dgs import match, miss_reason, read_machines
from cen_controles._docs import extract_all
from cen_controles._fetch import UNIT_LIST, fetch_unit, rank_units
from cen_controles._sheets import parse_sheets

logger = logging.getLogger("cen_controles")

DEFAULT_DATA = Path.home() / "data" / "fuentes" / "cen_infotecnica" / "controles"


def _offline_get(url: str) -> bytes:
    raise OSError(f"offline: {url} is not in the cache")


def _doc_get(url: str) -> bytes:
    return urllib_get(url, timeout=300.0, accept="*/*")


def make_clients(
    data: Path, api: str, pause: float, offline: bool
) -> tuple[InfotecnicaClient, PoliteCache]:
    """JSON client and annex downloader over the data directory."""
    retries = 0 if offline else 4
    json_cache = PoliteCache(
        data / "cache",
        get=_offline_get if offline else None,
        pause=pause,
        retries=retries,
        backoff=20.0,
    )
    doc_cache = PoliteCache(
        data / "pdf",
        get=_offline_get if offline else _doc_get,
        pause=pause,
        retries=retries,
        backoff=20.0,
    )
    return InfotecnicaClient(json_cache, api), doc_cache


def unit_mw(client: InfotecnicaClient, unit: dict[str, Any]) -> float:
    """Unit size from its general sheet (0 when unknown)."""
    try:
        sheet = client.ficha("unidades-generadoras", int(unit["id"]), "general")
    except OSError:
        return 0.0
    return parse_sheets([sheet]).mw()


def selected_units(
    client: InfotecnicaClient, group: str, top: int, skip: int = 0
) -> list[tuple[dict[str, Any], float]]:
    """``[(unit, MW)]`` of a group, largest first, ``skip``..``skip+top``."""
    units = client.list_all(UNIT_LIST)
    mw = {int(u["id"]): unit_mw(client, u) for u in units}
    ranked = rank_units(units, lambda u: mw[int(u["id"])], group)
    end = skip + top if top > 0 else len(ranked)
    return [(u, mw[int(u["id"])]) for u in ranked[skip:end]]


def cmd_fetch(a: argparse.Namespace) -> int:
    """Fetch sheets, annex lists and control annexes."""
    data = Path(a.data_dir or DEFAULT_DATA)
    client, docs = make_clients(data, a.api, a.pause, offline=False)
    sel = selected_units(client, a.group, a.top, a.skip)
    n_err = 0
    for k, (unit, mw) in enumerate(sel, 1):
        raw = fetch_unit(client, unit, docs, a.api, a.max_kb)
        n_err += bool(raw.errors)
        logger.info(
            "%d/%d %s (%.1f MW): %d docs, %d control annexes%s",
            k, len(sel), unit.get("nombre"), mw, len(raw.documents),
            len(raw.files), f", errors {raw.errors}" if raw.errors else "",
        )  # fmt: skip
    logger.info(
        "requests %d json + %d docs, cache hits %d + %d, units with errors %d",
        client.cache.requests, docs.requests, client.cache.hits, docs.hits, n_err,
    )  # fmt: skip
    return 0


def _fetched(client: InfotecnicaClient, unit: dict[str, Any]) -> bool:
    path = f"/unidades-generadoras/{int(unit['id'])}/documentos/"
    return client.cache.path_of(client.key(path)).exists()


def cmd_census(a: argparse.Namespace) -> int:
    """Build the census from the cache (offline) and the hand review."""
    data = Path(a.data_dir or DEFAULT_DATA)
    out_dir = Path(a.out_dir) if a.out_dir else data / "census"
    client, docs = make_clients(data, a.api, a.pause, offline=True)
    review = read_review(Path(a.review) if a.review else out_dir / "review.csv")
    everything = selected_units(client, a.group, 0)
    total_mw = sum(mw for _, mw in everything) or 1.0
    end = a.skip + a.top if a.top > 0 else len(everything)
    sel = [(u, mw) for u, mw in everything[a.skip : end] if _fetched(client, u)]
    raws = {int(u["id"]): fetch_unit(client, u, docs) for u, _ in sel}
    n_pdf = extract_all(
        (
            (p, data / "txt" / str(uid))
            for uid, r in raws.items()
            for p in r.files.values()
            if p.exists()
        ),
        a.jobs,
    )
    logger.info("texts of %d PDFs ready", n_pdf)
    rows: list[dict[str, Any]] = []
    for unit, mw in sel:
        raw = raws[int(unit["id"])]
        row, params = auto_row(raw, mw, data / "txt")
        if params:
            pfile = out_dir / "params" / f"{raw.uid}.auto.params.json"
            write_params(pfile, row, params)
            row["params_file"] = str(pfile.relative_to(out_dir))
        hand = out_dir / "params" / f"{raw.uid}.params.json"
        if hand.exists():
            row["params_file"] = str(hand.relative_to(out_dir))
            row["params_available"] = True
        if raw.uid in review:
            row = apply_review(row, review[raw.uid])
        rows.append(row)
    filled = fill_from_siblings(rows, keep=frozenset(review))
    logger.info("%d controllers taken from sister units", filled)
    unmatched_dgs: list[str] = []
    if a.dgs:
        machines = read_machines(Path(a.dgs))
        found, unmatched_dgs = match(rows, machines)
        for r in rows:
            m = found.get(int(r["infotecnica_id"]))
            r["dgs_name"] = m.name if m else ""
            r["dgs_method"] = m.method if m else "none"
            r["dgs_confidence"] = m.confidence if m else ""
            r["dgs_mva"] = f"{m.mva:g}" if m and m.mva else ""
            r["dgs_note"] = "" if m else miss_reason(r, machines)
    write_table(rows, out_dir / "census.csv", COLUMNS)
    rank_cols = ("kind", "standard", "units", "mw", "mw_pct")
    write_table(ranking(rows), out_dir / "ranking.csv", rank_cols)
    evidence = [r for r in rows if r["confidence"] in ("high", "medium")]
    write_table(ranking(evidence), out_dir / "ranking_evidence.csv", rank_cols)
    mw = sum(float(r["mw"] or 0) for r in rows)
    summary = {
        "group": a.group,
        "units": len(rows),
        "units_in_group": len(everything),
        "mw": round(mw, 1),
        "mw_in_group": round(total_mw, 1),
        "mw_pct": round(100 * mw / total_mw, 1),
        "not_published": sum(r["confidence"] == "none" for r in rows),
        "with_params": sum(bool(r["params_available"]) for r in rows),
        "dgs_unmatched_units": [
            f"{r['unit_name']} ({float(r['mw'] or 0):.1f} MW): {r['dgs_note']}"
            for r in rows
            if a.dgs and not r["dgs_name"]
        ],
        "dgs_methods": dict(Counter(str(r.get("dgs_method", "")) for r in rows)),
        "not_published_units": [
            f"{r['unit_name']} ({float(r['mw'] or 0):.1f} MW)"
            for r in rows
            if r["confidence"] == "none" or str(r["notes"]).startswith("not published")
        ],
        "dgs_unmatched_machines": unmatched_dgs,
    }
    (out_dir / "summary.json").write_text(
        json.dumps(summary, ensure_ascii=False, indent=1), encoding="utf-8"
    )
    logger.info(
        "census: %d units, %.1f MW (%.1f %% of %s), %d not published, %d with params",
        summary["units"], mw, summary["mw_pct"], a.group,
        summary["not_published"], summary["with_params"],
    )  # fmt: skip
    return 0


def cmd_rank(a: argparse.Namespace) -> int:
    """Print the unit ranking (MW) of a group from the cache."""
    client, _ = make_clients(
        Path(a.data_dir or DEFAULT_DATA), a.api, a.pause, offline=a.offline
    )
    out = [
        {"id": u["id"], "name": u.get("nombre"), "mw": mw}
        for u, mw in selected_units(client, a.group, a.top, a.skip)
    ]
    json.dump(out, sys.stdout, ensure_ascii=False, indent=1)
    sys.stdout.write("\n")
    return 0


def build_parser() -> argparse.ArgumentParser:
    """Argument parser."""
    p = argparse.ArgumentParser(
        prog="cen_controles", description=__doc__.split("\n", maxsplit=1)[0]
    )
    p.add_argument("-v", "--verbose", action="store_true")
    sub = p.add_subparsers(dest="cmd", required=True)

    def common(sp: argparse.ArgumentParser) -> None:
        sp.add_argument(
            "--data-dir",
            default=None,
            help="data directory (default: ~/data/fuentes/cen_infotecnica/controles)",
        )
        sp.add_argument("--api", default=INFOTECNICA_API)
        sp.add_argument("--pause", type=float, default=2.0, help="s between requests")
        sp.add_argument("--group", choices=("sync", "ibr", "all"), default="sync")
        sp.add_argument("--top", type=int, default=0, help="units (0 = all)")
        sp.add_argument("--skip", type=int, default=0, help="skip the first N")

    f = sub.add_parser("fetch", help="fetch sheets and control annexes")
    common(f)
    f.add_argument("--max-kb", type=float, default=80_000.0, help="annex size cap")
    f.set_defaults(func=cmd_fetch)

    r = sub.add_parser("rank", help="unit ranking by MW (JSON)")
    common(r)
    r.add_argument("--offline", action="store_true")
    r.set_defaults(func=cmd_rank)
    c = sub.add_parser("census", help="build the census (offline)")
    common(c)
    c.add_argument("--out-dir", default="", help="default DATA/census")
    c.add_argument("--review", default="", help="default OUT/review.csv")
    c.add_argument("--dgs", default="", help="DGS export to match machines")
    c.add_argument("--jobs", type=int, default=4, help="parallel text extraction")
    c.set_defaults(func=cmd_census)
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    a = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.DEBUG if a.verbose else logging.INFO,
        format="%(asctime)s %(levelname)s %(message)s",
    )
    return int(a.func(a))
