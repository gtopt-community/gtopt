# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests for tools/check_dep_audit.py (audited-dependency pin check).

Run:  cd tools && python -m pytest test_check_dep_audit.py -q
"""

from __future__ import annotations

import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).parent))

# pylint: disable=wrong-import-position
import check_dep_audit as cda

DAW_SHA = "507bdd08853b1ebbcc3ea90a4a871cfcd163a80a"
HDR_SHA = "57cb8d16a9ec60f0b119482859196a92213d3273"

CMAKE = f"""
CPMAddPackage(
  NAME daw
  GITHUB_REPOSITORY beached/daw_json_link
  VERSION 3.31.0
  GIT_TAG {DAW_SHA} # v3.31.0
  DOWNLOAD_ONLY YES
)
CPMAddPackage(
  NAME daw_header_libraries
  GITHUB_REPOSITORY beached/header_libraries
  # Pin a release tag (unreleased, 2026-10/11): parens in a comment.
  GIT_TAG {HDR_SHA} # v2.136.0
  DOWNLOAD_ONLY YES
)
CPMAddPackage(NAME gtopt SOURCE_DIR "${{CMAKE_CURRENT_LIST_DIR}}/..")
"""

LOCK = f"""# comment
beached/daw_json_link 3.31.0 {DAW_SHA} 2026-11-29 docs/a.md daw-json-auditor
beached/header_libraries 2.136.0 {HDR_SHA} 2026-11-29 docs/a.md daw-json-auditor
"""


def make_repo(tmp_path: Path, cmake: str = CMAKE, lock: str = LOCK) -> Path:
    """Write a fake repo with one CMakeLists.txt and the lock file."""
    (tmp_path / "tools").mkdir()
    (tmp_path / "CMakeLists.txt").write_text(cmake, encoding="utf-8")
    (tmp_path / "tools" / "dep_audit.lock").write_text(lock, encoding="utf-8")
    return tmp_path


def test_matching_pins_pass(tmp_path: Path) -> None:
    root = make_repo(tmp_path)
    assert cda.main(["--root", str(root)]) == 0


def test_block_form_parsing(tmp_path: Path) -> None:
    root = make_repo(tmp_path)
    pins = {p.repository: p for p in cda.find_pins(root)}
    assert pins["beached/daw_json_link"].version == "3.31.0"
    assert pins["beached/daw_json_link"].git_tag == DAW_SHA
    # VERSION taken from the GIT_TAG comment; parens in comments ignored.
    assert pins["beached/header_libraries"].version == "2.136.0"
    assert pins["beached/header_libraries"].git_tag == HDR_SHA
    assert "gtopt" not in " ".join(pins)  # SOURCE_DIR packages skipped


def test_version_bump_fails_with_message(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    cmake = CMAKE.replace("VERSION 3.31.0", "VERSION 3.38.1").replace(DAW_SHA, "0" * 40)
    root = make_repo(tmp_path, cmake)
    assert cda.main(["--root", str(root)]) == 1
    err = capsys.readouterr().err
    assert (
        "daw_json_link 3.31.0 → 3.38.1 not audited: run the daw-json-auditor agent"
        in err
    )


def test_tag_only_move_fails(tmp_path: Path) -> None:
    root = make_repo(tmp_path, CMAKE.replace(HDR_SHA, "1" * 40))
    problems = cda.check(root, root / "tools" / "dep_audit.lock")
    assert len(problems) == 1
    assert problems[0].startswith("header_libraries 2.136.0 → 2.136.0 not audited")


def test_warn_mode_exits_zero(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    root = make_repo(tmp_path, CMAKE.replace(DAW_SHA, "2" * 40))
    assert cda.main(["--root", str(root), "--warn", "CMakeLists.txt"]) == 0
    assert "warning: daw_json_link" in capsys.readouterr().err


def test_short_form(tmp_path: Path) -> None:
    cmake = 'CPMAddPackage("gh:beached/daw_json_link@3.31.0")\n'
    lock = f"beached/daw_json_link 3.31.0 {DAW_SHA} 2026-11-29 a.md auditor\n"
    root = make_repo(tmp_path, cmake, lock)
    assert not cda.check(root, root / "tools" / "dep_audit.lock")
    root2 = tmp_path / "r2"
    root2.mkdir()
    make_repo(root2, 'CPMAddPackage("gh:beached/daw_json_link@v3.40.0")\n', lock)
    problems = cda.check(root2, root2 / "tools" / "dep_audit.lock")
    assert len(problems) == 1
    problem = problems[0]
    assert "3.31.0 → 3.40.0 not audited: run the auditor agent" in problem


def test_short_form_hash(tmp_path: Path) -> None:
    root = make_repo(tmp_path, 'CPMAddPackage("gh:mosra/m.css#abc123")\n', "")
    pins = cda.find_pins(root)
    assert pins == [cda.Pin("mosra/m.css", "", "abc123", "CMakeLists.txt:1")]


def test_missing_pin_reported(tmp_path: Path) -> None:
    root = make_repo(tmp_path, "project(x)\n")
    problems = cda.check(root, root / "tools" / "dep_audit.lock")
    assert len(problems) == 2
    assert "no CPM pin found" in problems[0]


def test_git_repository_url(tmp_path: Path) -> None:
    cmake = (
        "CPMAddPackage(NAME daw\n"
        "  GIT_REPOSITORY https://github.com/beached/daw_json_link.git\n"
        f"  GIT_TAG {DAW_SHA} # v3.31.0\n)\n"
    )
    root = make_repo(tmp_path, cmake)
    pins = cda.find_pins(root)
    assert len(pins) == 1
    pin = pins[0]
    assert pin.repository == "beached/daw_json_link"
    assert pin.version == "3.31.0"


def test_build_dirs_skipped(tmp_path: Path) -> None:
    root = make_repo(tmp_path)
    deps = root / "build" / "_deps" / "x"
    deps.mkdir(parents=True)
    (deps / "CMakeLists.txt").write_text(
        'CPMAddPackage("gh:beached/daw_json_link@9.9.9")\n', encoding="utf-8"
    )
    assert cda.main(["--root", str(root)]) == 0


def test_bad_lock(tmp_path: Path, capsys: pytest.CaptureFixture[str]) -> None:
    root = make_repo(tmp_path, lock="only three cols\n")
    assert cda.main(["--root", str(root)]) == 2
    assert "expected 6 columns" in capsys.readouterr().err
    assert cda.main(["--root", str(root), "--warn"]) == 0


def test_real_repository_lock_is_consistent() -> None:
    """The committed lock matches the committed pins (host-independent)."""
    root = Path(__file__).resolve().parent.parent
    lock = root / "tools" / "dep_audit.lock"
    assert not cda.check(root, lock, installed=False)
    rows = cda.read_lock(lock)
    assert any(cda.is_installed_row(r) for r in rows)
    assert {r.name for r in rows} >= {"daw_json_link", "arrow", "pyarrow"}


INSTALLED_LOCK = (
    "pkg-config:arrow 23.0.1 - 2026-11-29 docs/a.md input-parser-auditor\n"
    "pypi:lxml 6.0.2 - 2026-11-29 docs/a.md input-parser-auditor\n"
    "cmd:mdb-ver 1.0.1 - 2026-11-29 docs/a.md input-parser-auditor\n"
)


def _which(name: str) -> str:
    return f"/usr/bin/{name}"


def test_installed_versions_match(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(INSTALLED_LOCK, encoding="utf-8")
    monkeypatch.setattr(cda.shutil, "which", _which)
    monkeypatch.setattr(cda.importlib.metadata, "version", lambda _n: "6.0.2")
    outputs = {"pkg-config": "23.0.1\n", "mdb-ver": "mdbtools v1.0.1\n"}

    def runner(cmd: list[str]) -> str:
        return outputs[Path(cmd[0]).name]

    assert not cda.check_installed(cda.read_lock(lock), runner)
    outputs["pkg-config"] = "24.0.0\n"
    outputs["mdb-ver"] = "mdbtools v1.0.2\n"
    problems = cda.check_installed(cda.read_lock(lock), runner)
    assert len(problems) == 2
    assert problems[0].startswith("arrow 23.0.1 → 24.0.0 (installed) not audited")
    assert "input-parser-auditor agent" in problems[0]
    assert problems[1].startswith("mdb-ver 1.0.1 → 1.0.2 (installed)")


def test_installed_older_than_audited_says_upgrade(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    # A host that kept the previous release after the lock moved on
    # (nightly 2026-12-18: pyarrow 24.0.0 in ~/.local, lock 26.0.1) is
    # told to upgrade, not to run an auditor on an old release.
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(INSTALLED_LOCK, encoding="utf-8")
    monkeypatch.setattr(cda.shutil, "which", _which)
    monkeypatch.setattr(cda.importlib.metadata, "version", lambda _n: "6.0.1")
    outputs = {"pkg-config": "23.0.1\n", "mdb-ver": "mdbtools v1.0.1rc2\n"}
    problems = cda.check_installed(
        cda.read_lock(lock), lambda cmd: outputs[Path(cmd[0]).name]
    )
    expected = (
        "lxml 6.0.2 → 6.0.1 (installed) is older than the audited release: "
        "upgrade this host to 6.0.2 (pypi:lxml; audit log docs/a.md)"
    )
    assert problems == [expected]


@pytest.mark.parametrize(
    ("installed", "audited", "older"),
    [
        ("24.0.0", "26.0.1", True),
        ("26.0.1", "26.0.1", False),
        ("26.0.2", "26.0.1", False),
        ("1.0", "1.0.1", True),
        ("unknown", "1.0", False),
        ("1.10.0", "1.9.9", False),
    ],
)
def test_is_older(installed: str, audited: str, older: bool) -> None:
    assert cda.is_older(installed, audited) is older


def test_installed_missing_is_skipped(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(INSTALLED_LOCK, encoding="utf-8")

    def not_found(name: str) -> str:
        raise cda.importlib.metadata.PackageNotFoundError(name)

    monkeypatch.setattr(cda.importlib.metadata, "version", not_found)
    monkeypatch.setattr(cda.shutil, "which", lambda _n: None)
    assert not cda.check_installed(cda.read_lock(lock), lambda _c: "")
    # pkg-config present, module unknown to it: skipped as well.
    monkeypatch.setattr(cda.shutil, "which", _which)
    assert (
        cda.installed_version(
            "pkg-config:arrow", lambda _c: "Package arrow was not found\n"
        )
        is None
    )
    assert cda.installed_version("cmd:mdb-ver", lambda _c: "no version") is None


def test_installed_bad_prefix() -> None:
    with pytest.raises(cda.LockError, match="unknown source prefix"):
        cda.installed_version("apt:zlib")


def test_installed_rows_not_cpm_pins(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """Prefixed rows never count as a missing CPM pin."""
    root = make_repo(tmp_path)
    lock = root / "tools" / "dep_audit.lock"
    lock.write_text(lock.read_text(encoding="utf-8") + INSTALLED_LOCK, "utf-8")
    monkeypatch.setattr(cda.shutil, "which", lambda _n: None)
    monkeypatch.setattr(cda.importlib.metadata, "version", lambda _n: "9.9")
    problems = cda.check(root, lock)
    expected = (
        "lxml 6.0.2 → 9.9 (installed) not audited: run the "
        "input-parser-auditor agent (audit log docs/a.md)"
    )
    assert problems == [expected]
    assert not cda.check(root, lock, installed=False)
    assert cda.main(["--root", str(root), "--no-installed"]) == 0


def test_run_handles_missing_executable() -> None:
    assert cda.run_version_query(["/nonexistent/binary-xyz", "--version"]) == ""


# ---------------------------------------------------------------------------
# Configure-time mode (cmake_local/ArrowPin.cmake)
# ---------------------------------------------------------------------------

ARROW_LOCK = (
    "pkg-config:arrow 24.0.0 - 2026-11-30 docs/a.md input-parser-auditor\n"
    "pkg-config:parquet 24.0.0 - 2026-11-30 docs/a.md input-parser-auditor\n"
    "pypi:lxml 6.0.2 - 2026-11-29 docs/a.md input-parser-auditor\n"
)


def _no_pkg_config(monkeypatch: pytest.MonkeyPatch) -> None:
    """A host where pkg-config does not know Arrow (CMake found it elsewhere)."""
    monkeypatch.setattr(cda.shutil, "which", lambda _n: None)


def test_only_restricts_rows_and_skips_cpm_scan(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """--only checks the named rows; a moved CPM pin elsewhere is ignored."""
    root = make_repo(tmp_path, cmake=CMAKE.replace("3.31.0", "3.38.1"))
    lock = root / "tools" / "dep_audit.lock"
    lock.write_text(lock.read_text(encoding="utf-8") + ARROW_LOCK, "utf-8")
    _no_pkg_config(monkeypatch)
    monkeypatch.setattr(cda.importlib.metadata, "version", lambda _n: "9.9")
    overrides = {"arrow": "24.0.0", "parquet": "24.0.0"}
    assert not cda.check(root, lock, only=["arrow", "parquet"], overrides=overrides)
    # Without --only the moved daw pin and lxml are reported.
    problems = cda.check(root, lock, overrides=overrides)
    assert any(p.startswith("daw_json_link 3.31.0 → 3.38.1") for p in problems)
    assert any(p.startswith("lxml 6.0.2 → 9.9") for p in problems)


def test_only_unknown_name_is_a_lock_error(tmp_path: Path) -> None:
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(ARROW_LOCK, encoding="utf-8")
    with pytest.raises(cda.LockError, match="not in the lock: arow"):
        cda.check(tmp_path, lock, only=["arow"])


def test_override_replaces_host_query(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    """The version CMake found is checked although pkg-config is absent."""
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(ARROW_LOCK, encoding="utf-8")
    _no_pkg_config(monkeypatch)
    entries = cda.select_entries(cda.read_lock(lock), ["arrow", "parquet"])
    assert not cda.check_installed(
        entries, overrides={"arrow": "24.0.0", "parquet": "24.0.0"}
    )
    problems = cda.check_installed(
        entries, overrides={"arrow": "23.0.1", "parquet": "24.0.1"}
    )
    tail = "(installed) not audited: run the input-parser-auditor agent"
    older = (
        "arrow 24.0.0 → 23.0.1 (installed) is older than the audited release: "
        "upgrade this host to 24.0.0 (pkg-config:arrow; audit log docs/a.md)"
    )
    assert problems == [
        older,
        f"parquet 24.0.0 → 24.0.1 {tail} (audit log docs/a.md)",
    ]


def test_require_turns_missing_into_error(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(ARROW_LOCK, encoding="utf-8")
    _no_pkg_config(monkeypatch)
    entries = cda.select_entries(cda.read_lock(lock), ["arrow"])
    notes: list[str] = []
    assert not cda.check_installed(entries, notes=notes)
    assert notes == ["arrow 24.0.0: not found on this host (pkg-config:arrow), skipped"]
    problems = cda.check_installed(entries, require=True)
    expected = (
        "arrow 24.0.0: not found on this host (pkg-config:arrow); "
        "cannot verify the audited version"
    )
    assert problems == [expected]


@pytest.mark.parametrize("bad", ["arrow", "arrow=", "=24.0.0"])
def test_parse_overrides_rejects_malformed(bad: str) -> None:
    with pytest.raises(cda.LockError, match="NAME=VERSION"):
        cda.parse_overrides([bad])


def test_parse_overrides_pairs() -> None:
    assert cda.parse_overrides(["arrow=24.0.0", "parquet=24.0.0"]) == {
        "arrow": "24.0.0",
        "parquet": "24.0.0",
    }


def test_main_configure_mode(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    """The exact command line cmake_local/ArrowPin.cmake runs."""
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(ARROW_LOCK, encoding="utf-8")
    _no_pkg_config(monkeypatch)
    base = ["--root", str(tmp_path), "--lock", str(lock)]
    base += ["--only", "arrow,parquet", "--require"]
    ok = ["--installed", "arrow=24.0.0", "--installed", "parquet=24.0.0"]
    assert cda.main(base + ok) == 0
    capsys.readouterr()
    bad = ["--installed", "arrow=23.0.1", "--installed", "parquet=23.0.1"]
    assert cda.main(base + bad) == 1
    err = capsys.readouterr().err
    assert "error: arrow 24.0.0 → 23.0.1 (installed) is older than" in err
    # --require without a version for parquet: error, not a skip.
    assert cda.main(base + ["--installed", "arrow=24.0.0"]) == 1
    assert "parquet 24.0.0: not found on this host" in capsys.readouterr().err
    assert cda.main(base + ["--installed", "arrow"]) == 2
    assert cda.main(base[:-3] + ["--only", "nope"]) == 2


def test_main_prints_skip_notes(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    """A row that is not installed is skipped visibly, never silently."""
    lock = tmp_path / "dep_audit.lock"
    lock.write_text(ARROW_LOCK, encoding="utf-8")
    _no_pkg_config(monkeypatch)
    monkeypatch.setattr(cda.importlib.metadata, "version", lambda _n: "6.0.2")
    assert cda.main(["--root", str(tmp_path), "--lock", str(lock)]) == 0
    out = capsys.readouterr().out
    assert "note: arrow 24.0.0: not found on this host" in out
    assert "note: parquet 24.0.0: not found on this host" in out


def _major(version: str) -> str:
    return version.split(".", 1)[0]


def test_real_lock_cpp_and_python_arrow_on_one_major() -> None:
    """Arrow, Parquet (C++ build pin) and pyarrow share one major, and the
    scripts/ and guiservice/ pyarrow specs allow exactly that major."""
    root = Path(__file__).resolve().parent.parent
    rows = {r.name: r for r in cda.read_lock(root / "tools" / "dep_audit.lock")}
    major = _major(rows["arrow"].version)
    assert rows["parquet"].version == rows["arrow"].version
    assert _major(rows["pyarrow"].version) == major
    spec = f'"pyarrow>={major},<{int(major) + 1}"'
    for manifest in ("scripts/pyproject.toml", "guiservice/pyproject.toml"):
        assert spec in (root / manifest).read_text(encoding="utf-8"), manifest
    reqs = (root / "scripts" / "requirements.txt").read_text(encoding="utf-8")
    assert spec.strip('"') in reqs.splitlines()
