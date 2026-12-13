# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``ose2gtopt --falla-segments first|all`` (the CenFalPar failure units).

The mini database has one system-wide curve: 5 % @ 300, 5 % @ 350,
10 % @ 450, 80 % @ 500 USD/MWh (``CenITra`` 1..4).
"""

from __future__ import annotations

import csv
import json
import os
import resource
import shutil
import subprocess
from pathlib import Path
from typing import Any

import pytest

from gtopt_shared.demand_tiers import DEFAULT_TIER_SEGMENTS, first_fail_segment
from ose2gtopt.builder import BuildOptions, CaseBuild, build_case
from ose2gtopt.catalog import Catalog
from ose2gtopt.database import OseDatabase
from ose2gtopt.main import main, make_parser

_FULL_CURVE: list[dict[str, Any]] = [
    {"fraction": 0.05, "cost": 300.0},
    {"fraction": 0.05, "cost": 350.0},
    {"fraction": 0.1, "cost": 450.0},
    {"cost": 500.0},
]


def _build(base: Path, **kw: Any) -> CaseBuild:
    return build_case(OseDatabase.load(Catalog.open(base)), BuildOptions(**kw))


def _segments(build: CaseBuild) -> dict[str, Any]:
    return {
        d["name"]: d.get("fail_segments")
        for d in build.planning["system"]["demand_array"]
    }


def test_default_is_first() -> None:
    assert DEFAULT_TIER_SEGMENTS == "first"
    assert BuildOptions().falla_segments == "first"
    args = make_parser().parse_args(["convert", "db", "-o", "out"])
    assert args.falla_segments == "first"


def test_parser_choices() -> None:
    args = make_parser().parse_args(
        ["convert", "db", "-o", "out", "--falla-segments", "all"]
    )
    assert args.falla_segments == "all"
    with pytest.raises(SystemExit):  # no sibling split for OSE2000
        make_parser().parse_args(
            ["convert", "db", "-o", "out", "--falla-segments", "split"]
        )


def test_first_one_segment_at_first_cost(flat_dir: Path) -> None:
    build = _build(flat_dir, falla_segments="first")
    segs = _segments(build)
    assert segs
    for curve in segs.values():
        assert curve == [{"fraction": 1.0, "cost": 300.0}]
        assert curve == first_fail_segment(300.0)
    # VOLL of the elastic slacks: the cheapest unit in both modes
    model = build.planning["options"]["model_options"]
    assert model["demand_fail_cost"] == pytest.approx(300.0)


def test_all_full_curve(flat_dir: Path) -> None:
    build = _build(flat_dir, falla_segments="all")
    for curve in _segments(build).values():
        assert curve == _FULL_CURVE
    model = build.planning["options"]["model_options"]
    assert model["demand_fail_cost"] == pytest.approx(300.0)


def test_bad_mode(flat_dir: Path) -> None:
    with pytest.raises(ValueError, match="falla_segments"):
        _build(flat_dir, falla_segments="split")


def _reordered_db(tmp_path: Path) -> Path:
    """The mini database with the failure units out of cost order."""
    base = tmp_path / "db"
    shutil.copytree(Path(__file__).parent / "data" / "mini_ose", base)
    (base / "Cen" / "Falla" / "CenFalPar.csv").write_text(
        "CenINum,CenSis,CenBar,CenFOpe,CenITra,Cen%Dem,CenCVar,CenAux,,\n"
        "1,*,*,T,2,5,300,CNE,,\n"
        "2,*,*,T,1,95,400,CNE,,\n",
        encoding="latin-1",
    )
    return base


def test_first_is_source_order_not_cheapest(tmp_path: Path) -> None:
    build = _build(_reordered_db(tmp_path), falla_segments="first")
    for curve in _segments(build).values():
        assert curve == [{"fraction": 1.0, "cost": 400.0}]  # CenITra 1
    assert any("not the cheapest" in i for i in build.issues)
    model = build.planning["options"]["model_options"]
    assert model["demand_fail_cost"] == pytest.approx(300.0)


# -- end to end: solve both modes ------------------------------------------


def _gtopt_bin() -> str | None:
    found = os.environ.get("GTOPT_BIN")
    return found if found and Path(found).is_file() else None


def _short_db(tmp_path: Path, factor: float) -> Path:
    """The mini database with the Norte 220 demand scaled by *factor*."""
    base = tmp_path / f"db_x{factor:g}"
    shutil.copytree(Path(__file__).parent / "data" / "mini_ose", base)
    path = base / "Dem" / "Industrial" / "DemIndDatOpe.csv"
    with path.open(newline="", encoding="latin-1") as fh:
        rows = list(csv.reader(fh))
    for row in rows[1:]:
        if row[4] == "Norte 220":
            row[8:] = [f"{float(v) * factor:g}" for v in row[8:]]
    with path.open("w", newline="", encoding="latin-1") as fh:
        csv.writer(fh).writerows(rows)
    return base


def _solve(binary: str, base: Path, out: Path, mode: str) -> float:
    rc = main(
        [
            "convert",
            str(base),
            "-o",
            str(out),
            "--last-stage",
            "2007-02",
            "--simulations",
            "1",
            "--method",
            "monolithic",
            "--falla-segments",
            mode,
        ]
    )
    assert rc == 0
    plan = json.loads((out / f"{out.name}.json").read_text())
    assert all(
        len(d["fail_segments"]) == (1 if mode == "first" else 4)
        for d in plan["system"]["demand_array"]
    )
    _soft, hard = resource.getrlimit(resource.RLIMIT_CORE)
    resource.setrlimit(resource.RLIMIT_CORE, (hard, hard))
    done = subprocess.run(  # noqa: S603 - argument list, no shell
        [binary, f"{out.name}.json", "--solver", "highs"],
        cwd=out,
        capture_output=True,
        text=True,
        check=False,
    )
    assert done.returncode == 0, done.stdout[-3000:] + done.stderr[-3000:]
    with (out / "results" / "solution.csv").open(newline="") as fh:
        return sum(float(r["obj_value"]) for r in csv.DictReader(fh))


@pytest.mark.integration
def test_first_vs_all_objective(tmp_path: Path) -> None:
    binary = _gtopt_bin()
    if binary is None:
        pytest.skip("GTOPT_BIN not set")
    # no shortage: the failure curve is never used, same objective
    base = _short_db(tmp_path, 1.0)
    first = _solve(binary, base, tmp_path / "ok_first", "first")
    every = _solve(binary, base, tmp_path / "ok_all", "all")
    assert first == pytest.approx(every, rel=1e-9)
    # Norte 220 x 30: the shortage goes well past the first 5 % tier, so
    # the full curve (350 / 450 / 500 USD/MWh) costs more than 300 flat
    base = _short_db(tmp_path, 30.0)
    first = _solve(binary, base, tmp_path / "short_first", "first")
    every = _solve(binary, base, tmp_path / "short_all", "all")
    assert every > first * (1.0 + 1e-3)
