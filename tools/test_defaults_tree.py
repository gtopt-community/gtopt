# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Tests of tools/defaults_tree.py and of the tree of option defaults."""

from __future__ import annotations

import json
import re
import shutil
import sys
from pathlib import Path

import pytest

sys.path.insert(0, str(Path(__file__).resolve().parent))

import defaults_tree as dt  # pylint: disable=wrong-import-position
import options_catalog as oc  # pylint: disable=wrong-import-position

MAIN_OPTIONS = dt.ROOT / "include/gtopt/main_options.hpp"


@pytest.fixture(scope="module", name="tree")
def _tree() -> dt.Tree:
    return dt.load_tree()


@pytest.fixture(scope="module", name="catalog")
def _catalog() -> list[dict]:
    data = oc.load_catalog()
    assert data is not None
    return data["options"]


def _copy(tmp_path: Path) -> Path:
    shutil.copytree(dt.ROOT / dt.TREE, tmp_path / dt.TREE)
    return tmp_path


def test_generated_files_are_current() -> None:
    """Fix: ``python tools/defaults_tree.py``."""
    assert not dt.stale(dt.outputs())
    assert dt.main(["--check"]) == 0


def test_every_moment_and_group_is_used(tree: dt.Tree) -> None:
    assert {i.group for i in tree.items} == set(tree.groups)
    assert {m for i in tree.items for m in i.moments} == set(tree.moments)


def test_every_json_option_has_group_and_moments(
    tree: dt.Tree, catalog: list[dict]
) -> None:
    """Only keys that gtopt no longer uses have no group."""
    from gtopt_shared import (  # pylint: disable=import-outside-toplevel
        json_contracts as jc,
    )

    retired = {
        key
        for table in (jc.DEPRECATED_KEYS, jc.REMOVED_KEYS)
        for keys in table.values()
        for key in keys
    }
    for entry in catalog:
        if entry["surface"] != "gtopt-json":
            continue
        if not entry["group"]:
            assert entry["name"].rpartition(".")[2] in retired, entry["name"]
            continue
        assert entry["group"] in tree.groups, entry["name"]
        assert set(entry["moments"]) <= set(tree.moments), entry["name"]
        assert entry["moments"], entry["name"]


def test_cli_paths_cover_every_flag(catalog: list[dict]) -> None:
    flags = {e["name"].removeprefix("--") for e in catalog if e["tool"] == "gtopt"
             and e["surface"] == "gtopt-cli"}  # fmt: skip
    paths = dt.cli_paths()
    assert set(paths) == flags
    options = {e["set_key"] for e in catalog if e["surface"] == "gtopt-json"}
    unknown = {p for ps in paths.values() for p in ps} - options
    # Only a flag sets these two: the planning JSON has no field for them.
    assert unknown == {
        "sddp_options.pool_cpu_factor",
        "sddp_options.pool_memory_limit_mb",
    }


def test_cli_paths_agree_with_the_deprecation_hints() -> None:
    """``warn_deprecated_cli`` tells the user the ``--set`` name of a flag."""
    calls = re.findall(
        r'warn_deprecated_cli\(\s*\w[^"]*"([^"]+)"\s*,\s*"([^"]+)"',
        MAIN_OPTIONS.read_text("utf-8"),
    )
    assert calls
    paths = dt.cli_paths()
    for flag, hint in calls:
        assert [p for p in paths[flag] if p == hint or p.endswith(f".{hint}")], flag


def test_config_file_keys_are_flag_names(catalog: list[dict]) -> None:
    """``[gtopt]`` of .gtopt.conf uses the names of the command line."""
    keys = {
        e["name"].split("] ")[1]
        for e in catalog
        if e["surface"] == "gtopt-conf" and e["name"].startswith("[gtopt] ")
    }
    assert keys
    assert keys <= set(dt.cli_paths())


def test_pampl_scalars_are_options(tree: dt.Tree) -> None:
    names = {i.key.replace("-", "_") for i in tree.items}
    scalars = dt.pampl_scalars()
    assert "use_kirchhoff" in scalars
    assert scalars <= names


