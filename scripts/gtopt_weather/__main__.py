# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt_weather``: consistent weather scenarios for transmission and
distribution studies.

Subcommands::

    build     locations + weather years -> hourly table, block schedules
              (GeneratorProfile PV / rooftop, Weather/temperature, ...)
              and weather_manifest.json
    check     are two builds (and a planning) on the same realisations?
    validate  hold-out check of the ERA5 bias correction vs Explorador Solar

See ``docs/scripts/gtopt_weather.md``.
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import sys
from collections.abc import Sequence
from datetime import date
from pathlib import Path
from typing import Any

from dlr2gtopt import _typical as dty
from gtopt_shared import explorador_solar as es
from gtopt_shared import weather_source as ws
from gtopt_shared.check_options import parse_args_checked
from gtopt_weather import _build as bld
from gtopt_weather import _cache
from gtopt_weather import _emit
from gtopt_weather import _manifest as mf
from gtopt_weather import _pv
from gtopt_weather import _report
from gtopt_weather._biascorr import BiasError
from gtopt_weather._locations import LocationError, read_locations

logger = logging.getLogger("gtopt_weather")


def _years(text: str) -> list[int]:
    out = ws.parse_years(text)
    if not out:
        raise argparse.ArgumentTypeError(f"no years in {text!r}")
    return out


def _record(text: str) -> tuple[int, int]:
    a, _, b = text.partition("-")
    try:
        return int(a), int(b or a)
    except ValueError:
        raise argparse.ArgumentTypeError(
            f"record must be FIRST-LAST, got {text!r}"
        ) from None


def _source_args(p: argparse.ArgumentParser) -> None:
    g = p.add_argument_group("sources")
    g.add_argument(
        "--source",
        choices=bld.MODES,
        default="era5-bc",
        help="era5-bc (default): ERA5 quantile-mapped onto Explorador Solar; "
        "era5: raw; explorador-solar: the 2004-2016 series only",
    )
    g.add_argument(
        "--era5-model",
        default="era5",
        help="Open-Meteo archive model (era5, era5_land, era5_seamless)",
    )
    g.add_argument(
        "--overlap-years",
        type=_years,
        default=None,
        help="bias-correction fit years (default 2004-2016)",
    )
    g.add_argument(
        "--explorador-solar-profile",
        choices=es.PROFILES,
        default=None,
        help="Explorador Solar download-profile declaration (the site requires it; no default)",
    )
    g.add_argument(
        "--explorador-solar-profile-other",
        default=None,
        help="text for the profile 'Otro'",
    )
    g.add_argument(
        "--api-key", default=None, help="Open-Meteo customer API key (commercial use)"
    )
    g.add_argument("--base-url", default=None, help="own Open-Meteo archive server")
    g.add_argument(
        "--utc-offset",
        type=float,
        default=-4.0,
        help="fixed local calendar offset [h] (default -4)",
    )
    g.add_argument("--quantiles", type=int, default=51)
    g.add_argument(
        "--hour-window",
        type=int,
        default=0,
        help="pool local hours h +- W in the QM fit",
    )
    g.add_argument(
        "--cache-dir",
        type=Path,
        default=None,
        help="raw-download root (default $GTOPT_WEATHER_DIR, else "
        "~/data/fuentes/clima when it exists, else ~/.cache/gtopt/weather)",
    )
    g.add_argument("--pause", type=float, default=3.0, help="seconds between requests")
    g.add_argument("--pv-model", choices=_pv.PV_MODELS, default="auto")


def _config(a: argparse.Namespace) -> bld.SourceConfig:
    return bld.SourceConfig(
        mode=a.source,
        era5_model=a.era5_model,
        overlap_years=tuple(a.overlap_years)
        if a.overlap_years
        else bld.SourceConfig().overlap_years,
        solar_profile=a.explorador_solar_profile,
        solar_profile_other=a.explorador_solar_profile_other,
        api_key=a.api_key,
        base_url=a.base_url,
        utc_offset=a.utc_offset,
        n_q=a.quantiles,
        window=a.hour_window,
    )


