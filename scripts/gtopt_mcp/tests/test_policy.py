# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Path allowlist, capabilities and size caps."""

from __future__ import annotations

import json
import os
from pathlib import Path

import pytest

from gtopt_mcp._policy import MIB, Policy, PolicyError


@pytest.fixture(name="two_roots")
def fixture_two_roots(tmp_path: Path) -> tuple[Path, Path, Path]:
    ws = tmp_path / "ws"
    ex = tmp_path / "ex"
    outside = tmp_path / "outside"
    for d in (ws, ex, outside):
        d.mkdir()
    (ws / "case").mkdir()
    (ws / "case" / "a.json").write_text("{}")
    (ex / "demo").mkdir()
    (outside / "secret.txt").write_text("secret")
    return ws, ex, outside


def test_create_resolves_and_dedupes(two_roots) -> None:
    ws, ex, _ = two_roots
    pol = Policy.create([ws, str(ws)], [ex, ws])
    assert pol.roots == (ws.resolve(),)
    assert pol.example_roots == (ex.resolve(),)
    assert pol.read_roots == (ws.resolve(), ex.resolve())
    assert pol.default_root() == ws.resolve()


@pytest.mark.parametrize("bad", ["missing", "file"])
def test_create_rejects_bad_roots(tmp_path: Path, bad: str) -> None:
    (tmp_path / "file").write_text("x")
    with pytest.raises(PolicyError):
        Policy.create([tmp_path / bad])


def test_create_rejects_filesystem_root_and_empty(tmp_path: Path) -> None:
    with pytest.raises(PolicyError, match="filesystem root"):
        Policy.create([Path("/")])
    with pytest.raises(PolicyError, match="at least one"):
        Policy.create([])
    with pytest.raises(PolicyError, match="max-jobs"):
        Policy.create([tmp_path], max_jobs=0)


def test_resolve_relative_absolute_and_examples(two_roots) -> None:
    ws, ex, _ = two_roots
    pol = Policy.create([ws], [ex])
    assert pol.resolve("case") == (ws / "case").resolve()
    assert pol.resolve(str(ws / "case" / "a.json")).name == "a.json"
    assert pol.resolve("demo") == (ex / "demo").resolve()
    # example roots are read-only
    with pytest.raises(PolicyError, match="writable"):
        pol.resolve(str(ex / "demo"), write=True)
    assert pol.resolve("new", write=True, must_exist=False) == ws.resolve() / "new"
    assert pol.is_writable(ws / "case")
    assert not pol.is_writable(ex / "demo")


@pytest.mark.parametrize(
    ("path", "match"),
    [
        ("", "empty"),
        ("   ", "empty"),
        ("a\x00b", "control"),
        ("a\nb", "control"),
        ("~/x", "~"),
        ("../outside", r"'\.\.'"),
        ("case/../../outside", r"'\.\.'"),
        ("case\\..\\..\\x", r"'\.\.'"),
        ("nope", "not found"),
    ],
)
def test_resolve_refuses(two_roots, path: str, match: str) -> None:
    ws, _, _ = two_roots
    with pytest.raises(PolicyError, match=match):
        Policy.create([ws]).resolve(path)


def test_resolve_refuses_absolute_outside(two_roots) -> None:
    ws, _, outside = two_roots
    pol = Policy.create([ws])
    with pytest.raises(PolicyError, match="not inside"):
        pol.resolve(str(outside / "secret.txt"))
    with pytest.raises(PolicyError, match="not found"):
        pol.resolve(str(outside / "missing.txt"))
    with pytest.raises(PolicyError, match="empty"):
        pol.resolve(None)  # type: ignore[arg-type]


def test_resolve_refuses_symlink_escape(two_roots) -> None:
    ws, _, outside = two_roots
    (ws / "link").symlink_to(outside)
    (ws / "flink").symlink_to(outside / "secret.txt")
    pol = Policy.create([ws])
    with pytest.raises(PolicyError, match="not inside"):
        pol.resolve("link/secret.txt")
    with pytest.raises(PolicyError, match="not inside"):
        pol.resolve("flink")
    # a new file below an escaping directory symlink is refused too
    with pytest.raises(PolicyError, match="not inside"):
        pol.resolve("link/new.txt", write=True, must_exist=False)


