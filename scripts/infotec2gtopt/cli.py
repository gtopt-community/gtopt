# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``infotec2gtopt`` -- SEN AC network from CEN Infotécnica, AC checks.

Subcommands (each reads the previous one's output)::

    infotec2gtopt fetch   --cache-dir ~/.cache/gtopt/infotec2gtopt
    infotec2gtopt build   -o net/ [--match-case case.json]
    infotec2gtopt oppoint --network net/ --case case.json \\
                          --results case/output -o op/ --start-date 2027-01-01
    infotec2gtopt acflow  --network net/ --oppoint op/

``fetch`` is resumable (one cache file per URL) and polite (pause between
requests, retries with backoff); ``build`` fetches through the same cache
so a rerun costs no requests.  The data belong to the Coordinador
Eléctrico Nacional: keep outputs private, never commit them.
"""

from __future__ import annotations


import argparse
import logging
from collections.abc import Sequence
from datetime import date
from pathlib import Path
from typing import Any

from gtopt_shared.infotecnica import (
    INFOTECNICA_API,
    InfotecnicaClient,
    PoliteCache,
    urllib_get,
)
from gtopt_shared.check_options import parse_args_checked
from infotec2gtopt._fetch import LISTS, RawData, fetch
from infotec2gtopt._network import BuildOptions, build_network
from infotec2gtopt._quality import Policy, to_json

logger = logging.getLogger("infotec2gtopt")

USER_AGENT = "gtopt-infotec2gtopt/1.0 (+https://github.com/gtopt-community/gtopt)"
DEFAULT_CACHE = Path.home() / ".cache" / "gtopt" / "infotec2gtopt"


def _offline_get(url: str) -> bytes:
    raise OSError(f"offline: {url} is not in the cache")


def _client(a: argparse.Namespace) -> InfotecnicaClient:
    def get(url: str) -> bytes:
        return urllib_get(url, user_agent=USER_AGENT)

    cache = PoliteCache(
        Path(a.cache_dir),
        get=_offline_get if a.offline else get,
        pause=0.0 if a.offline else a.pause,
        retries=0 if a.offline else a.retries,
        backoff=a.backoff,
    )
    return InfotecnicaClient(cache, a.api)


def parse_classes(text: str | None) -> tuple[tuple[float, float], ...]:
    """``"345=1.02,154=1.01,0=1.0"`` -> ((345, 1.02), (154, 1.01), (0, 1.0))."""
    if not text:
        return ()
    out = []
    for item in text.split(","):
        k, _, v = item.partition("=")
        out.append((float(k), float(v)))
    return tuple(out)


def _targets(text: str | None) -> tuple[tuple[str, float], ...]:
    """'BUS=vm;BUS=vm' -> ((BUS, vm), ...)."""
    out = []
    for part in (text or "").split(";"):
        if part.strip():
            name, _, vm = part.rpartition("=")
            out.append((name.strip(), float(vm)))
    return tuple(out)


def _band(text: str) -> tuple[float, float]:
    lo, hi = (float(v) for v in text.split(","))
    return lo, hi


def parse_blocks(text: str | None) -> list[int] | None:
    """``"1-3,7"`` -> [1, 2, 3, 7]."""
    if not text:
        return None
    out: list[int] = []
    for item in text.split(","):
        lo, _, hi = item.partition("-")
        out.extend(range(int(lo), int(hi or lo) + 1))
    return out


def _fetch(a: argparse.Namespace) -> RawData:
    client = _client(a)
    lists = tuple(a.lists.split(",")) if getattr(a, "lists", None) else None

    def progress(name: str, done: int, total: int) -> None:
        logger.info(
            "%s: %d/%d sheets (requests %d, cache hits %d)",
            name, done, total, client.cache.requests, client.cache.hits,
        )  # fmt: skip

    raw = fetch(
        client,
        lists=lists,
        refresh=a.refresh,
        max_fichas=a.max_fichas,
        progress=progress,
    )
    logger.info(
        "fetch: %d requests, %d cache hits, %d errors",
        client.cache.requests,
        client.cache.hits,
        len(raw.errors),
    )
    return raw


def cmd_fetch(a: argparse.Namespace) -> int:
    """Fill the cache."""
    raw = _fetch(a)
    for e in raw.errors[:20]:
        logger.warning("%s", e)
    return 0


def _case_names(path: Path) -> tuple[list[str], list[str]]:
    import json  # noqa: PLC0415

    sys_ = json.loads(path.read_text(encoding="utf-8")).get("system", {})
    return (
        [str(b.get("name")) for b in sys_.get("bus_array", [])],
        [str(g.get("name")) for g in sys_.get("generator_array", [])],
    )


def cmd_build(a: argparse.Namespace) -> int:
    """Fetch (cached) and write the network files."""
    from infotec2gtopt._writer import write_all  # noqa: PLC0415

    from infotec2gtopt._repair import read_overrides  # noqa: PLC0415

    raw = _fetch(a)
    overrides = read_overrides(Path(a.overrides) if a.overrides else None)
    opts = BuildOptions(
        policy=Policy(rejected=a.rejected, unreviewed=a.unreviewed, missing=a.missing),
        as_of=date.fromisoformat(a.as_of) if a.as_of else None,
        season=a.season,
        bus_merge_tol=a.bus_merge_tol,
        shunt_mode=a.shunt_mode,
        line_reactors=a.line_reactors,
        phase_shift=a.phase_shift,
        qmin_ratio=a.qmin_ratio,
        q_defaults=a.q_defaults,
        implausible=a.implausible,
        merge_switchyards=not a.no_merge_switchyards,
        min_leg_x_pct=a.min_leg_x_pct,
        overrides=overrides,
        join_islands=not a.no_join_islands,
        island_min_score=a.island_min_score,
        level_transformers=not a.no_level_transformers,
        open_small_loops_mva=a.open_small_loops_mva,
        fix_z_base=not a.no_fix_z_base,
        single_phase_banks=not a.no_single_phase_banks,
        tap_name_substation=not a.no_tap_name_substation,
        skip_spare_shunts=not a.keep_spare_shunts,
        skip_mv_shunt_at_hv=not a.keep_mv_shunts_at_hv,
        generic_site_names=tuple(
            x.strip() for x in a.generic_site_names.split(",") if x.strip()
        ),
    )
    net = build_network(raw, opts)
    vl = tuple(float(v) for v in a.vlimits.split(",")) if a.vlimits else None
    match = _case_names(Path(a.match_case)) if a.match_case else None
    paths = write_all(
        net,
        Path(a.output),
        slack=a.slack,
        vlimits=(vl[0], vl[1]) if vl else None,
        match=match,
        overrides=overrides,
        ac_fields=a.ac_fields == "gtopt",
    )
    for k, p in paths.items():
        logger.info("%s: %s", k, p)
    return 0


def cmd_oppoint(a: argparse.Namespace) -> int:
    """Operating points of every block of a gtopt dispatch."""
    from infotec2gtopt._oppoint import DEFAULT_VSET, OpOptions, build  # noqa: PLC0415
    from infotec2gtopt._repair import read_overrides  # noqa: PLC0415

    opts = OpOptions(
        start_date=date.fromisoformat(a.start_date) if a.start_date else None,
        load_pf=a.load_pf,
        load_pf_by_class=parse_classes(a.load_pf_class),
        vset_by_class=parse_classes(a.vset_class) or DEFAULT_VSET,
        slack=a.slack,
        blocks=parse_blocks(a.blocks),
        fuzzy_min_score=a.fuzzy_min_score,
        radial_factor=a.radial_factor,
        relocate_pockets=not a.no_relocate_pockets,
        demand_weights=Path(a.demand_weights) if a.demand_weights else None,
        ac_fields=a.ac_fields == "gtopt",
        drop_buses=frozenset(
            ov.a
            for ov in read_overrides(Path(a.overrides) if a.overrides else None)
            if ov.action == "drop"
        ),
    )
    rep = build(
        Path(a.network),
        Path(a.case),
        Path(a.results),
        Path(a.output),
        opts,
        Path(a.mapping) if a.mapping else None,
    )
    logger.info(
        "oppoint: %s unit rows, %s injection rows, %d unmatched generators, "
        "%d unmatched demand buses",
        rep["rows"]["units"],
        rep["rows"]["injections"],
        len(rep["unmatched_generators"]),
        len(rep["unmatched_demand_buses"]),
    )
    return 0


def cmd_acflow(a: argparse.Namespace) -> int:
    """pandapower AC power flow of every block."""
    from infotec2gtopt._acflow import AcOptions, run  # noqa: PLC0415

    band = tuple(float(v) for v in a.oltc_band.split(","))
    opts = AcOptions(
        slack_weights=a.slack_weights,
        enforce_q_lims=a.enforce_q_lims,
        bank_mode=a.bank_mode,
        virtual_svc=a.virtual_svc,
        svc_mode=a.svc_mode,
        svc_targets=_targets(a.svc_targets),
        open_lines=tuple(
            x.strip() for x in (a.open_lines or "").split(";") if x.strip()
        ),
        bank_band=_band(a.bank_band),
        tap_mode=a.tap_mode,
        oltc_band=(band[0], band[1]),
        blocks=parse_blocks(a.blocks),
        export_dir=Path(a.export_pp) if a.export_pp else None,
        open_weak_loops=a.open_weak_loops,
    )
    summ = run(Path(a.oppoint), Path(a.network), opts)
    print(to_json({k: v for k, v in summ.items() if not k.startswith("worst")}))
    return 0


def _common(p: argparse.ArgumentParser) -> None:
    p.add_argument("--cache-dir", default=str(DEFAULT_CACHE))
    p.add_argument("--api", default=INFOTECNICA_API)
    p.add_argument("--pause", type=float, default=0.25, help="seconds between requests")
    p.add_argument("--retries", type=int, default=5)
    p.add_argument("--backoff", type=float, default=10.0)
    p.add_argument("--offline", action="store_true", help="use the cache only")
    p.add_argument(
        "--refresh",
        choices=("none", "lists", "all"),
        default="none",
        help="refetch the element lists (new installations) or everything",
    )
    p.add_argument("--max-fichas", type=int, default=None, help="quick runs")
    p.add_argument("--lists", default=None, help=f"subset of {','.join(LISTS)}")


def make_parser() -> argparse.ArgumentParser:
    """The CLI."""
    ap = argparse.ArgumentParser(
        prog="infotec2gtopt", description=__doc__.split("\n", maxsplit=1)[0]
    )
    ap.add_argument("-v", "--verbose", action="store_true")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p = sub.add_parser("fetch", help="fill the Infotécnica cache")
    _common(p)
    p.set_defaults(func=cmd_fetch)

    p = sub.add_parser("build", help="write the gtopt AC network")
    _common(p)
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--as-of", default=None, help="drop elements commissioned later")
    for st, dflt in (("rejected", "fallback"), ("unreviewed", "use")):
        p.add_argument(f"--{st}", choices=("use", "skip", "fallback"), default=dflt)
    p.add_argument("--missing", choices=("typical", "drop"), default="typical")
    p.add_argument("--season", choices=("summer", "winter", "min"), default="summer")
    p.add_argument("--bus-merge-tol", type=float, default=0.07)
    p.add_argument(
        "--min-leg-x-pct",
        type=float,
        default=0.5,
        help="least reactance of a 3-winding star leg [%% on its base]",
    )
    p.add_argument(
        "--no-merge-switchyards",
        action="store_true",
        help="keep a plant HV bus that only transformers reach separate "
        "from the same-named substation with the lines",
    )
    p.add_argument(
        "--overrides",
        default=None,
        help="CSV of manual repairs (merge, tie, map_bus, map_unit, drop); "
        "see infotec2gtopt/templates/overrides.csv",
    )
    p.add_argument("--no-join-islands", action="store_true")
    p.add_argument(
        "--island-min-score",
        type=float,
        default=0.85,
        help="least substation-name score to join an island (0..1)",
    )
    p.add_argument("--no-level-transformers", action="store_true")
    p.add_argument(
        "--open-small-loops-mva",
        type=float,
        default=1.0,
        help="open a transformer rated below this [MVA] that closes a loop "
        "(a station-service unit meshing a plant with a substation); 0 = keep",
    )
    p.add_argument(
        "--no-fix-z-base",
        action="store_true",
        help="keep a transformer impedance base that puts the impedance on "
        "the rating beyond 100 %% (a kVA / MVA slip); default: use the rating",
    )
    p.add_argument(
        "--no-tap-name-substation",
        action="store_true",
        help="keep a line-end tap with no tap record as its own bus instead "
        "of the substation named TAP OFF <name> (circuit suffix dropped)",
    )
    p.add_argument(
        "--no-single-phase-banks",
        action="store_true",
        help="take a shunt sheet rated '(Unidad Monofasica)' as the whole "
        "bank (default: 3x, a three-phase bank of single-phase units)",
    )
    p.add_argument(
        "--keep-spare-shunts",
        action="store_true",
        help="model spare shunt units (K7Z-R, KZR-1, R-R1, RESERVA) too",
    )
    p.add_argument(
        "--keep-mv-shunts-at-hv",
        action="store_true",
        help="keep a shunt below 36 kV whose site has no bus at its voltage "
        "on the site's >= 220 kV bus (default: leave out, an SVC branch)",
    )
    p.add_argument(
        "--generic-site-names",
        default="TAP,TAP OFF",
        help="substation names matched only exactly, never as the prefix of "
        "a longer line-end name (comma list; empty = prefix-match all)",
    )
    p.add_argument("--shunt-mode", choices=("fixed", "switched"), default="fixed")
    p.add_argument("--line-reactors", choices=("elements", "ficha"), default="elements")
    p.add_argument("--phase-shift", choices=("none", "vector-group"), default="none")
    p.add_argument("--qmin-ratio", type=float, default=0.5)
    p.add_argument(
        "--q-defaults",
        choices=("ntsycs", "legacy"),
        default="ntsycs",
        help="Q capability where the sheet gives none: NTSyCS minimum "
        "(Art. 3-7 pf 0.92 synchronous, Art. 3-9 pf 0.95 at 95%% Pnom for "
        "wind/PV/BESS) or legacy (Smax and power factor only)",
    )
    p.add_argument("--implausible", choices=("typical", "keep"), default="typical")
    p.add_argument("--slack", default=None, help="reference unit (name)")
    p.add_argument("--vlimits", default=None, help="e.g. 0.95,1.05 on every bus")
    p.add_argument(
        "--ac-fields",
        choices=("extras", "gtopt"),
        default="extras",
        help="gtopt: write Line.shunt_q/smax, Generator.smax/vmin_pu/vmax_pu "
        "and switched shunts as capacitor_array (needs a gtopt with the "
        "feat/ac-transmission fields); extras: lump line charging into "
        "Bus.shunt_q (any gtopt)",
    )
    p.add_argument("--match-case", default=None, help="gtopt JSON to match names")
    p.set_defaults(func=cmd_build)

    p = sub.add_parser("oppoint", help="per-block operating points of a dispatch")
    p.add_argument("--network", required=True, help="build output directory")
    p.add_argument("--case", required=True, help="gtopt planning JSON")
    p.add_argument("--results", required=True, help="gtopt output directory")
    p.add_argument("--mapping", default=None, help="edited mapping CSV")
    p.add_argument("--overrides", default=None, help="drop rows (see build)")
    p.add_argument(
        "--ac-fields",
        choices=("extras", "gtopt"),
        default="extras",
        help="gtopt: also write Generator.vset and Demand.qload for the case "
        "(ac_fields/; needs the feat/ac-transmission fields)",
    )
    p.add_argument(
        "--fuzzy-min-score",
        type=float,
        default=0.9,
        help="least name score to place an unmapped case bus (0 = off)",
    )
    p.add_argument(
        "--radial-factor",
        type=float,
        default=1.5,
        help="move the injections of a bus (or pocket) whose branch ratings "
        "are below its peak |P| / this to the branch's other end (0 = off)",
    )
    p.add_argument(
        "--no-relocate-pockets",
        action="store_true",
        help="relocate single buses only, not pockets behind a bridge",
    )
    p.add_argument(
        "--demand-weights",
        default=None,
        help="CSV bus,block,mw of measured withdrawals per network bus: "
        "spread each case bus's demand over its nearest measured buses",
    )
    p.add_argument("-o", "--output", required=True)
    p.add_argument("--start-date", default=None, help="date of the first block")
    p.add_argument("--load-pf", type=float, default=0.98)
    p.add_argument("--load-pf-class", default=None, help="e.g. 220=0.99,0=0.97")
    p.add_argument("--vset-class", default=None, help="e.g. 345=1.02,154=1.01,0=1.0")
    p.add_argument("--slack", default=None)
    p.add_argument("--blocks", default=None, help="block uids (quick runs)")
    p.set_defaults(func=cmd_oppoint)

    p = sub.add_parser("acflow", help="pandapower AC power flow of every block")
    p.add_argument("--network", required=True)
    p.add_argument("--oppoint", required=True)
    p.add_argument("--slack-weights", choices=("headroom", "pmax"), default="headroom")
    p.add_argument(
        "--bank-mode",
        choices=("discrete", "continuous"),
        default="discrete",
        help="switched reactor / capacitor banks: switched whole to a "
        "fixed point before the Q limits (discrete) or regulating like a "
        "reactive unit (continuous)",
    )
    p.add_argument(
        "--svc-mode",
        choices=("collapse", "band", "targets"),
        default="collapse",
        help="collapse: virtual SVCs only for a block that fails; band: "
        "also in every converged block, at the buses outside the NTSyCS "
        "Art. 5-19 Estado Normal band (their Q is the static requirement); "
        "targets: only at the --svc-targets buses, held at their |V|",
    )
    p.add_argument(
        "--svc-targets",
        default=None,
        help="'BUS=vm;BUS=vm' control buses of --svc-mode targets "
        "(e.g. 'KIMAL 500=1.0;PUERTO MONTT 220=1.0')",
    )
    p.add_argument(
        "--open-lines",
        default=None,
        help="';'-separated line / transformer names out of service in every "
        "block (an operating-measure scenario, e.g. 'LOS CHANGOS - KIMAL "
        "500KV C1')",
    )
    p.add_argument(
        "--virtual-svc",
        type=int,
        default=0,
        metavar="N",
        help="a block that fails gets up to N virtual SVCs at its weakest "
        "buses; their Q (ac_virtual_svc.parquet) is its reactive deficit",
    )
    p.add_argument(
        "--bank-band",
        default="0.95,1.05",
        help="|V| band of the bank switching [p.u.] (lo,hi)",
    )
    p.add_argument(
        "--no-enforce-q-lims",
        dest="enforce_q_lims",
        action="store_false",
        help="keep every PV unit PV past its Q limits (diagnosis); the "
        "default turns it PQ at the limit and counts the hits",
    )
    p.add_argument("--tap-mode", choices=("central", "oltc"), default="central")
    p.add_argument(
        "--open-weak-loops",
        type=float,
        default=200.0,
        help="on failure, open loop-closing transformers a DC flow loads "
        "beyond this %% and retry (0 = off)",
    )
    p.add_argument("--oltc-band", default="0.98,1.02")
    p.add_argument("--blocks", default=None)
    p.add_argument("--export-pp", default=None, help="write pandapower nets here")
    p.set_defaults(func=cmd_acflow)
    return ap


def main(argv: Sequence[str] | None = None) -> int:
    """Entry point."""
    a = parse_args_checked(make_parser(), argv)
    logging.basicConfig(
        level=logging.DEBUG if a.verbose else logging.INFO,
        format="%(levelname)s %(name)s: %(message)s",
    )
    rc: Any = a.func(a)
    return int(rc)
