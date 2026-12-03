#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write the static DC transmission expansion (TEP) benchmarks of the
disjunctive-model literature as gtopt JSON.

Systems (Romero, Monticelli, Garcia, Haffner, "Test systems and
mathematical models for transmission network expansion planning", IEE
Proc. GTD 149(1), 27-36, 2002, doi:10.1049/ip-gtd:20020026):

* ``garver6``      Garver 6-bus, with generation redispatch (optimum 110)
* ``garver6_fixed`` Garver 6-bus, fixed generation 50/165/545 MW (200)
* ``ieee24``       IEEE 24-bus with redispatch (152, Schiavinato 2024)
* ``south46``      Southern Brazil 46-bus with redispatch (72.87)

The Garver data (Romero 2002, Tables 1-2) are written from the table
below.  The IEEE 24-bus and 46-bus data are NOT stored in this
repository: ``--fetch`` downloads the public thesis that tabulates them,
M. D. Schiavinato, "Análise comparativa de modelos relaxados no
planejamento da expansão de sistemas de transmissão", UNESP Ilha
Solteira, 2024, Appendix B (Tables 5-8),
https://repositorio.unesp.br/bitstreams/2a0491c4-adf9-45dd-9043-4f24353b4e29/download
and parses its text with ``pdftotext -layout`` (poppler-utils).  The
optima are the MLD column of its Table 1 (MUS$).

Model: every possible added circuit is its own candidate line (0 MW
installed, one integer module of the circuit rating, ``integer_expmod``)
so a second circuit halves the corridor reactance; existing circuits are
separate lines.  One 8760 h block, ``annual_capcost = cost / rating``:
the objective is the investment cost in the units of the source
(10^3 US$ for Garver, MUS$ for the others).  Generation has no cost
(redispatch) or is fixed; load shedding is priced far above any plan.
``candidate_line_kvl_disjunctive`` gives the disjunctive model of
Bahiense et al. (2001) with the big-M of ``kvl_big_m_mode``.

