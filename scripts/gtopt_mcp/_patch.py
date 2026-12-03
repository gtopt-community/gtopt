# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""JSON-patch-like edits of a planning dict (``derive_case``).

An edit is ``{"op": ..., "path": ..., "value": ...}`` with ``path`` a JSON
pointer (RFC 6901, ``~0`` / ``~1`` escapes).  Operations:

``add``      RFC 6902 add: insert into an array (index or ``-`` = append)
             or set an object member.
``replace``  the target must exist; its value is replaced.
``remove``   the target must exist; it is deleted.
``set``      ``replace`` when the target exists, ``add`` otherwise.

Besides integer indices, an array step may select an element by a field:
``/system/generator_array/name=g1/pmax`` addresses ``pmax`` of the
generator named ``g1`` (``uid=3`` works too).  The selector must match
exactly one element.
"""

from __future__ import annotations

import copy
from collections.abc import Mapping, Sequence
from typing import Any

from gtopt_mcp._policy import PolicyError

#: Most edits one derive_case call applies.
MAX_EDITS = 1000
OPS = ("add", "replace", "remove", "set")


class PatchError(PolicyError):
    """An edit that does not apply to the planning."""


def parse_pointer(pointer: str) -> list[str]:
    """Split a JSON pointer into its unescaped reference tokens."""
    if not isinstance(pointer, str) or not pointer.startswith("/"):
        raise PatchError(f"path {pointer!r} must be a JSON pointer starting with '/'")
    return [t.replace("~1", "/").replace("~0", "~") for t in pointer[1:].split("/")]


def _select(array: list[Any], token: str, path: str) -> int:
    """Index of the array element addressed by *token* (index or key=value)."""
    if "=" in token:
        key, want = token.split("=", 1)
        hits = [
            i
            for i, item in enumerate(array)
            if isinstance(item, dict) and key in item and str(item[key]) == want
        ]
        if len(hits) != 1:
            raise PatchError(
                f"{path}: selector {token!r} matches {len(hits)} elements (need 1)"
            )
        return hits[0]
    try:
        index = int(token)
    except ValueError as exc:
        raise PatchError(f"{path}: {token!r} is not an array index") from exc
    if not 0 <= index < len(array):
        raise PatchError(f"{path}: index {index} out of range (size {len(array)})")
    return index


def _parent(doc: Any, tokens: list[str], path: str) -> Any:
    node = doc
    for token in tokens:
        if isinstance(node, dict):
            if token not in node:
                raise PatchError(f"{path}: {token!r} not found")
            node = node[token]
        elif isinstance(node, list):
            node = node[_select(node, token, path)]
        else:
            raise PatchError(f"{path}: cannot descend into a {type(node).__name__}")
    return node


def _apply_one(doc: Any, edit: Mapping[str, Any]) -> None:
    op = edit.get("op")
    path = edit.get("path", "")
    if op not in OPS:
        raise PatchError(f"unknown op {op!r} (use one of {', '.join(OPS)})")
    tokens = parse_pointer(path)
    if tokens == [""]:
        raise PatchError("the whole document can not be replaced")
    parent = _parent(doc, tokens[:-1], path)
    last = tokens[-1]
    has_value = "value" in edit
    if op != "remove" and not has_value:
        raise PatchError(f"{path}: op {op!r} needs a 'value'")
    value = copy.deepcopy(edit.get("value"))
    if isinstance(parent, dict):
        exists = last in parent
        if op in ("replace", "remove") and not exists:
            raise PatchError(f"{path}: {last!r} not found")
        if op == "remove":
            del parent[last]
        else:
            parent[last] = value
        return
    if not isinstance(parent, list):
        raise PatchError(f"{path}: parent is a {type(parent).__name__}")
    if op == "add" or (op == "set" and last == "-"):
        if last == "-":
            parent.append(value)
            return
        index = _list_insert_index(parent, last, path)
        parent.insert(index, value)
        return
    index = _select(parent, last, path)
    if op == "remove":
        del parent[index]
    else:
        parent[index] = value


def _list_insert_index(array: list[Any], token: str, path: str) -> int:
    try:
        index = int(token)
    except ValueError as exc:
        raise PatchError(f"{path}: add into an array needs an index or '-'") from exc
    if not 0 <= index <= len(array):
        raise PatchError(f"{path}: index {index} out of range (size {len(array)})")
    return index


def apply_edits(planning: Any, edits: Sequence[Mapping[str, Any]]) -> Any:
    """Return a copy of *planning* with *edits* applied in order."""
    if len(edits) > MAX_EDITS:
        raise PatchError(f"{len(edits)} edits: at most {MAX_EDITS} per call")
    doc = copy.deepcopy(planning)
    for number, edit in enumerate(edits, start=1):
        if not isinstance(edit, Mapping):
            raise PatchError(f"edit {number} is not an object")
        try:
            _apply_one(doc, edit)
        except PatchError as exc:
            raise PatchError(f"edit {number}: {exc}") from exc
    return doc