def test_symlink_inside_roots_is_fine(two_roots) -> None:
    ws, _, _ = two_roots
    (ws / "alias").symlink_to(ws / "case")
    assert Policy.create([ws]).resolve("alias") == (ws / "case").resolve()


def test_capabilities(two_roots) -> None:
    ws, _, _ = two_roots
    pol = Policy.create([ws])
    with pytest.raises(PolicyError, match="--allow-run"):
        pol.require_run("x")
    with pytest.raises(PolicyError, match="--allow-network"):
        pol.require_network("x")
    pol = Policy.create([ws], allow_run=True, allow_network=True)
    pol.require_run("x")
    pol.require_network("x")


def test_check_tree_sizes_and_symlinks(two_roots) -> None:
    ws, _, outside = two_roots
    tree = ws / "tree"
    (tree / "sub").mkdir(parents=True)
    (tree / "sub" / "f.bin").write_bytes(b"x" * 100)
    (tree / "inner").symlink_to(tree / "sub" / "f.bin")
    pol = Policy.create([ws])
    assert pol.check_tree(tree) == 200
    assert pol.check_tree(tree / "sub" / "f.bin") == 100
    with pytest.raises(PolicyError, match="size cap"):
        pol.check_tree(tree, max_bytes=150)
    with pytest.raises(PolicyError, match="above"):
        pol.check_tree(tree / "sub" / "f.bin", max_bytes=10)
    few = Policy.create([ws], max_tree_files=1)
    with pytest.raises(PolicyError, match="size cap"):
        few.check_tree(tree)
    (tree / "bad").symlink_to(outside / "secret.txt")
    with pytest.raises(PolicyError, match="points outside"):
        pol.check_tree(tree)
    (tree / "bad").unlink()
    (tree / "dirlink").symlink_to(tree / "sub")
    with pytest.raises(PolicyError, match="directory symlink"):
        pol.check_tree(tree)


def test_read_json_and_text(two_roots) -> None:
    ws, _, _ = two_roots
    pol = Policy.create([ws], max_json_bytes=50, max_doc_bytes=10)
    good = ws / "g.json"
    good.write_text(json.dumps({"a": 1}))
    assert pol.read_json(good) == {"a": 1}
    bad = ws / "b.json"
    bad.write_text("{nope")
    with pytest.raises(PolicyError, match="invalid JSON"):
        pol.read_json(bad)
    big = ws / "big.json"
    big.write_text(json.dumps({"a": "x" * 100}))
    with pytest.raises(PolicyError, match="cap"):
        pol.read_json(big)
    txt = ws / "t.md"
    txt.write_text("0123456789AB")
    with pytest.raises(PolicyError, match="cap"):
        pol.read_text(txt)
    assert pol.read_text(txt, max_bytes=MIB) == "0123456789AB"


def test_check_planning_paths(two_roots) -> None:
    ws, ex, outside = two_roots
    pol = Policy.create([ws], [ex])
    case = ws / "case"
    ok = {
        "options": {"input_directory": "input", "output_directory": ""},
        "system": {
            "name": "A/B",
            "description": "/etc/passwd is only prose here",
            "generator_array": [{"name": "g", "pmax": "pmax_file"}],
        },
    }
    pol.check_planning_paths(ok, case)
    for bad in (
        {"options": {"input_directory": str(outside)}},
        {"options": {"input_directory": "../../outside"}},
        {"system": {"generator_array": [{"pmax": "../../../outside/x"}]}},
        {"options": {"sddp_options": {"cut_directory": os.sep + "tmp"}}},
    ):
        with pytest.raises(PolicyError, match="outside"):
            pol.check_planning_paths(bad, case)
    with pytest.raises(PolicyError, match="NUL"):
        pol.check_planning_paths({"options": {"log_file": "a\x00b"}}, case)
    # a path into a read-only example root is still a readable path
    pol.check_planning_paths({"options": {"input_directory": str(ex)}}, case)