usage: python make_cases.py [--fetch] [--cache DIR]
"""

from __future__ import annotations

import argparse
import json
import re
import shutil
import subprocess
import urllib.request
from pathlib import Path

THESIS_URL = (
    "https://repositorio.unesp.br/bitstreams/"
    "2a0491c4-adf9-45dd-9043-4f24353b4e29/download"
)

# Garver 6-bus (Romero 2002, Tables 1-2): a, b, n0, x [p.u.], rating
# [MW], cost [10^3 US$]; at most 5 added circuits per corridor.
GARVER_CORRIDORS = (
    (1, 2, 1, 0.40, 100, 40),
    (1, 3, 0, 0.38, 100, 38),
    (1, 4, 1, 0.60, 80, 60),
    (1, 5, 1, 0.20, 100, 20),
    (1, 6, 0, 0.68, 70, 68),
    (2, 3, 1, 0.20, 100, 20),
    (2, 4, 1, 0.40, 100, 40),
    (2, 5, 0, 0.31, 100, 31),
    (2, 6, 0, 0.30, 100, 30),
    (3, 4, 0, 0.59, 82, 59),
    (3, 5, 1, 0.20, 100, 20),
    (3, 6, 0, 0.48, 100, 48),
    (4, 5, 0, 0.63, 75, 63),
    (4, 6, 0, 0.30, 100, 30),
    (5, 6, 0, 0.61, 78, 61),
)
GARVER_BUSES = (  # bus, Gmax [MW], fixed level [MW], load [MW]
    (1, 150, 50, 80),
    (2, 0, 0, 240),
    (3, 360, 165, 40),
    (4, 0, 0, 160),
    (5, 0, 0, 240),
    (6, 600, 545, 0),
)
GARVER_MAX_ADD = 5


def build_case(
    name: str,
    buses: list[tuple[int, float, float | None, float]],
    corridors: list[tuple[int, int, int, float, float, float, int]],
) -> dict:
    """Planning JSON of one static DC TEP instance.

    buses: (bus, Gmax, fixed level or None, load)
    corridors: (a, b, n0, x, rating, cost, max added circuits)
    """
    lines: list[dict] = []
    for a, b, n0, x, rating, cost, n_add in corridors:
        for k in range(1, n0 + 1):
            lines.append(
                {
                    "uid": len(lines) + 1,
                    "name": f"e{a}_{b}_{k}",
                    "bus_a": a,
                    "bus_b": b,
                    "reactance": x,
                    "tmax_ab": rating,
                    "tmax_ba": rating,
                }
            )
        for k in range(1, n_add + 1):
            lines.append(
                {
                    "uid": len(lines) + 1,
                    "name": f"c{a}_{b}_{k}",
                    "bus_a": a,
                    "bus_b": b,
                    "reactance": x,
                    "tmax_ab": rating,
                    "tmax_ba": rating,
                    "capacity": 0,
                    "expcap": rating,
                    "expmod": 1,
                    "integer_expmod": True,
                    "annual_capcost": round(cost / rating, 12),
                }
            )
    gens = []
    for bus, gmax, fixed, _load in buses:
        if gmax <= 0:
            continue
        gens.append(
            {
                "uid": bus,
                "name": f"g{bus}",
                "bus": bus,
                "gcost": 0,
                "pmin": fixed if fixed is not None else 0,
                "pmax": fixed if fixed is not None else gmax,
                "capacity": gmax,
            }
        )
    return {
        "options": {
            "output_format": "csv",
            "output_compression": "uncompressed",
            "model_options": {
                "use_single_bus": False,
                "use_kirchhoff": True,
                "line_losses_mode": "none",
                "candidate_line_kvl_disjunctive": True,
                "scale_objective": 1,
                "demand_fail_cost": 1.0,
            },
        },
        "simulation": {
            "annual_discount_rate": 0.0,
            "block_array": [{"uid": 1, "duration": 8760}],
            "stage_array": [{"uid": 1, "first_block": 0, "count_block": 1}],
            "scenario_array": [{"uid": 1, "probability_factor": 1}],
        },
        "system": {
            "name": name,
            "bus_array": [
                {
                    "uid": bus,
                    "name": f"b{bus}",
                    **({"reference_theta": 0} if k == 0 else {}),
                }
                for k, (bus, _g, _f, _l) in enumerate(buses)
            ],
            "generator_array": gens,
            "demand_array": [
                {"uid": bus, "name": f"d{bus}", "bus": bus, "lmax": [[load]]}
                for bus, _g, _f, load in buses
                if load > 0
            ],
            "line_array": lines,
        },
    }


def garver(fixed: bool) -> dict:
    buses = [
        (bus, gmax, level if fixed else None, load)
        for bus, gmax, level, load in GARVER_BUSES
    ]
    corridors = [(*c, GARVER_MAX_ADD) for c in GARVER_CORRIDORS]
    return build_case("garver6_fixed" if fixed else "garver6", buses, corridors)


# ── thesis tables ──────────────────────────────────────────────────────

_NUM = r"(\d+(?:\.\d+)?)"
_BUS_ROW = re.compile(rf"^\s*(\d+)\s+[01]\s+{_NUM}\s+{_NUM}\s*$")
_CIRCUIT_ROW = re.compile(
    rf"^\s*\d+\s*\((\d+)-(\d+)\)\s+(\d+)\s+{_NUM}\s+{_NUM}\s+{_NUM}\s+(\d+)\s*$"
)


def _table_lines(text: str, title: str) -> list[str]:
    """Lines of every page of the thesis table whose caption starts with
    ``title`` (continuation pages included)."""
    out: list[str] = []
    keep = False
    for line in text.splitlines():
        if line.strip().startswith("Tabela"):
            keep = title in line
            continue
        if keep:
            out.append(line)
    return out


def _rating(value: str) -> float:
    """Ratings printed with a thousands dot (``1.800``) mean 1800 MW."""
    v = float(value)
    return v * 1000.0 if "." in value and v < 10.0 else v


def parse_system(text: str, bus_title: str, circuit_title: str):
    buses = []
    for line in _table_lines(text, bus_title):
        if m := _BUS_ROW.match(line):
            buses.append((int(m[1]), float(m[2]), None, float(m[3])))
    corridors = []
    for line in _table_lines(text, circuit_title):
        if m := _CIRCUIT_ROW.match(line):
            corridors.append(
                (
                    int(m[1]),
                    int(m[2]),
                    int(m[3]),
                    float(m[4]),
                    _rating(m[5]),
                    float(m[6]),
                    int(m[7]),
                )
            )
    return buses, corridors


def thesis_text(cache: Path) -> str:
    cache.mkdir(parents=True, exist_ok=True)
    pdf = cache / "schiavinato2024.pdf"
    txt = cache / "schiavinato2024.txt"
    if not pdf.exists():
        with urllib.request.urlopen(THESIS_URL, timeout=300) as resp:
            pdf.write_bytes(resp.read())
    if not txt.exists():
        if shutil.which("pdftotext") is None:
            raise SystemExit("pdftotext (poppler-utils) is required for --fetch")
        subprocess.run(["pdftotext", "-layout", str(pdf), str(txt)], check=True)
    return txt.read_text(encoding="utf-8", errors="replace")


# Thesis text errata: the 46-bus Table 7 prints the loads of buses 20 and
# 42 without their thousands digit (91.2 / 607.9).  The published system
# carries 1091.2 and 1607.9 MW (6880 MW in total; Haffner et al. 2000 as
# redistributed in github.com/MahdiMehrtash/Global-TEP, Data46/Busdata).
LOAD_ERRATA = {"south46": {20: 1091.2, 42: 1607.9}}

EXPECTED = {  # bus count, corridor count, total load [MW]
    "ieee24": (24, 41, 8550.0),
    "south46": (46, 79, 6880.0),
}


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument(
        "--fetch",
        action="store_true",
        help="download the thesis and write ieee24.json / south46.json",
    )
    parser.add_argument(
        "--cache",
        type=Path,
        default=Path.home() / ".cache" / "gtopt" / "tep_binato",
        help="download cache directory",
    )
    args = parser.parse_args()
    here = Path(__file__).parent

    def write(name: str, data: dict) -> None:
        (here / f"{name}.json").write_text(
            json.dumps(data, indent=1) + "\n", encoding="utf-8"
        )

    write("garver6", garver(fixed=False))
    write("garver6_fixed", garver(fixed=True))
    if not args.fetch:
        return
    text = thesis_text(args.cache)
    systems = {
        "ieee24": ("Sistema IEEE de 24 Barras", "Sistema IEEE de 24 Barras"),
        "south46": (
            "Sistema Sul Brasileiro de 46",
            "Sistema Sul Brasileiro de 46",
        ),
    }
    for name, (bus_title, circuit_title) in systems.items():
        buses, corridors = parse_system(
            text,
            "Dados das Barras - " + bus_title,
            "Dados dos Circuitos - " + circuit_title,
        )
        fix = LOAD_ERRATA.get(name, {})
        buses = [(b, g, f, fix.get(b, ld)) for b, g, f, ld in buses]
        nbus, ncor, load = EXPECTED[name]
        got_load = sum(b[3] for b in buses)
        if len(buses) != nbus or len(corridors) != ncor or abs(got_load - load) > 1:
            raise SystemExit(
                f"{name}: parsed {len(buses)} buses / {len(corridors)} corridors"
                f" / {got_load:.1f} MW, expected {nbus} / {ncor} / {load:.1f}"
            )
        write(name, build_case(name, buses, corridors))


if __name__ == "__main__":
    main()
