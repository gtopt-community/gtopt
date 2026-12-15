# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/nightly_crosscheck.py (profiling x coverage join).

Run:  cd tools && python -m pytest test_nightly_crosscheck.py -q
"""

from __future__ import annotations

import csv
import json
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent))

# pylint: disable=wrong-import-position,redefined-outer-name
import nightly_crosscheck as nc

CALLGRIND = """\
# callgrind format
version: 1
creator: callgrind-3.26.0
positions: line
events: Ir Dr
summary: 1000 10

ob=(1) /bin/gtopt
fl=(1) {root}/source/hot.cpp
fn=(1) gtopt::solve()
10 100 1
+2 300
cfn=(2) gtopt::helper()
calls=5 20
* 400
fi=(2) {root}/include/gtopt/inl.hpp
5 50
fe=(1)
-3 0
fn=(2)
cfl=(3) /usr/include/c++/vector
cfn=(3) std::vector::push_back
calls=1 0
20 100
fl=(3)
fn=(3)
1 50
"""

LCOV = """\
SF:{root}/source/hot.cpp
DA:10,4
DA:12,0
DA:20,7
DA:30,2
LF:4
LH:3
FNF:2
FNH:1
BRF:4
BRH:2
end_of_record
SF:{root}/include/gtopt/inl.hpp
DA:5,0
LF:1
LH:0
end_of_record
"""

TIMING = """\
=== Repetition 1 ===
\tElapsed (wall clock) time (h:mm:ss or m:ss): 0:01.50
\tMaximum resident set size (kbytes): 20480
\tExit status: 0

