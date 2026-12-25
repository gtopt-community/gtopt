# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""A gtopt case as gtopt reads it: the main JSON plus its ``system_files``.

A planning JSON may name system fragments in ``system.system_files``
(``plp2gtopt`` writes each irrigation agreement as
``laja_water_rights.json`` + ``laja.pampl``).  gtopt merges every fragment
right after the file that names it: arrays appended, ``user_constraint_files``
concatenated, fragments of fragments followed.  A Python tool that read
only the main JSON would see a *partial* case; these helpers give the same
merged view, and fail loudly when a fragment is missing.

* :func:`load_case_planning` -- load a planning JSON with its fragments
  merged (the merged planning has no ``system_files``: it is complete);
* :func:`merge_system_files` -- the same for an already loaded planning;
* :func:`fragment_paths` -- the resolved fragment files of a planning.

Lookup of a relative entry, as gtopt does: next to the naming file first,
then under the planning's ``options.input_directory``.  A planning that
names no fragment is returned unchanged (a shallow copy).
"""

from __future__ import annotations

from collections.abc import Callable
from pathlib import Path
from typing import Any, Mapping

from gtopt_shared.json_input import find_json_file, load_json

__all__ = [
    "FragmentError",
    "FragmentReader",
    "fragment_paths",
    "load_case_planning",
    "merge_system_files",
]


class FragmentError(FileNotFoundError):
    """A ``system_files`` fragment is missing, unreadable or repeated."""


def _input_dir(planning: Mapping[str, Any], base_dir: Path) -> Path | None:
    options = planning.get("options")
    if not isinstance(options, Mapping):
        return None
    in_dir = options.get("input_directory")
    if not isinstance(in_dir, str) or not in_dir:
        return None
    return base_dir / in_dir


def _resolve(
    name: str, naming_dir: Path, input_dir: Path | None, named_by: Path | str
) -> Path:
    cand = Path(name)
    tries = [cand] if cand.is_absolute() else [naming_dir / cand]
    if not cand.is_absolute() and input_dir is not None:
        tries.append(input_dir / cand.name)
    for t in tries:
        found = find_json_file(t)
        if found is not None:
            return found
    raise FragmentError(
        f"system_files entry {name!r} (named by {named_by}) not found; "
        f"looked for {', '.join(str(t) for t in tries)}"
    )


#: Reads one fragment file (``load_json`` by default; a sandboxed
#: reader in ``gtopt_mcp``).
FragmentReader = Callable[[Path], Any]


def fragment_paths(
    planning: Mapping[str, Any],
    planning_path: str | Path,
    reader: FragmentReader = load_json,
) -> list[Path]:
    """Resolved files of every fragment *planning* names, nested ones too.

    In merge order.  Raises :class:`FragmentError` when one is missing or a
    file would be read twice.  *reader* loads a fragment (to follow its own
    ``system_files``).
    """
    base = Path(planning_path).resolve().parent
    input_dir = _input_dir(planning, base)
    out: list[Path] = []
    seen: set[Path] = {Path(planning_path).resolve()}

    def walk(system: Any, naming_dir: Path, named_by: Path | str) -> None:
        if not isinstance(system, Mapping):
            return
        for name in system.get("system_files") or []:
            path = _resolve(str(name), naming_dir, input_dir, named_by).resolve()
            if path in seen:
                raise FragmentError(
                    f"system_files entry {name!r} (named by {named_by}): "
                    f"{path} is read twice"
                )
            seen.add(path)
            out.append(path)
            data = reader(path)
            if not isinstance(data, Mapping):
                raise FragmentError(f"{path}: not a JSON object")
            walk(data.get("system"), path.parent, path)

    walk(planning.get("system"), base, Path(planning_path))
    return out


def merge_system_files(
    planning: Mapping[str, Any],
    planning_path: str | Path,
    reader: FragmentReader = load_json,
) -> dict[str, Any]:
    """*planning* (loaded from *planning_path*) with its fragments merged.

    Returns a shallow copy whose ``system`` holds every fragment element
    and no ``system_files``; *planning* itself is not modified.  Arrays
    and ``user_constraint_files`` are appended in gtopt's merge order;
    other fragment members fill only what the main system leaves unset.
    """
    out = dict(planning)
    system = dict(planning.get("system") or {})
    paths = fragment_paths(planning, planning_path, reader)
    system.pop("system_files", None)
    for path in paths:
        fragment = reader(path).get("system") or {}
        for key, val in fragment.items():
            if key == "system_files":
                continue
            if isinstance(val, list) and (
                key.endswith("_array") or key == "user_constraint_files"
            ):
                system[key] = list(system.get(key) or []) + val
            elif key not in system:
                system[key] = val
    out["system"] = system
    return out


def load_case_planning(path: str | Path) -> Any:
    """Load the planning JSON at *path* with its ``system_files`` merged.

    A drop-in for ``load_json`` on a planning file: a document that is not
    a JSON object, or names no fragment, is returned as loaded.
    """
    data = load_json(path)
    if not isinstance(data, dict):
        return data
    system = data.get("system")
    if not isinstance(system, Mapping) or not system.get("system_files"):
        return data
    return merge_system_files(data, path)
