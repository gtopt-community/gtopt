#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Map the fuel units of a gtopt planning to their commune.

Input for ``--local-pollutants green-tax`` (gtopt_shared.social_costs):
a ``generator,commune`` CSV.  The commune of each plant comes from the
CEN Infotécnica plant list (``/v1/centrales/``, field
``comuna_nombre``), matched by name: the unit name, upper-cased and
accent-folded, must start with the plant name (``TER`` / ``PMGD TER``
prefix dropped, roman numerals as digits); the longest plant name
wins.  ``--alias PREFIX=PLANT`` rewrites a unit-name prefix before the
match (the CEN defaults below cover the names that differ).

Units with no match are written with an empty commune and listed on
stderr: their local pollutants stay unpriced.

    tools/build_commune_map.py --planning case.json \\
        --centrales centrales.json --out commune_map.csv

``--centrales`` defaults to downloading
https://api-infotecnica.coordinador.cl/v1/centrales/ .  The output is
plant-level operator data: keep it with the private study files.
"""

from __future__ import annotations

import argparse
import csv
import json
import logging
import re
import sys
import unicodedata
import urllib.request
from collections.abc import Sequence
from pathlib import Path
from typing import Any

# The JSON input readers of the scripts packages of this checkout (a case
# may be stored as <name>.json.gz / <name>.json.zst).
_SCRIPTS = Path(__file__).resolve().parents[1] / "scripts"
if str(_SCRIPTS) not in sys.path:
    sys.path.insert(0, str(_SCRIPTS))
# pylint: disable-next=wrong-import-position
from gtopt_shared.json_input import load_json

logger = logging.getLogger("build_commune_map")

INFOTECNICA_URL = "https://api-infotecnica.coordinador.cl/v1/centrales/"

#: CEN unit-name prefixes that differ from the Infotécnica plant name.
CEN_ALIASES: dict[str, str] = {
    "ATA": "ATACAMA",
    "IE": "IEM",
    "ERSA": "PETROPOWER",
    "ENAP": "",
    "ANDES": "ANDES GENERACION",
    "CEMENTOS": "CEMENTOS BIO BIO CENTRO",
    "ESPINOS": "LOS ESPINOS",
    "LINARES": "LINARES NORTE",
    "SAN_LORENZO": "SAN LORENZO DE D. DE ALMAGRO",
}

_ROMAN = {"I": "1", "II": "2", "III": "3", "IV": "4"}
_PLANT_PREFIX = re.compile(r"^(PMGD )?(TER|GEO|CSP|HP|HE|PFV|PE) ")


def name_key(text: str) -> str:
    """Accent-folded upper-case key: tokens joined, roman numerals as digits."""
    folded = unicodedata.normalize("NFKD", str(text))
    folded = folded.encode("ascii", "ignore").decode().upper()
    folded = re.sub(r"\(.*?\)", " ", folded)
    tokens = [t for t in re.split(r"[^A-Z0-9]+", folded) if t]
    return "".join(_ROMAN.get(t, t) for t in tokens)


def plant_keys(centrales: list[dict[str, Any]]) -> list[tuple[str, dict[str, Any]]]:
    """(key, plant) pairs, longest key first."""
    out = []
    for plant in centrales:
        key = name_key(_PLANT_PREFIX.sub("", str(plant.get("nombre", "")).upper()))
        if key:
            out.append((key, plant))
    out.sort(key=lambda kv: -len(kv[0]))
    return out


def apply_alias(name: str, aliases: dict[str, str]) -> str:
    """Rewrite the longest alias prefix of @p name (at a separator)."""
    for prefix in sorted(aliases, key=len, reverse=True):
        if name == prefix or re.match(rf"^{re.escape(prefix)}[-_ +]", name):
            return aliases[prefix] + name[len(prefix) :]
    return name


def match_units(
    generators: list[dict[str, Any]],
    centrales: list[dict[str, Any]],
    aliases: dict[str, str],
    *,
    all_generators: bool = False,
) -> list[dict[str, str]]:
    """One row per fuel unit (every unit with @p all_generators)."""
    keys = plant_keys(centrales)
    rows = []
    for gen in generators:
        if not all_generators and not gen.get("fuel"):
            continue
        name = str(gen.get("name", ""))
        key = name_key(apply_alias(name, aliases))
        plant = next((p for k, p in keys if key.startswith(k)), None)
        rows.append(
            {
                "generator": name,
                "plant": str(plant.get("nombre", "")) if plant else "",
                "commune": str(plant.get("comuna_nombre", "")) if plant else "",
                "region": str(plant.get("region_nombre", "")) if plant else "",
                "match": "name" if plant else "unmapped",
            }
        )
    return rows


def load_centrales(source: str | None) -> list[dict[str, Any]]:
    if source:
        return json.loads(Path(source).read_text(encoding="utf-8"))
    with urllib.request.urlopen(INFOTECNICA_URL, timeout=60) as resp:
        return json.loads(resp.read().decode("utf-8"))


def parse_aliases(items: Sequence[str] | None) -> dict[str, str]:
    out = dict(CEN_ALIASES)
    for item in items or ():
        prefix, sep, plant = item.partition("=")
        if not sep or not prefix:
            raise SystemExit(f"--alias expects PREFIX=PLANT, got {item!r}")
        out[prefix] = plant
    return out


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description=__doc__.split("\n\n", maxsplit=1)[0])
    p.add_argument("--planning", type=Path, required=True, help="gtopt case JSON")
    p.add_argument(
        "--centrales",
        default=None,
        help=f"Infotécnica plant list JSON (default: download {INFOTECNICA_URL})",
    )
    p.add_argument("--out", type=Path, required=True, help="output CSV")
    p.add_argument(
        "--alias",
        action="append",
        metavar="PREFIX=PLANT",
        help="unit-name prefix rewrite before matching (repeatable)",
    )
    p.add_argument(
        "--all-generators",
        action="store_true",
        help=(
            "map every generator, not only those with a fuel (cases whose "
            "fuels come from elsewhere, e.g. gtopt-daily on a PLP base)"
        ),
    )
    return p


def main(argv: Sequence[str] | None = None) -> int:
    args = build_parser().parse_args(argv)
    logging.basicConfig(level=logging.INFO, format="%(levelname)s %(message)s")
    planning = load_json(args.planning)
    gens = planning.get("system", {}).get("generator_array", []) or []
    rows = match_units(
        gens,
        load_centrales(args.centrales),
        parse_aliases(args.alias),
        all_generators=args.all_generators,
    )
    args.out.parent.mkdir(parents=True, exist_ok=True)
    with args.out.open("w", encoding="utf-8", newline="") as fh:
        writer = csv.DictWriter(
            fh, fieldnames=["generator", "plant", "commune", "region", "match"]
        )
        writer.writeheader()
        writer.writerows(rows)
    unmapped = [r["generator"] for r in rows if not r["commune"]]
    logger.info(
        "%d units, %d mapped, %d unmapped -> %s",
        len(rows),
        len(rows) - len(unmapped),
        len(unmapped),
        args.out,
    )
    if unmapped:
        print("unmapped: " + ", ".join(unmapped), file=sys.stderr)
    return 0


if __name__ == "__main__":
    sys.exit(main())
