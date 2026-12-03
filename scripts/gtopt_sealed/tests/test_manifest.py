# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of gtopt_sealed._manifest: write, verify, tamper detection."""

from __future__ import annotations

import json
import os
import subprocess
from pathlib import Path

import pytest

from gtopt_sealed import _manifest as m
from gtopt_sealed.tests.conftest import make_tree

TS = "2026-12-02T00:00:00Z"


def _seal(prefix: Path) -> Path:
    return m.write_manifest(prefix, {"internal": {"x": 1}}, TS)


def test_safe_rel() -> None:
    assert m.safe_rel("lib/pkg/a.py")
    for bad in ("", "/abs", "a/../b", "a//b", "./a", "a\\b", "a\nb", "a\0b"):
        assert not m.safe_rel(bad), bad


def test_write_and_verify_clean(tree: Path) -> None:
    path = _seal(tree)
    assert path == m.manifest_path(tree)
    doc = json.loads(path.read_text())
    assert doc["_type"] == m.STATEMENT_TYPE
    names = [s["name"] for s in doc["subject"]]
    assert "lib/pkg/m0.py" in names and "bin/tool" in names
    internal = doc["predicate"]["buildDefinition"]["internalParameters"]
    assert internal["format"] == m.FORMAT and internal["x"] == 1
    assert doc["predicate"]["runDetails"]["metadata"]["finishedOn"] == TS
    rep = m.verify_tree(tree)
    assert rep.ok, rep.problems
    assert rep.checked == len(names)


def test_sums_file_checks_with_sha256sum(tree: Path) -> None:
    _seal(tree)
    out = subprocess.run(
        ["sha256sum", "-c", "--quiet", f"{m.STATE_DIR}/{m.SUMS_NAME}"],
        cwd=tree,
        capture_output=True,
        text=True,
        check=False,
    )
    assert out.returncode == 0, out.stdout + out.stderr


@pytest.mark.parametrize(
    "tamper, expect",
    [
        (lambda p: (p / "lib/pkg/m1.py").write_text("X = 666\n"), "modified"),
        (lambda p: (p / "lib/pkg/m1.py").unlink(), "missing"),
        (
            lambda p: (p / "lib/pkg/evil.pth").write_text("import os\n"),
            "not in the manifest",
        ),
        (lambda p: os.chmod(p / "lib/pkg/m0.py", 0o666), "writable by group or others"),
        (lambda p: os.chmod(p / "lib", 0o777), "writable by group or others"),
        (lambda p: os.symlink("/etc/passwd", p / "lib/pkg/link.py"), "symbolic link"),
        (lambda p: os.mkfifo(p / "lib/pkg/fifo"), "not a regular file"),
        (
            lambda p: (p / m.STATE_DIR / m.SUMS_NAME).write_text("x\n"),
            "differs from the manifest",
        ),
        (lambda p: (p / m.STATE_DIR / m.SUMS_NAME).unlink(), "missing or unreadable"),
    ],
)
def test_tamper_detected(tree: Path, tamper, expect: str) -> None:
    _seal(tree)
    tamper(tree)
    rep = m.verify_tree(tree)
    assert not rep.ok
    assert any(expect in p for p in rep.problems), rep.problems


def test_pyc_tamper_detected(tree: Path) -> None:
    cache = tree / "lib/pkg/__pycache__"
    cache.mkdir()
    (cache / "m0.cpython-312.pyc").write_bytes(b"\x00" * 16)
    os.chmod(cache, 0o755)
    os.chmod(cache / "m0.cpython-312.pyc", 0o644)
    _seal(tree)
    (cache / "m0.cpython-312.pyc").write_bytes(b"\x01" * 16)
    rep = m.verify_tree(tree)
    assert any("m0.cpython-312.pyc: modified" in p for p in rep.problems)


def test_modes_can_be_skipped(tree: Path) -> None:
    _seal(tree)
    os.chmod(tree / "lib/pkg/m0.py", 0o666)
    assert m.verify_tree(tree, check_modes=False).ok


def test_unreadable_dir_and_file(tree: Path) -> None:
    if os.geteuid() == 0:
        pytest.skip("root reads everything")
    _seal(tree)
    os.chmod(tree / "lib/pkg/m0.py", 0o000)
    rep = m.verify_tree(tree)
    assert any("m0.py: unreadable" in p for p in rep.problems)
    os.chmod(tree / "lib/pkg/m0.py", 0o644)
    os.chmod(tree / "lib/pkg", 0o000)
    try:
        rep = m.verify_tree(tree)
        assert any("lib/pkg: unreadable" in p for p in rep.problems)
    finally:
        os.chmod(tree / "lib/pkg", 0o755)


