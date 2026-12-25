# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS (PCP) <-> PLP element name mapping with a coverage report.

Both CEN models name most elements alike (``ANGAMOS_1``, ``COLBUN``,
``Charrua220``); the rest differ by case, separators or a handful of
historical names.  Matching rule, first hit wins:

1. exact name;
2. explicit alias (built-in :data:`DEFAULT_ALIASES` plus a user JSON
   ``{"<class>": {"<pcp name>": "<plp name>"}}``);
3. normalised key: upper case, ``_``/``-``/blank/``.`` removed.  A
   normalised key that maps to several base names is ambiguous and
   left unmatched (reported).

Each target takes at most one source: exact matches are made first, and a
later alias / normalised hit on a target already taken is left unmatched
and reported under ``duplicate_target``.

Everything that does not match is reported per class; the builder never
guesses beyond these rules.
"""

from __future__ import annotations

import json
import re
from collections.abc import Iterable, Mapping
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

#: Known PCP -> PLP renames, per element class.
DEFAULT_ALIASES: dict[str, dict[str, str]] = {
    "reservoir": {"L_Maule": "LMAULE"},
    # same plant, MW and MWh in both CEN models (2026-05-25, 2026-11-03)
    "battery": {
        "BAT_BOLERO_FV": "BAT_BOLERO_1_FV",
        "BAT_SAN_ANDRES_2": "BAT_SAN_ANDRES_2_FV",
        "BAT_SALVADOR_2": "BAT_SALVADOR_2_FV",
    },
}

_NORM_RX = re.compile(r"[\s_\-.]+")


def norm_key(name: str) -> str:
    """Normalised matching key of a name."""
    return _NORM_RX.sub("", name).upper()


@dataclass
class NameMap:
    """Mapping of one element class (``source`` name -> ``target`` name)."""

    cls: str
    mapping: dict[str, str] = field(default_factory=dict)
    how: dict[str, str] = field(default_factory=dict)
    unmatched_source: list[str] = field(default_factory=list)
    unmatched_target: list[str] = field(default_factory=list)
    ambiguous: dict[str, list[str]] = field(default_factory=dict)
    duplicate_target: dict[str, str] = field(default_factory=dict)

    def get(self, name: str) -> str | None:
        """Target name of *name*, or ``None``."""
        return self.mapping.get(name)

    def summary(self) -> dict[str, Any]:
        """JSON-able coverage summary."""
        n_src = len(self.mapping) + len(self.unmatched_source)
        by_rule: dict[str, int] = {}
        for rule in self.how.values():
            by_rule[rule] = by_rule.get(rule, 0) + 1
        return {
            "class": self.cls,
            "source": n_src,
            "matched": len(self.mapping),
            "coverage": (len(self.mapping) / n_src) if n_src else 1.0,
            "by_rule": by_rule,
            "unmatched_source": sorted(self.unmatched_source),
            "unmatched_target": sorted(self.unmatched_target),
            "ambiguous": {k: sorted(v) for k, v in sorted(self.ambiguous.items())},
            "duplicate_target": dict(sorted(self.duplicate_target.items())),
        }


def match_names(
    cls: str,
    source: Iterable[str],
    target: Iterable[str],
    aliases: Mapping[str, str] | None = None,
) -> NameMap:
    """Map *source* names onto *target* names (rules in the module doc)."""
    tgt = list(dict.fromkeys(target))
    tgt_set = set(tgt)
    by_norm: dict[str, list[str]] = {}
    for t in tgt:
        by_norm.setdefault(norm_key(t), []).append(t)
    alias = dict(aliases or {})
    nm = NameMap(cls)
    srcs = list(dict.fromkeys(source))
    # Exact names first, so a looser rule never steals an exact target.
    for s in srcs:
        if s in tgt_set:
            nm.mapping[s], nm.how[s] = s, "exact"
    taken = set(nm.mapping.values())
    for s in srcs:
        if s in nm.mapping:
            continue
        rule, hit = "", None
        if s in alias and alias[s] in tgt_set:
            rule, hit = "alias", alias[s]
        else:
            cands = by_norm.get(norm_key(s), [])
            if len(cands) == 1:
                rule, hit = "normalised", cands[0]
            elif len(cands) > 1:
                nm.ambiguous[s] = cands
        if hit is not None and hit in taken:
            nm.duplicate_target[s] = hit
            hit = None
        if hit is None:
            nm.unmatched_source.append(s)
            continue
        nm.mapping[s], nm.how[s] = hit, rule
        taken.add(hit)
    used = set(nm.mapping.values())
    nm.unmatched_target = [t for t in tgt if t not in used]
    return nm


def load_aliases(path: Path | None) -> dict[str, dict[str, str]]:
    """Built-in aliases merged with the optional user file."""
    out = {k: dict(v) for k, v in DEFAULT_ALIASES.items()}
    if path is None:
        return out
    with Path(path).open(encoding="utf-8") as fh:
        user = json.load(fh)
    if not isinstance(user, dict):
        # ValueError: a bad aliases file is a usage error (main exits 2).
        raise ValueError(  # noqa: TRY004
            f"{path}: expected an object of per-class objects"
        )
    for cls, table in user.items():
        if not isinstance(table, dict):
            raise ValueError(  # noqa: TRY004
                f"{path}: class {cls!r} must map names to names"
            )
        out.setdefault(cls, {}).update({str(k): str(v) for k, v in table.items()})
    return out