def config_from_manifest(m: mf.Manifest, a: argparse.Namespace) -> bld.SourceConfig:
    """The source configuration a manifest was built with (the profile
    and key come from the command line; they are not part of the
    realisation)."""
    src, bcd = m.sources, m.bias_correction
    era5 = src.get("era5", {})
    return bld.SourceConfig(
        mode=str(src.get("mode", "era5-bc")),
        era5_model=str(era5.get("model", "era5")),
        overlap_years=tuple(
            bcd.get("overlap_years") or bld.SourceConfig().overlap_years
        ),
        solar_profile=a.explorador_solar_profile,
        solar_profile_other=a.explorador_solar_profile_other,
        api_key=a.api_key,
        base_url=a.base_url,
        utc_offset=float(m.calendar.get("utc_offset", -4.0)),
        n_q=int(bcd.get("quantiles") or 51),
        window=int(bcd.get("hour_window") or 0),
        bc_fields=tuple(bcd.get("fields") or ("temperature", "ghi")),
    )


def _scenarios(a: argparse.Namespace) -> list[mf.WeatherScenario]:
    monthly = mf.read_monthly_delta(a.warming_monthly) if a.warming_monthly else None
    warming = mf.parse_warming(a.warming, monthly)
    record = a.record or (1940, date.today().year - 1)
    if a.scenarios:
        return mf.scenarios_from_table(
            a.scenarios, record, policy=a.hydrology_policy, warming=warming
        )
    if a.first_hydrology_year is not None:
        if not a.planning:
            raise mf.ManifestError("--first-hydrology-year needs --planning")
        planning = json.loads(a.planning.read_text(encoding="utf-8"))
        return mf.scenarios_from_planning(
            planning,
            a.first_hydrology_year,
            record,
            policy=a.hydrology_policy,
            warming=warming,
        )
    if a.weather_years:
        return mf.scenarios_from_years(a.weather_years, warming=warming)
    raise mf.ManifestError(
        "give the scenarios: --weather-years, --scenarios CSV, --planning with "
        "--first-hydrology-year, or --from-manifest"
    )


def _specs(a: argparse.Namespace) -> tuple[list[dty.BlockSpec], _emit.StageCalendar]:
    stages, cal = _emit.monthly_stages(a.first_month, a.stages, a.start_year)
    kind, _, arg = a.layout.partition(":")
    if kind == "month-bands":
        return dty.blocks_from_bands(stages, dty.parse_bands(arg or "1-24")), cal
    if kind == "chronological":
        return dty.blocks_chronological(stages, int(arg or 1)), cal
    if kind == "block-map":
        sob = None
        if a.planning:
            sob = dty.stage_of_block_from_planning(
                json.loads(a.planning.read_text(encoding="utf-8"))
            )
        return dty.blocks_from_map(dty.read_frame(Path(arg)), sob), cal
    raise mf.ManifestError(
        f"layout {a.layout!r}: use month-bands:<bands>, chronological:<hours> or block-map:<csv>"
    )


