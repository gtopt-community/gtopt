#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build ``gtopt_shared/data/hydro_network/plexos_hydro_map.csv``.

The map ties every hydro object of the CEN PLEXOS PCP model (Generator,
Storage, Junction, Waterway) to the PLP central of the same plant and to
the keys of the packaged hydro tables (travel times, regulation ponds,
topology override), so plexos2gtopt can apply the tables built for PLP.

It holds **names only** (plant names, PLP topology, the real production
factors already packaged for plp2gtopt): no PCP value.

Inputs (read only):

* the converted PCP cases ``$GTOPT_CASES_DIR/chile/daily_scheduling/
  pcp_*/case/pcp_*.json`` (object names: the union over every week);
* the PLP topology ``$GTOPT_CASES_DIR/chile/medium_long_term/plp_2y/
  source/plpcnfce.dat.xz`` (``ser_hid`` walk -> ``plp_downstream``);
* the internal ``real_production_factors.csv`` table.

The storage / junction / waterway rows (a few dozen) are curated below:
they encode which PLP link each PLEXOS arc stands for.

Usage::

    eval "$(bash tools/get_cases.sh)"
    python tools/build_plexos_hydro_map.py           # (re)write the map
    python tools/build_plexos_hydro_map.py --check   # exit 1 when stale