=== Repetition 2 ===
\tElapsed (wall clock) time (h:mm:ss or m:ss): 0:02.50
\tMaximum resident set size (kbytes): 30720
\tExit status: 0
"""


@pytest.fixture
def tree(tmp_path: Path) -> Path:
    """Fake repo + profiling dir + coverage.info."""
    root = tmp_path / "repo"
    (root / "source").mkdir(parents=True)
    (root / "include" / "gtopt").mkdir(parents=True)
    (root / "source" / "hot.cpp").write_text("x\n", encoding="utf-8")
    (root / "include" / "gtopt" / "inl.hpp").write_text("x\n", encoding="utf-8")
    case = tmp_path / "prof" / "case1"
    case.mkdir(parents=True)
    (case / "callgrind.out").write_text(CALLGRIND.format(root=root), encoding="utf-8")
    (case / "timing.txt").write_text(TIMING, encoding="utf-8")
    (tmp_path / "coverage.info").write_text(LCOV.format(root=root), encoding="utf-8")
    return tmp_path


def test_parse_callgrind(tree: Path) -> None:
    """Relative positions, inlined files, calls and name compression."""
    root = tree / "repo"
    prof = nc.parse_callgrind(tree / "prof" / "case1" / "callgrind.out")
    assert prof.total_ir == 1000
    hot = f"{root}/source/hot.cpp"
    assert prof.line_self[(hot, 10)] == 100
    assert prof.line_self[(hot, 12)] == 300
    # call cost goes to the inclusive cost of the call site only
    assert prof.line_self[(hot, 12)] == 300
    assert prof.line_incl[(hot, 12)] == 700
    assert prof.line_self[(f"{root}/include/gtopt/inl.hpp", 5)] == 50
    solve = prof.functions["gtopt::solve()"]
    assert solve.self_ir == 450
    assert solve.incl_ir == 850
    assert prof.functions["gtopt::helper()"].incl_ir == 100
    assert prof.functions["std::vector::push_back"].self_ir == 50


def test_parse_timing(tree: Path) -> None:
    """Median wall, max RSS, exit status."""
    t = nc.parse_timing(tree / "prof" / "case1" / "timing.txt")
    assert t["reps"] == 2
    assert t["wall_s_median"] == pytest.approx(2.0)
    assert t["rss_mb_max"] == pytest.approx(30.0)
    assert t["exit_status"] == 0


def test_path_mapper(tree: Path) -> None:
    """Roots, marker fallback and the gtopt-only filter."""
    root = tree / "repo"
    m = nc.PathMapper([str(root)])
    assert m(f"{root}/source/hot.cpp") == "source/hot.cpp"
    assert m("/other/checkout/source/hot.cpp") == "source/hot.cpp"
    assert m("/other/checkout/source/missing.cpp") is None
    assert m("/usr/include/c++/vector") is None


def test_join(tree: Path) -> None:
    """The four cross-check categories and the trend vs a previous night."""
    out = tree / "xc"
    prev = tree / "prev.json"
    prev.write_text(json.dumps({"hot_uncovered_lines": 0}), encoding="utf-8")
    rc = nc.main(
        [
            "join",
            "--profiling-dir",
            str(tree / "prof"),
            "--coverage-info",
            str(tree / "coverage.info"),
            "--repo-root",
            str(tree / "repo"),
            "--out-dir",
            str(out),
            "--md",
            str(out / "summary.md"),
            "--prev-json",
            str(prev),
            "--hot-line-pct",
            "1",
        ]
    )
    assert rc == 0
    summary = json.loads((out / "summary.json").read_text(encoding="utf-8"))
    # hot.cpp:12 (70% incl, 0 hits) and inl.hpp:5 (5%, 0 hits)
    assert summary["hot_uncovered"] == [
        "source/hot.cpp:12",
        "include/gtopt/inl.hpp:5",
    ]
    assert summary["used_uncovered_lines"] == 2
    # hot.cpp:30 is covered but never executed by the profile
    assert summary["covered_unused_lines"] == 1
    # line 20 executes in helper(); line 10 in solve(): both covered
    assert summary["profiled_gtopt_lines"] == 4
    fns = {f["name"]: f for f in summary["hot_functions"]}
    assert "std::vector::push_back" not in fns
    assert fns["gtopt::solve()"]["incl_pct"] == pytest.approx(85.0)
    assert fns["gtopt::solve()"]["coverage_pct"] == pytest.approx(100 / 3, abs=0.1)
    md = (out / "summary.md").read_text(encoding="utf-8")
    assert "Δ +2 vs previous night ⚠" in md
    with (out / "hot_uncovered.csv").open(encoding="utf-8") as fh:
        rows = list(csv.DictReader(fh))
    assert rows[0]["file"] == "source/hot.cpp"
    assert rows[0]["line"] == "12"


def test_profile_trend(tree: Path) -> None:
    """Regression flag above the threshold."""
    prev = tree / "prev.json"
    prev.write_text(
        json.dumps({"cases": {"case1": {"wall_s_median": 1.0, "rss_mb_max": 29.0}}}),
        encoding="utf-8",
    )
    md = tree / "p.md"
    rc = nc.main(
        [
            "profile",
            "--profiling-dir",
            str(tree / "prof"),
            "--out-json",
            str(tree / "p.json"),
            "--md",
            str(md),
            "--prev-json",
            str(prev),
        ]
    )
    assert rc == 0
    text = md.read_text(encoding="utf-8")
    assert "case1: wall +100.0%" in text
    assert "RSS" in text and "case1: RSS" not in text  # +3.4% < 10%
    data = json.loads((tree / "p.json").read_text(encoding="utf-8"))
    assert data["cases"]["case1"]["total_ir"] == 1000
    assert data["cases"]["case1"]["top_functions"][0]["name"] == "gtopt::solve()"


def test_coverage_trend(tree: Path) -> None:
    """lcov + coverage.py totals, drop flagged."""
    py = tree / "cov.json"
    py.write_text(json.dumps({"totals": {"percent_covered": 95.5}}), encoding="utf-8")
    prev = tree / "prev.json"
    prev.write_text(
        json.dumps({"cpp_lines": 70.0, "python_total": 95.0}), encoding="utf-8"
    )
    md = tree / "c.md"
    rc = nc.main(
        [
            "coverage",
            "--lcov-info",
            str(tree / "coverage.info"),
            "--py-coverage-json",
            str(py),
            "--out-json",
            str(tree / "c.json"),
            "--md",
            str(md),
            "--prev-json",
            str(prev),
        ]
    )
    assert rc == 0
    data = json.loads((tree / "c.json").read_text(encoding="utf-8"))
    assert data["cpp_lines"] == pytest.approx(60.0)
    assert data["cpp_functions"] == pytest.approx(50.0)
    assert data["python_total"] == pytest.approx(95.5)
    text = md.read_text(encoding="utf-8")
    assert "**Coverage drops:** cpp_lines -10.00 pp" in text
    assert "python_total" in text


def test_no_previous(tree: Path) -> None:
    """Missing / unreadable previous summary is handled."""
    md = tree / "c.md"
    assert (
        nc.main(
            [
                "coverage",
                "--out-json",
                str(tree / "c.json"),
                "--md",
                str(md),
                "--prev-json",
                str(tree / "nope.json"),
            ]
        )
        == 0
    )
    assert "No coverage data today." in md.read_text(encoding="utf-8")
