# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Fingerprint v2 (level >= 2): value Merkle tree check and element diff.

A level-2 ``lp_fingerprint_*.json`` carries, per LP class, the SHA-256 of
the values (bounds, costs, coefficients, RHS) of every element ``uid`` --
``exact`` over the IEEE-754 bits, ``rounded`` over 12 significant digits
-- and the Merkle nodes above them::

    class digest = SHA-256( "uid:element_digest\\n" ... )   (uid ascending)
    root         = SHA-256( "Class:class_digest\\n" ... )   (class ascending)

This module recomputes the class digests and the roots from the element
digests (so a hand-edited file is caught) and diffs two fingerprints down
to the element that changed (an injected or edited UserConstraint, a
generator whose cost moved, ...).
"""

from __future__ import annotations

import hashlib
import json
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from ._fingerprint import FingerprintError

VARIANTS = ("exact", "rounded")


@dataclass(frozen=True)
class ValueDiff:
    """One difference between two value trees."""

    status: str  # changed | added | removed
    class_name: str
    uid: int | None = None  # None: the whole class
    detail: str = ""


def _class_digest(elements: list[dict[str, Any]], variant: str) -> str:
    h = hashlib.sha256()
    for e in sorted(elements, key=lambda e: int(e["uid"])):
        h.update(f"{int(e['uid'])}:{e[variant]}\n".encode())
    return h.hexdigest()


def _root_digest(classes: list[dict[str, Any]], variant: str) -> str:
    h = hashlib.sha256()
    for c in sorted(classes, key=lambda c: str(c["class"]).encode()):
        h.update(f"{c['class']}:{c[variant]}\n".encode())
    return h.hexdigest()


def load_values(path: Path) -> dict[str, Any]:
    """Load the ``values`` section of a level >= 2 fingerprint and check it.

    Raises :class:`FingerprintError` when the file has no value tree
    (level 1) or when a stored class digest / root does not follow from
    the element digests.
    """
    data = json.loads(path.read_text(encoding="utf-8"))
    values = data.get("values")
    if not isinstance(values, dict) or "classes" not in values:
        raise FingerprintError(
            f"{path}: no value digests (written with fingerprint level < 2)"
        )
    classes = values["classes"]
    for variant in VARIANTS:
        for c in classes:
            if _class_digest(c["elements"], variant) != c[variant]:
                raise FingerprintError(
                    f"{path}: class {c['class']} {variant} digest does not "
                    "match its elements (edited or corrupt fingerprint file)"
                )
        if _root_digest(classes, variant) != values.get(variant):
            raise FingerprintError(
                f"{path}: {variant} root does not match the class digests "
                "(edited or corrupt fingerprint file)"
            )
    return values


def diff_values(a_path: Path, b_path: Path, variant: str = "exact") -> list[ValueDiff]:
    """Element-level differences between two level >= 2 fingerprints."""
    if variant not in VARIANTS:
        raise FingerprintError(f"unknown digest variant '{variant}'")
    a = load_values(a_path)
    b = load_values(b_path)
    if a[variant] == b[variant]:
        return []
    ca = {str(c["class"]): c for c in a["classes"]}
    cb = {str(c["class"]): c for c in b["classes"]}
    out: list[ValueDiff] = []
    for name in sorted(ca.keys() | cb.keys()):
        if name not in cb:
            out.append(ValueDiff("removed", name))
            continue
        if name not in ca:
            out.append(ValueDiff("added", name))
            continue
        if ca[name][variant] == cb[name][variant]:
            continue
        ea = {int(e["uid"]): e for e in ca[name]["elements"]}
        eb = {int(e["uid"]): e for e in cb[name]["elements"]}
        for uid in sorted(ea.keys() | eb.keys()):
            if uid not in eb:
                out.append(ValueDiff("removed", name, uid))
            elif uid not in ea:
                out.append(ValueDiff("added", name, uid))
            elif ea[uid][variant] != eb[uid][variant]:
                shape_a = (ea[uid].get("cols"), ea[uid].get("rows"))
                shape_b = (eb[uid].get("cols"), eb[uid].get("rows"))
                detail = (
                    ""
                    if shape_a == shape_b
                    else f"cols/rows {shape_a[0]}/{shape_a[1]} -> "
                    f"{shape_b[0]}/{shape_b[1]}"
                )
                out.append(ValueDiff("changed", name, uid, detail))
    return out