"""

from __future__ import annotations

import argparse
import csv
import io
import json
import lzma
import os
import re
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

from plp2gtopt.central_parser import CentralParser

OUT = ROOT / "scripts/gtopt_shared/data/hydro_network/plexos_hydro_map.csv"
RPF = ROOT / "scripts/gtopt_shared/data/hydro_network/real_production_factors.csv"
COLUMNS = [
    "plexos_class",
    "plexos_object",
    "plant",
    "role",
    "match",
    "travel_key",
    "on_waterway",
    "plp_downstream",
    "plp_path",
    "real_pf",
    "qmax_m3s",
    "note",
]

#: PLEXOS Storage -> (plant, role, note).  ``reservoir_pond``: the PLEXOS
#: storage IS the regulation pond of ``plant`` (one storage, never two).
STORAGES = {
    "ANGOSTURA": (
        "ANGOSTURA",
        "reservoir_pond",
        "ANGOSTURA pond (6.41 hm3 in the ponds table)",
    ),
    "CANUTILLAR": ("CANUTILLAR", "reservoir", ""),
    "CIPRESES": ("CIPRESES", "reservoir", ""),
    "COLBUN": ("COLBUN", "reservoir", ""),
    "ELTORO": ("ELTORO", "reservoir", ""),
    "L_Maule": ("LMAULE", "reservoir", "PLP LMAULE"),
    "MACHICURA": ("MACHICURA", "reservoir_pond", "Colbun -> Machicura regulating pond"),
    "PANGUE": ("PANGUE", "reservoir", ""),
    "PEHUENCHE": ("PEHUENCHE", "reservoir", ""),
    "POLCURA": (
        "ANTUCO",
        "reservoir_pond",
        "Polcura = the Antuco intake pond (El Toro -> Antuco)",
    ),
    "RALCO": ("RALCO", "reservoir", ""),
    "RAPEL": ("RAPEL", "reservoir", ""),
}

#: PLEXOS Junction (without a Storage) -> (plant, role, note).
JUNCTIONS = {
    "B_C_Isla": ("B_C_Isla", "plp_node", "PLP bocatoma node"),
    "B_M_Isla": ("B_M_Isla", "plp_node", "PLP bocatoma node"),
    "B_Maule": ("B_Maule", "plp_node", "PLP bocatoma node"),
    "CURILLINQUE": ("CURILLINQUE", "plant_intake", ""),
    "ISLA": ("ISLA", "plant_intake", ""),
    "LAJA_I": ("LAJA_I", "plant_intake", ""),
    "LA_MINA": ("LA_MINA", "plant_intake", ""),
    "LOMAALTA": ("LOMA_ALTA", "plant_intake", ""),
    "QUILLECO": ("QUILLECO", "plant_intake", ""),
    "RUCUE": ("RUCUE", "plant_intake", ""),
    "SANIGNACIO": ("SAN_IGNACIO", "plant_intake", ""),
    "Post_Antuco": ("ANTUCO", "tailrace", "synthetic PLEXOS tailrace node"),
    "Post_Isla": ("ISLA", "tailrace", "synthetic PLEXOS tailrace node"),
    "Post_Machicura": ("MACHICURA", "tailrace", "synthetic PLEXOS tailrace node"),
    "Post_Pangue": ("PANGUE", "tailrace", "synthetic PLEXOS tailrace node"),
    "Post_Quilleco": ("QUILLECO", "tailrace", "synthetic PLEXOS tailrace node"),
}

#: PLEXOS Waterway -> (plant, role, travel_key, note).  ``travel_key`` =
#: the ``link:element`` row of water_travel_times.csv whose time applies
#: (empty: no PLP link with the same ends).
WATERWAYS = {
    "B_C_Isla": ("B_C_Isla", "link", "waterway:B_C_Isla_gen_9_10", ""),
    "B_M_Isla": ("B_M_Isla", "link", "waterway:B_M_Isla_gen_5_10", ""),
    "B_Maule": ("B_Maule", "link", "waterway:B_Maule_gen_13_21", ""),
    "Caudal_Eco_Ralco": (
        "RALCO",
        "ecological",
        "waterway:RALCO_extrac_2_65_66",
        "feeds PALMUCHO in PLP",
    ),
    "Ext_Maule": ("LMAULE", "extraction", "", "no PLP link L_Maule -> LA_MINA"),
    "Filt_Inv": (
        "CIPRESES",
        "filtration",
        "waterway:filt_CIPRESES_6_7",
        "feeds OJOS_DE_AGUA in PLP",
    ),
    "Filt_Laja": (
        "ELTORO",
        "filtration",
        "waterway:filt_ELTORO_37_38",
        "feeds ABANICO in PLP",
    ),
    "Post_Antuco": (
        "ANTUCO",
        "tailrace",
        "waterway:CLAJRUCUE_gen_43_44",
        "Antuco tailrace -> Rucue intake (PLP canal Laja-Rucue)",
    ),
    "Post_Isla": ("ISLA", "tailrace", "", "travel on the ISLA turbine (turbined:ISLA)"),
    "Post_Machicura": (
        "MACHICURA",
        "tailrace",
        "waterway:RieSur123SCDZ_ver_34_35",
        "Machicura -> San Ignacio (validated ~1.75 h)",
    ),
    "Post_Pangue": (
        "PANGUE",
        "tailrace",
        "",
        "travel on the PANGUE turbine (turbined:PANGUE)",
    ),
    "Post_Quilleco": (
        "QUILLECO",
        "tailrace",
        "",
        "composite PLP route via TUCAPEL / RieSaltos: not mapped",
    ),
    "Vert_ANGOSTURA": ("ANGOSTURA", "spill", "", "drains (no downstream)"),
    "Vert_B_C_Isla": ("B_C_Isla", "spill", "waterway:B_C_Isla_ver_9_13", ""),
    "Vert_B_M_Isla": ("B_M_Isla", "spill", "waterway:B_M_Isla_ver_5_13", ""),
    "Vert_B_Maule": (
        "B_Maule",
        "spill",
        "",
        "PLP spill B_Maule -> CMNTronco, PLEXOS -> COLBUN: ends differ",
    ),
    "Vert_CURILLINQUE": ("CURILLINQUE", "spill", "waterway:CURILLINQUE_ver_11_13", ""),
    "Vert_ISLA": (
        "ISLA",
        "spill",
        "",
        "PLP spill ISLA -> B_Maule, PLEXOS -> CURILLINQUE: ends differ",
    ),
    "Vert_LA_MINA": ("LA_MINA", "spill", "waterway:LA_MINA_ver_4_5", ""),
    "Vert_LOMAALTA": ("LOMA_ALTA", "spill", "waterway:LOMA_ALTA_ver_12_13", ""),
    "Vert_PANGUE": ("PANGUE", "spill", "spill:PANGUE", ""),
    "Vert_QUILLECO": (
        "QUILLECO",
        "spill",
        "waterway:QUILLECO_ver_45_46",
        "PLP spill -> TUCAPEL (approx.)",
    ),
    "Vert_RUCUE": (
        "RUCUE",
        "spill",
        "waterway:RUCUE_ver_44_46",
        "PLP spill -> TUCAPEL (approx.)",
    ),
}

#: Run-of-river generators PLEXOS feeds through one of its own waterways:
#: the projection puts the plant ON that waterway (no own inflow).
ON_WATERWAY = {
    "OJOS_DE_AGUA": "Filt_Inv",
    "ABANICO": "Filt_Laja",
    "PALMUCHO": "Caudal_Eco_Ralco",
}

#: PLEXOS hydro generators with no PLP central (kept as they are).
UNMAPPED_NOTES = {
    "JUNCALITO": "no PLP central of this name in plp_2y plpcnfce.dat",
}

#: PLP ``termica`` centrals PLEXOS models as hydro generators: the
#: Tarapacá water-supply pipeline plants (bus 19, about 1 MW each; NOT the
#: Laja El Toro).  Mapped by name; PLP gives them no hydro topology.
PLP_TERMICA_HYDRO = {
    "ALTO_HOSPICIO": "PLP termica: water-supply pipeline plant (Tarapacá)",
    "EL_TORO_N2": (
        "PLP termica: water-supply pipeline plant (Tarapacá), not the "
        "Laja El Toro (ELTORO)"
    ),
    "SANTA_ROSA": "PLP termica: water-supply pipeline plant (Tarapacá)",
}

#: Chains taken from PLP that the CEN-meter validation has not confirmed.
UNVERIFIED = {
    "ANCOA": "ANCOA -> ROBLERIA (PLP ser_hid) unverified",
}


def _norm(name: str) -> str:
    return re.sub(r"[^A-Z0-9]", "", name.upper())


def _plexos_objects(cases: Path) -> tuple[set[str], dict[str, str]]:
    """Union of the hydro generators over the PCP weeks and ``{gen: kind}``
    (``plexos_turbine`` when some week models it with water)."""
    gens: set[str] = set()
    turbine_gens: set[str] = set()
    pattern = "chile/daily_scheduling/pcp_*/case/pcp_*.json"
    for path in sorted(cases.glob(pattern)):
        with open(path, encoding="utf-8") as fh:
            data = json.load(fh)
        system = data.get("system")
        if not system:
            continue
        tg = {t["generator"] for t in system.get("turbine_array", [])}
        turbine_gens |= tg
        for gen in system.get("generator_array", []):
            if "hydro" in str(gen.get("type")) or gen["name"] in tg:
                gens.add(gen["name"])
    kind = {g: ("plexos_turbine" if g in turbine_gens else "ror_profile") for g in gens}
    # Offline units of a turbine plant (dropped from turbine_array in the
    # weeks they are out) are turbines too.
    for g in gens:
        base = re.sub(r"_U\d+$", "", g)
        if base != g and any(t.startswith(base + "_U") for t in turbine_gens):
            kind[g] = "plexos_turbine"
    return gens, kind


def _plp(cases: Path) -> list[dict]:
    src = cases / "chile/medium_long_term/plp_2y/source/plpcnfce.dat.xz"
    with tempfile.TemporaryDirectory() as tmp:
        target = Path(tmp) / "plpcnfce.dat"
        target.write_bytes(lzma.decompress(src.read_bytes()))
        parser = CentralParser(target)
        parser.parse()
        return [
            dict(c)
            for c in parser.centrals
            if c.get("type") in ("embalse", "serie", "pasada")
            or c.get("name") in PLP_TERMICA_HYDRO
        ]


def _real_pf() -> dict[str, tuple[str, str]]:
    out: dict[str, tuple[str, str]] = {}
    with open(RPF, newline="", encoding="utf-8") as fh:
        for row in csv.DictReader(fh):
            out[row["plant"]] = (
                row.get("real_production_factor") or "",
                row.get("qmax_m3s") or "",
            )
    return out


def _downstream(
    plant: str, by_name: dict[str, dict], by_num: dict, present: set[str]
) -> tuple[str, str]:
    """Walk PLP ``ser_hid`` from ``plant`` to the first central that exists
    in PLEXOS (a mapped plant or junction).  Irrigation offtakes (``Rie*``)
    and the sea end the walk (drain)."""
    path: list[str] = []
    cur = by_name[plant]
    for _ in range(8):
        nxt = by_num.get(cur.get("ser_hid"))
        if nxt is None:
            return "", " > ".join(path)
        name = str(nxt["name"])
        path.append(name)
        if name in present:
            return name, " > ".join(path)
        if name.startswith(("Rie", "RIE")):
            return "", " > ".join(path)
        cur = nxt
    return "", " > ".join(path)


def build(cases: Path) -> str:
    """The map CSV text."""
    gens, kind = _plexos_objects(cases)
    plp = _plp(cases)
    by_name = {str(c["name"]): c for c in plp}
    by_num = {c["number"]: c for c in plp}
    norm = {_norm(n): n for n in by_name}
    rpf = _real_pf()

    gen_plant: dict[str, tuple[str, str]] = {}
    for g in sorted(gens):
        base = re.sub(r"_U\d+$", "", g)
        if base in PLP_TERMICA_HYDRO and base in by_name:
            gen_plant[g] = (base, "exact_plp_termica")
        elif base in by_name:
            gen_plant[g] = (base, "exact" if base == g else "unit_suffix")
        elif _norm(base) in norm:
            gen_plant[g] = (norm[_norm(base)], "normalized")
    present = {p for p, _ in gen_plant.values()}
    present |= {p for p, _, _ in STORAGES.values()}
    present |= {p for p, role, _ in JUNCTIONS.values() if role != "tailrace"}

    rows: list[dict[str, str]] = []
    for g in sorted(gens):
        if g not in gen_plant:
            rows.append(
                {
                    "plexos_class": "generator",
                    "plexos_object": g,
                    "role": "unmapped",
                    "match": "none",
                    "note": UNMAPPED_NOTES.get(g, "no PLP central of this name"),
                }
            )
            continue
        plant, match = gen_plant[g]
        down, path = _downstream(plant, by_name, by_num, present)
        pf, qmax = rpf.get(plant, ("", ""))
        rows.append(
            {
                "plexos_class": "generator",
                "plexos_object": g,
                "plant": plant,
                "role": kind[g],
                "match": match,
                "on_waterway": ON_WATERWAY.get(plant, ""),
                "plp_downstream": down,
                "plp_path": path,
                "real_pf": pf,
                "qmax_m3s": qmax,
                "note": PLP_TERMICA_HYDRO.get(
                    plant,
                    "; ".join(
                        x
                        for x in (
                            f"PLP {by_name[plant]['type']}",
                            UNVERIFIED.get(plant),
                        )
                        if x
                    ),
                ),
            }
        )
    for name, (plant, role, note) in sorted(STORAGES.items()):
        rows.append(
            {
                "plexos_class": "storage",
                "plexos_object": name,
                "plant": plant,
                "role": role,
                "match": "exact" if name == plant else "alias",
                "note": note,
            }
        )
    for name, (plant, role, note) in sorted(JUNCTIONS.items()):
        rows.append(
            {
                "plexos_class": "junction",
                "plexos_object": name,
                "plant": plant,
                "role": role,
                "match": "exact" if name == plant else "alias",
                "note": note,
            }
        )
    for name, (plant, role, key, note) in sorted(WATERWAYS.items()):
        rows.append(
            {
                "plexos_class": "waterway",
                "plexos_object": name,
                "plant": plant,
                "role": role,
                "match": "curated",
                "travel_key": key,
                "note": note,
            }
        )
    buf = io.StringIO()
    writer = csv.DictWriter(buf, fieldnames=COLUMNS, lineterminator="\n")
    writer.writeheader()
    for row in rows:
        writer.writerow({c: row.get(c, "") for c in COLUMNS})
    return buf.getvalue()


def main(argv: list[str] | None = None) -> int:
    """CLI entry point."""
    ap = argparse.ArgumentParser(description=__doc__.split("\n", 1)[0])
    ap.add_argument("--check", action="store_true", help="exit 1 when stale")
    ap.add_argument("--cases-dir", default=os.environ.get("GTOPT_CASES_DIR"))
    args = ap.parse_args(argv)
    if not args.cases_dir:
        ap.error('set GTOPT_CASES_DIR (eval "$(bash tools/get_cases.sh)")')
    text = build(Path(args.cases_dir))
    # OUT names the logical table; it is committed as .csv.zst (>= 4 KiB,
    # the committed-CSV size rule of gtopt_shared.committed_csv)
    sys.path.insert(0, str(ROOT / "scripts"))
    # pylint: disable-next=import-outside-toplevel
    from gtopt_shared.committed_csv import (
        read_csv_text,
        resolve_csv_path,
        store_for_commit,
    )

    if args.check:
        stored = resolve_csv_path(OUT)
        current = read_csv_text(stored) if stored.exists() else ""
        if current != text:
            print(f"{OUT} is out of date", file=sys.stderr)
            return 1
        return 0
    OUT.write_text(text, encoding="utf-8")
    print(f"wrote {store_for_commit(OUT)}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
