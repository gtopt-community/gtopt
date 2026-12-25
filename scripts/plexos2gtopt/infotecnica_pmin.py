# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Machine minimums from CEN Infotécnica → ``--commitment-pmin-table`` CSV.

For each PLEXOS generator (a central), read the technical sheets of its
generating units from the public Infotécnica API
(``https://api-infotecnica.coordinador.cl``):

* ``/v1/unidades-generadoras/<id>/fichas-tecnicas/turbinas-hidraulicas/``
  → ``13.1.9 Caudal mínimo de turbinación`` and ``13.1.8 Caudal máximo de
  turbinación`` [m3/s], ``11.1.36 Potencia nominal de la turbina
  hidráulica`` [MW];
* ``/v1/unidades-generadoras/<id>/fichas-tecnicas/general/`` →
  ``11.1.7 Potencia mínima técnica`` [MW] (and ``11.1.4 Potencia máxima
  bruta`` as the nominal power fallback).

Source priority per generator:

1. a minimum documented and accepted by the CEN (MT report, acceptance
   letter): ``--documented`` CSV (``unit, pmin_mw, source, url``; default
   the shipped ``data/commitment_pmin_documented.csv``, ``none`` disables);
2. Infotécnica ``11.1.7 Potencia mínima técnica`` (:func:`machine_min`);
3. last resort, the turbine estimate: ``Qmin × production factor`` of the
   unit's turbine in the case (MW per m3/s), else ``Pnom × Qmin / Qmax``
   (not when Qmin is missing / not a number or ``Qmin >= Qmax``, a data
   error).  It failed often against the documents (PALMUCHO's Qmin is the
   Ralco ecological flow; Pelton units run far below it).

"Mínimo técnico acorde a normativa ambiental" is NEVER used: it is an
environmental operating rule, not a commitment minimum.  Per central the
minimum is the smallest positive machine minimum (a central is ON with one
machine at its minimum); 0 when every machine reports 0.

Names: Infotécnica central names (``HP ABANICO``, ``HE RAPEL``, ``PFV
ALMEYDA``) and PLEXOS generators (``ABANICO``, ``ALMEYDA_FV``) are matched
after :func:`normalize_name` (accents, technology prefixes / suffixes,
separators); ``--name-map`` (CSV ``generator, central[, units]``) overrides
it, e.g. a PLEXOS generator that is a subset of a central's units.
Unmatched generators are reported.

Requests use a generic User-Agent, at least 0.5 s apart, and every raw
response is cached under ``--cache-dir`` (``u<id>.json`` general,
``turb_u<id>.json`` turbine; keep it under ``~/data/fuentes/
cen_infotecnica/<dated dir>``, never in a repository).  CEN public data:
cite the API URL with the derived table.

Usage::

    python -m plexos2gtopt.infotecnica_pmin --planning case/DATOS.json \\
        --cache-dir ~/data/fuentes/cen_infotecnica/api_2026-12-19_unit_pmin \\
        -o commitment_pmin.csv
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import re
import sys
import time
import unicodedata
import urllib.error
import urllib.request
from collections.abc import Callable, Iterable, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from ._commitment_pmin import (
    DEFAULT_DOCUMENTED,
    DEFAULT_TECHNOLOGIES,
    TABLE_COLUMNS,
    PminEntry,
    fill_eligible,
    parse_technologies,
    inertia_sscc_providers,
    read_documented_pmin,
)

logger = logging.getLogger(__name__)

API_ROOT = "https://api-infotecnica.coordinador.cl/v1"
USER_AGENT = "gtopt-infotecnica-client/1.0"
MIN_DELAY_S = 0.5

GENERAL = "general"
TURBINE = "turbinas-hidraulicas"
_CACHE_PREFIX = {GENERAL: "u", TURBINE: "turb_u"}

#: Concept-name prefixes read from the sheets.
C_QMIN = "13.1.9"
C_QMAX = "13.1.8"
C_PMIN = "11.1.7"
C_PNOM_TURBINE = "11.1.36 Potencia nominal"
C_PNOM_GENERAL = "11.1.4"

#: Technology prefixes of Infotécnica central names / suffixes of PLEXOS
#: generator names, dropped by :func:`normalize_name`.
_PREFIXES = frozenset(
    {"HP", "HE", "CH", "HB", "PFV", "PE", "PMGD", "CT", "CTM", "TER", "CSP", "FV"}
)
_SUFFIXES = frozenset({"FV", "EO", "PV", "HP", "CH", "CSP"})
_ROMAN = {"I": "1", "II": "2", "III": "3", "IV": "4", "V": "5", "VI": "6"}

#: Infotécnica central-name prefixes per gtopt generator technology
#: (``Generator.type`` family), to pick between centrals of one name.
TECH_PREFIXES: dict[str, frozenset[str]] = {
    "renewable:hydro": frozenset({"HP", "HE", "HB", "CH"}),
    "renewable:solar": frozenset({"PFV", "FV", "CSP"}),
    "renewable:wind": frozenset({"PE"}),
    "renewable:geothermal": frozenset({"GEO", "CG"}),
    "thermal": frozenset({"TER", "CT", "CTM"}),
}

_NUM_RX = re.compile(r"^\s*[-+]?\d+(?:[.,]\d+)?\s*$")


def ficha_url(unit_id: int, kind: str) -> str:
    """API URL of a unit's technical sheet."""
    return (
        f"{API_ROOT}/unidades-generadoras/{unit_id}/fichas-tecnicas/{kind}/?format=json"
    )


def normalize_name(name: str) -> str:
    """Upper-case ASCII ``A_B`` form without technology prefix / suffix."""
    text = unicodedata.normalize("NFKD", name)
    text = "".join(ch for ch in text if not unicodedata.combining(ch)).upper()
    tokens = [t for t in re.split(r"[^A-Z0-9]+", text) if t]
    while len(tokens) > 1 and tokens[0] in _PREFIXES:
        tokens = tokens[1:]
    while len(tokens) > 1 and tokens[-1] in _SUFFIXES:
        tokens = tokens[:-1]
    if len(tokens) > 1:
        tokens[-1] = _ROMAN.get(tokens[-1], tokens[-1])
    return "_".join(tokens)


def _central_prefixes(central: str) -> set[str]:
    text = unicodedata.normalize("NFKD", central).upper()
    return {t for t in re.split(r"[^A-Z0-9]+", text) if t} & set().union(
        *TECH_PREFIXES.values(), {"PMGD"}
    )


def pick_central(
    centrals: Mapping[str, list[Mapping[str, Any]]], gen_type: str | None
) -> list[Mapping[str, Any]] | None:
    """The units of the central matching *gen_type* among same-name
    *centrals* (``None`` when ambiguous); non-PMGD centrals first."""
    if len(centrals) == 1:
        return next(iter(centrals.values()))
    family = str(gen_type or "")
    family = family if family in TECH_PREFIXES else family.split(":", 1)[0]
    wanted = TECH_PREFIXES.get(family, frozenset())
    hits = [n for n in centrals if _central_prefixes(n) & wanted]
    if len(hits) > 1:
        hits = [n for n in hits if "PMGD" not in _central_prefixes(n)]
    return centrals[hits[0]] if len(hits) == 1 else None


def parse_number(text: Any) -> float | None:
    """A plain number (``"19,8"``, ``"35"``, ``18.8``) or ``None``."""
    if isinstance(text, bool) or text is None:
        return None
    if isinstance(text, (int, float)):
        return float(text)
    s = str(text)
    if not _NUM_RX.match(s):
        return None
    return float(s.strip().replace(",", "."))


def ficha_value(ficha: Mapping[str, Any] | None, prefix: str) -> Any:
    """Raw value of the first row whose concept starts with *prefix*."""
    if not ficha:
        return None
    for row in ficha.values():
        if not isinstance(row, Mapping):
            continue
        concept = str(row.get("nombre_concepto") or "")
        if concept.startswith(prefix):
            num = row.get("valor_numerico")
            return num if num is not None else row.get("valor_texto")
    return None


@dataclass(frozen=True)
class MachineMin:
    """Machine minimum of one unit."""

    unit: str
    unit_id: int
    pmin_mw: float | None
    source: str
    note: str = ""


def machine_min(
    unit: str,
    unit_id: int,
    general: Mapping[str, Any] | None,
    turbine: Mapping[str, Any] | None,
    production_factor: float | None = None,
) -> MachineMin:
    """Minimum of one unit: ``11.1.7`` first, the turbine estimate as last
    resort (see the module docstring)."""
    p117 = parse_number(ficha_value(general, C_PMIN))
    if p117 is not None:
        return MachineMin(unit, unit_id, p117, f"{C_PMIN} Potencia mínima técnica")
    q_min_raw = ficha_value(turbine, C_QMIN)
    q_min = parse_number(q_min_raw)
    q_max = parse_number(ficha_value(turbine, C_QMAX))
    p_nom = parse_number(ficha_value(turbine, C_PNOM_TURBINE))
    if p_nom is None:
        p_nom = parse_number(ficha_value(general, C_PNOM_GENERAL))
    note = "no numeric 11.1.7; turbine estimate (last resort)"
    if q_min_raw in (None, ""):
        why = "Qmin missing"
    elif q_min is None:
        why = f"Qmin not a number ({q_min_raw!r})"
    elif q_max is not None and q_min >= q_max and q_min > 0.0:
        why = f"Qmin {q_min:g} >= Qmax {q_max:g} m3/s (data error)"
    elif production_factor is not None and production_factor > 0.0:
        return MachineMin(
            unit,
            unit_id,
            q_min * production_factor,
            f"{C_QMIN} Qmin {q_min:g} m3/s x production factor "
            f"{production_factor:g} MW/(m3/s)",
            note,
        )
    elif q_max is not None and q_max > 0.0 and p_nom is not None:
        return MachineMin(
            unit,
            unit_id,
            p_nom * q_min / q_max,
            f"{C_QMIN} Pnom {p_nom:g} MW x Qmin {q_min:g} / Qmax {q_max:g} m3/s",
            note,
        )
    else:
        why = "no Qmax / Pnom for Qmin"
    return MachineMin(unit, unit_id, None, "unresolved", f"no numeric 11.1.7; {why}")


def central_pmin(machines: Sequence[MachineMin]) -> float | None:
    """Smallest positive machine minimum; 0 if all are 0; ``None`` if none
    is known."""
    known = [m.pmin_mw for m in machines if m.pmin_mw is not None]
    if not known:
        return None
    positive = [v for v in known if v > 0.0]
    return min(positive) if positive else 0.0


# ---------------------------------------------------------------------------
# Fetch + cache
# ---------------------------------------------------------------------------

Fetcher = Callable[[str], Any]


def http_fetcher(delay: float = MIN_DELAY_S) -> Fetcher:
    """GET JSON with a generic User-Agent, at least *delay* s apart;
    ``None`` on HTTP 404."""
    last = [0.0]

    def _get(url: str) -> Any:
        wait = max(delay, MIN_DELAY_S) - (time.monotonic() - last[0])
        if wait > 0:
            time.sleep(wait)
        if not url.startswith("https://"):
            raise ValueError(f"only https URLs are fetched: {url!r}")
        req = urllib.request.Request(  # noqa: S310 - https only (checked)
            url, headers={"User-Agent": USER_AGENT}
        )
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:  # noqa: S310
                return json.loads(resp.read().decode("utf-8"))
        except urllib.error.HTTPError as exc:
            if exc.code == 404:
                return None
            raise
        finally:
            last[0] = time.monotonic()

    return _get


def cached_ficha(
    unit_id: int, kind: str, cache_dir: Path, fetch: Fetcher | None
) -> Any:
    """The sheet of *unit_id* from *cache_dir*, fetched (and cached) when
    missing and *fetch* is given."""
    path = cache_dir / f"{_CACHE_PREFIX[kind]}{unit_id}.json"
    if path.exists():
        return json.loads(path.read_text(encoding="utf-8"))
    if fetch is None:
        return None
    data = fetch(ficha_url(unit_id, kind))
    cache_dir.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(data, ensure_ascii=False), encoding="utf-8")
    return data


