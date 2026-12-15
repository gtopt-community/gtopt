# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of check_install_code_policies.py."""

from __future__ import annotations

import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))

import check_install_code_policies as cicp


def test_in_list_in_install_code_flagged(tmp_path: Path) -> None:
    text = 'install(CODE "if(NOT \\"a\\" IN_LIST X)\n  list(APPEND X a)\nendif()")\n'
    got = cicp.check_text(text, "f", tmp_path)
    assert len(got) == 1 and "IN_LIST" in got[0]


def test_list_find_ok_and_outside_install_ok(tmp_path: Path) -> None:
    text = (
        'if("a" IN_LIST Y)\nendif()\n'
        'install(CODE "list(FIND X \\"a\\" _i)\nif(_i EQUAL -1)\nendif()")\n'
    )
    assert not cicp.check_text(text, "f", tmp_path)


def test_bracket_and_other_operators(tmp_path: Path) -> None:
    text = "install(CODE [==[if(TEST foo)\nendif()\nif(a PATH_EQUAL b)\nendif()]==])"
    got = cicp.check_text(text, "f", tmp_path)
    assert len(got) == 2


def test_comment_ignored(tmp_path: Path) -> None:
    text = 'install(CODE "# IN_LIST is not allowed here\nset(A 1)")'
    assert not cicp.check_text(text, "f", tmp_path)


def test_install_script_file_scanned(tmp_path: Path) -> None:
    (tmp_path / "w.cmake").write_text('if("a" IN_LIST B)\nendif()\n')
    text = 'install(SCRIPT "${CMAKE_CURRENT_LIST_DIR}/w.cmake")'
    got = cicp.check_text(text, "f", tmp_path)
    assert len(got) == 1 and "w.cmake" in got[0]


def test_repository_is_clean() -> None:
    root = Path(__file__).resolve().parents[1]
    assert cicp.main(["x", str(root)]) == 0