def cmd_build(a: argparse.Namespace) -> int:
    """``build``."""
    locations = read_locations(a.locations)
    if a.from_manifest:
        base = mf.read_manifest(a.from_manifest)
        scenarios = list(base.scenarios)
        cfg = config_from_manifest(base, a)
    else:
        scenarios = _scenarios(a)
        cfg = _config(a)
    mf.check_scenarios(scenarios)
    cache = _cache.WeatherCache(a.cache_dir or _cache.weather_root(), pause=a.pause)
    wset = bld.build_weather(
        cache,
        locations,
        scenarios,
        cfg,
        pv_model=a.pv_model,
        warming_year=a.start_year,
        keep_raw=a.keep_raw,
    )
    out: Path = a.output
    manifest = mf.Manifest(
        scenarios,
        [x.as_dict() for x in locations],
        cfg.sources_dict(),
        cfg.bc_dict(),
        {"utc_offset": cfg.utc_offset, "local_year": "8760 h, 29 February dropped"},
    )
    hourly = _emit.write_hourly(wset, out / "hourly" / "weather_hourly", a.format)
    manifest.add_output(hourly, out, "hourly")
    specs, cal = _specs(a)
    for path, kind in _emit.write_schedules(
        wset,
        specs,
        out,
        calendar=cal,
        utc_offset=cfg.utc_offset,
        fmt=a.format,
        hdh_base=a.hdh_base,
        cdh_base=a.cdh_base,
    ):
        manifest.add_output(path, out, kind)
    if wset.tables:
        from gtopt_weather import _biascorr as bc  # pylint: disable=import-outside-toplevel

        p = out / "bias_correction.json"
        p.write_text(
            json.dumps(
                {
                    n: {f: bc.table_to_dict(t) for f, t in per.items()}
                    for n, per in wset.tables.items()
                }
            ),
            encoding="utf-8",
        )
        manifest.add_output(p, out, "bias_correction")
    prov = out / "build_provenance.json"
    prov.write_text(
        json.dumps(wset.provenance, indent=2, default=str) + "\n", encoding="utf-8"
    )
    path = manifest.write(out)
    print(
        f"{path}  manifest_id {manifest.manifest_id[:12]}  "
        f"scenarios {len(scenarios)}  locations {len(locations)}"
    )
    return 0


def cmd_check(a: argparse.Namespace) -> int:
    """``check``: exit 1 on any inconsistency."""
    ms = [mf.read_manifest(p) for p in a.manifests]
    problems: list[str] = []
    for m, p in zip(ms, a.manifests):
        if a.outputs:
            root = p if p.is_dir() else p.parent
            problems += [f"{p}: {x}" for x in mf.verify_outputs(m, root)]
    for m in ms[1:]:
        problems += mf.compare_manifests(ms[0], m)
    if a.planning:
        planning = json.loads(a.planning.read_text(encoding="utf-8"))
        problems += [f"planning: {x}" for x in mf.check_planning(planning, ms[0])]
    for x in problems:
        print(x)
    if not problems:
        print(f"consistent: manifest_id {ms[0].manifest_id[:12]}")
    return 1 if problems else 0


def cmd_validate(a: argparse.Namespace) -> int:
    """``validate``: hold-out table (CSV) and annual summary (JSON)."""
    locations = read_locations(a.locations)
    cfg = _config(a)
    if cfg.mode != "era5-bc":
        raise bld.BuildError("validate needs --source era5-bc")
    cfg.validate([])
    cache = _cache.WeatherCache(a.cache_dir or _cache.weather_root(), pause=a.pause)
    era5 = bld.fetch_era5(cache, locations, cfg.overlap_years, cfg)
    solar = bld.fetch_solar(cache, locations, cfg)
    rows = _report.holdout_report(era5, solar, locations, cfg, a.holdout, a.pv_model)
    a.output.mkdir(parents=True, exist_ok=True)
    with (a.output / "validation_monthly.csv").open(
        "w", newline="", encoding="utf-8"
    ) as fh:
        w = csv.DictWriter(fh, fieldnames=list(rows[0]))
        w.writeheader()
        w.writerows(rows)
    summary = _report.annual_summary(rows)
    (a.output / "validation_summary.json").write_text(
        json.dumps(summary, indent=2) + "\n", encoding="utf-8"
    )
    for r in summary:
        print(
            f"{r['location']:<20} {r['variant']:<11} GHI {r['ghi_mean']:7.1f} "
            f"CF {r['pv_cf']:.3f} (MAE {r['cf_mae_vs_explorador']:.3f}) "
            f"T p01 {r['t_p01']:6.1f} p99 {r['t_p99']:6.1f}"
        )
    return 0