# ---------------------------------------------------------------------------
# Table
# ---------------------------------------------------------------------------


@dataclass(frozen=True)
class NameMapEntry:
    """``--name-map`` row: the central and, optionally, a subset of units."""

    central: str
    units: tuple[str, ...] = ()


def read_name_map(path: Path) -> dict[str, NameMapEntry]:
    """CSV ``generator, central[, units]`` (units ``;``-separated)."""
    out: dict[str, NameMapEntry] = {}
    with path.open(newline="", encoding="utf-8") as fh:
        for row in csv.DictReader(fh):
            gen = (row.get("generator") or "").strip()
            if not gen:
                continue
            units = tuple(
                u.strip() for u in (row.get("units") or "").split(";") if u.strip()
            )
            out[gen] = NameMapEntry((row.get("central") or "").strip(), units)
    return out


def units_by_central(
    units: Iterable[Mapping[str, Any]],
) -> dict[str, dict[str, list[Mapping[str, Any]]]]:
    """Infotécnica units by normalised central name, then central name."""
    out: dict[str, dict[str, list[Mapping[str, Any]]]] = {}
    for u in units:
        central = str(u.get("central_nombre", ""))
        out.setdefault(normalize_name(central), {}).setdefault(central, []).append(u)
    return out


@dataclass(frozen=True)
class PminRow:
    """One output row."""

    generator: str
    pmin_mw: float
    source: str
    note: str


