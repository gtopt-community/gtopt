"""Extract the tables of IEEE DataPort zda8-j670 (DataGTT.pdf) into data/*.csv.

Run once against the DataPort download (not committed):

    python extract_dataset.py <path>/DataGTT.pdf data/

The PDF is a LaTeX document with text tables; ``pdftotext -layout``
(poppler-utils) keeps their rows on one line each.  Every table is read
by a regular expression over its rows and checked against the row count
the paper states (33 nodes, 37 lines, 20 gas nodes, 17 pipes, ...); any
mismatch raises instead of guessing.
"""

import csv
import hashlib
import re
import subprocess
import sys
from pathlib import Path

NUM = r"-?\d+(?:\.\d+)?"


def _write(path: Path, header: list[str], rows: list[list[object]]) -> None:
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh, lineterminator="\n")
        writer.writerow(header)
        writer.writerows(rows)


def _section(text: str, start: str, end: str) -> str:
    i = text.index(start)
    j = text.index(end, i + len(start))
    return text[i:j]


def _nums(line: str) -> list[str]:
    return re.findall(NUM, line)


def _expect(rows: list, n: int, what: str) -> None:
    if len(rows) != n:
        raise ValueError(f"{what}: {len(rows)} rows read, {n} expected")


def extract(pdf: Path, out: Path) -> None:
    text = subprocess.run(
        ["pdftotext", "-layout", str(pdf), "-"],
        check=True,
        capture_output=True,
        text=True,
    ).stdout
    out.mkdir(parents=True, exist_ok=True)

    # Table 1: lines, two side-by-side column groups of 4 numbers
    lines: list[list[object]] = []
    for ln in _section(text, "Table 1:", "Preprint").splitlines():
        if "Node" in ln:
            continue
        v = _nums(ln)
        if len(v) in (4, 8):
            for k in range(0, len(v), 4):
                a, b, r, x = v[k : k + 4]
                lines.append([int(a), int(b), float(r), float(x)])
    _expect(lines, 37, "Table 1 lines")
    _write(out / "lines.csv", ["bus_a", "bus_b", "r_ohm", "x_ohm"], lines)

    nodes = []
    for ln in _section(text, "Table 2:", "Table 3:").splitlines():
        v = _nums(ln)
        if len(v) == 7:
            nodes.append([int(v[0]), *map(float, v[1:])])
    _expect(nodes, 33, "Table 2 nodes")
    _write(
        out / "buses.csv",
        ["bus", "p_kw", "q_kvar", "value_usd_per_kw", "factor", "vmin_pu", "vmax_pu"],
        nodes,
    )

    t3 = _section(text, "Table 3:", "2. Parameters for the gas")
    pairs = re.findall(r"\((\d+),(\d+)\)", t3)
    times = _nums(t3.split("Repaired time (min)")[1].splitlines()[0])
    _expect(pairs, 8, "Table 3 damaged lines")
    _write(
        out / "damaged_lines.csv",
        ["bus_a", "bus_b", "repair_min"],
        [[int(a), int(b), float(t)] for (a, b), t in zip(pairs, times, strict=True)],
    )

    gnodes = []
    for ln in _section(text, "Table 4:", "Table 5:").splitlines():
        v = _nums(ln)
        if len(v) in (4, 8):
            for k in range(0, len(v), 4):
                gnodes.append([int(v[k]), *map(float, v[k + 1 : k + 4])])
    gnodes.sort()
    _expect(gnodes, 20, "Table 4 gas nodes")
    _write(
        out / "gas_nodes.csv",
        ["gas_node", "load_kcfh", "pmin_psig", "pmax_psig"],
        gnodes,
    )

    pipes = []
    for ln in _section(text, "Table 5:", "Table 6:").splitlines():
        v = _nums(ln)
        if len(v) in (4, 8):
            for k in range(0, len(v), 4):
                pipes.append([int(v[k]), int(v[k + 1]), int(v[k + 2]), float(v[k + 3])])
    pipes.sort()
    _expect(pipes, 17, "Table 5 pipes")
    _write(
        out / "gas_pipes.csv",
        ["pipe", "from_node", "to_node", "phi_kcf_per_psig"],
        pipes,
    )

    comps = []
    for ln in _section(text, "Table 6:", "Table 7:").splitlines():
        v = _nums(ln)
        if len(v) == 4:
            comps.append([int(v[0]), int(v[1]), int(v[2]), float(v[3])])
    _expect(comps, 2, "Table 6 compressors")
    _write(
        out / "gas_compressors.csv",
        ["compressor", "from_node", "to_node", "ratio"],
        comps,
    )

    srcs = []
    for ln in _section(text, "Table 7:", "Table 8:").splitlines():
        v = _nums(ln)
        if len(v) == 4:
            srcs.append([int(v[0]), int(v[1]), float(v[2]), float(v[3])])
    _expect(srcs, 2, "Table 7 sources")
    _write(
        out / "gas_sources.csv", ["source", "gas_node", "fmax_kcfh", "fmin_kcfh"], srcs
    )

    gens = []
    for ln in _section(text, "Table 8:", "Table 9:").splitlines():
        v = _nums(ln)
        if len(v) == 5:
            gens.append([int(v[0]), float(v[1]), float(v[2]), int(v[3]), int(v[4])])
    _expect(gens, 3, "Table 8 gas-fired generators")
    _write(
        out / "gas_generators.csv",
        ["gen", "pmax_kw", "qmax_kvar", "bus", "gas_node"],
        gens,
    )

    # Table 9: one parameter per row, three storages per row
    t9 = _section(text, "Table 9:", "Table 10:")
    keys = []
    vals = []
    for ln in t9.splitlines():
        v = _nums(ln)
        if len(v) == 3 and not ln.strip().startswith("Storage ID"):
            keys.append(ln.split()[0] if not re.match(NUM, ln.split()[0]) else "?")
            vals.append([float(x) for x in v])
    # rows in PDF order: distribution node, gas node, transportation node,
    # Cap, c_RP max, c_RP min, d_RP max, d_RP min, c_RV max, c_RV min,
    # S_G max, S_G min, eta
    names = [
        "bus",
        "gas_node",
        "transport_node",
        "cap_rp",
        "c_rp_max_kgh",
        "c_rp_min_kgh",
        "d_rp_max_kgh",
        "d_rp_min_kgh",
        "c_rv_max_kgh",
        "c_rv_min_kgh",
        "smax_kg",
        "smin_kg",
        "efficiency",
    ]
    _expect(vals, len(names), "Table 9 storage parameters")
    _write(
        out / "lng_storages.csv",
        ["storage", *names],
        [[s + 1, *[vals[i][s] for i in range(len(names))]] for s in range(3)],
    )

    def damaged(
        start: str, end: str, what: str, n: int, single: bool = False
    ) -> list[list[object]]:
        sec = _section(text, start, end)
        times = _nums(sec.split("Repaired time (min)")[1].splitlines()[0])
        if single:
            ids = _nums(sec.split("Gas source node")[1].splitlines()[0])
            rows = [[int(i), float(t)] for i, t in zip(ids, times, strict=True)]
        else:
            ps = re.findall(r"\((\d+),(\d+)\)", sec)
            rows = [
                [int(a), int(b), float(t)] for (a, b), t in zip(ps, times, strict=True)
            ]
        _expect(rows, n, what)
        return rows

    _write(
        out / "damaged_pipes.csv",
        ["from_node", "to_node", "repair_min"],
        damaged("Table 10:", "Table 11:", "Table 10", 5),
    )
    _write(
        out / "damaged_compressors.csv",
        ["from_node", "to_node", "repair_min"],
        damaged("Table 11:", "Table 12:", "Table 11", 1),
    )
    _write(
        out / "damaged_sources.csv",
        ["gas_node", "repair_min"],
        damaged(
            "Table 12:",
            "3. Parameters for the transportation",
            "Table 12",
            2,
            single=True,
        ),
    )

    edges = []
    for ln in _section(text, "Table 13:", "4. Parameters for trailers").splitlines():
        v = _nums(ln)
        if len(v) == 4:
            edges.append([int(v[0]), int(v[1]), int(v[2]), float(v[3])])
    _expect(edges, 20, "Table 13 transport edges")
    _write(
        out / "transport_edges.csv", ["edge", "node_a", "node_b", "travel_min"], edges
    )

    trailer = (
        _section(text, "4. Parameters for trailers", "\f6")
        if "\f6" in text
        else text[text.index("4. Parameters for trailers") :]
    )
    cap = float(re.search(r"LNG capacity:\s*(" + NUM + r")\s*tons", trailer).group(1))
    rate = float(re.search(r":\s*(" + NUM + r")\s*tons/h", trailer).group(1))
    eff = float(re.search(r"efficiency[^:]*:\s*(" + NUM + ")", trailer).group(1))
    locs = [
        int(x) for x in re.findall(r"#(\d+)", trailer.split("initial locations")[1])
    ]
    _expect(locs, 4, "trailer initial locations")
    _write(
        out / "trailers.csv",
        ["trailer", "capacity_t", "rate_t_per_h", "efficiency", "initial_node"],
        [[k + 1, cap, rate, eff, n] for k, n in enumerate(locs)],
    )

    print(f"sha256({pdf.name}) = {hashlib.sha256(pdf.read_bytes()).hexdigest()}")


if __name__ == "__main__":
    extract(Path(sys.argv[1]), Path(sys.argv[2]))
