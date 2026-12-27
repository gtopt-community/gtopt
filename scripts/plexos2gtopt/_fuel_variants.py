# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--uc-fuel-variants``: one configuration commitment per physical unit.

PLEXOS models the fuel / contract variants of one thermal unit as separate
generators (``NEHUENCO_1_TG_DIE``, ``NEHUENCO_1_TG_GNL``; ``ATA-TG1A_DIE``,
``_GN_A``, ``_GN_B``, ``_GN_C``), each with its own unit commitment, and
ties them with ``*_Uniq`` / ``ConfTG`` rows (``Σ status ≤ 1``).  That is one
integer status per variant for what is physically one machine, and a fuel
switch is a shutdown of one variant plus a start-up of another.

Mode ``merge`` (the default) folds each variant group into ONE gtopt
configuration commitment (``Commitment.members``): one integer status y,
a continuous share u_k per variant with Σ u_k = y and the variant's own
band ``pmin_k·u_k ≤ p_k ≤ pmax_k·u_k``.  ``keep`` leaves the case
untouched (the output before this option, byte for byte).

**Groups.**  The stem is the generator name without its fuel suffix
(:data:`FUEL_SUFFIX_RX`: ``_DIE``, ``_GLP``, ``_GN_A/B/C``, ``_GNL``,
``_GNL_A/B/C/F/X``, ``_GNL_INF``, ``_CA_GNL``, ``_NOGNL_INF``, ``_NOGNL_X``);
the variants of one group share the stem and the bus.  Unit and
configuration duplicates (``KELAR_TG1_DIE`` vs ``KELAR-TG1+0.5TV_DIE``)
have different stems and stay separate groups.  A group is confirmed by a
``plant_array`` entry holding its generators, a ``Σ status ≤ 1``
exclusivity row over its commitments, distinct ``Generator.fuel``
memberships, or — for the rest — the distinct fuel suffixes themselves
(reported as *naming*).  A generator without a fuel suffix (``LOS_VIENTOS``
next to ``LOS_VIENTOS_GN_A``) joins only with a plant or row confirmation.

**Variants left out** (keep their own commitment, reported): not a plain
generator commitment, ``fixed_status`` / ``must_run`` pins (a pinned
variant cannot be expressed on a share), ``noload_fuel`` /
``power_based`` / trajectories, a relaxed variant in an integer group, a
reference other than ``.status`` / ``.startup`` / ``.shutdown``, a
``.startup`` / ``.shutdown`` reference that cannot be rewritten (outside
the inline user constraints, not a plain ``± c * term`` summand of a
``lhs op number`` row, or members of one configuration with different
coefficients).  A group whose commitment grid (``cycle``,
``commitment_period``, ``commitment_grid``, ``commitment_breaks``,
``long_transition``, ``active``) differs between variants is not merged.

A variant whose status is the sum of other variants of its group (the row
``-status(X_CA_GNL) + Σ status(others) = 0``) is not one more fuel: it stands
for the machine.  As a member it would take half of the unit, because the
shares add up to 1.  It stays apart; ``--plexos-native-ucs all`` then makes
a machine commitment of it.

**Merged commitment** ``uc_cfg_<stem>`` (uid of the first variant):

* members: ``{generator, name, pmin, noload_cost, startup_cost}`` —
  ``name`` is the variant's old commitment name, so every
  ``commitment("uc_X").status`` reference reads the share u_k unchanged;
* start-up cost (``--uc-config-startup``): ``member`` (default) gives
  each member its variant's ``startup_cost`` under
  ``startup_cost_mode = "member"`` (a start on fuel k pays c_k);
  ``min`` puts the minimum over the variants on the configuration (one
  value per start, whatever the fuel);
* ``shutdown_cost``: the minimum over the variants that set it;
* ``min_up_time`` / ``min_down_time``: the maximum over the variants
  (minimum up times by start type too, when every variant that has them
  uses the same type thresholds; else the longest as ``min_up_time``);
* ``ramp_up`` / ``ramp_down`` / ``startup_ramp`` / ``shutdown_ramp`` and
  ``max_starts``: the least restrictive (the maximum when every variant
  sets it, else unset), so no variant loses a dispatch it had;
* initial state: on when a variant is on (its hours), else the most
  recent shutdown; ``initial_power`` summed.

