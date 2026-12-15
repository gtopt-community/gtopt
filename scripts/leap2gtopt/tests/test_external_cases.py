# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end tests on real LEAP data kept outside the repository.

Set ``LEAP2GTOPT_CASES_DIR`` to one or more directories (``os.pathsep``
separated).  Each is a case directory (it holds ``case.json``) or a
directory of case directories.  Without it these tests are skipped, like
the ``GTOPT_CASES_DIR`` cases.  ``GTOPT_BIN`` adds the gtopt solve and the
balance check.

``case.json``::

    {"name": "...", "size": "small" | "medium",
     "inputs": ["inputs.csv", "../dir"],      # relative to the case dir
     "sheets": ["Datos LEAP"],                # optional
     "scenario": "Baseline", "base_year": 2010, "years": "2010-2040",
     "fuel_map": "fuel_map.json",             # optional
     "branch_prefix": "Household",            # optional, prepended to items
     "expected": "expected.csv", "unit": "Million GJ",
     "abs_tol": 0.06, "rel_tol": 0.01}

``expected.csv`` (``kind, item, year, value`` + optional ``abs_tol`` /
``rel_tol`` / ``sector`` per row; ``sector`` restricts ``fuel`` and
``branch`` rows to one demand sector), kinds:

- ``fuel``: final energy of a catalogue fuel (``TOTAL`` = all fuels);
- ``branch``: final energy below a demand branch (``A\\B``);
- ``leap_check``: a row item of ``leap_check.csv`` (LEAP results export);
  ``value`` is ignored and the converter's relative difference is checked.

A row passes when ``|ours - value| <= max(abs_tol, rel_tol * |value|)``.
"""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from gtopt_shared.committed_csv import resolve_csv_path
from leap2gtopt.balance import read_balance
from leap2gtopt.main import main
from leap2gtopt.units import energy_factor

pytestmark = pytest.mark.integration


def _case_dirs() -> list[Path]:
    out: list[Path] = []
    for root in filter(
        None, os.environ.get("LEAP2GTOPT_CASES_DIR", "").split(os.pathsep)
    ):
        path = Path(root).expanduser()
        if (path / "case.json").is_file():
            out.append(path)
        elif path.is_dir():
            out.extend(sorted(p.parent for p in path.glob("*/case.json")))
    return out


def _params() -> list[Any]:
    cases = _case_dirs()
    if not cases:
        return [
            pytest.param(
                None, marks=pytest.mark.skip(reason="set LEAP2GTOPT_CASES_DIR")
            )
        ]
    params = []
    for case in cases:
        spec = json.loads((case / "case.json").read_text(encoding="utf-8"))
        marks = [pytest.mark.slow] if spec.get("size") == "medium" else []
        params.append(pytest.param(case, id=spec.get("name", case.name), marks=marks))
    return params


def _convert(case: Path, spec: dict[str, Any], out: Path) -> None:
    argv = ["convert", *(str(case / p) for p in spec["inputs"]), "-o", str(out)]
    argv += ["--slices", spec.get("slices", "annual")]
    if spec.get("sheets"):
        argv += ["--sheets", *spec["sheets"]]
    for key, flag in (
        ("scenario", "--scenario"),
        ("base_year", "--base-year"),
        ("years", "--years"),
    ):
        if spec.get(key) is not None:
            argv += [flag, str(spec[key])]
    if spec.get("fuel_map"):
        argv += ["--fuel-map", str(case / spec["fuel_map"])]
    assert main(argv) == 0


def _ours(
    kind: str, item: str, year: int, final: pd.DataFrame, check: pd.DataFrame
) -> float:
    if kind == "leap_check":
        row = check[(check["item"] == item) & (check["year"] == year)]
        assert len(row) == 1, (item, year)
        return float(row["rel_diff"].iloc[0])
    sel = final[final["year"] == year]
    if kind == "fuel":
        return float(
            sel["value_tj"].sum()
            if item == "TOTAL"
            else sel.loc[sel["fuel"] == item, "value_tj"].sum()
        )
    if kind == "branch":
        mask = (sel["branch"] == item) | sel["branch"].str.startswith(item + "\\")
        return float(sel.loc[mask, "value_tj"].sum())
    raise ValueError(f"unknown expected kind {kind!r}")


def _compare(spec: dict[str, Any], case: Path, out: Path) -> pd.DataFrame:
    exp = pd.read_csv(case / spec["expected"])
    final = pd.read_parquet(out / "final_energy.parquet")
    check_path = resolve_csv_path(out / "leap_check.csv")
    check = pd.read_csv(check_path) if check_path.exists() else pd.DataFrame()
    to_unit = 1.0 / energy_factor(spec["unit"])
    prefix = spec.get("branch_prefix")
    rows = []
    for rec in exp.to_dict("records"):
        kind, item, year = rec["kind"], str(rec["item"]), int(rec["year"])
        if kind == "branch" and prefix:
            item = f"{prefix}\\{item}"
        sector = rec.get("sector")
        scoped = (
            final if not isinstance(sector, str) else final[final["sector"] == sector]
        )
        ours = _ours(kind, item, year, scoped, check)
        if kind == "leap_check":
            value, ours_v = 0.0, ours
        else:
            value, ours_v = float(rec["value"]), ours * to_unit
        abs_tol = rec.get("abs_tol", spec.get("abs_tol", 0.0))
        rel_tol = rec.get("rel_tol", spec.get("rel_tol", 0.0))
        abs_tol = spec.get("abs_tol", 0.0) if pd.isna(abs_tol) else float(abs_tol)
        rel_tol = spec.get("rel_tol", 0.0) if pd.isna(rel_tol) else float(rel_tol)
        limit = rel_tol if kind == "leap_check" else max(abs_tol, rel_tol * abs(value))
        rows.append((kind, item, year, value, ours_v, abs(ours_v - value) <= limit))
    return pd.DataFrame(
        rows, columns=["kind", "item", "year", "expected", "ours", "ok"]
    )


@pytest.mark.parametrize("case", _params())
def test_external_case(case: Path, tmp_path: Path) -> None:
    spec = json.loads((case / "case.json").read_text(encoding="utf-8"))
    out = tmp_path / spec.get("name", "case")
    _convert(case, spec, out)
    table = _compare(spec, case, out)
    table.to_csv(tmp_path / "comparison.csv", index=False)
    bad = table[~table["ok"]]
    assert bad.empty, f"{len(bad)} of {len(table)} values off:\n{bad.to_string()}"

    gtopt = os.environ.get("GTOPT_BIN", "")
    if not gtopt or not Path(gtopt).is_file():
        return
    planning = json.loads(
        (out / "leap2gtopt_manifest.json").read_text(encoding="utf-8")
    )["planning"]
    proc = subprocess.run(
        ["bash", "-c", f'ulimit -c unlimited; exec "{gtopt}" "{planning}"'],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert proc.returncode == 0, proc.stderr[-2000:]
    bal = read_balance(out)
    d0 = pd.read_parquet(out / "d0.parquet")
    tfc = bal[bal["flow"] == "TFC"].groupby(["year", "carrier"])["value_tj"].sum()
    want = d0.groupby(["year", "fuel"])["value_tj"].sum()
    want.index.names = ["year", "carrier"]
    joined = pd.concat({"served": tfc, "d0": want}, axis=1).fillna(0.0)
    assert (joined["served"] - joined["d0"]).abs().max() <= 1e-4 * max(
        1.0, joined["d0"].abs().max()
    )
    assert (
        bal[bal["flow"] == "UNMET"]["value_tj"].abs().sum() <= 1e-6 * joined["d0"].sum()
    )