# pytest-xdist workers run threads; a launcher forks single-threaded.
@pytest.mark.filterwarnings(
    "ignore:This process .* is multi-threaded:DeprecationWarning"
)
def test_parallel_hashing(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    prefix = make_tree(tmp_path / "big", n=200)
    _seal(prefix)
    monkeypatch.setattr(m, "PARALLEL_MIN_FILES", 0)
    assert m.verify_tree(prefix, workers=4).ok
    (prefix / "lib/pkg/m150.py").write_text("changed\n")
    rep = m.verify_tree(prefix, workers=4)
    assert len(rep.problems) == 1
    assert rep.problems[0].startswith("lib/pkg/m150.py: modified")
    # Same digests in-process and in the pool; a missing file is "".
    names = ["lib/pkg/m1.py", "nope"] * 40
    assert m.hash_files(prefix, names, workers=1) == m.hash_files(
        prefix, names, workers=3
    )
    assert m.hash_files(prefix, ["nope"], workers=3) == {"nope": ""}


def test_parallel_hashing_falls_back(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    prefix = make_tree(tmp_path / "p", n=5)
    monkeypatch.setattr(m, "PARALLEL_MIN_FILES", 0)

    def no_fork(method: str) -> None:
        raise ValueError(method)

    monkeypatch.setattr(m.multiprocessing, "get_context", no_fork)
    assert len(m.hash_files(prefix, ["lib/pkg/m0.py", "bin/tool"], workers=2)) == 2


def test_hash_files_unreadable(tmp_path: Path) -> None:
    assert m.hash_files(tmp_path, ["nope"]) == {"nope": ""}


def test_write_refuses_bad_trees(tmp_path: Path) -> None:
    prefix = make_tree(tmp_path / "p")
    os.symlink("x", prefix / "lib/l")
    with pytest.raises(m.ManifestError, match="symbolic link"):
        _seal(prefix)
    (prefix / "lib/l").unlink()
    (prefix / "lib/bad\tname").write_text("")
    with pytest.raises(m.ManifestError, match="unsafe file names"):
        _seal(prefix)
    (prefix / "lib/bad\tname").unlink()
    if os.geteuid() != 0:
        (prefix / "lib/secret").write_text("")
        os.chmod(prefix / "lib/secret", 0)
        with pytest.raises(m.ManifestError, match="unreadable files"):
            _seal(prefix)
    with pytest.raises(m.ManifestError, match="cannot read the install prefix"):
        m.write_manifest(tmp_path / "absent", {}, TS)


def test_reseal_drops_stale_signatures(tree: Path) -> None:
    _seal(tree)
    sig = tree / m.STATE_DIR / (m.MANIFEST_NAME + m.SIG_SUFFIX)
    sig.write_text("old")
    _seal(tree)
    assert not sig.exists()


def _rewrite(prefix: Path, edit) -> None:
    p = m.manifest_path(prefix)
    doc = json.loads(p.read_text())
    edit(doc)
    p.write_text(json.dumps(doc))


@pytest.mark.parametrize(
    "edit, expect",
    [
        (lambda d: d.update({"_type": "x"}), "not an in-toto Statement"),
        (lambda d: d.update({"predicateType": "x"}), "unexpected predicateType"),
        (lambda d: d.update({"predicate": {}}), "no internalParameters"),
        (
            lambda d: d["predicate"]["buildDefinition"]["internalParameters"].update(
                {"format": "other"}
            ),
            "not a gtopt-sealed-python manifest",
        ),
        (
            lambda d: d["predicate"]["buildDefinition"]["internalParameters"].update(
                {"format_version": 9}
            ),
            "format_version 9",
        ),
        (lambda d: d.update({"subject": []}), "no subjects"),
        (lambda d: d["subject"].append({"name": "x"}), "malformed subject"),
        (
            lambda d: d["subject"].append(
                {"name": "../x", "digest": {"sha256": "a" * 64}}
            ),
            "unsafe subject name",
        ),
        (
            lambda d: d["subject"].append({"name": "x", "digest": {"sha256": "abc"}}),
            "bad digest",
        ),
        (lambda d: d["subject"].append(d["subject"][0]), "duplicate subject"),
    ],
)
def test_malformed_manifest(tree: Path, edit, expect: str) -> None:
    _seal(tree)
    _rewrite(tree, edit)
    rep = m.verify_tree(tree)
    assert not rep.ok and expect in rep.problems[0], rep.problems


def test_manifest_not_json_or_absent(tree: Path) -> None:
    rep = m.verify_tree(tree)
    assert "no sealed manifest" in rep.problems[0]
    _seal(tree)
    m.manifest_path(tree).write_text("{")
    assert "not JSON" in m.verify_tree(tree).problems[0]


def test_verify_absent_prefix(tmp_path: Path, tree: Path) -> None:
    _seal(tree)
    (tree / "lib").rename(tmp_path / "moved")
    rep = m.verify_tree(tree)
    assert any("missing" in p for p in rep.problems)


def test_prefix_owner_and_mode(tree: Path) -> None:
    _seal(tree)
    real_stat = os.stat_result

    def fake(st: os.stat_result) -> os.stat_result:
        vals = list(st)
        vals[4] = st.st_uid + 1  # st_uid
        return real_stat(vals)

    st = tree.stat()
    assert m._mode_problem("x", fake(st), st.st_uid).startswith("x: owned by uid")
    os.chmod(tree, 0o777)
    try:
        assert any(p.startswith(".:") for p in m.verify_tree(tree).problems)
    finally:
        os.chmod(tree, 0o755)