**Rows.**  A ``Σ_k status ≤ 1`` row (all coefficients 1, no ``rhs``
schedule, no ``daily_sum``) whose commitments all belong to ONE
configuration is implied by Σ u_k = y ≤ 1 and is dropped.  Start /
stop references are rewritten (see :func:`_rewrite_transitions`):

* ``.shutdown`` of members of one configuration (equal coefficients)
  becomes ONE ``commitment("uc_cfg_X").shutdown`` term: a stop of the
  unit (a fuel switch while on is no stop any more);
* ``.startup`` of ALL members of one configuration (equal coefficients)
  becomes ONE ``commitment("uc_cfg_X").startup`` term: a start of the
  unit;
* ``.startup`` of SOME members is a start in that fuel: it stays on the
  member, whose ``startup`` is the member start s_k = u_k·v
  (``startup_cost_mode = "member"`` is set on that configuration); the
  row is reported as *fuel-specific*.

Every other row is kept as written (``.status`` reads the shares).
"""

from __future__ import annotations

import logging
import re
from collections import Counter
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.uc_times import (
    MIN_UP_BY_TYPE,
    has_min_up_by_type,
    longest_min_up_time,
    min_up_times,
)

from ._trivial_commitments import (
    _OP_RX,
    _TAIL_RX,
    _cut,
    _fmt,
    _ref_terms,
    _Term,
    referenced_commitment_names,
    strings_in,
)
from ._uc_exact_native import machine_terms
from ._uc_simplify import read_row

logger = logging.getLogger(__name__)

#: ``--uc-fuel-variants`` choices.
UC_FUEL_VARIANT_MODES: tuple[str, ...] = ("merge", "keep")
#: ``--uc-config-startup`` choices (start-up cost of a configuration).
UC_CONFIG_STARTUP_MODES: tuple[str, ...] = ("member", "min")
#: Start / stop attributes a rewrite handles.
_TRANSITIONS: tuple[str, ...] = ("startup", "shutdown")

#: Fuel / contract suffix of a PLEXOS variant generator name.
FUEL_SUFFIX_RX = re.compile(
    r"_(?:DIE|GLP|GN_[A-Z]|GNL|GNL_[A-Z]|GNL_INF|CA_GNL|NOGNL_INF|NOGNL_X)$"
)

#: Fields that exclude a variant from a merge (see the module docstring).
_EXCLUDING_FIELDS: tuple[str, ...] = (
    "fixed_status",
    "must_run",
    "noload_fuel",
    "startup_trajectory",
    "shutdown_trajectory",
    "members",
    "demand",
    "battery",
)
#: Commitment grid fields every variant of a group must share.
_GRID_FIELDS: tuple[str, ...] = (
    "cycle",
    "commitment_period",
    "commitment_grid",
    "commitment_breaks",
    "long_transition",
    "active",
    "uc_formulation",
)
#: Least-restrictive unit-level limits (max over the variants, unset when
#: one variant has none).
_LOOSE_FIELDS: tuple[str, ...] = (
    "ramp_up",
    "ramp_down",
    "startup_ramp",
    "shutdown_ramp",
)

#: Evidence labels of a confirmed group.
EVIDENCE_PLANT = "plant"
EVIDENCE_ROW = "exclusivity_row"
EVIDENCE_FUEL = "fuel"
EVIDENCE_NAMING = "naming"


@dataclass
class FuelVariantReport:
    """What :func:`merge_fuel_variants` did."""

    mode: str
    before: int = 0
    after: int = 0
    integer_before: int = 0
    integer_after: int = 0
    #: configuration name -> member commitment names
    groups: dict[str, list[str]] = field(default_factory=dict)
    #: configuration name -> evidence label
    evidence: dict[str, str] = field(default_factory=dict)
    #: commitment name -> why it was left out of its group
    excluded: dict[str, str] = field(default_factory=dict)
    #: groups not merged (stem -> reason)
    skipped_groups: dict[str, str] = field(default_factory=dict)
    dropped_rows: list[str] = field(default_factory=list)
    #: row name -> "unit" (rewritten to configuration start / stop) or
    #: "fuel-specific" (a member start s_k kept)
    rewritten_rows: dict[str, str] = field(default_factory=dict)

    def as_dict(self) -> dict[str, Any]:
        """JSON-friendly summary."""
        return {
            "mode": self.mode,
            "commitments_before": self.before,
            "commitments_after": self.after,
            "integer_before": self.integer_before,
            "integer_after": self.integer_after,
            "configurations": len(self.groups),
            "members": sum(len(v) for v in self.groups.values()),
            "evidence": dict(Counter(self.evidence.values())),
            "excluded": dict(self.excluded),
            "skipped_groups": dict(self.skipped_groups),
            "dropped_rows": list(self.dropped_rows),
            "rewritten_rows": dict(self.rewritten_rows),
        }


def fuel_variant_stem(generator_name: str) -> tuple[str, bool]:
    """``(stem, has_suffix)`` of a generator name (see :data:`FUEL_SUFFIX_RX`)."""
    m = FUEL_SUFFIX_RX.search(generator_name)
    if m is None:
        return generator_name, False
    return generator_name[: m.start()], True


def _gen_index(generators: Iterable[Mapping[str, Any]]) -> dict[str, Mapping[str, Any]]:
    out: dict[str, Mapping[str, Any]] = {}
    for g in generators:
        out[str(g.get("name"))] = g
        out[str(g.get("uid"))] = g
    return out


def _is_integer(c: Mapping[str, Any]) -> bool:
    return not c.get("relax")


#: ``commitment(<name>)`` and the attribute read after it (if any).
_REF_ATTR_RX = re.compile(
    r"""(?:simple_)?commitment\(\s*(["']?)(?P<name>[^"')\s]+)\1\s*\)"""
    r"""(?:\s*\.\s*(?P<attr>[A-Za-z_][A-Za-z_0-9]*))?"""
)


def _outside_texts(system: Mapping[str, Any], output_dir: Path | None) -> list[str]:
    """Every string of *system* but its commitments and the inline row
    expressions, plus the text of its ``user_constraint_files`` (relative
    to *output_dir*): references there cannot be rewritten."""
    rest = {
        k: v
        for k, v in system.items()
        if k not in ("commitment_array", "user_constraint_array")
    }
    texts = list(strings_in(rest))
    for uc in system.get("user_constraint_array", []) or []:
        texts.extend(strings_in({k: v for k, v in uc.items() if k != "expression"}))
    for name in system.get("user_constraint_files", []) or []:
        path = Path(str(name))
        if not path.is_absolute() and output_dir is not None:
            path = output_dir / path
        try:
            texts.append(path.read_text(encoding="utf-8"))
        except OSError:
            logger.warning(
                "--uc-fuel-variants: cannot read user-constraint file %s; "
                "its commitment references are not checked",
                path,
            )
    return texts


def _non_status_refs(texts: Iterable[str], allowed: tuple[str, ...] = ()) -> set[str]:
    """Commitment names read in *texts* with an attribute other than
    ``status`` and *allowed* (a bare reference counts as other)."""
    out: set[str] = set()
    for text in texts:
        for m in _REF_ATTR_RX.finditer(text):
            attr = m.group("attr")
            if attr != "status" and attr not in allowed:
                out.add(m.group("name"))
    return out


@dataclass
class _RowPlan:
    """A ``lhs op number`` row with start / stop terms to rewrite."""

    lhs: str
    op: str
    rhs: str
    terms: list[_Term]


def _transition_rows(
    ucs: Sequence[Mapping[str, Any]], names: set[str]
) -> tuple[dict[int, _RowPlan], set[str]]:
    """Plans of the inline rows that read a ``.startup`` / ``.shutdown``
    of *names*, and the names whose references cannot be rewritten."""
    plans: dict[int, _RowPlan] = {}
    blocked: set[str] = set()
    for i, uc in enumerate(ucs):
        expr = str(uc.get("expression", ""))
        refs = [(m.group("name"), m.group("attr")) for m in _REF_ATTR_RX.finditer(expr)]
        blocked |= {
            n for n, a in refs if n in names and a != "status" and a not in _TRANSITIONS
        }
        trans = {n for n, a in refs if n in names and a in _TRANSITIONS}
        if not trans:
            continue
        tail = _TAIL_RX.match(expr) if len(_OP_RX.findall(expr)) == 1 else None
        if tail is None:
            blocked |= trans
            continue
        lhs = tail.group("lhs")
        terms = _ref_terms(lhs, referenced_commitment_names([lhs]) & names)
        if terms is None:
            blocked |= trans
            continue
        plans[i] = _RowPlan(
            lhs=lhs,
            op=tail.group("op"),
            rhs=tail.group("rhs").strip(),
            terms=[t for t in terms if t.attr in _TRANSITIONS],
        )
    return plans, blocked


def _rewrite_transitions(
    plan: _RowPlan,
    members_of: Mapping[str, str],
    config_members: Mapping[str, Sequence[str]],
) -> tuple[str | None, set[str], set[str]]:
    """Rewrite the member start / stop terms of *plan* (see the module
    docstring).  Returns ``(expression or None when nothing changes,
    names that block the rewrite, configurations needing member starts)``."""
    by_key: dict[tuple[str, str], list[_Term]] = {}
    for t in plan.terms:
        if t.name in members_of:
            by_key.setdefault((members_of[t.name], t.attr), []).append(t)
    if not by_key:
        return None, set(), set()
    blocked: set[str] = set()
    member_start: set[str] = set()
    cut: list[_Term] = []
    added: list[tuple[float, str, str]] = []
    for (cfg, attr), terms in sorted(by_key.items()):
        names = [t.name for t in terms]
        if len({t.coef for t in terms}) != 1 or len(set(names)) != len(names):
            blocked |= set(names)
            continue
        if attr == "startup" and set(names) != set(config_members[cfg]):
            member_start.add(cfg)  # a start in that fuel: s_k stays
            continue
        cut.extend(terms)
        added.append((terms[0].coef, cfg, attr))
    if blocked or not added:
        return None, blocked, member_start
    pieces = [_cut(plan.lhs, cut)] if _cut(plan.lhs, cut) else []
    for coef, cfg, attr in added:
        sign = "-" if coef < 0 else "+"
        pieces.append(f'{sign} {_fmt(abs(coef))} * commitment("{cfg}").{attr}')
    lhs = " ".join(pieces).strip()
    if lhs.startswith("+"):
        lhs = lhs[1:].lstrip()
    return f"{lhs} {plan.op} {plan.rhs}", set(), member_start


def _machine_variants(
    ucs: Sequence[Mapping[str, Any]],
    candidates: Mapping[tuple[str, str], list[tuple[dict[str, Any], str, bool]]],
) -> dict[str, str]:
    """Commitment name -> row, for the variants whose status is the sum of
    other variants of their group."""
    group_of = {
        str(c.get("name")): key
        for key, entries in candidates.items()
        for c, _, _ in entries
    }
    out: dict[str, str] = {}
    for uc in ucs:
        row = read_row(uc)
        split = machine_terms(row) if row is not None else None
        if split is None or split[0] not in group_of:
            continue
        machine, terms = split
        if any(group_of.get(n) == group_of[machine] for n in terms):
            out[machine] = str(uc.get("name"))
    return out


def _le_one_sets(ucs: Sequence[Mapping[str, Any]], names: set[str]) -> list[set[str]]:
    """Commitment-name sets of the ``Σ status ≤ 1`` rows of *ucs* (all +1,
    no rhs schedule, no daily_sum); see :func:`_le_one_row`."""
    out = []
    for uc in ucs:
        s = _le_one_row(uc, names)
        if s:
            out.append(s)
    return out


def _le_one_row(uc: Mapping[str, Any], names: set[str]) -> set[str] | None:
    """The commitment names of *uc* when it is exactly
    ``Σ 1·commitment(n).status <= 1`` over *names*, else ``None``."""
    if uc.get("daily_sum") or "rhs" in uc:
        return None
    expr = str(uc.get("expression", ""))
    if len(_OP_RX.findall(expr)) != 1:
        return None
    tail = _TAIL_RX.match(expr)
    if tail is None or tail.group("op") != "<=":
        return None
    if float(tail.group("rhs").replace(" ", "")) != 1.0:
        return None
    lhs = tail.group("lhs")
    refs = referenced_commitment_names([lhs])
    if not refs or not refs <= names:
        return None
    terms = _ref_terms(lhs, refs)
    if terms is None or any(t.attr != "status" or t.coef != 1.0 for t in terms):
        return None
    if len({t.name for t in terms}) != len(terms):
        return None
    rest = lhs
    for t in sorted(terms, key=lambda x: x.start, reverse=True):
        rest = rest[: t.start] + rest[t.end :]
    if rest.replace("+", "").strip():
        return None  # another variable or a constant on the lhs
    return {t.name for t in terms}


def _num(v: Any) -> float | None:
    if isinstance(v, bool) or not isinstance(v, (int, float)):
        return None
    return float(v)


def _min_cost(values: Sequence[Any]) -> Any:
    """Minimum of the scalar *values*; a schedule (list / file) when all
    are equal; otherwise the value with the smallest mean (logged)."""
    nums = [_num(v) for v in values]
    if all(n is not None for n in nums):
        return min(n for n in nums if n is not None)
    if all(v == values[0] for v in values):
        return values[0]

    def mean(v: Any) -> float:
        flat = [x for x in _flatten(v) if _num(x) is not None]
        return sum(flat) / len(flat) if flat else float("inf")

    return min(values, key=mean)


def _flatten(v: Any) -> Iterable[Any]:
    if isinstance(v, list):
        for x in v:
            yield from _flatten(x)
    else:
        yield v


def _merge_unit_fields(
    variants: Sequence[Mapping[str, Any]],
) -> dict[str, Any]:
    """Unit-level fields of the configuration (see the module docstring)."""
    out: dict[str, Any] = {}
    for key in ("startup_cost", "shutdown_cost"):
        vals = [c[key] for c in variants if key in c]
        if vals:
            out[key] = _min_cost(vals)
    for key in ("min_up_time", "min_down_time"):
        nums = [_num(c.get(key)) for c in variants if key in c]
        vals = [n for n in nums if n is not None]
        if vals:
            out[key] = max(vals)
    typed = [c for c in variants if has_min_up_by_type(c)]
    limits = {(c.get("hot_start_time"), c.get("cold_start_time")) for c in typed}
    if len(limits) == 1:
        out["hot_start_time"], out["cold_start_time"] = limits.pop()
        by_type = [min_up_times(c) for c in variants]
        for i, key in enumerate(MIN_UP_BY_TYPE):
            out[key] = max(times[i] or 0.0 for times in by_type)
    elif typed:
        out["min_up_time"] = max(longest_min_up_time(c) for c in variants)
    for key in _LOOSE_FIELDS:
        nums = [_num(c.get(key)) for c in variants]
        if all(n is not None for n in nums):
            out[key] = max(n for n in nums if n is not None)
    starts = [c.get("max_starts") for c in variants]
    scopes = {str(c.get("starts_scope")) for c in variants}
    if all(isinstance(s, int) for s in starts) and len(scopes) == 1:
        out["max_starts"] = max(s for s in starts if isinstance(s, int))
        if "starts_scope" in variants[0]:
            out["starts_scope"] = variants[0]["starts_scope"]
    mins = [c.get("min_starts") for c in variants]
    if all(isinstance(s, int) for s in mins) and len(scopes) == 1:
        out["min_starts"] = min(s for s in mins if isinstance(s, int))
        if "starts_scope" in variants[0]:
            out["starts_scope"] = variants[0]["starts_scope"]

    # Initial state: on when a variant is on, else the latest shutdown.
    on = [c for c in variants if float(c.get("initial_status", 0.0) or 0.0) >= 0.5]
    pool = on or list(variants)
    if any("initial_status" in c for c in variants):
        out["initial_status"] = 1.0 if on else 0.0
    # ``initial_hours`` = hours already in that status (>= 0): the
    # longest-running ON variant, else the most recent shutdown (fewest
    # hours OFF).
    with_hours = [c for c in pool if _num(c.get("initial_hours")) is not None]
    if with_hours:
        pick = max if on else min
        ref = pick(with_hours, key=lambda c: abs(float(c["initial_hours"])))
        out["initial_hours"] = ref["initial_hours"]
        for key in ("ini_hours_up", "ini_hours_down"):
            if key in ref:
                out[key] = ref[key]
    powers = [_num(c.get("initial_power")) for c in variants if "initial_power" in c]
    if powers and all(p is not None for p in powers):
        out["initial_power"] = sum(p for p in powers if p is not None)
    fast = {c.get("fast_start") for c in variants}
    if len(fast) == 1 and None not in fast:
        out["fast_start"] = fast.pop()
    if all(c.get("relax") for c in variants):
        out["relax"] = True
    for key in _GRID_FIELDS:
        if key in variants[0]:
            out[key] = variants[0][key]
    return out


def _confirm(
    gens: Sequence[str],
    cnames: Sequence[str],
    gen_index: Mapping[str, Mapping[str, Any]],
    plants: Sequence[set[str]],
    rows: Sequence[set[str]],
) -> str:
    """Evidence label of a candidate group (see the module docstring)."""
    gset = set(gens)
    if any(gset <= p for p in plants):
        return EVIDENCE_PLANT
    cset = set(cnames)
    if any(cset <= r for r in rows):
        return EVIDENCE_ROW
    fuels = [gen_index[g].get("fuel") for g in gens]
    if all(fuels) and len(set(map(str, fuels))) == len(fuels):
        return EVIDENCE_FUEL
    return EVIDENCE_NAMING


def _linked(
    base_gen: str,
    base_cname: str,
    others: Sequence[tuple[str, str]],
    plants: Sequence[set[str]],
    rows: Sequence[set[str]],
) -> bool:
    """True when the unsuffixed *base* shares a plant or an exclusivity row
    with one of the suffixed *others* ``(generator, commitment)``."""
    for g, c in others:
        if any({base_gen, g} <= p for p in plants):
            return True
        if any({base_cname, c} <= r for r in rows):
            return True
    return False


@dataclass
class _Group:
    """A variant group chosen for one configuration."""

    stem: str
    chosen: list[tuple[dict[str, Any], str, bool]]


def _candidates(
    commitments: Sequence[dict[str, Any]],
    gen_index: Mapping[str, Mapping[str, Any]],
    report: FuelVariantReport,
) -> dict[tuple[str, str], list[tuple[dict[str, Any], str, bool]]]:
    """Plain generator commitments grouped by (stem, bus)."""
    groups: dict[tuple[str, str], list[tuple[dict[str, Any], str, bool]]] = {}
    for c in commitments:
        name = str(c.get("name"))
        gen = gen_index.get(str(c.get("generator")))
        if gen is None or any(k in c for k in _EXCLUDING_FIELDS):
            if gen is not None and FUEL_SUFFIX_RX.search(str(gen.get("name"))):
                report.excluded[name] = "pinned or not a plain generator commitment"
            continue
        if c.get("uc_formulation") == "power_based":
            continue
        gname = str(gen.get("name"))
        stem, has_suffix = fuel_variant_stem(gname)
        groups.setdefault((stem, str(gen.get("bus"))), []).append(
            (c, gname, has_suffix)
        )
    return groups


def _select_groups(
    candidates: Mapping[tuple[str, str], list[tuple[dict[str, Any], str, bool]]],
    blocked: Mapping[str, str],
    plants: Sequence[set[str]],
    rows: Sequence[set[str]],
) -> tuple[list[_Group], dict[str, str], dict[str, str]]:
    """The groups to merge, the variants left out (name -> reason) and the
    skipped groups (stem -> reason)."""
    out: list[_Group] = []
    excluded: dict[str, str] = {}
    skipped: dict[str, str] = {}
    for (stem, _bus), entries in sorted(candidates.items()):
        suffixed = [e for e in entries if e[2]]
        if not suffixed or len(entries) < 2:
            continue
        chosen: list[tuple[dict[str, Any], str, bool]] = []
        for c, gname, has_sfx in entries:
            cname = str(c.get("name"))
            if cname in blocked:
                excluded[cname] = blocked[cname]
                continue
            if not has_sfx and not _linked(
                gname,
                cname,
                [(g, str(cc.get("name"))) for cc, g, _ in suffixed],
                plants,
                rows,
            ):
                continue
            chosen.append((c, gname, has_sfx))
        if any(_is_integer(c) for c, _, _ in chosen):
            for c, _, _ in [e for e in chosen if not _is_integer(e[0])]:
                excluded[str(c.get("name"))] = "relaxed variant in an integer group"
            chosen = [e for e in chosen if _is_integer(e[0])]
        if len(chosen) < 2:
            continue
        variants = [c for c, _, _ in chosen]
        grid = {key: {repr(c.get(key)) for c in variants} for key in _GRID_FIELDS}
        if any(len(v) > 1 for v in grid.values()):
            skipped[stem] = "commitment grid differs between variants"
            continue
        out.append(_Group(stem=stem, chosen=chosen))
    return out, excluded, skipped


def _config_names(
    groups: Sequence[_Group], taken: set[str]
) -> tuple[list[str], dict[str, str], dict[str, list[str]]]:
    """Configuration names, member -> configuration, configuration ->
    members."""
    used = set(taken)
    names: list[str] = []
    members_of: dict[str, str] = {}
    config_members: dict[str, list[str]] = {}
    for g in groups:
        cname = f"uc_cfg_{g.stem}"
        while cname in used:
            cname += "_"
        used.add(cname)
        names.append(cname)
        config_members[cname] = [str(c.get("name")) for c, _, _ in g.chosen]
        for m in config_members[cname]:
            members_of[m] = cname
    return names, members_of, config_members


def _build_config(  # noqa: PLR0913 - one configuration's inputs
    group: _Group,
    cname: str,
    evidence: str,
    *,
    startup: str,
    member_start: bool,
) -> dict[str, Any]:
    """The configuration commitment of *group*."""
    variants = [c for c, _, _ in group.chosen]
    members = []
    for c, gname, _ in group.chosen:
        m: dict[str, Any] = {"generator": gname, "name": str(c.get("name"))}
        keys = ("pmin", "noload_cost", "startup_cost")
        for key in keys if startup == "member" else keys[:2]:
            if key in c:
                m[key] = c[key]
        members.append(m)
    config: dict[str, Any] = {
        "uid": min(int(c["uid"]) for c in variants),
        "name": cname,
        "members": members,
    }
    config.update(_merge_unit_fields(variants))
    if startup == "member":
        config.pop("startup_cost", None)
        if any("startup_cost" in m for m in members):
            member_start = True
    if member_start:
        config["startup_cost_mode"] = "member"
    config["type"] = "commitment"
    config["description"] = (
        f"Configuration commitment of the fuel variants of '{group.stem}' "
        f"({', '.join(g for _, g, _ in group.chosen)}): one status, a "
        f"continuous share per variant (plexos2gtopt --uc-fuel-variants "
        f"merge; evidence: {evidence})"
    )
    return config


def merge_fuel_variants(  # noqa: PLR0912, PLR0915 - one linear pass
    planning: dict[str, Any],
    *,
    mode: str = "merge",
    output_dir: Path | None = None,
    startup: str = "member",
) -> FuelVariantReport:
    """Fold the fuel-variant commitments of *planning* into configuration
    commitments (in place); see the module docstring.

    *output_dir* resolves relative ``user_constraint_files`` (a
    ``.startup`` / ``.shutdown`` reference there keeps a variant out);
    *startup* is the ``--uc-config-startup`` mode.

    Raises:
        ValueError: on an unknown *mode* or *startup*.
    """
    if mode not in UC_FUEL_VARIANT_MODES:
        raise ValueError(
            f"unknown --uc-fuel-variants mode {mode!r}; "
            f"expected {UC_FUEL_VARIANT_MODES}"
        )
    if startup not in UC_CONFIG_STARTUP_MODES:
        raise ValueError(
            f"unknown --uc-config-startup mode {startup!r}; "
            f"expected {UC_CONFIG_STARTUP_MODES}"
        )
    report = FuelVariantReport(mode=mode)
    system = planning.get("system", {}) or {}
    commitments: list[dict[str, Any]] = list(system.get("commitment_array") or [])
    report.before = report.after = len(commitments)
    report.integer_before = report.integer_after = sum(
        1 for c in commitments if _is_integer(c)
    )
    if mode == "keep" or len(commitments) < 2:
        return report
    model_opts = (planning.get("options", {}) or {}).get("model_options", {}) or {}
    if model_opts.get("uc_formulation") == "power_based":
        logger.info(
            "--uc-fuel-variants merge: skipped, uc_formulation = power_based "
            "(a configuration commitment uses the energy-block rows)"
        )
        return report

    gen_index = _gen_index(system.get("generator_array", []) or [])
    ucs: list[dict[str, Any]] = list(system.get("user_constraint_array", []) or [])
    names = {str(c.get("name")) for c in commitments}
    blocked: dict[str, str] = dict.fromkeys(
        _non_status_refs(_outside_texts(system, output_dir)) & names,
        "start / stop referenced outside the inline user constraints",
    )
    plans, unplannable = _transition_rows(ucs, names)
    for n in unplannable:
        blocked.setdefault(n, "start / stop reference cannot be rewritten")
    plants = [
        set(map(str, p.get("generator_names") or []))
        for p in system.get("plant_array", []) or []
    ]
    rows = _le_one_sets(ucs, names)
    candidates = _candidates(commitments, gen_index, report)
    for name, uc_name in _machine_variants(ucs, candidates).items():
        blocked[name] = f"its status is the sum of other variants ({uc_name})"

    # Choose the groups; a row that cannot be rewritten for them blocks
    # its variants and the choice is made again (monotone, so it ends).
    while True:
        groups, excluded, skipped = _select_groups(candidates, blocked, plants, rows)
        cnames, members_of, config_members = _config_names(groups, names)
        rewrites: dict[int, str] = {}
        fuel_specific: dict[int, set[str]] = {}
        newly: set[str] = set()
        for i, plan in plans.items():
            expr, bad, member_start = _rewrite_transitions(
                plan, members_of, config_members
            )
            newly |= bad
            if expr is not None:
                rewrites[i] = expr
            if member_start:
                fuel_specific[i] = member_start
        if not newly:
            break
        for n in newly:
            blocked[n] = "members of one configuration with different coefficients"

    report.excluded.update(excluded)
    report.skipped_groups.update(skipped)
    if not groups:
        _log_report(report)
        return report

    needs_member_start = (
        set().union(*fuel_specific.values()) if fuel_specific else set()
    )
    merged: dict[str, dict[str, Any]] = {}  # first member name -> config
    for group, cname in zip(groups, cnames, strict=True):
        variants = [c for c, _, _ in group.chosen]
        evidence = _confirm(
            [g for _, g, _ in group.chosen],
            [str(c.get("name")) for c in variants],
            gen_index,
            plants,
            rows,
        )
        merged[str(variants[0].get("name"))] = _build_config(
            group,
            cname,
            evidence,
            startup=startup,
            member_start=cname in needs_member_start,
        )
        report.groups[cname] = [str(c.get("name")) for c in variants]
        report.evidence[cname] = evidence

    new_commitments: list[dict[str, Any]] = []
    for c in commitments:
        name = str(c.get("name"))
        if name in merged:
            new_commitments.append(merged[name])
        elif name not in members_of:
            new_commitments.append(c)
    system["commitment_array"] = new_commitments

    # Start / stop references -> the configuration (or the member start),
    # then the exclusivity rows implied by Σ u_k = y ≤ 1.
    for i, expr in rewrites.items():
        ucs[i] = {**ucs[i], "expression": expr}
        report.rewritten_rows[str(ucs[i].get("name"))] = "unit"
    for i in fuel_specific:
        report.rewritten_rows[str(ucs[i].get("name"))] = "fuel-specific"
    kept_ucs = []
    for uc in ucs:
        s = _le_one_row(uc, set(members_of))
        if s is not None and len({members_of[n] for n in s}) == 1:
            report.dropped_rows.append(str(uc.get("name")))
            continue
        kept_ucs.append(uc)
    if report.dropped_rows or rewrites:
        system["user_constraint_array"] = kept_ucs

    report.after = len(new_commitments)
    report.integer_after = sum(1 for c in new_commitments if _is_integer(c))
    _log_report(report)
    return report


def _log_report(report: FuelVariantReport) -> None:
    logger.info(
        "--uc-fuel-variants merge: %d commitment(s) (%d integer) -> %d (%d "
        "integer): %d configuration(s) of %d fuel variant(s) (evidence: %s); "
        "%d implied exclusivity row(s) dropped",
        report.before,
        report.integer_before,
        report.after,
        report.integer_after,
        len(report.groups),
        sum(len(v) for v in report.groups.values()),
        ", ".join(
            f"{n} {k}" for k, n in sorted(Counter(report.evidence.values()).items())
        )
        or "none",
        len(report.dropped_rows),
    )
    if report.rewritten_rows:
        logger.info(
            "--uc-fuel-variants merge: start / stop rows rewritten: %s",
            "; ".join(f"{n} ({k})" for n, k in sorted(report.rewritten_rows.items())),
        )
    if report.excluded:
        logger.info(
            "--uc-fuel-variants merge: %d variant(s) kept separate: %s",
            len(report.excluded),
            "; ".join(f"{n} ({r})" for n, r in sorted(report.excluded.items())),
        )
    if report.skipped_groups:
        logger.info(
            "--uc-fuel-variants merge: group(s) not merged: %s",
            "; ".join(f"{n} ({r})" for n, r in sorted(report.skipped_groups.items())),
        )
