"""Extract the small tables of IEEE DataPort ywev-jn88 into data/*.csv.

Run once against the DataPort download (not committed):

    python extract_dataset.py <path>/Dataset.xlsx data/

Writes four CSV extracts (csv module, never hand-joined):

* ``plants.csv``   — Table "Basic information of each power station".
* ``units.csv``    — Table "Main Parameters of the Cascade", one row per
  unit, with the generation vibration ranges parsed into
  ``zone_lo``/``zone_hi`` pairs (``;``-separated, MW).
* ``profiles.csv`` — the 24 h wind / PV / load forecasts (MW).
* ``pareto.csv``   — the published Pareto sets A1..D2, normalised to
  (set, point, joint_output, reciprocal, pvd).

Data fixes (documented in README.md, "Changes made"):

* Excel stored the ranges "60-130" etc. as the numbers -60130; they are
  split back into (60, 130) using the unit's generation limit.
* In sets B1, B2 and D1 the first two Pareto columns are swapped; the
  extract orders them as (joint_output, reciprocal).
"""

import csv
import hashlib
import re
import sys
from pathlib import Path

import openpyxl

UNIT_RE = re.compile(r"(\d+)#")


def _split_negative_range(value: float, pmax: float) -> tuple[float, float]:
    """Undo Excel's "60-130" -> -60130 conversion.

    Tries every split of the digits and keeps the one with
    0 < lo < hi <= pmax (unique for every row of the dataset).
    """
    digits = str(abs(int(value)))
    hits = []
    for k in range(1, len(digits)):
        if digits[k] == "0":
            continue  # "6" + "0130": no leading zero in a printed bound
        lo, hi = float(digits[:k]), float(digits[k:])
        if 0.0 < lo < hi <= pmax:
            hits.append((lo, hi))
    if len(hits) != 1:
        raise ValueError(f"ambiguous vibration range {value} (pmax {pmax})")
    return hits[0]


def _parse_zones(cell: object, pmax: float) -> list[tuple[float, float]]:
    if isinstance(cell, (int, float)):
        return [_split_negative_range(float(cell), pmax)]
    text = str(cell)
    pairs = re.findall(r"\(\s*([\d.]+)\s*,\s*([\d.]+)\s*\)", text)
    if not pairs:
        raise ValueError(f"cannot parse vibration range {text!r}")
    return [(float(a), float(b)) for a, b in pairs]


def _write(path: Path, header: list[str], rows: list[list[object]]) -> None:
    with path.open("w", newline="", encoding="utf-8") as fh:
        writer = csv.writer(fh, lineterminator="\n")
        writer.writerow(header)
        writer.writerows(rows)


def extract(xlsx: Path, out: Path) -> None:
    out.mkdir(parents=True, exist_ok=True)
    wb = openpyxl.load_workbook(xlsx, data_only=True, read_only=True)
    sheets = wb.worksheets

    rows = [r for r in sheets[0].iter_rows(min_row=2, values_only=True) if r[0]]
    _write(
        out / "plants.csv",
        [
            "plant",
            "normal_level_m",
            "dead_level_m",
            "capacity_mw",
            "qmax_m3s",
            "regulation",
        ],
        [list(r[:6]) for r in rows],
    )

    unit_rows: list[list[object]] = []
    plant = ""
    for r in sheets[1].iter_rows(min_row=2, values_only=True):
        if r[1] is None:
            continue
        plant = r[0] or plant
        pmax = float(r[2])
        pump = 0.0 if r[3] in (None, "-") else float(r[3])
        zones = _parse_zones(r[4], pmax)
        for num in UNIT_RE.findall(str(r[1])):
            unit_rows.append(
                [
                    plant,
                    f"{plant}{num}",
                    pmax,
                    pump,
                    ";".join(f"{lo:g}-{hi:g}" for lo, hi in zones),
                ]
            )
    _write(
        out / "units.csv",
        ["plant", "unit", "pmax_mw", "pump_mw", "zones_mw"],
        unit_rows,
    )

    prof = [
        list(r)
        for r in sheets[2].iter_rows(min_row=2, values_only=True)
        if r[0] is not None
    ]
    _write(
        out / "profiles.csv",
        ["hour", "wind_full_mw", "pv_full_mw", "load_mw", "wind_lack_mw", "pv_lack_mw"],
        prof,
    )

    data = [list(r) for r in sheets[3].iter_rows(values_only=True)]
    heads = [i for i, r in enumerate(data) if r[0] in ("A1", "C1")]
    pareto: list[list[object]] = []
    for h in heads:
        for c in (0, 4, 8, 12):
            label = data[h][c]
            for k, r in enumerate(data[h + 2 :], start=1):
                if not isinstance(r[c], (int, float)):
                    break
                a, b, pvd = float(r[c]), float(r[c + 1]), float(r[c + 2])
                joint, recip = (a, b) if a > 1.0 else (b, a)
                pareto.append([label, k, joint, recip, pvd])
    _write(
        out / "pareto.csv",
        ["set", "point", "joint_output", "reciprocal", "pvd_mw"],
        pareto,
    )

    digest = hashlib.sha256(xlsx.read_bytes()).hexdigest()
    print(f"sha256({xlsx.name}) = {digest}")


if __name__ == "__main__":
    extract(Path(sys.argv[1]), Path(sys.argv[2]))