def build_table(
    generators: Iterable[str],
    units: Iterable[Mapping[str, Any]],
    cache_dir: Path,
    *,
    fetch: Fetcher | None = None,
    production_factors: Mapping[str, float] | None = None,
    name_map: Mapping[str, NameMapEntry] | None = None,
    gen_types: Mapping[str, str] | None = None,
    documented: Mapping[str, PminEntry] | None = None,
) -> tuple[list[PminRow], list[str], list[str]]:
    """Rows for *generators*, the generators left unmatched (no / ambiguous
    central) and those unresolved (no machine minimum in the sheets)."""
    groups = units_by_central(units)
    by_unit_name = {
        normalize_name(str(u.get("nombre", ""))): u
        for g in groups.values()
        for members in g.values()
        for u in members
    }
    by_central = {
        central: members for g in groups.values() for central, members in g.items()
    }
    rows: list[PminRow] = []
    unmatched: list[str] = []
    unresolved: list[str] = []
    for gen in generators:
        doc = (documented or {}).get(gen)
        if doc is not None:
            rows.append(PminRow(gen, round(doc.pmin_mw, 6), doc.source, doc.note))
            continue
        mapped = (name_map or {}).get(gen)
        if mapped is not None and mapped.units:
            members = [
                by_unit_name[normalize_name(n)]
                for n in mapped.units
                if normalize_name(n) in by_unit_name
            ]
        elif mapped is not None and mapped.central in by_central:
            members = by_central[mapped.central]
        else:
            key = normalize_name(mapped.central if mapped else gen)
            members = (
                pick_central(groups[key], (gen_types or {}).get(gen))
                if key in groups
                else None
            ) or []
        if not members:
            unmatched.append(gen)
            continue
        factor = (production_factors or {}).get(gen)
        machines = []
        for u in sorted(members, key=lambda x: str(x.get("nombre"))):
            uid = int(u["id"])
            machines.append(
                machine_min(
                    str(u.get("nombre")),
                    uid,
                    cached_ficha(uid, GENERAL, cache_dir, fetch),
                    cached_ficha(uid, TURBINE, cache_dir, fetch),
                    factor,
                )
            )
        value = central_pmin(machines)
        if value is None:
            unresolved.append(gen)
            logger.warning(
                "%s: no machine minimum in Infotécnica (%s)",
                gen,
                "; ".join(f"{m.unit}: {m.note}" for m in machines),
            )
            continue
        best = next(
            (m for m in machines if m.pmin_mw == value),
            machines[0],
        )
        notes = [
            f"{m.unit} {m.pmin_mw if m.pmin_mw is not None else '?'}" for m in machines
        ]
        rows.append(
            PminRow(
                gen,
                round(value, 6),
                f"Infotécnica {best.unit} (id {best.unit_id}): {best.source}; "
                f"{ficha_url(best.unit_id, TURBINE)}",
                "; ".join(x for x in (best.note, "units: " + ", ".join(notes)) if x),
            )
        )
    return rows, unmatched, unresolved


