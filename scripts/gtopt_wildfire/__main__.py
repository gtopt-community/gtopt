# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-wildfire``: per-span, date- and weather-dependent wildfire risk
of transmission lines -> gtopt ``LineCommitment.status_cost`` (PSPS).

Subcommands::

    structural  routes (towers CSV / planning JSON) + CONAF class rasters
                -> structural class and weight per span
    danger      LIVE fire-weather danger per span and day
                (DMC 30-30-30, GWIS FWI forecast, Open-Meteo FWI)
    risk        class x danger x length -> span / line risk per day,
                tables and a GeoJSON map
    emit        line risk -> LineCommitment/status_cost schedule + JSON
    run         the four steps in one go

See ``docs/methods/wildfire-span-risk.md``.
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import math
import sys
from collections.abc import Sequence
from datetime import date, datetime, timedelta, timezone
from pathlib import Path
from typing import Any

from dlr2gtopt._emit import Block, read_blocks, uniform_blocks
from gtopt_wildfire import _danger as dg
from gtopt_wildfire import _emit as em
from gtopt_wildfire import _risk as rk
from gtopt_wildfire import _route as rt
from gtopt_wildfire import _structural as st
from gtopt_wildfire._live import DEFAULT_CACHE_ROOT, LiveCache, OfflineMiss, Provenance
from gtopt_shared.check_options import parse_args_checked

logger = logging.getLogger("gtopt_wildfire")

SOURCE_DIRS = {
    "dmc": "dmc_riesgo_incendios",
    "gwis": "gwis_fwi",
    "openmeteo-fwi": "open_meteo_fwi",
}
STRUCT_FIELDS = (
    "line",
    "span",
    "lat_a",
    "lon_a",
    "lat_b",
    "lon_b",
    "length_m",
    "class",
    "class_weight",
    "nodata_fraction",
)


# ---------------------------------------------------------------------------
# file formats of the intermediate steps
# ---------------------------------------------------------------------------