def build_parser() -> argparse.ArgumentParser:
    """The argument parser."""
    p = argparse.ArgumentParser(
        prog="gtopt_weather",
        description=__doc__,
        formatter_class=argparse.RawDescriptionHelpFormatter,
    )
    p.add_argument("-v", "--verbose", action="store_true")
    sub = p.add_subparsers(dest="cmd", required=True)

    b = sub.add_parser("build", help="build a weather-scenario set")
    b.add_argument(
        "--locations",
        type=Path,
        required=True,
        help="CSV / JSON of name, lat, lon, role[, uid, element, PV overrides]",
    )
    sc = b.add_argument_group("scenarios")
    sc.add_argument(
        "--weather-years",
        type=_years,
        default=None,
        help="one scenario per year (e.g. 1991-2020 or 2007,2010)",
    )
    sc.add_argument(
        "--scenarios",
        type=Path,
        default=None,
        help="CSV uid, hydrology_year|weather_year[, probability, name]",
    )
    sc.add_argument(
        "--planning",
        type=Path,
        default=None,
        help="gtopt planning JSON (scenarios with --first-hydrology-year; stages for a block map)",
    )
    sc.add_argument(
        "--first-hydrology-year",
        type=int,
        default=None,
        help="calendar year of hydrology index 0 (PLP)",
    )
    sc.add_argument(
        "--record",
        type=_record,
        default=None,
        help="weather record FIRST-LAST for the hydrology mapping (default 1940-last year)",
    )
    sc.add_argument(
        "--hydrology-policy", choices=mf.HYDRO_POLICIES, default="same-year"
    )
    sc.add_argument(
        "--warming",
        default="none",
        help="none | delta:<C> | linear:<C per decade>@<base year>[+<C>]",
    )
    sc.add_argument(
        "--warming-monthly",
        type=Path,
        default=None,
        help="CSV month, delta_c added to the warming (e.g. a CMIP6 delta)",
    )
    sc.add_argument(
        "--from-manifest",
        type=Path,
        default=None,
        help="reuse the scenarios and sources of another build "
        "(e.g. the transmission manifest for a VAD build)",
    )
    _source_args(b)
    o = b.add_argument_group("output")
    o.add_argument(
        "--layout",
        default="month-bands:1-24",
        help="month-bands:<bands> | chronological:<hours> | block-map:<csv>",
    )
    o.add_argument("--first-month", type=int, default=1)
    o.add_argument("--stages", type=int, default=12)
    o.add_argument(
        "--start-year",
        type=int,
        default=date.today().year,
        help="calendar year of the first stage (warming)",
    )
    o.add_argument("--hdh-base", type=float, default=15.0)
    o.add_argument("--cdh-base", type=float, default=22.0)
    o.add_argument("--format", choices=_emit.FORMATS, default="parquet")
    o.add_argument(
        "--keep-raw",
        action="store_true",
        help="also write the uncorrected temperature and GHI",
    )
    o.add_argument("-o", "--output", type=Path, required=True)
    b.set_defaults(func=cmd_build)

    c = sub.add_parser(
        "check", help="check that builds share their weather realisations"
    )
    c.add_argument("manifests", type=Path, nargs="+")
    c.add_argument(
        "--planning",
        type=Path,
        default=None,
        help="also check the planning's scenarios / probabilities",
    )
    c.add_argument(
        "--outputs", action="store_true", help="verify the recorded output hashes"
    )
    c.set_defaults(func=cmd_check)

    v = sub.add_parser("validate", help="hold-out validation of the bias correction")
    v.add_argument("--locations", type=Path, required=True)
    v.add_argument(
        "--holdout",
        type=_years,
        required=True,
        help="overlap years left out of the fit",
    )
    _source_args(v)
    v.add_argument("-o", "--output", type=Path, required=True)
    v.set_defaults(func=cmd_validate)
    return p


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    a = parse_args_checked(build_parser(), argv)
    logging.basicConfig(
        level=logging.INFO if a.verbose else logging.WARNING,
        format="%(levelname)s %(message)s",
    )
    try:
        rc: Any = a.func(a)
    except (
        mf.ManifestError,
        bld.BuildError,
        BiasError,
        LocationError,
        ws.WeatherSourceError,
    ) as e:
        print(f"gtopt_weather: error: {e}", file=sys.stderr)
        return 2
    return int(rc)


if __name__ == "__main__":
    sys.exit(main())
