# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``gtopt-rm-mapping``: check the PLAINTEXT mapping of a reserve market.

The confidential part of a reserve auction is the bidders' raw offers
(prices and quantities), sealed and opened only inside gtopt.  Everything
else is a plaintext mapping that this tool checks without ever reading an
offer:

- configurations (``market_id`` -> configuration -> generator / provision,
  technology, status), participants -> business groups, services
  (``market_id`` -> service), theta per technology and service, market
  blocks <-> clock hours, capacity flags;
- coverage against the case: generators and provisions that exist,
  provisions of the case that no configuration offers.

It refuses sealed (``*.gtseal``) files and never opens the raw offer
table nor any offer table.  ``template`` prints a configuration skeleton
(one per generator with a reserve provision) to start a mapping from.
See docs/security/encrypted-inputs.md ("Raw offers and the plaintext
mapping").
"""

from __future__ import annotations

import argparse
import json
import sys
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.case_files import load_case_planning
from gtopt_shared.committed_csv import open_csv_text, resolve_csv_path
from gtopt_shared.check_options import parse_args_checked

SEALED_SUFFIX = ".gtseal"
CEN_BLOCKS = [
    ("B1", 0, 6),
    ("B2", 6, 10),
    ("B3", 10, 17),
    ("B4", 17, 21),
    ("B5", 21, 24),
]
STATUSES = ("in_force", "testing", "unavailable", "not_in_force")
# Plaintext mapping tables a market may name; offer tables are never read.
MAPPING_TABLES = {
    "participant_table": "participant_array",
    "configuration_table": "configuration_array",
    "theta_table": "theta_array",
    "capacity_table": "capacity_array",
}


class MappingError(Exception):
    """The mapping cannot be checked (e.g. a sealed file was given)."""


@dataclass
class Report:
    """Problems (errors) and notes (coverage) of one check."""

    errors: list[str] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)

    def ok(self) -> bool:
        return not self.errors


def _refuse_sealed(path: Path) -> None:
    if path.name.endswith(SEALED_SUFFIX):
        raise MappingError(
            f"{path}: sealed files are opened only by gtopt (C++); Python "
            "tools check the plaintext mapping"
        )


def _read_table(input_dir: Path, name: str) -> list[dict[str, Any]]:
    """Rows of a plaintext mapping table ``ReserveMarket/<name>``."""
    base = input_dir / "ReserveMarket" / name
    for ext in (".parquet", ".csv"):
        sealed = base.with_name(base.name + ext + SEALED_SUFFIX)
        if sealed.exists():
            _refuse_sealed(sealed)
    pq_path = base.with_name(base.name + ".parquet")
    if pq_path.exists():
        import pyarrow.parquet as pq  # noqa: PLC0415 -- heavy, optional

        return list(pq.read_table(pq_path).to_pylist())
    csv_path = resolve_csv_path(base.with_name(base.name + ".csv"))
    if csv_path.exists():
        import csv  # noqa: PLC0415

        with open_csv_text(csv_path) as fh:
            return list(csv.DictReader(fh))
    raise MappingError(f"mapping table '{name}' not found under {base.parent}")


def _blocks(market: dict[str, Any]) -> list[tuple[str, float, float]]:
    if market.get("rules") == "cen":
        return [(n, float(lo), float(hi)) for n, lo, hi in CEN_BLOCKS]
    rows = market.get("block_array") or [{"name": "ALL"}]
    return [
        (b["name"], float(b.get("start_hour", 0.0)), float(b.get("end_hour", 24.0)))
        for b in rows
    ]


def _ids(rows: list[dict[str, Any]], key: str = "name") -> set[str]:
    return {str(r[key]) for r in rows if key in r}


def _ref(value: Any) -> str:
    return str(value)


def load_market(market: dict[str, Any], input_dir: Path) -> dict[str, Any]:
    """The market with its plaintext mapping tables merged in."""
    m = dict(market)
    for table, array in MAPPING_TABLES.items():
        if m.get(table):
            m[array] = list(m.get(array, [])) + _read_table(input_dir, m[table])
    return m


def check_market(market: dict[str, Any], system: dict[str, Any]) -> Report:
    """Check one market's mapping against the case ``system``."""
    rep = Report()
    name = market.get("name", "?")

    def err(msg: str) -> None:
        rep.errors.append(f"ReserveMarket '{name}': {msg}")

    def note(msg: str) -> None:
        rep.notes.append(f"ReserveMarket '{name}': {msg}")

    services = market.get("service_array", [])
    configs = market.get("configuration_array", [])
    participants = market.get("participant_array", [])
    if not services:
        err("no service_array")
    # market ids are unique (names stand in when unset)
    for what, rows in (("service", services), ("configuration", configs)):
        seen: set[str] = set()
        for r in rows:
            mid = str(r.get("market_id") or r.get("name"))
            if mid in seen:
                err(f"{what} market_id '{mid}' is used twice")
            seen.add(mid)
    svc_names = _ids(services)
    part_names = _ids(participants)
    for p in participants:
        if not p.get("group"):
            err(f"participant '{p.get('name')}' has no group")
    gens = {_ref(g.get("name")) for g in system.get("generator_array", [])}
    gens |= {_ref(g.get("uid")) for g in system.get("generator_array", [])}
    provisions = system.get("reserve_provision_array", [])
    gens |= {_ref(p.get("generator")) for p in provisions if "generator" in p}
    prov_ids = {_ref(p.get("name")) for p in provisions}
    prov_ids |= {_ref(p.get("uid")) for p in provisions}
    techs: set[str] = set()
    offered_gens: set[str] = set()
    for c in configs:
        cname = c.get("name")
        if c.get("participant") not in part_names:
            err(
                f"configuration '{cname}': unknown participant '{c.get('participant')}'"
            )
        if _ref(c.get("generator")) not in gens:
            err(f"configuration '{cname}': unknown generator '{c.get('generator')}'")
        offered_gens.add(_ref(c.get("generator")))
        if c.get("reserve_provision") is not None and (
            _ref(c["reserve_provision"]) not in prov_ids
        ):
            err(
                f"configuration '{cname}': unknown reserve_provision "
                f"'{c['reserve_provision']}'"
            )
        if c.get("status", "in_force") not in STATUSES:
            err(f"configuration '{cname}': status '{c.get('status')}'")
        if not c.get("technology"):
            err(f"configuration '{cname}': no technology")
        techs.add(str(c.get("technology")))
    theta = {
        (t.get("technology"), t.get("service")) for t in market.get("theta_array", [])
    }
    for t in sorted(techs):
        for s in sorted(svc_names):
            if (t, s) not in theta:
                err(f"no theta for technology '{t}', service '{s}'")
    # blocks tile the day once
    blocks = sorted(_blocks(market), key=lambda b: b[1])
    edge = 0.0
    for bname, lo, hi in blocks:
        if lo != edge or hi <= lo:
            err(f"blocks do not tile 0-24 h at block '{bname}'")
            break
        edge = hi
    else:
        if edge != 24.0:
            err("blocks do not reach 24 h")
    # capacity rows (the computed availability Ō) refer to known pairs
    cfg_names = _ids(configs)
    for cap in market.get("capacity_array", []):
        pair = f"{cap.get('configuration')}/{cap.get('service')}"
        if (
            cap.get("configuration") not in cfg_names
            or cap.get("service") not in svc_names
        ):
            err(f"capacity row {pair}: unknown configuration or service")
        if market.get("raw_offer_table") and float(cap.get("max_mw") or 0.0) == 0.0:
            note(
                f"capacity row {pair} has max_mw 0: price-only raw offers of "
                "that pair have no availability (discarded) unless "
                "reserve_market_options.offer_quantity_source = 'offer'"
            )
    if market.get("offer_array") or market.get("offer_table"):
        if market.get("raw_offer_table"):
            err("raw_offer_table and offer_array / offer_table are exclusive")
    # coverage: provisions of the case nobody offers
    for p in provisions:
        if _ref(p.get("generator")) not in offered_gens:
            note(
                f"reserve provision '{p.get('name')}' (generator "
                f"'{p.get('generator')}') has no configuration: it can serve "
                "only as a non-bidder"
            )
    return rep


def check_case(case: Path, input_dir: Path | None = None) -> Report:
    """Check every market of a planning file (plaintext only)."""
    _refuse_sealed(case)
    planning = load_case_planning(case)
    system = planning.get("system", {})
    opts = planning.get("options", {})
    root = input_dir or (case.parent / opts.get("input_directory", "."))
    rep = Report()
    markets = system.get("reserve_market_array", [])
    if not markets:
        rep.notes.append(f"{case}: no reserve_market_array")
    for market in markets:
        sub = check_market(load_market(market, root), system)
        rep.errors += sub.errors
        rep.notes += sub.notes
    return rep


def template(case: Path, market_name: str) -> list[dict[str, Any]]:
    """Configuration skeleton: one row per provision's generator."""
    _refuse_sealed(case)
    system = load_case_planning(case).get("system", {})
    seen: set[str] = set()
    rows = []
    for p in system.get("reserve_provision_array", []):
        gen = _ref(p.get("generator"))
        if gen in seen:
            continue
        seen.add(gen)
        rows.append(
            {
                "name": f"{market_name}_{gen}",
                "market_id": gen,
                "participant": "TODO",
                "generator": p.get("generator"),
                "technology": "TODO",
            }
        )
    return rows


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(
        prog="gtopt-rm-mapping", description=__doc__.splitlines()[0]
    )
    sub = ap.add_subparsers(dest="cmd", required=True)
    c = sub.add_parser("check", help="check the plaintext mapping of a case")
    c.add_argument("case", type=Path)
    c.add_argument("--input-directory", type=Path)
    c.add_argument("--json", action="store_true", help="print a JSON report")
    t = sub.add_parser("template", help="print a configuration_array skeleton")
    t.add_argument("case", type=Path)
    t.add_argument("--market", default="mk")
    args = parse_args_checked(ap, argv)
    try:
        if args.cmd == "template":
            print(
                json.dumps(
                    {"configuration_array": template(args.case, args.market)}, indent=2
                )
            )
            return 0
        rep = check_case(args.case, args.input_directory)
    except (MappingError, OSError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps({"errors": rep.errors, "notes": rep.notes}, indent=2))
    else:
        for e in rep.errors:
            print("ERROR:", e)
        for n in rep.notes:
            print("note:", n)
        print("OK" if rep.ok() else f"{len(rep.errors)} error(s)")
    return 0 if rep.ok() else 1
