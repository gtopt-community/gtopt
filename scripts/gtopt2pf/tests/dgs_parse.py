# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Minimal DGS reader for the gtopt2pf tests (independent of the writer).

Parses the ``;``-separated sections with :mod:`csv` and rebuilds the
bus-branch view (terminal of every element side) from ``StaCubic``, the
way PowerFactory and ``pf2gtopt`` read a DGS file.
"""

from __future__ import annotations

import csv
import io
import re
from dataclasses import dataclass, field

_HEADER = re.compile(r"^(?P<name>.+?)\((?P<kind>[a-z])(?::\d+)?\)$")


@dataclass
class Parsed:
    """Objects per class (attribute name -> raw text) and the version."""

    version: str = ""
    header: dict[str, list[str]] = field(default_factory=dict)
    objects: dict[str, dict[str, dict[str, str]]] = field(default_factory=dict)
    banner: list[str] = field(default_factory=list)

    def by_name(self, cls: str) -> dict[str, dict[str, str]]:
        """Objects of ``cls`` keyed by ``loc_name``."""
        return {o["loc_name"]: o for o in self.objects.get(cls, {}).values()}

    def real(self, cls: str, oid: str, attr: str) -> float:
        """Real attribute of one object."""
        return float(self.objects[cls][oid][attr])

    def ends(self) -> dict[str, dict[int, str]]:
        """Element ID -> {obj_bus: terminal ID}."""
        out: dict[str, dict[int, str]] = {}
        for cub in self.objects.get("StaCubic", {}).values():
            out.setdefault(cub["obj_id"], {})[int(cub["obj_bus"])] = cub["fold_id"]
        return out

    def find(self, oid: str) -> tuple[str, dict[str, str]]:
        """Class and attributes of object ``oid``."""
        for cls, objs in self.objects.items():
            if oid in objs:
                return cls, objs[oid]
        raise KeyError(oid)


def parse(text: str) -> Parsed:
    """Parse DGS text."""
    out = Parsed()
    cls: str | None = None
    cols: list[str] = []
    for row in csv.reader(io.StringIO(text), delimiter=";", quotechar='"'):
        if not row:
            continue
        first = row[0].strip()
        if first.startswith("*"):
            out.banner.append(first)
            continue
        if first.startswith("$$"):
            cls = first[2:]
            cols = []
            for cell in row[1:]:
                match = _HEADER.match(cell)
                assert match is not None, f"bad header cell {cell!r}"
                cols.append(match.group("name"))
            out.header[cls] = row[1:]
            out.objects.setdefault(cls, {})
            continue
        assert cls is not None
        assert len(row) == len(cols), f"{cls}: {len(row)} cells for {len(cols)}"
        attrs = {c: v.strip() for c, v in zip(cols, row, strict=True)}
        if cls == "General":
            if attrs["Descr"] == "Version":
                out.version = attrs["Val"]
            continue
        oid = attrs.get("FID", attrs.get("ID", ""))
        assert oid not in out.objects[cls], f"duplicate ID {oid}"
        out.objects[cls][oid] = attrs
    return out