@pytest.mark.parametrize(
    ("edit", "message"),
    [
        (lambda t: t.replace("# at: run\nmethod", "method"), "needs one"),
        (lambda t: t.replace("# at: run\nmethod", "# at: noon\nmethod"), "moments"),
        (lambda t: t.replace("[planning]", "[nowhere]"), "unknown section"),
        (lambda t: t.replace("[planning]\n", ""), "outside a"),
        (
            lambda t: t.replace("# at: run\nmethod", "# at: run\n# also: x\nmethod"),
            "not an element field",
        ),
        (lambda t: t + "oops\n", "cannot read"),
        (lambda t: t + "\n# at: read\nmethod = sddp\n", "two groups"),
    ],
)
def test_bad_fragment(tmp_path: Path, edit, message: str) -> None:
    root = _copy(tmp_path)
    path = root / dt.TREE / "run/method.conf"
    path.write_text(edit(path.read_text("utf-8")), "utf-8")
    with pytest.raises(dt.TreeError, match=message):
        dt.load_tree(root)


def test_unlisted_file(tmp_path: Path) -> None:
    root = _copy(tmp_path)
    (root / dt.TREE / "run/other.conf").write_text("# x\n", "utf-8")
    with pytest.raises(dt.TreeError, match="run/other"):
        dt.load_tree(root)


def test_stale_and_write(tmp_path: Path) -> None:
    files = {dt.PAGES / "a.md": "new\n"}
    old = tmp_path / dt.PAGES / "gone.md"
    old.parent.mkdir(parents=True)
    old.write_text("x", "utf-8")
    assert set(dt.stale(files, tmp_path)) == {dt.PAGES / "a.md", dt.PAGES / "gone.md"}
    dt.write(files, tmp_path)
    assert not old.exists()
    assert not dt.stale(files, tmp_path)


def test_list(capsys: pytest.CaptureFixture[str], tree: dt.Tree) -> None:
    assert dt.main(["--list"]) == 0
    assert len(capsys.readouterr().out.splitlines()) == len(tree.groups)


@pytest.mark.parametrize(
    ("section", "key", "json_path", "sheet"),
    [
        ("planning", "output-format", "options.output_format", "output_format"),
        ("model", "use-kirchhoff", "options.model_options.use_kirchhoff",
         "use_kirchhoff"),
        ("solver", "mip-gap", "options.solver_options.mip_gap", "solver_mip_gap"),
        ("future-cost", "sharing", "system.future_cost_array[].sharing",
         "future_cost_sharing"),
        ("simulation", "kappa-warning", "simulation.kappa_warning", ""),
    ],
)  # fmt: skip
def test_names(section: str, key: str, json_path: str, sheet: str) -> None:
    assert dt.json_path(section, key) == json_path
    assert dt.sheet_name(json_path) == sheet


def test_paths_that_exist(catalog: list[dict]) -> None:
    known = {e["set_key"]: e for e in catalog if e["surface"] == "gtopt-json"}
    level = "options.cascade_options.level_array.N"
    for name, path in (
        ("model_options.f_base", "options.model_options.f_base"),
        ("cascade_options.uid", f"{level}.uid"),
        (
            "cascade_options.inherit_optimality_cuts",
            f"{level}.transition.inherit_optimality_cuts",
        ),
        ("sddp_options.pass_threads", ""),
    ):
        assert dt.resolve_path(f"options.{name}", known) == path


def test_element_fields_exist(tree: dt.Tree) -> None:
    from gtopt_shared import (  # pylint: disable=import-outside-toplevel
        json_contracts as jc,
    )

    types = jc.load_snapshot()["types"]
    named = [f for i in tree.items for f in i.fields]
    assert named
    for name in named:
        cls, field_name = name.removesuffix(" (by stage)").split(".")
        assert field_name in types[cls]["fields"], name


def test_scope(catalog: list[dict]) -> None:
    by_key = {e["set_key"]: e for e in catalog if e["surface"] == "gtopt-json"}
    for key, scope in (
        (
            "model_options.reservoir_periodic_bounds",
            ["global", "cascade level", "element", "stage"],
        ),
        ("model_options.loss_segments", ["global", "cascade level", "element"]),
        ("model_options.commitment_breaks",
         ["global", "cascade level", "element", "stage"]),
        ("solver_options.mip_gap", ["global"]),
        ("cascade_options.level_array.N.uid", ["cascade level"]),
        ("cascade_options.level_array.N.sddp_options.forward_scenes",
         ["cascade level"]),
    ):  # fmt: skip
        assert by_key[key]["scope"] == scope, key


def test_groups_json_has_no_duplicates() -> None:
    meta = json.loads((dt.ROOT / dt.TREE / "groups.json").read_text("utf-8"))
    for table, key in (("groups", "group"), ("sections", "section"),
                       ("moments", "moment")):  # fmt: skip
        names = [row[key] for row in meta[table]]
        assert len(names) == len(set(names)), table