def write_table(rows: Iterable[PminRow], path: Path) -> None:
    """Write the ``--commitment-pmin-table`` CSV."""
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh)
        writer.writerow(TABLE_COLUMNS)
        for r in rows:
            writer.writerow([r.generator, f"{r.pmin_mw:g}", r.source, r.note])


def planning_targets(
    planning: Mapping[str, Any],
    technologies: frozenset[str] | None = DEFAULT_TECHNOLOGIES,
) -> tuple[list[str], dict[str, float], dict[str, str]]:
    """Generators of a converted case that need a machine minimum (hydro /
    thermal inertia / SSCC providers whose commitment has no ``pmin``), the scalar turbine
    production factors and the ``Generator.type`` by generator."""
    system = planning.get("system", {}) or {}
    providers = inertia_sscc_providers(system)
    gens = {str(g.get("name")): g for g in system.get("generator_array", []) or []}
    targets = sorted(
        {
            str(c.get("generator"))
            for c in system.get("commitment_array", []) or []
            if "pmin" not in c
            and str(c.get("generator")) in providers
            and fill_eligible(gens.get(str(c.get("generator"))), technologies)
        }
    )
    factors = {
        str(t.get("generator")): float(t["production_factor"])
        for t in system.get("turbine_array", []) or []
        if isinstance(t.get("production_factor"), (int, float))
        and not isinstance(t.get("production_factor"), bool)
    }
    types = {
        str(g.get("name")): str(g.get("type"))
        for g in system.get("generator_array", []) or []
        if g.get("type")
    }
    return targets, factors, types


