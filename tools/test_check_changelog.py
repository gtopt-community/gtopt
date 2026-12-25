# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""tools/check_changelog.py: the CHANGELOG defects of the 1.5.0 candidate."""

from __future__ import annotations

import importlib.util
import sys
from pathlib import Path

import pytest

_PATH = Path(__file__).resolve().parent / "check_changelog.py"
_SPEC = importlib.util.spec_from_file_location("check_changelog", _PATH)
assert _SPEC is not None and _SPEC.loader is not None
cl = importlib.util.module_from_spec(_SPEC)
sys.modules["check_changelog"] = cl
_SPEC.loader.exec_module(cl)

HEAD = "# Changelog\n\n## [Unreleased]\n\n### Added\n"
TAIL = "\n## [1.4.0] - 2026-12-13\n\n- Fixed in 1.4.0.\n"


def _write(tmp_path: Path, body: str) -> Path:
    path = tmp_path / "CHANGELOG.md"
    path.write_text(HEAD + body + TAIL, encoding="utf-8")
    return path


def test_truncated_bullet(tmp_path: Path) -> None:
    body = (
        "- **`gtopt --version` names each solver library.**  `--version` ends with an\n"
        "- **Next entry.**  Complete sentence.\n"
    )
    out = cl.check_changelog(_write(tmp_path, body), cl.REPO)
    assert any("truncated bullet" in o for o in out), out


def test_complete_bullets_pass(tmp_path: Path) -> None:
    body = (
        "- **A.**  It ends with a full stop.\n"
        "- `foo` renamed to `bar`\n"
        "- **B.**  Wrapped over\n  two lines (see `x`).\n"
        "  - nested detail without a stop\n"
    )
    assert cl.check_changelog(_write(tmp_path, body), cl.REPO) == []


@pytest.mark.skipif(
    not (cl.REPO / "tools" / "public_exclude.txt").is_file(),
    reason="dev repository only (needs tools/public_exclude.txt)",
)
def test_link_to_unpublished_doc(tmp_path: Path) -> None:
    body = (
        "- **Carriers.**  See [the design](docs/design/diesel-carrier.md).\n"
        "- **Public.**  See [osemosys](docs/design/osemosys-mapping.md).\n"
    )
    out = cl.check_changelog(_write(tmp_path, body), cl.REPO)
    assert len(out) == 1 and "diesel-carrier.md" in out[0], out


def test_internal_wording(tmp_path: Path) -> None:
    body = "- **Diesel carriers** on master's carrier model.\n"
    out = cl.check_changelog(_write(tmp_path, body), cl.REPO)
    assert any("internal wording" in o for o in out), out


def test_phantom_version() -> None:
    rx = cl.phantom_regex([(1, 3, 0), (1, 4, 0)], (1, 5, 0))
    assert rx is not None
    assert rx.search("deferred to 1.4.1 / tanda 24")
    assert rx.search("since v1.4.2")
    assert not rx.search("HiGHS 1.16.1 and gtopt 1.5.0")
    assert not rx.search("1.4.0 and 11.4.1 and 1.4.10.2")
    # Preparing a patch release: nothing is skipped.
    assert cl.phantom_regex([(1, 4, 0)], (1, 4, 1)) is None


def test_phantom_version_only_outside_history(tmp_path: Path) -> None:
    path = tmp_path / "CHANGELOG.md"
    path.write_text(
        HEAD + "- Ships in 1.4.1.\n" + "\n## [1.4.0] - 2026-12-13\n\n- until 1.4.1.\n",
        encoding="utf-8",
    )
    rx = cl.phantom_regex([(1, 4, 0)], (1, 5, 0))
    assert rx is not None
    out = cl.check_versions(path, rx, changelog=True)
    assert len(out) == 1 and ":6:" in out[0], out


def test_repository_changelog_structure() -> None:
    """The real CHANGELOG: no truncated bullet, unpublished link or internal wording."""
    assert cl.check_changelog(cl.REPO / "CHANGELOG.md", cl.REPO) == []


def test_main_warn_versions(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    doc = tmp_path / "doc.md"
    doc.write_text("Deferred to 1.4.1.\n", encoding="utf-8")
    monkeypatch.setattr(cl, "project_version", lambda repo=cl.REPO: (1, 5, 0))
    monkeypatch.setattr(
        cl, "released_versions", lambda text, current=None: [(1, 3, 0), (1, 4, 0)]
    )
    assert cl.main([str(doc)]) == 1
    assert cl.main(["--warn-versions", str(doc)]) == 0


def test_duplicate_link_definitions(tmp_path: Path) -> None:
    """[regresión] The 1.5.0 candidate defined [Unreleased] and [1.1.0]
    twice with different targets."""
    body = "- Done.\n"
    path = _write(tmp_path, body)
    path.write_text(
        path.read_text(encoding="utf-8")
        + "\n[Unreleased]: https://x/compare/v1.5.0...HEAD\n"
        "[1.1.0]: https://x/releases/tag/v1.1.0\n"
        "[Unreleased]: https://x/compare/v1.4.0...HEAD\n"
        "[1.1.0]: https://x/compare/v1.0.0...v1.1.0\n",
        encoding="utf-8",
    )
    out = cl.check_changelog(path, cl.REPO)
    dups = [o for o in out if "duplicate link definition" in o]
    assert len(dups) == 2, out
    assert "[Unreleased]" in dups[0] and "[1.1.0]" in dups[1], out


def test_duplicate_subheading_in_one_version(tmp_path: Path) -> None:
    """[regresión] Two ``### Fixed`` under ``## [1.5.0]``; the same heading
    under two versions is fine."""
    body = (
        "- Unreleased item.\n\n## [1.5.0] - 2026-12-16\n\n### Fixed\n\n- A.\n\n"
        "### Changed\n\n- B.\n\n### Fixed\n\n- C.\n"
    )
    out = cl.check_changelog(_write(tmp_path, body), cl.REPO)
    dups = [o for o in out if "duplicate heading" in o]
    assert len(dups) == 1 and "[1.5.0]" in dups[0] and "Fixed" in dups[0], out
    ok = "- U.\n\n## [1.5.0] - 2026-12-16\n\n### Fixed\n\n- A.\n"
    assert cl.check_changelog(_write(tmp_path, ok), cl.REPO) == []


def test_section_in_preparation_is_checked(tmp_path: Path) -> None:
    """[regresión] With CMake at 1.5.0 the ``## [1.5.0]`` section is not
    history: it does not disable the phantom check (it used to count as
    the last release, so 1.4.1 passed everywhere) and is itself checked."""
    text = (
        "# Changelog\n\n## [Unreleased]\n\n## [1.5.0] - 2026-12-16\n\n"
        "- Deferred to 1.4.1.\n\n## [1.4.0] - 2026-12-13\n\n- until 1.4.1.\n"
    )
    released = cl.released_versions(text, (1, 5, 0))
    assert released == [(1, 4, 0)]
    rx = cl.phantom_regex(released, (1, 5, 0))
    assert rx is not None
    path = tmp_path / "CHANGELOG.md"
    path.write_text(text, encoding="utf-8")
    out = cl.check_versions(path, rx, changelog=True, current=(1, 5, 0))
    assert len(out) == 1 and ":7:" in out[0], out