def write_structural(
    path: Path, spans: Sequence[rt.SpanGeom], classes: Sequence[st.SpanClass]
) -> None:
    """Structural CSV: span geometry + class + weight."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as f:
        w = csv.writer(f)
        w.writerow(STRUCT_FIELDS)
        for s, c in zip(spans, classes):
            w.writerow(
                [s.line, s.span]
                + [f"{x:.7f}" for x in (s.lat_a, s.lon_a, s.lat_b, s.lon_b)]
                + [f"{s.length_m:.1f}", c.cls, c.weight, f"{c.nodata_fraction:.3f}"]
            )


def read_structural(
    path: Path,
) -> tuple[list[rt.SpanGeom], dict[tuple[str, int], st.SpanClass]]:
    """Read a structural CSV."""
    spans: list[rt.SpanGeom] = []
    classes: dict[tuple[str, int], st.SpanClass] = {}
    with path.open(newline="", encoding="utf-8") as f:
        for r in csv.DictReader(f):
            s = rt.SpanGeom(
                r["line"],
                int(r["span"]),
                float(r["lat_a"]),
                float(r["lon_a"]),
                float(r["lat_b"]),
                float(r["lon_b"]),
            )
            spans.append(s)
            classes[s.line, s.span] = st.SpanClass(
                s.line,
                s.span,
                float(r["length_m"]),
                int(r["class"]),
                float(r["class_weight"]),
                float(r["nodata_fraction"]),
            )
    return spans, classes


def series_to_json(series: Sequence[dg.DangerSeries]) -> dict[str, Any]:
    """Danger series -> JSON (nan -> null)."""
    return {
        "series": [
            {
                "source": s.source,
                "kind": s.kind,
                "days": [d.isoformat() for d in s.days],
                "provenance": [p.to_json() for p in s.provenance],
                "values": [
                    {
                        "line": k[0],
                        "span": k[1],
                        "values": [None if math.isnan(v) else v for v in vals],
                    }
                    for k, vals in s.values.items()
                ],
            }
            for s in series
        ]
    }


def series_from_json(doc: dict[str, Any]) -> list[dg.DangerSeries]:
    """Inverse of :func:`series_to_json`."""
    out = []
    for s in doc["series"]:
        out.append(
            dg.DangerSeries(
                s["source"],
                s["kind"],
                [date.fromisoformat(d) for d in s["days"]],
                {
                    (v["line"], int(v["span"])): [
                        math.nan if x is None else float(x) for x in v["values"]
                    ]
                    for v in s["values"]
                },
                [Provenance(**p) for p in s["provenance"]],
            )
        )
    return out


# ---------------------------------------------------------------------------
# steps
# ---------------------------------------------------------------------------


def _load_spans(args: argparse.Namespace) -> list[rt.SpanGeom]:
    spans: list[rt.SpanGeom] = []
    for p in args.towers or []:
        spans += rt.spans_from_towers(Path(p), args.min_length)
    if args.planning:
        got, items = rt.spans_from_planning(
            rt.load_planning(Path(args.planning)), args.lines, args.min_length
        )
        for name, it in items.items():
            if it.get("skipped"):
                logger.warning("line %s: no route (waypoints / bus lat,lon)", name)
        spans += got
    if args.lines and args.towers:
        spans = [s for s in spans if s.line in args.lines]
    if not spans:
        raise SystemExit("no spans: give --towers CSV(s) or --planning JSON")
    return spans


def step_structural(args: argparse.Namespace) -> Path:
    """Spans + class rasters -> structural CSV."""
    spans = _load_spans(args)
    paths = [p for r in args.raster for p in st.find_rasters(Path(r))]
    if not paths:
        raise SystemExit("no class raster found (--raster FILE|DIR)")
    with st.ClassRasters(paths) as rasters:
        classes = st.span_classes(
            spans,
            rasters,
            step_m=args.step_m,
            how=args.span_agg,
            weights=st.parse_weights(args.class_weights),
        )
    out = Path(args.structural)
    write_structural(out, spans, classes)
    print(f"{len(spans)} spans -> {out}")
    return out


def _days(args: argparse.Namespace) -> list[date]:
    start = (
        date.fromisoformat(args.start) if args.start else dg.local_now(args.tz).date()
    )
    return [start + timedelta(days=k) for k in range(args.days)]


def _cache(args: argparse.Namespace, source: str) -> LiveCache:
    return LiveCache(
        Path(args.cache_root),
        SOURCE_DIRS[source],
        offline=args.offline,
        pause=args.pause,
        retries=args.retries,
    )


def fetch_series(
    args: argparse.Namespace, spans: Sequence[rt.SpanGeom], days: Sequence[date]
) -> list[dg.DangerSeries]:
    """Each requested live source; a failing source is reported and skipped."""
    now_utc = datetime.now(timezone.utc)
    out: list[dg.DangerSeries] = []
    for source in args.danger_source:
        try:
            cache = _cache(args, source)
            if source == "dmc":
                s = dg.dmc_danger(
                    spans,
                    cache,
                    now_local=dg.local_now(args.tz),
                    max_km=args.dmc_max_km,
                )
            elif source == "gwis":
                s = dg.gwis_danger(
                    spans,
                    cache,
                    days,
                    issue=now_utc.strftime("%Y-%m-%d"),
                    layer=args.gwis_layer,
                    res_deg=args.gwis_res,
                )
            else:
                s = dg.openmeteo_fwi_danger(
                    spans,
                    cache,
                    days,
                    issue=now_utc.strftime("%Y-%m-%dT")
                    + f"{now_utc.hour // 6 * 6:02d}",
                    snap_deg=args.om_snap,
                    past_days=args.om_spinup_days,
                    noon_utc=args.noon_utc,
                )
        except (OSError, OfflineMiss, dg.DangerSourceError) as exc:
            logger.error("danger source %s failed: %s", source, exc)
            continue
        covered = sum(
            1 for vals in s.values.values() for v in vals if not math.isnan(v)
        )
        logger.info("%s: %d span-days with data", source, covered)
        out.append(s)
    if not out:
        raise SystemExit("no danger source returned data")
    return out


def step_danger(args: argparse.Namespace) -> Path:
    """Structural CSV -> danger JSON."""
    spans, _ = read_structural(Path(args.structural))
    days = _days(args)
    series = fetch_series(args, spans, days)
    doc = series_to_json(series)
    doc["days"] = [d.isoformat() for d in days]
    out = Path(args.danger)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8")
    print(f"{len(series)} danger source(s), {len(days)} days -> {out}")
    return out


def step_risk(args: argparse.Namespace) -> Path:
    """Structural CSV + danger JSON -> tables, GeoJSON, risk JSON."""
    spans, classes = read_structural(Path(args.structural))
    doc = json.loads(Path(args.danger).read_text(encoding="utf-8"))
    series = series_from_json(doc)
    days = [date.fromisoformat(d) for d in doc["days"]]
    cells = dg.combine(
        series,
        spans,
        days,
        fwi_mult=dg.parse_multipliers(args.fwi_multipliers, dg.DEFAULT_FWI_MULTIPLIERS),
        dmc_mult=dg.parse_multipliers(args.dmc_multipliers, dg.DEFAULT_DMC_MULTIPLIERS),
    )
    risks = rk.span_risks(spans, classes, cells)
    lines = rk.line_risk(risks, len(days), args.line_agg)
    out_dir = Path(args.out_dir)
    em.write_tables(out_dir, risks, lines, days, args.prefix)
    provenance = [p.to_json() for s in series for p in s.provenance]
    meta = {
        "generated_at": datetime.now(timezone.utc).isoformat(timespec="seconds"),
        "structural_source": st.CONAF_SOURCE,
        "danger_sources": [s.source for s in series],
        "provenance": provenance,
        "line_agg": args.line_agg,
        "formula": "risk = class_weight * g(danger) * length_km",
    }
    map_day = 0
    if args.map_date:
        map_day = days.index(date.fromisoformat(args.map_date))
    gj = rk.geojson(risks, days, map_day, meta)
    (out_dir / f"{args.prefix}_spans.geojson").write_text(
        json.dumps(gj) + "\n", encoding="utf-8"
    )
    risk_doc = {
        "days": [d.isoformat() for d in days],
        "lines": {
            k: [None if math.isnan(v) else v for v in row] for k, row in lines.items()
        },
        "metadata": meta,
    }
    path = out_dir / f"{args.prefix}_risk.json"
    path.write_text(json.dumps(risk_doc, indent=1) + "\n", encoding="utf-8")
    for line, row in lines.items():
        print(line, " ".join("-" if math.isnan(v) else f"{v:.2f}" for v in row))
    return path


def _blocks(args: argparse.Namespace, n_days: int) -> list[Block]:
    if args.blocks:
        return read_blocks(Path(args.blocks))
    return uniform_blocks(24 * n_days, args.block_hours)


def _line_map(items: Sequence[str] | None) -> dict[str, str]:
    out = {}
    for it in items or []:
        k, _, v = it.partition("=")
        if not v:
            raise SystemExit(f"--gtopt-line wants RISK_LINE=GTOPT_LINE, got {it!r}")
        out[k] = v
    return out


def step_emit(args: argparse.Namespace) -> dict[str, Any]:
    """Risk JSON -> LineCommitment status_cost schedule + JSON snippet."""
    if args.k_price is None:
        raise SystemExit("emit needs -K/--k-price ($/h per unit of risk)")
    doc = json.loads(Path(args.risk).read_text(encoding="utf-8"))
    lines = {
        k: [math.nan if v is None else float(v) for v in row]
        for k, row in doc["lines"].items()
    }
    names = sorted(lines)
    commits = [
        em.Commitment(args.uid_base + i, f"{n}_psps", n) for i, n in enumerate(names)
    ]
    blocks = _blocks(args, len(doc["days"]))
    out_dir = Path(args.out_dir)
    snippet = em.emit(
        out_dir,
        lines,
        commits,
        blocks,
        k_price=args.k_price,
        prefix=args.prefix,
        fmt=args.format,
        missing=args.missing,
        gtopt_line=_line_map(args.gtopt_line),
    )
    meta = {
        "k_price": args.k_price,
        "days": doc["days"],
        "blocks": len(blocks),
        "risk": str(args.risk),
        **doc.get("metadata", {}),
    }
    (out_dir / f"{args.prefix}_status_cost.meta.json").write_text(
        json.dumps(meta, indent=1) + "\n", encoding="utf-8"
    )
    print(
        f"{len(commits)} LineCommitment(s), {len(blocks)} blocks -> "
        f"{out_dir}/LineCommitment/{args.prefix}_status_cost.{args.format}"
    )
    return snippet


def cmd_structural(args: argparse.Namespace) -> int:
    """``structural``."""
    step_structural(args)
    return 0


def cmd_danger(args: argparse.Namespace) -> int:
    """``danger``."""
    step_danger(args)
    return 0


def cmd_risk(args: argparse.Namespace) -> int:
    """``risk``."""
    step_risk(args)
    return 0


def cmd_emit(args: argparse.Namespace) -> int:
    """``emit``."""
    step_emit(args)
    return 0


def cmd_run(args: argparse.Namespace) -> int:
    """``run``: structural -> danger -> risk [-> emit with -K]."""
    out = Path(args.out_dir)
    args.structural = str(out / f"{args.prefix}_structural.csv")
    args.danger = str(out / f"{args.prefix}_danger.json")
    step_structural(args)
    step_danger(args)
    args.risk = str(step_risk(args))
    if args.k_price is not None:
        step_emit(args)
    return 0


# ---------------------------------------------------------------------------
# argument parser
# ---------------------------------------------------------------------------


def _csv_list(text: str) -> list[str]:
    out = [x.strip() for x in text.split(",") if x.strip()]
    bad = [x for x in out if x not in dg.SOURCES]
    if bad:
        raise argparse.ArgumentTypeError(
            f"unknown danger source(s) {bad}; choose from {dg.SOURCES}"
        )
    return out


def _add_routes(p: argparse.ArgumentParser) -> None:
    p.add_argument("--towers", action="append", help="dlr2gtopt towers CSV (repeat)")
    p.add_argument(
        "--planning", help="gtopt planning JSON (Line.waypoints / Bus lat,lon)"
    )
    p.add_argument("--lines", nargs="+", help="only these lines (names or uids)")
    p.add_argument(
        "--min-length", type=float, default=1.0, help="merge vertices closer [m]"
    )
    p.add_argument(
        "--raster",
        action="append",
        required=True,
        help="class raster file or directory of *riesgo*.tif (repeat)",
    )
    p.add_argument(
        "--step-m", type=float, default=50.0, help="sampling step on a span [m]"
    )
    p.add_argument(
        "--span-agg", choices=st.AGGREGATIONS, default="max", help="[%(default)s]"
    )
    p.add_argument(
        "--class-weights",
        help='class:weight list [default "0:0,1:1,2:2,3:4,4:8"]',
    )


def _add_danger(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "--danger-source",
        type=_csv_list,
        default=["gwis", "openmeteo-fwi"],
        help="sources in priority order, comma separated, from "
        f"{', '.join(dg.SOURCES)} [gwis,openmeteo-fwi]",
    )
    p.add_argument("--start", help="first day YYYY-MM-DD [today, --tz]")
    p.add_argument("--days", type=int, default=8, help="days [%(default)s]")
    p.add_argument("--tz", default=dg.CHILE_TZ, help="local time zone [%(default)s]")
    p.add_argument(
        "--cache-root",
        default=str(DEFAULT_CACHE_ROOT),
        help="live cache root; <root>/<source>/cache [%(default)s]",
    )
    p.add_argument("--offline", action="store_true", help="only the cache")
    p.add_argument("--pause", type=float, default=2.0, help="s between requests")
    p.add_argument("--retries", type=int, default=2, help="network retries")
    p.add_argument(
        "--dmc-max-km", type=float, default=40.0, help="max span-station distance"
    )
    p.add_argument("--gwis-layer", default="ecmwf.fwi", help="[%(default)s]")
    p.add_argument("--gwis-res", type=float, default=0.05, help="GetMap cell [deg]")
    p.add_argument(
        "--om-snap", type=float, default=0.1, help="Open-Meteo point grid [deg]"
    )
    p.add_argument(
        "--om-spinup-days", type=int, default=30, help="FWI spin-up days (<= 92)"
    )
    p.add_argument(
        "--noon-utc",
        type=int,
        default=16,
        help="UTC hour of local-standard noon (Chile UTC-4: 16)",
    )


def _add_risk(p: argparse.ArgumentParser) -> None:
    p.add_argument(
        "--fwi-multipliers",
        help="g per EFFIS class low..very_extreme [0,0.25,0.5,1,2,3]",
    )
    p.add_argument("--dmc-multipliers", help="g per 30-30-30 count 0..3 [0,0.5,1,3]")
    p.add_argument("--line-agg", choices=rk.LINE_AGG, default="sum")
    p.add_argument("--map-date", help="GeoJSON danger/risk date [first day]")
    p.add_argument("--prefix", default="wildfire", help="output prefix")


def _add_emit(p: argparse.ArgumentParser, k_required: bool) -> None:
    p.add_argument(
        "-K",
        "--k-price",
        type=float,
        required=k_required,
        help="$/h per unit of risk (status_cost = K * R)",
    )
    p.add_argument("--block-hours", type=int, default=1, help="[%(default)s]")
    p.add_argument("--blocks", help="blocks CSV [stage,]block,hours (from day 0)")
    p.add_argument("--format", choices=("parquet", "csv"), default="parquet")
    p.add_argument("--missing", choices=em.MISSING, default="hold")
    p.add_argument("--uid-base", type=int, default=1, help="first commitment uid")
    p.add_argument(
        "--gtopt-line",
        action="append",
        help="RISK_LINE=GTOPT_LINE name map (repeat)",
    )


def build_parser() -> argparse.ArgumentParser:
    """CLI parser."""
    ap = argparse.ArgumentParser(
        prog="gtopt-wildfire",
        description=__doc__.split("\n\n", 1)[0] if __doc__ else None,
    )
    ap.add_argument("-v", "--verbose", action="store_true")
    sub = ap.add_subparsers(dest="cmd", required=True)

    s = sub.add_parser("structural", help="structural class per span")
    _add_routes(s)
    s.add_argument("-o", "--structural", required=True, help="output CSV")
    s.set_defaults(func=cmd_structural)

    d = sub.add_parser("danger", help="LIVE fire-weather danger per span and day")
    d.add_argument("--structural", required=True, help="structural CSV")
    _add_danger(d)
    d.add_argument("-o", "--danger", required=True, help="output JSON")
    d.set_defaults(func=cmd_danger)

    r = sub.add_parser("risk", help="span / line risk, tables, GeoJSON")
    r.add_argument("--structural", required=True)
    r.add_argument("--danger", required=True)
    _add_risk(r)
    r.add_argument("-o", "--out-dir", required=True)
    r.set_defaults(func=cmd_risk)

    e = sub.add_parser("emit", help="LineCommitment.status_cost schedule + JSON")
    e.add_argument("--risk", required=True, help="risk JSON of `risk`")
    e.add_argument("--prefix", default="wildfire")
    _add_emit(e, k_required=False)
    e.add_argument("-o", "--out-dir", required=True)
    e.set_defaults(func=cmd_emit)

    a = sub.add_parser("run", help="structural + danger + risk [+ emit with -K]")
    _add_routes(a)
    _add_danger(a)
    _add_risk(a)
    _add_emit(a, k_required=False)
    a.add_argument("-o", "--out-dir", required=True)
    a.set_defaults(func=cmd_run)
    return ap


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    args = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if args.verbose else logging.WARNING,
        format="%(levelname)s %(name)s: %(message)s",
    )
    return int(args.func(args))


if __name__ == "__main__":
    sys.exit(main())
