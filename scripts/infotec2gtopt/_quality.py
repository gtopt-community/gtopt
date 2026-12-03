# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Bookkeeping of where every value came from, and the quality report."""

from __future__ import annotations

import json
from collections import Counter, defaultdict
from dataclasses import dataclass, field
from typing import Any

from infotec2gtopt._parse import IN_USE, REJECTED, UNREVIEWED, VALIDATED, Value

#: Value outcomes, in report order.
OUTCOMES = (
    "validated",
    "in_use",
    "unreviewed_used",
    "rejected_used",
    "uncertified",
    "list",
    "name",
    "derived",
    "typical",
    "missing",
)


@dataclass
class Policy:
    """What to do with values by certification status.

    ``rejected`` / ``unreviewed``: ``use`` the value, ``skip`` it (treated
    as missing) or ``fallback`` (replace it by the typical value).
    ``missing``: ``typical`` fills a missing required value with the
    typical one of its voltage class; ``drop`` drops the element."""

    rejected: str = "fallback"
    unreviewed: str = "use"
    missing: str = "typical"

    def __post_init__(self) -> None:
        for name in ("rejected", "unreviewed"):
            if getattr(self, name) not in ("use", "skip", "fallback"):
                raise ValueError(f"{name}: use | skip | fallback")
        if self.missing not in ("typical", "drop"):
            raise ValueError("missing: typical | drop")


@dataclass
class Quality:
    """Per (element kind, field) counters of value outcomes, and events."""

    policy: Policy = field(default_factory=Policy)
    fields: dict[str, dict[str, Counter[str]]] = field(
        default_factory=lambda: defaultdict(lambda: defaultdict(Counter))
    )
    events: Counter[str] = field(default_factory=Counter)
    examples: dict[str, list[str]] = field(default_factory=lambda: defaultdict(list))
    status_seen: Counter[str] = field(default_factory=Counter)

    def event(self, name: str, example: str | None = None, n: int = 1) -> None:
        """Count an event (keep up to 10 examples)."""
        self.events[name] += n
        if example is not None and len(self.examples[name]) < 10:
            self.examples[name].append(example)

    def rule(self, status: str) -> str | None:
        """Policy rule of a certification status (``None``: use it)."""
        if status == REJECTED:
            return self.policy.rejected
        if status == UNREVIEWED:
            return self.policy.unreviewed
        return None

    def accept(self, kind: str, fname: str, v: Value) -> tuple[Value, bool]:
        """Apply the policy to a ficha value.

        Returns ``(value, want_typical)``: the value to use (possibly
        :data:`MISSING`) and whether the caller should substitute the
        typical value.  Nothing is recorded yet; call :meth:`record`."""
        if v.status:
            self.status_seen[v.status] += 1
        if not v.ok:
            return v, True
        rule = self.rule(v.status)
        if rule == "skip":
            self.event(f"{kind}.{fname}.{_slug(v.status)}_skipped")
            return Value(None, v.status, "missing", v.text), True
        if rule == "fallback":
            self.event(f"{kind}.{fname}.{_slug(v.status)}_fallback")
            return Value(None, v.status, "missing", v.text), True
        return v, False

    def record(self, kind: str, fname: str, v: Value) -> None:
        """Count the final provenance of one value."""
        self.fields[kind][fname][outcome(v)] += 1

    def coverage(self) -> dict[str, dict[str, dict[str, Any]]]:
        """``kind -> field -> {n, from_data_pct, typical_pct, ...}``."""
        out: dict[str, dict[str, dict[str, Any]]] = {}
        for kind, fields in sorted(self.fields.items()):
            out[kind] = {}
            for fname, c in sorted(fields.items()):
                n = sum(c.values())
                data = sum(c[k] for k in OUTCOMES[:7])
                out[kind][fname] = {
                    "n": n,
                    "from_data_pct": round(100.0 * data / n, 1) if n else 0.0,
                    "derived_pct": round(100.0 * c["derived"] / n, 1) if n else 0.0,
                    "typical_pct": round(100.0 * c["typical"] / n, 1) if n else 0.0,
                    "missing_pct": round(100.0 * c["missing"] / n, 1) if n else 0.0,
                    "outcomes": {k: c[k] for k in OUTCOMES if c[k]},
                }
        return out

    def to_dict(self) -> dict[str, Any]:
        """JSON-ready report body."""
        return {
            "policy": {
                "rejected": self.policy.rejected,
                "unreviewed": self.policy.unreviewed,
                "missing": self.policy.missing,
            },
            "coverage": self.coverage(),
            "events": dict(sorted(self.events.items())),
            "examples": dict(sorted(self.examples.items())),
            "certification_status_seen": dict(self.status_seen),
        }


def _slug(status: str) -> str:
    return {REJECTED: "rejected", UNREVIEWED: "unreviewed"}.get(status, "other")


def outcome(v: Value) -> str:
    """Outcome label of a final value."""
    if not v.ok:
        return "missing"
    if v.source in ("list", "name", "derived", "typical"):
        return v.source
    return {
        VALIDATED: "validated",
        IN_USE: "in_use",
        UNREVIEWED: "unreviewed_used",
        REJECTED: "rejected_used",
    }.get(v.status, "uncertified")


def to_json(obj: Any) -> str:
    """Pretty JSON (sorted keys off, UTF-8 kept)."""
    return json.dumps(obj, indent=2, ensure_ascii=False, default=str)