def main(argv: Sequence[str] | None = None) -> int:
    """CLI entry point."""
    parser = argparse.ArgumentParser(
        prog="python -m plexos2gtopt.infotecnica_pmin",
        description=__doc__.split("\n\n", 1)[0] if __doc__ else None,
    )
    src = parser.add_mutually_exclusive_group(required=True)
    src.add_argument(
        "--planning",
        type=Path,
        help="converted case JSON: its inertia / SSCC units without pmin",
    )
    src.add_argument("--generators", help="comma-separated PLEXOS generator names")
    parser.add_argument("--cache-dir", type=Path, required=True)
    parser.add_argument(
        "--units-json",
        type=Path,
        default=None,
        help="Infotécnica /v1/unidades-generadoras/ list (default: "
        "<cache-dir>/unidades-generadoras.json, fetched when missing)",
    )
    parser.add_argument("--name-map", type=Path, default=None)
    parser.add_argument(
        "--documented",
        default=str(DEFAULT_DOCUMENTED),
        help="CSV unit,pmin_mw,source,url of minimums documented and accepted "
        "by the CEN (priority 1; default: the shipped file); 'none' disables",
    )
    parser.add_argument(
        "--technologies",
        default="hydro,thermal",
        help="technologies of --planning targets (default hydro,thermal; "
        "'all' includes solar / wind)",
    )
    parser.add_argument("--offline", action="store_true", help="cache only")
    parser.add_argument("-o", "--output", type=Path, required=True)
    args = parser.parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")

    fetch = None if args.offline else http_fetcher()
    units_path = args.units_json or args.cache_dir / "unidades-generadoras.json"
    if units_path.exists():
        units = json.loads(units_path.read_text(encoding="utf-8"))
    elif fetch is not None:
        units = fetch(f"{API_ROOT}/unidades-generadoras/?format=json")
        units_path.parent.mkdir(parents=True, exist_ok=True)
        units_path.write_text(json.dumps(units, ensure_ascii=False), encoding="utf-8")
    else:
        parser.error(f"{units_path} missing (and --offline)")
    if args.planning is not None:
        targets, factors, types = planning_targets(
            json.loads(args.planning.read_text(encoding="utf-8")),
            parse_technologies(args.technologies),
        )
    else:
        targets = [g.strip() for g in args.generators.split(",") if g.strip()]
        factors, types = {}, {}
    rows, unmatched, unresolved = build_table(
        targets,
        units,
        args.cache_dir,
        fetch=fetch,
        production_factors=factors,
        name_map=read_name_map(args.name_map) if args.name_map else None,
        gen_types=types,
        documented=(
            None
            if args.documented == "none"
            else read_documented_pmin(Path(args.documented))
        ),
    )
    write_table(rows, args.output)
    logger.info(
        "%d generator(s): %d row(s) written to %s (%d with a positive "
        "minimum); %d unmatched name(s)%s; %d unresolved%s",
        len(targets),
        len(rows),
        args.output,
        sum(1 for r in rows if r.pmin_mw > 0.0),
        len(unmatched),
        f" ({', '.join(unmatched)})" if unmatched else "",
        len(unresolved),
        f" ({', '.join(unresolved)})" if unresolved else "",
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
