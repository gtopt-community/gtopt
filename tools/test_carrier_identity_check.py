# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/carrier_identity_check.py.

No solves: a fake ``gtopt`` writes a tiny LP and output tree, or fails,
as each fake planning JSON asks; ``compare`` runs on hand-made trees.
"""

from __future__ import annotations

import json
import os
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

# pylint: disable=wrong-import-position
import carrier_identity_check as cic

FAKE_GTOPT = """\
import json, pathlib, sys
argv = sys.argv[1:]
plan = json.loads(pathlib.Path(argv[0]).read_text())
lp = pathlib.Path(argv[argv.index("-l") + 1])
out = pathlib.Path(argv[argv.index("-d") + 1])
fake = plan.get("fake", {})
if fake.get("rc"):
    print("[2026-12-05 10:00:00.000] [info] loading " + str(out))
    print("[2026-12-05 10:00:00.%03d] [error] " % fake.get("ms", 1) + fake["msg"])
    sys.exit(fake["rc"])
lp.parent.mkdir(parents=True, exist_ok=True)
pathlib.Path(str(lp) + ".lp").write_text("min: x;\\n")
out.mkdir(parents=True, exist_ok=True)
(out / "solution.csv").write_text("obj_value\\n%s\\n" % fake.get("obj", 1.0))
(out / "cascade_progress.json").write_text(json.dumps({
    "schema_version": 1,
    "run_id": str(id(plan)) + str(lp),
    "levels": [{"index": 0, "cuts_file": str(out / "cuts" / "l0.csv")}],
}))
"""


@pytest.fixture(name="gtopt")
def fixture_gtopt(tmp_path: Path) -> Path:
    exe = tmp_path / "bin" / "gtopt"
    exe.parent.mkdir()
    exe.write_text(f"#!{sys.executable}\n{FAKE_GTOPT}", encoding="utf-8")
    exe.chmod(0o755)
    return exe


def _case(root: Path, rel: str, fake: dict[str, object] | None = None) -> Path:
    """A case dir ``root/rel`` holding ``<leaf>.json``."""
    d = root / rel
    d.mkdir(parents=True, exist_ok=True)
    (d / f"{d.name}.json").write_text(json.dumps({"fake": fake or {}}))
    return d


def _snapshot(gtopt: Path, out: Path, root: Path, *cases: str, jobs: int = 2) -> int:
    return cic.main(
        [
            "snapshot",
            "--gtopt",
            str(gtopt),
            "--out",
            str(out),
            "--root",
            str(root),
            "-j",
            str(jobs),
            *cases,
        ]
    )


# ── item 2: unique keys ─────────────────────────────────────────────────


def test_case_keys_are_relative_paths(tmp_path: Path) -> None:
    a = _case(tmp_path, "cases/ieee9b_line_limit/full")
    b = _case(tmp_path, "cases/line_limit_tolls/full")
    ka, kb = cic.case_key(a, tmp_path), cic.case_key(b, tmp_path)
    assert ka == "cases__ieee9b_line_limit__full"
    assert kb == "cases__line_limit_tolls__full"
    plan = cic.case_key(b / "full.json", tmp_path)
    assert plan == "cases__line_limit_tolls__full__full"
    # outside the root: from the last 'cases' component on
    other = tmp_path / "elsewhere"
    other.mkdir()
    assert cic.case_key(a, other) == ka


def test_duplicate_keys_fail_loudly(tmp_path: Path) -> None:
    a = _case(tmp_path, "cases/x/full")
    with pytest.raises(ValueError, match="same snapshot key"):
        cic.check_unique_keys([str(a), str(a) + "/"], tmp_path)
    # a variant label keeps them apart
    keys = cic.check_unique_keys([str(a), f"{a}@v:k=1"], tmp_path)
    assert keys == ["cases__x__full", "cases__x__full@v"]


def test_two_full_cases_do_not_collide(gtopt: Path, tmp_path: Path) -> None:
    a = _case(tmp_path, "cases/ieee9b_line_limit/full", {"obj": 1})
    b = _case(tmp_path, "cases/line_limit_tolls/full", {"obj": 2})
    out = tmp_path / "snap"
    assert _snapshot(gtopt, out, tmp_path, str(a), str(b)) == 0
    dirs = sorted(p.name for p in out.iterdir() if p.is_dir())
    assert dirs == ["cases__ieee9b_line_limit__full", "cases__line_limit_tolls__full"]


# ── item 1: failed and missing cases by name, count check ──────────────


def test_snapshot_lists_failed_cases(
    gtopt: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ok = _case(tmp_path, "cases/ok")
    bad = _case(tmp_path, "cases/bad", {"rc": 3, "msg": "infeasible LP"})
    bad2 = _case(tmp_path, "cases/bad2", {"rc": 1, "msg": "parse error"})
    out = tmp_path / "snap"
    rc = _snapshot(gtopt, out, tmp_path, str(ok), str(bad), str(bad2), jobs=3)
    assert rc == 1
    text = capsys.readouterr().out
    assert "1/3 cases ran ok" in text
    assert "cases__bad: rc=3: infeasible LP" in text
    assert "cases__bad2: rc=1: parse error" in text
    index = json.loads((out / cic.SNAPSHOT_INDEX).read_text())
    assert [c["key"] for c in index["cases"]] == [
        "cases__ok",
        "cases__bad",
        "cases__bad2",
    ]
    assert [c["rc"] for c in index["cases"]] == [0, 3, 1]


def test_snapshot_unreadable_case_is_named(
    gtopt: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ok = _case(tmp_path, "cases/ok")
    empty = tmp_path / "cases" / "empty"
    empty.mkdir(parents=True)
    rc = _snapshot(gtopt, tmp_path / "snap", tmp_path, str(ok), str(empty))
    assert rc == 1
    assert "cases__empty: not run" in capsys.readouterr().out


def test_compare_names_missing_cases_and_checks_count(
    gtopt: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    a = _case(tmp_path, "cases/a")
    b = _case(tmp_path, "cases/b")
    c = _case(tmp_path, "cases/c")
    before, after = tmp_path / "before", tmp_path / "after"
    assert _snapshot(gtopt, before, tmp_path, str(a), str(b), str(c)) == 0
    # the 'after' run lost case c (e.g. an xargs worker died)
    assert _snapshot(gtopt, after, tmp_path, str(a), str(b)) == 0
    capsys.readouterr()
    rc = cic.main(["compare", str(before), str(after), "--root", str(tmp_path)])
    assert rc == 1
    captured = capsys.readouterr()
    assert "MISSING in after (1):\n  cases__c" in captured.out
    assert "2/3 cases identical" in captured.out
    assert "compared 2 cases, expected 3" in captured.err


def test_compare_against_case_list(gtopt: Path, tmp_path: Path) -> None:
    a = _case(tmp_path, "cases/a")
    b = _case(tmp_path, "cases/b")
    before, after = tmp_path / "before", tmp_path / "after"
    for snap in (before, after):
        assert _snapshot(gtopt, snap, tmp_path, str(a)) == 0
    # both snapshots skipped b: only the case list can tell
    report = cic.compare_snapshots(before, after, expected=["cases__a", "cases__b"])
    assert report.keys("missing_before") == ["cases__b"]
    assert report.compared == 1
    assert not report.ok()
    cases_file = tmp_path / "cases.txt"
    cases_file.write_text(f"# list\n{a}\n{b}  # second\n")
    rc = cic.main(
        [
            "compare",
            str(before),
            str(after),
            "--root",
            str(tmp_path),
            "--cases-file",
            str(cases_file),
        ]
    )
    assert rc == 1
    # a snapshot case that is not in the list is an error too
    report = cic.compare_snapshots(before, after, expected=[])
    assert report.unexpected() == ["cases__a"]
    assert not report.ok()


def test_compare_identical_ok(gtopt: Path, tmp_path: Path) -> None:
    a = _case(tmp_path, "cases/a", {"obj": 5})
    before, after = tmp_path / "before", tmp_path / "after"
    for snap in (before, after):
        assert _snapshot(gtopt, snap, tmp_path, str(a)) == 0
    assert cic.main(["compare", str(before), str(after)]) == 0


def test_compare_reports_a_difference(gtopt: Path, tmp_path: Path) -> None:
    a = _case(tmp_path, "cases/a", {"obj": 5})
    before, after = tmp_path / "before", tmp_path / "after"
    assert _snapshot(gtopt, before, tmp_path, str(a)) == 0
    _case(tmp_path, "cases/a", {"obj": 6})
    assert _snapshot(gtopt, after, tmp_path, str(a)) == 0
    report = cic.compare_snapshots(before, after)
    assert report.keys("different") == ["cases__a"]
    assert any("solution.csv:2" in d for d in report.results[0].detail)


# ── item 3: cascade_progress.json ───────────────────────────────────────


def test_cascade_progress_is_normalised(gtopt: Path, tmp_path: Path) -> None:
    """run_id and the snapshot path differ run to run: not a difference."""
    a = _case(tmp_path, "cases/reserve_cascade_hydro")
    before, after = tmp_path / "before", tmp_path / "after"
    for snap in (before, after):
        assert _snapshot(gtopt, snap, tmp_path, str(a)) == 0
    key = "cases__reserve_cascade_hydro"
    raw_b = (before / key / "output" / "cascade_progress.json").read_text()
    raw_a = (after / key / "output" / "cascade_progress.json").read_text()
    assert raw_b != raw_a
    report = cic.compare_snapshots(before, after)
    assert report.keys("identical") == [key]


def test_cascade_progress_real_change_still_differs(tmp_path: Path) -> None:
    def write(root: Path, run_id: str, iters: int) -> Path:
        path = root / "cascade_progress.json"
        root.mkdir(parents=True)
        path.write_text(
            json.dumps(
                {
                    "run_id": run_id,
                    "levels": [{"iters": iters, "cuts_file": f"{root}/cuts/l0.csv"}],
                }
            )
        )
        return path

    b = write(tmp_path / "b", "r1", 4)
    a = write(tmp_path / "a", "r2", 4)
    assert cic.first_difference(b, a, (b.parent, a.parent)) is None
    a2 = write(tmp_path / "a2", "r3", 5)
    diff = cic.first_difference(b, a2, (b.parent, a2.parent))
    assert diff is not None
    assert "iters" in diff[1]


# ── item 4: same failure on both sides ──────────────────────────────────


def test_same_failure_reported_apart(
    gtopt: Path, tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    ok = _case(tmp_path, "cases/ok")
    bad = _case(tmp_path, "cases/bad", {"rc": 3, "msg": "LP is infeasible"})
    before, after = tmp_path / "before", tmp_path / "after"
    assert _snapshot(gtopt, before, tmp_path, str(ok), str(bad)) == 1
    # the timestamp of the error line differs; the message does not
    _case(tmp_path, "cases/bad", {"rc": 3, "msg": "LP is infeasible", "ms": 999})
    assert _snapshot(gtopt, after, tmp_path, str(ok), str(bad)) == 1
    capsys.readouterr()
    report = cic.compare_snapshots(before, after)
    assert report.keys("identical") == ["cases__ok"]
    assert report.keys("same_failure") == ["cases__bad"]
    assert report.results[0].detail == ["rc=3: LP is infeasible"]
    assert report.ok()
    assert not report.ok(strict=True)
    assert cic.main(["compare", str(before), str(after)]) == 0
    text = capsys.readouterr().out
    assert "1/2 cases identical, 1 same failure" in text
    assert "SAME FAILURE on both sides" in text
    assert cic.main(["compare", "--strict", str(before), str(after)]) == 1


def test_failure_message_or_exit_code_change(gtopt: Path, tmp_path: Path) -> None:
    bad = _case(tmp_path, "cases/bad", {"rc": 3, "msg": "LP is infeasible"})
    before, after = tmp_path / "before", tmp_path / "after"
    _snapshot(gtopt, before, tmp_path, str(bad))
    _case(tmp_path, "cases/bad", {"rc": 3, "msg": "LP is unbounded"})
    _snapshot(gtopt, after, tmp_path, str(bad))
    report = cic.compare_snapshots(before, after)
    assert report.keys("failure_changed") == ["cases__bad"]
    assert not report.ok()
    _case(tmp_path, "cases/bad", {"rc": 4, "msg": "LP is unbounded"})
    _snapshot(gtopt, after, tmp_path, str(bad))
    report = cic.compare_snapshots(before, after)
    assert report.keys("exit_code") == ["cases__bad"]
    assert report.results[0].detail[0] == "rc 3 -> 4"


def test_failure_message_strips_log_prefix(tmp_path: Path) -> None:
    d = tmp_path / "case"
    d.mkdir()
    (d / "run.log").write_text(
        f"[t1] [info] reading {d}/x.json\n"
        f"[t2] [error] cannot open {d}/missing.parquet\n"
        "done\n"
    )
    assert cic.failure_message(d) == "cannot open <snapshot>/missing.parquet"
    assert cic.failure_message(tmp_path / "nowhere") == ""


def test_old_snapshot_without_index(tmp_path: Path) -> None:
    """Snapshots without snapshot_cases.json still compare (no count)."""
    for side in ("before", "after"):
        d = tmp_path / side / "k"
        d.mkdir(parents=True)
        (d / "cmd.json").write_text(json.dumps({"rc": 0}))
        (d / "x.lp").write_text("min: x;\n")
    report = cic.compare_snapshots(tmp_path / "before", tmp_path / "after")
    assert report.expected is None
    assert report.ok()


def test_snapshot_needs_cases(gtopt: Path, tmp_path: Path) -> None:
    assert cic.main(["snapshot", "--gtopt", str(gtopt), "--out", str(tmp_path)]) == 2


def test_cases_file_lists_unique_keys() -> None:
    """The checked-in case list has unique snapshot keys."""
    repo = Path(__file__).resolve().parent.parent
    specs = cic.read_cases_file(repo / "tools" / "carrier_identity_cases.txt")
    keys = cic.check_unique_keys(specs, repo)
    assert len(keys) == len(specs)
    assert os.sep not in "".join(keys)
