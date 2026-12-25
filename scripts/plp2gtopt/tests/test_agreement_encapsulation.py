# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The irrigation agreements are self-contained file pairs.

``plp2gtopt --expand-water-rights`` writes each agreement as
``<tag>_water_rights.json`` (a ``system_files`` fragment of the main JSON)
+ ``<tag>.pampl``; the main JSON keeps the physical system only.  Dropping
a pair (a cascade level's ``exclude_files``) must leave a complete case:
no reference in what is left may resolve to a name only the dropped pair
defines.  With ``--method cascade`` the first two levels list the pairs in
``exclude_files``.
"""

from __future__ import annotations

import importlib
import json
import re
import shutil
from pathlib import Path
from typing import Any, Iterator

import pytest

from gtopt_shared.testing.planning_json import load_case_system

from plp2gtopt._writer_hydro import HydroMixin, take_agreement_entities
from plp2gtopt.gtopt_writer import GTOptWriter

_main_mod = importlib.import_module("plp2gtopt.main")
_CASES = Path(__file__).resolve().parents[2] / "cases"
_TAGS = ("laja", "maule")
_PAIR_FILES = [
    "laja_water_rights.json",
    "laja.pampl",
    "maule_water_rights.json",
    "maule.pampl",
]
#: string members that never reference another element
_NOT_REFS = {"name", "description", "expression"}


def _convert(tmp_path: Path, *extra: str) -> Path:
    src = tmp_path / "plp"
    src.mkdir()
    for dat in (_CASES / "plp_min_irrigation").glob("*.dat"):
        shutil.copy(dat, src / dat.name)
    out = tmp_path / "case"
    _main_mod.main([str(src), "-o", str(out), "--expand-water-rights", *extra])
    return out


def _load(path: Path) -> dict[str, Any]:
    data: dict[str, Any] = json.loads(path.read_text(encoding="utf-8"))
    return data


def _elements(system: dict[str, Any]) -> Iterator[tuple[str, dict[str, Any]]]:
    for key, arr in system.items():
        if key.endswith("_array") and isinstance(arr, list):
            for e in arr:
                if isinstance(e, dict):
                    yield key, e


def _names(system: dict[str, Any]) -> set[str]:
    return {str(e["name"]) for _, e in _elements(system) if e.get("name")}


def _strings(node: Any, key: str = "") -> Iterator[tuple[str, str]]:
    if isinstance(node, dict):
        for k, v in node.items():
            yield from _strings(v, str(k))
    elif isinstance(node, list):
        for v in node:
            yield from _strings(v, key)
    elif isinstance(node, str):
        yield key, node


def _pampl_defs(text: str) -> set[str]:
    """Constraint and param names a PAMPL file defines."""
    return set(re.findall(r"^\s*(?:constraint|param)\s+(\w+)", text, re.M))


def _pampl_refs(text: str) -> set[str]:
    """Quoted element ids and bare identifiers of a PAMPL file (no comments)."""
    body = "\n".join(line.split("#", 1)[0] for line in text.splitlines())
    quoted = set(re.findall(r"""['"]([^'"]+)['"]""", body))
    idents = set(re.findall(r"\b[A-Za-z_]\w*\b", re.sub(r"'[^']*'", "", body)))
    return quoted | idents


def _dangling(case: Path, main: dict[str, Any], dropped: str) -> list[str]:
    """References of the case without the *dropped* pair to its names."""
    kept_fragments = [t for t in _TAGS if t != dropped]
    kept_system = dict(main["system"])
    kept_system.pop("system_files", None)
    systems = [kept_system] + [
        _load(case / f"{t}_water_rights.json")["system"]
        for t in kept_fragments
        if (case / f"{t}_water_rights.json").is_file()
    ]
    kept_pampl = [
        (case / f"{t}.pampl").read_text(encoding="utf-8")
        for t in kept_fragments
        if (case / f"{t}.pampl").is_file()
    ]
    kept_names = set().union(*(_names(s) for s in systems))
    for text in kept_pampl:
        kept_names |= _pampl_defs(text)

    gone = _names(_load(case / f"{dropped}_water_rights.json")["system"])
    pampl = case / f"{dropped}.pampl"
    if pampl.is_file():
        gone |= _pampl_defs(pampl.read_text(encoding="utf-8"))
    only_gone = gone - kept_names

    problems: list[str] = []
    for system in systems:
        for key, element in _elements(system):
            for member, value in _strings(element):
                if member not in _NOT_REFS and value in only_gone:
                    problems.append(f"{key} {element.get('name')}.{member} -> {value}")
            expr = element.get("expression")
            if isinstance(expr, str):
                problems += [
                    f"{key} {element.get('name')} expression -> {r}"
                    for r in sorted(_pampl_refs(expr) & only_gone)
                ]
    for text in kept_pampl:
        problems += [f"pampl -> {r}" for r in sorted(_pampl_refs(text) & only_gone)]
    return problems


@pytest.fixture(name="cascade_case", scope="module")
def _cascade_case(tmp_path_factory: pytest.TempPathFactory) -> Path:
    return _convert(tmp_path_factory.mktemp("encap"), "-M", "cascade")


def test_main_json_keeps_only_the_physical_system(cascade_case: Path) -> None:
    main = _load(cascade_case / "case.json")
    system = main["system"]
    assert system["system_files"] == [
        "laja_water_rights.json",
        "maule_water_rights.json",
    ]
    # no agreement PAMPL named by the main JSON
    assert not set(system.get("user_constraint_files") or []) & {
        "laja.pampl",
        "maule.pampl",
    }
    main_keys = {(k, e.get("name")) for k, e in _elements(system)}
    for tag in _TAGS:
        fragment = _load(cascade_case / f"{tag}_water_rights.json")["system"]
        assert fragment["user_constraint_files"] == [f"{tag}.pampl"]
        frag_keys = {(k, e.get("name")) for k, e in _elements(fragment)}
        assert frag_keys, tag
        assert not frag_keys & main_keys, tag


def test_case_view_merges_the_fragments(cascade_case: Path) -> None:
    """``load_case_system`` (gtopt's view) sees every agreement element."""
    merged = load_case_system(cascade_case / "case.json")
    names = _names(merged)
    for tag in _TAGS:
        fragment = _load(cascade_case / f"{tag}_water_rights.json")["system"]
        assert _names(fragment) <= names
    assert {"laja.pampl", "maule.pampl"} <= set(merged["user_constraint_files"])


@pytest.mark.parametrize("dropped", _TAGS)
def test_dropping_a_pair_leaves_no_dangling_reference(
    cascade_case: Path, dropped: str
) -> None:
    main = _load(cascade_case / "case.json")
    assert _dangling(cascade_case, main, dropped) == []


def test_dropping_both_pairs_leaves_no_dangling_reference(
    cascade_case: Path,
) -> None:
    main = _load(cascade_case / "case.json")
    system = dict(main["system"])
    system.pop("system_files", None)
    gone: set[str] = set()
    for tag in _TAGS:
        gone |= _names(_load(cascade_case / f"{tag}_water_rights.json")["system"])
        gone |= _pampl_defs((cascade_case / f"{tag}.pampl").read_text("utf-8"))
    only_gone = gone - _names(system)
    refs = [
        (key, member, value)
        for key, element in _elements(system)
        for member, value in _strings(element)
        if member not in _NOT_REFS and value in only_gone
    ]
    assert refs == []


def test_cascade_uninodal_levels_exclude_the_pairs(cascade_case: Path) -> None:
    main = _load(cascade_case / "case.json")
    levels = main["options"]["cascade_options"]["level_array"]
    assert len(levels) >= 3
    assert levels[0]["exclude_files"] == _PAIR_FILES
    assert levels[1]["exclude_files"] == _PAIR_FILES
    for level in levels[2:]:
        assert "exclude_files" not in level, level["name"]
    # every listed file exists next to the main JSON
    for name in _PAIR_FILES:
        assert (cascade_case / name).is_file(), name


def test_no_cascade_exclude_agreements(tmp_path: Path) -> None:
    out = _convert(tmp_path, "-M", "cascade", "--no-cascade-exclude-agreements")
    levels = _load(out / "case.json")["options"]["cascade_options"]["level_array"]
    assert all("exclude_files" not in level for level in levels)
    # the pairs are still separate files
    assert _load(out / "case.json")["system"]["system_files"]


def test_only_the_pairs_the_case_emits(tmp_path: Path) -> None:
    """Without plpmaulen.dat only the Laja pair is listed."""
    src = tmp_path / "plp"
    src.mkdir()
    for dat in (_CASES / "plp_min_irrigation").glob("*.dat"):
        if dat.name != "plpmaulen.dat":
            shutil.copy(dat, src / dat.name)
    out = tmp_path / "case"
    _main_mod.main([str(src), "-o", str(out), "--expand-water-rights", "-M", "cascade"])
    main = _load(out / "case.json")
    assert main["system"]["system_files"] == ["laja_water_rights.json"]
    levels = main["options"]["cascade_options"]["level_array"]
    assert levels[0]["exclude_files"] == ["laja_water_rights.json", "laja.pampl"]


def test_sddp_has_no_cascade_lists(tmp_path: Path) -> None:
    out = _convert(tmp_path, "-M", "sddp")
    main = _load(out / "case.json")
    assert "cascade_options" not in main["options"]
    assert main["system"]["system_files"] == [
        "laja_water_rights.json",
        "maule_water_rights.json",
    ]


def test_without_agreements_nothing_changes(tmp_path: Path) -> None:
    src = tmp_path / "plp"
    src.mkdir()
    for dat in (_CASES / "plp_min_irrigation").glob("*.dat"):
        shutil.copy(dat, src / dat.name)
    out = tmp_path / "case"
    _main_mod.main([str(src), "-o", str(out), "-M", "cascade"])
    main = _load(out / "case.json")
    assert "system_files" not in main["system"]
    levels = main["options"]["cascade_options"]["level_array"]
    assert all("exclude_files" not in level for level in levels)
    assert not list(out.glob("*_water_rights.json"))


def test_take_agreement_entities_by_identity_and_name() -> None:
    fr_a = {"name": "laja_a", "junction_a": "J"}
    fr_copy = {"name": "laja_b"}  # a copy: found by name
    physical = {"name": "J_irrigation_right"}
    system: dict[str, Any] = {
        "flow_right_array": [physical, fr_a, dict(fr_copy)],
        "user_constraint_files": ["uc.pampl", "laja.pampl"],
    }
    entities = {
        "flow_right_array": [fr_a, fr_copy],
        "user_constraint_file": "laja.pampl",
    }
    fragment = take_agreement_entities(system, entities)
    assert system["flow_right_array"] == [physical]
    assert system["user_constraint_files"] == ["uc.pampl"]
    assert [e["name"] for e in fragment["flow_right_array"]] == ["laja_a", "laja_b"]
    assert fragment["user_constraint_file"] == "laja.pampl"

    # the last PAMPL entry gone: the key goes too
    system2: dict[str, Any] = {"user_constraint_files": ["laja.pampl"]}
    take_agreement_entities(system2, {"user_constraint_file": "laja.pampl"})
    assert "user_constraint_files" not in system2


class _Writer(HydroMixin):
    """The HydroMixin surface the split needs."""

    def __init__(self, planning: dict[str, Any]) -> None:
        self.planning = planning


def test_split_agreement_fragments(tmp_path: Path) -> None:
    fr = {"name": "laja_der_riego", "junction_a": "ELTORO"}
    vr = {"name": "laja_vol_der_riego", "reservoir": "ELTORO"}
    physical = {"name": "RIEGZACO_irrigation_right"}
    planning: dict[str, Any] = {
        "options": {},
        "system": {
            "flow_right_array": [physical, fr],
            "volume_right_array": [vr],
            "user_constraint_files": ["laja.pampl"],
        },
    }
    writer = _Writer(planning)
    # no agreement: the main document is the planning
    assert writer.split_agreement_fragments(planning, tmp_path, tmp_path) == planning
    assert not writer.agreement_case_files()

    writer._register_agreement(  # pylint: disable=protected-access
        "laja",
        {
            "flow_right_array": [fr],
            "volume_right_array": [vr],
            "user_constraint_file": "laja.pampl",
        },
    )
    assert writer.agreement_case_files() == ["laja_water_rights.json", "laja.pampl"]
    main = writer.split_agreement_fragments(planning, tmp_path, tmp_path)
    assert main["system"]["flow_right_array"] == [physical]
    assert not main["system"]["volume_right_array"]
    assert "user_constraint_files" not in main["system"]
    assert main["system"]["system_files"] == ["laja_water_rights.json"]
    # the full in-memory planning is untouched
    assert planning["system"]["flow_right_array"] == [physical, fr]
    assert planning["system"]["user_constraint_files"] == ["laja.pampl"]
    fragment = _load(tmp_path / "laja_water_rights.json")["system"]
    assert fragment == {
        "flow_right_array": [fr],
        "volume_right_array": [vr],
        "user_constraint_files": ["laja.pampl"],
    }

    # fragments in another directory than the main JSON: absolute path
    other = tmp_path / "elsewhere"
    other.mkdir()
    main2 = writer.split_agreement_fragments(planning, other, tmp_path)
    assert main2["system"]["system_files"] == [
        str((tmp_path / "laja_water_rights.json").resolve())
    ]


def test_cascade_reduced_level_files_name_the_fragments(tmp_path: Path) -> None:
    """The reduced level systems name the same fragments (L1 drops them)."""
    out = _convert(tmp_path, "-M", "cascade-reduced")
    main = _load(out / "case.json")
    levels = main["options"]["cascade_options"]["level_array"]
    assert levels[0]["exclude_files"] == _PAIR_FILES
    # L1 is the reduced transport network (not uninodal): agreements on
    assert levels[1]["system_file"] == "case.L1.json"
    assert "exclude_files" not in levels[1]
    assert all("exclude_files" not in level for level in levels[1:])
    for name in ("case.L1.json", "case.L2.json"):
        reduced = _load(out / name)["system"]
        assert reduced["system_files"] == [
            "laja_water_rights.json",
            "maule_water_rights.json",
        ], name
        frag_names = set()
        for tag in _TAGS:
            frag_names |= _names(_load(out / f"{tag}_water_rights.json")["system"])
        assert not _names(reduced) & frag_names, name


def _writer_with_levels(levels: list, model_options: dict | None = None):
    writer = GTOptWriter.__new__(GTOptWriter)
    options: dict = {"cascade_options": {"level_array": levels}}
    if model_options is not None:
        options["model_options"] = model_options
    writer.planning = {"options": options}
    writer.agreement_case_files = lambda: list(_PAIR_FILES)  # type: ignore[method-assign]
    return writer


def test_exclude_follows_use_single_bus_inheritance() -> None:
    """A level that does not state use_single_bus inherits the previous one."""
    levels = [
        {"name": "a", "model_options": {"use_single_bus": True}},
        {"name": "b"},
        {"name": "c", "model_options": {"use_single_bus": False}},
        {"name": "d"},
        {"name": "e", "model_options": {"use_single_bus": True}},
        {"name": "f", "model_options": {"use_single_bus": False}},
    ]
    _writer_with_levels(levels)._stamp_cascade_agreement_excludes({})
    got = [lv["name"] for lv in levels if "exclude_files" in lv]
    assert got == ["a", "b", "e"]


def test_exclude_never_on_last_level() -> None:
    """Planning-wide use_single_bus: the last level keeps the agreements."""
    levels = [{"name": "a"}, {"name": "b"}]
    writer = _writer_with_levels(levels, {"use_single_bus": True})
    writer._stamp_cascade_agreement_excludes({})
    assert levels[0]["exclude_files"] == _PAIR_FILES
    assert "exclude_files" not in levels[1]
