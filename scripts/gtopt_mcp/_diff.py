# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Structural difference of two planning dicts (``diff_cases``).

``options`` (and any other top-level object) are compared key by key on
their dotted paths.  The ``*_array`` lists of ``system`` and
``simulation`` are matched element by element on ``name`` (else
``uid``, else position), so a reordered array is not a change; each
matched element is compared field by field.
"""

from __future__ import annotations

import json
from typing import Any

#: Longest rendering of one value in a change record.
MAX_VALUE_CHARS = 200


def _render(value: Any) -> Any:
    """Keep scalars; render big values as a truncated JSON string."""
    if value is None or isinstance(value, (bool, int, float)):
        return value
    text = value if isinstance(value, str) else json.dumps(value, sort_keys=True)
    if len(text) > MAX_VALUE_CHARS:
        return text[:MAX_VALUE_CHARS] + "..."
    return value if isinstance(value, str) else text


def _flatten(node: Any, prefix: str, out: dict[str, Any]) -> None:
    if isinstance(node, dict) and node:
        for key, value in node.items():
            _flatten(value, f"{prefix}.{key}" if prefix else str(key), out)
    else:
        out[prefix] = node


def _element_key(elem: Any, index: int) -> str:
    if isinstance(elem, dict):
        if "name" in elem:
            return f"name={elem['name']}"
        if "uid" in elem:
            return f"uid={elem['uid']}"
    return str(index)


def _keyed(array: list[Any]) -> dict[str, Any]:
    out: dict[str, Any] = {}
    for index, elem in enumerate(array):
        key = _element_key(elem, index)
        if key in out:  # duplicate names: fall back to the position
            key = f"{key}#{index}"
        out[key] = elem
    return out


class _Collector:
    def __init__(self, limit: int) -> None:
        self.limit = limit
        self.total = 0
        self.changes: list[dict[str, Any]] = []

    def add(self, kind: str, path: str, a: Any = None, b: Any = None) -> None:
        self.total += 1
        if len(self.changes) < self.limit:
            rec: dict[str, Any] = {"kind": kind, "path": path}
            if kind in ("changed", "removed"):
                rec["a"] = _render(a)
            if kind in ("changed", "added"):
                rec["b"] = _render(b)
            self.changes.append(rec)


def _diff_values(col: _Collector, path: str, a: Any, b: Any) -> None:
    fa: dict[str, Any] = {}
    fb: dict[str, Any] = {}
    _flatten(a, "", fa)
    _flatten(b, "", fb)
    for key in sorted(set(fa) | set(fb)):
        sub = f"{path}.{key}" if key else path
        if key not in fb:
            col.add("removed", sub, a=fa[key])
        elif key not in fa:
            col.add("added", sub, b=fb[key])
        elif fa[key] != fb[key]:
            col.add("changed", sub, fa[key], fb[key])


def _diff_arrays(
    col: _Collector, path: str, a: list[Any], b: list[Any], counts: dict[str, Any]
) -> None:
    ka, kb = _keyed(a), _keyed(b)
    added = [k for k in kb if k not in ka]
    removed = [k for k in ka if k not in kb]
    changed = 0
    for key, elem in ka.items():
        if key in kb and elem != kb[key]:
            changed += 1
            _diff_values(col, f"{path}[{key}]", elem, kb[key])
    for key in removed:
        col.add("removed", f"{path}[{key}]", a=ka[key])
    for key in added:
        col.add("added", f"{path}[{key}]", b=kb[key])
    if added or removed or changed:
        counts[path] = {
            "a": len(a),
            "b": len(b),
            "added": len(added),
            "removed": len(removed),
            "changed": changed,
        }


def _diff_section(
    col: _Collector, name: str, a: Any, b: Any, counts: dict[str, Any]
) -> None:
    if not (isinstance(a, dict) and isinstance(b, dict)):
        if a != b:
            col.add("changed", name, a, b)
        return
    for key in sorted(set(a) | set(b)):
        path = f"{name}.{key}"
        va, vb = a.get(key), b.get(key)
        if key not in b:
            col.add("removed", path, a=va)
        elif key not in a:
            col.add("added", path, b=vb)
        elif isinstance(va, list) and isinstance(vb, list) and key.endswith("_array"):
            _diff_arrays(col, path, va, vb, counts)
        elif va != vb:
            _diff_values(col, path, va, vb)


def diff_plannings(
    a: dict[str, Any], b: dict[str, Any], limit: int = 200
) -> dict[str, Any]:
    """Differences between two plannings (``a`` = old, ``b`` = new)."""
    col = _Collector(limit)
    counts: dict[str, Any] = {}
    for section in sorted(set(a) | set(b)):
        if section not in b:
            col.add("removed", section, a=a[section])
        elif section not in a:
            col.add("added", section, b=b[section])
        else:
            _diff_section(col, section, a[section], b[section], counts)
    return {
        "identical": col.total == 0,
        "total_changes": col.total,
        "truncated": col.total > len(col.changes),
        "arrays": counts,
        "changes": col.changes,
    }
