# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--uc-trivial``: the minimum-technical commitment rule.

Decision per commitment (mode ``drop``, the default):

* it has a minimum technical (``Commitment.pmin``: the PLEXOS Min Stable
  Level, whatever the unit size, or the machine minimum filled by
  ``--commitment-pmin-table``) → a REAL commitment: integer.  A
  ``relax: true`` set by the cost-free / PLEXOS-linear relaxation of
  ``--uc-relax`` is removed (reported as *promoted*); not under
  ``--lp-relax`` (``promote_integer=False``);
* no minimum and a cost or dynamics (start-up / shut-down / no-load cost
  or fuel, min up / down, ramps, start limits, ``must_run``) → kept as
  today;
* no minimum and no cost or dynamics → TRIVIAL: no commitment, the unit
  is declared available (below).  This includes the units whose machine
  minimum the pmin fill skipped as small (``--uc-small-pmin-mw``; reason
  ``small_pmin``).

A gtopt ``Commitment`` adds a status column ``u`` per block (plus the
start-up / shut-down columns).  On the CEN PCP bundles most of them carry
no unit-commitment datum at all: no ``Commitment.pmin`` (Min Stable
Level) on any block, no start-up / shut-down / no-load cost or fuel, no
minimum up / down time, no ramp or start-up ramp, no start limit and no
``must_run`` (:data:`INERT_FIELDS`) — solar, wind, run-of-river.  A unit
with no minimum has no commitment at all: it is DECLARED AVAILABLE
(always committed when it has capacity, as in PLP).  Units that provide
inertia / SSCC get their machine minimum first (``--commitment-pmin-table``,
:mod:`plexos2gtopt._commitment_pmin`), which makes them non-trivial.

:func:`apply_trivial_commitment_policy` (mode ``drop``, the default)
removes the trivial commitments from the ``system``:

* **PLEXOS pins** (``Gen_Commit`` → ``fixed_status``).  A forced-OFF
  block where the emitted ``Generator.pmax`` is already 0 (a solar night:
  the capacity profile gives 0) is redundant and discarded; on a block
  with capacity it is real unavailability and becomes ``pmax = 0`` there.
  A forced-ON pin restricts nothing on a unit with no minimum and no cost
  and is discarded.
* **References** — ``commitment("uc_X").status`` in a user constraint
  (e.g. the ``Inertia_SEN`` row) becomes the unit's AVAILABILITY per
  block: 1 where the emitted ``pmax`` (Gen_Rating, maintenance, folded
  pins) is positive, 0 where it is 0 MW.  The term is a constant: it moves
  to the per-block ``UserConstraint.rhs`` schedule (``rhs_b = rhs -
  Σ c · avail_b``; the ``.pampl`` writer emits it as an ``rhs [...]``
  header clause).  ``.startup`` / ``.shutdown`` of an always-committed
  unit are 0: the term is removed.  A row left with no variable is
  dropped and reported (with whether the constant row holds).
* **Provisions** of the unit stay on the generator: gtopt gates a
  ``ReserveProvision`` by ``u`` only when the unit has a Commitment, and
  its default cap is the generator ``pmax``.  An offline (cold) provision
  needs a Commitment; it is removed afterwards by
  ``drop_uncommitted_offline`` (logged).

A trivial commitment is KEPT, and reported, only where this cannot be
written exactly: a referencing row is a range (``rhs`` overrides both
bounds), a ``daily_sum`` row, has a file-reference ``rhs`` or a term that
is not a plain ``± c * commitment(...).attr`` summand; the status is read
outside the inline user constraints (another element, an already written
``.pampl`` file); or ``pmax`` cannot be read / edited per block (file
reference, ``pmax_segments``, another shape, or a ``Generator.pmin`` on
a forced-OFF block).

Commitment uids stay on the source index (gaps are fine, as for the
``pmax = 0`` phantoms skipped by ``build_commitment_array``).  ``keep``
leaves the case untouched (the output before this option).  Not applied
under ``model_options.uc_formulation = "power_based"`` (a commitment
changes the generation model there).
"""

from __future__ import annotations

import logging
import re
from collections import Counter, defaultdict
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from .gtopt_writer import start_unavailable_units_offline

logger = logging.getLogger(__name__)

#: ``--uc-trivial`` choices.
UC_TRIVIAL_MODES: tuple[str, ...] = ("drop", "keep")

#: Commitment fields that put no restriction on a unit without a minimum,
#: costs, ramps or up / down times: identity, the relaxation flag, the
#: initial state (read only by min up / down and ramp rows), the cycle
#: flag and the per-block pins (folded into ``pmax``).  Any other field
#: (``pmin``, costs, ramps, ``must_run``, start limits, a future field)
#: makes the commitment non-trivial.
INERT_FIELDS: frozenset[str] = frozenset(
    {
        "uid",
        "name",
        "generator",
        "type",
        "description",
        "relax",
        "initial_status",
        "initial_hours",
        "ini_hours_up",
        "ini_hours_down",
        "initial_power",
        "fixed_status",
        "cycle",
    }
)

#: ``commitment("uc_X")`` / ``commitment('uc_X')`` / ``commitment(uc_X)``.
_UC_REF_RX = re.compile(
    r"""(?:simple_)?commitment\(\s*(["']?)(?P<name>[^"')\s]+)\1\s*\)"""
)
_NUM = r"(?:\d+(?:\.\d*)?|\.\d+)(?:[eE][+-]?\d+)?"
#: The comparison operators of a row (``=`` alone, not inside ``<=``).
_OP_RX = re.compile(r"<=|>=|==|(?<![<>=!])=(?!=)")
#: Row ``<lhs> <op> <number>``.
_TAIL_RX = re.compile(
    rf"^(?P<lhs>.*?)(?P<op><=|>=|==|=)\s*(?P<rhs>[-+]?\s*{_NUM})\s*$", re.S
)
#: Any element / function reference left in an LHS.
_VAR_RX = re.compile(r"[A-Za-z_][A-Za-z_0-9]*\s*\(")

#: Why a commitment is dropped (unit declared available).
DROP_NO_MIN = "no_min_technical"
DROP_SMALL = "small_pmin"

#: Reasons a trivial commitment is kept.
REASON_ROW = "row_not_substitutable"
REASON_OTHER_REF = "referenced_outside_user_constraints"
REASON_PMAX = "pmax_not_per_block"

#: Examples of real (non-redundant) folded pins kept per technology.
_MAX_EXAMPLES = 5


@dataclass
class TrivialCommitmentReport:
    """Outcome of :func:`apply_trivial_commitment_policy`."""

    mode: str = "drop"
    #: Trivial commitments found (dropped + kept).
    trivial: int = 0
    #: Dropped commitment names.
    dropped: list[str] = field(default_factory=list)
    #: Dropped count per generator ``type`` (``renewable:solar``, ...).
    dropped_by_type: dict[str, int] = field(default_factory=dict)
    #: Dropped commitments that were integer (no ``relax``).
    dropped_integer: list[str] = field(default_factory=list)
    #: Forced-OFF blocks already at pmax = 0 (discarded), per type.
    redundant_off_blocks: dict[str, int] = field(default_factory=dict)
    #: Forced-OFF blocks folded into ``pmax = 0`` (real unavailability).
    folded_off_blocks: dict[str, int] = field(default_factory=dict)
    #: ``type -> [(generator, [block index...], [pmax there...])]`` examples.
    folded_examples: dict[str, list[tuple[str, list[int], list[float]]]] = field(
        default_factory=dict
    )
    #: Forced-ON blocks discarded (no effect on a trivial unit).
    dropped_on_blocks: int = 0
    #: References substituted by availability: row name -> count.
    substituted: dict[str, int] = field(default_factory=dict)
    #: Rows left with no variable, dropped: row name -> "holds" / "violated".
    dropped_rows: dict[str, str] = field(default_factory=dict)
    #: Trivial commitments kept: name -> reasons.
    kept: dict[str, list[str]] = field(default_factory=dict)
    #: Commitments with a minimum made integer (were ``relax: true``).
    promoted: list[str] = field(default_factory=list)
    #: Candidate name -> :data:`DROP_NO_MIN` / :data:`DROP_SMALL`.
    drop_reason: dict[str, str] = field(default_factory=dict)

    def dropped_by_reason(self) -> dict[str, int]:
        """Dropped count per :data:`DROP_NO_MIN` / :data:`DROP_SMALL`."""
        return dict(Counter(self.drop_reason[n] for n in self.dropped))

    def as_dict(self) -> dict[str, Any]:
        """JSON-friendly summary."""
        return {
            "mode": self.mode,
            "trivial": self.trivial,
            "dropped": len(self.dropped),
            "dropped_by_type": dict(sorted(self.dropped_by_type.items())),
            "dropped_integer": sorted(self.dropped_integer),
            "redundant_off_blocks": dict(sorted(self.redundant_off_blocks.items())),
            "folded_off_blocks": dict(sorted(self.folded_off_blocks.items())),
            "dropped_on_blocks": self.dropped_on_blocks,
            "substituted": dict(sorted(self.substituted.items())),
            "dropped_rows": dict(sorted(self.dropped_rows.items())),
            "kept": {k: list(v) for k, v in sorted(self.kept.items())},
            "promoted": sorted(self.promoted),
            "dropped_by_reason": dict(sorted(self.dropped_by_reason().items())),
        }


def commitment_is_trivial(entry: Mapping[str, Any]) -> bool:
    """True when the emitted Commitment *entry* restricts nothing but its pins
    (every field in :data:`INERT_FIELDS`)."""
    return set(entry) <= INERT_FIELDS


def has_dynamics(entry: Mapping[str, Any]) -> bool:
    """True when the commitment carries a cost or a dynamic constraint (any
    field beyond :data:`INERT_FIELDS` and ``pmin``)."""
    return bool(set(entry) - INERT_FIELDS - {"pmin"})


def referenced_commitment_names(texts: Iterable[str]) -> set[str]:
    """Names of every ``commitment(<name>)`` reference in *texts*."""
    out: set[str] = set()
    for text in texts:
        out.update(m.group("name") for m in _UC_REF_RX.finditer(text))
    return out


def strings_in(obj: Any) -> Iterable[str]:
    """Every string value nested in *obj* — scanned raw, never through
    ``json.dumps`` (which escapes the quotes of a reference)."""
    if isinstance(obj, str):
        yield obj
    elif isinstance(obj, Mapping):
        for v in obj.values():
            yield from strings_in(v)
    elif isinstance(obj, (list, tuple)):
        for v in obj:
            yield from strings_in(v)


# ---------------------------------------------------------------------------
# Per-block shapes
# ---------------------------------------------------------------------------


def as_tb(value: Any, stage_blocks: Sequence[int]) -> list[list[float]] | None:
    """*value* (scalar / per-stage list / ``[[...]]`` matrix) as one row of
    floats per stage, or ``None`` when its shape does not fit
    *stage_blocks* (or it is a file reference)."""
    if isinstance(value, bool) or value is None:
        return None
    if isinstance(value, (int, float)):
        return [[float(value)] * n for n in stage_blocks]
    if not isinstance(value, list) or len(value) != len(stage_blocks):
        return None
    if all(isinstance(r, list) for r in value):
        if [len(r) for r in value] != list(stage_blocks):
            return None
        if not all(
            isinstance(v, (int, float)) and not isinstance(v, bool)
            for r in value
            for v in r
        ):
            return None
        return [[float(v) for v in r] for r in value]
    if all(isinstance(v, (int, float)) and not isinstance(v, bool) for v in value):
        return [[float(v)] * n for v, n in zip(value, stage_blocks, strict=True)]
    return None


def availability(
    gen: Mapping[str, Any] | None, stage_blocks: Sequence[int]
) -> list[list[float]] | None:
    """1 / 0 per (stage, block): emitted ``Generator.pmax > 0``."""
    if gen is None or gen.get("pmax_segments"):
        return None
    pmax_tb = as_tb(gen.get("pmax"), stage_blocks)
    if pmax_tb is None:
        return None
    return [[1.0 if v > 0.0 else 0.0 for v in row] for row in pmax_tb]


def split_off_pins(
    gen: Mapping[str, Any], off: Sequence[bool]
) -> tuple[list[int], list[int]] | None:
    """``(redundant, real)`` forced-OFF block indices of a one-stage pin row:
    redundant where ``pmax`` is already 0, real where it is positive.
    ``None`` when the pins cannot be folded into ``pmax`` (see
    :func:`fold_off_pins_into_pmax`)."""
    n = len(off)
    if gen.get("pmax_segments"):
        return None
    pmax = as_tb(gen.get("pmax"), [n])
    pmin = as_tb(gen.get("pmin", 0.0), [n])
    if pmax is None or pmin is None:
        return None
    redundant = [b for b, o in enumerate(off) if o and pmax[0][b] <= 0.0]
    real = [b for b, o in enumerate(off) if o and pmax[0][b] > 0.0]
    if any(pmin[0][b] > 0.0 for b in real):
        return None
    return redundant, real


def fold_off_pins_into_pmax(gen: dict[str, Any], off: Sequence[bool]) -> bool:
    """Set ``gen["pmax"] = 0`` on the *off* blocks that still have capacity;
    False when not foldable (the generator is then unchanged).

    Foldable: a scalar or one-stage ``[[...]]`` inline ``pmax`` of
    ``len(off)`` blocks, no ``pmax_segments`` and no positive
    ``Generator.pmin`` on a block to fold.
    """
    split = split_off_pins(gen, off)
    if split is None:
        return False
    _redundant, real = split
    if real:
        pmax = as_tb(gen.get("pmax"), [len(off)])
        assert pmax is not None  # noqa: S101 - checked by split_off_pins
        row = pmax[0]
        for b in real:
            row[b] = 0.0
        gen["pmax"] = [row]
    return True


# ---------------------------------------------------------------------------
# Row substitution
# ---------------------------------------------------------------------------


@dataclass
class _Term:
    start: int
    end: int
    name: str
    attr: str
    coef: float


def _ref_terms(lhs: str, names: set[str]) -> list[_Term] | None:
    """The ``± c * commitment(<name>).attr`` summands of *lhs* for *names*,
    or ``None`` when one of those references is not a plain summand."""
    terms: list[_Term] = []
    for m in _UC_REF_RX.finditer(lhs):
        name = m.group("name")
        if name not in names:
            continue
        attr_m = re.match(r"\.\s*(status|startup|shutdown)\b", lhs[m.end() :])
        if attr_m is None:
            return None
        end = m.end() + attr_m.end()
        after = lhs[end:].lstrip()
        if after and after[0] not in "+-":
            return None  # multiplied / divided on the right
        before = lhs[: m.start()]
        cm = re.search(rf"(?P<sign>[+-])?\s*(?:(?P<coef>{_NUM})\s*\*\s*)?$", before)
        assert cm is not None  # noqa: S101 - the pattern matches the empty tail
        prefix = before[: cm.start()].rstrip()
        sign = cm.group("sign")
        if (prefix and sign is None) or prefix.endswith(("*", "/", "(", ",")):
            return None
        coef = float(cm.group("coef")) if cm.group("coef") else 1.0
        if sign == "-":
            coef = -coef
        terms.append(_Term(cm.start(), end, name, attr_m.group(1), coef))
    return terms


def _cut(lhs: str, terms: Sequence[_Term]) -> str:
    out = []
    pos = 0
    for t in sorted(terms, key=lambda x: x.start):
        out.append(lhs[pos : t.start])
        pos = t.end
    out.append(lhs[pos:])
    text = re.sub(r"\s+", " ", "".join(out)).strip()
    if text.startswith("+"):
        text = text[1:].lstrip()
    return text


def _fmt(v: float) -> str:
    r = round(v, 9)
    return repr(0.0 if r == 0.0 else r)


@dataclass
class _RowPlan:
    """How one user-constraint row is rewritten."""

    uc: dict[str, Any]
    lhs: str
    op: str
    rhs_text: str
    base: list[list[float]]
    terms: list[_Term]


def _plan_row(
    uc: Mapping[str, Any], names: set[str], stage_blocks: Sequence[int]
) -> _RowPlan | str:
    """Plan the substitution of *names* in *uc*, or a reason it cannot."""
    expr = str(uc.get("expression", ""))
    if uc.get("daily_sum"):
        return "daily_sum row"
    if len(_OP_RX.findall(expr)) != 1:
        return "range or unparsed row"
    tail = _TAIL_RX.match(expr)
    if tail is None:
        return "row rhs is not a number"
    rhs_text = tail.group("rhs").replace(" ", "")
    base = as_tb(uc["rhs"] if "rhs" in uc else float(rhs_text), stage_blocks)
    if base is None:
        return "rhs schedule of another shape / file reference"
    terms = _ref_terms(tail.group("lhs"), names)
    if terms is None:
        return "reference is not a plain summand"
    return _RowPlan(
        dict(uc), tail.group("lhs"), tail.group("op"), rhs_text, base, terms
    )


def _holds(op: str, rhs: float) -> bool:
    eps = 1e-9 * max(1.0, abs(rhs))
    if op == "<=":
        return rhs >= -eps
    if op == ">=":
        return rhs <= eps
    return abs(rhs) <= eps


def _apply_row(
    plan: _RowPlan, avail: Mapping[str, list[list[float]]]
) -> tuple[dict[str, Any] | None, bool]:
    """Rewritten row (``None`` = no variable left) and whether the constant
    row holds in every block."""
    rhs = [list(r) for r in plan.base]
    for t in plan.terms:
        if t.attr != "status":
            continue  # an always-committed unit never starts / stops
        for s, row in enumerate(avail[t.name]):
            for b, a in enumerate(row):
                rhs[s][b] -= t.coef * a
    lhs = _cut(plan.lhs, plan.terms)
    if not _VAR_RX.search(lhs):
        return None, all(_holds(plan.op, v) for r in rhs for v in r)
    uc = plan.uc
    flat = [v for r in rhs for v in r]
    uniform = all(abs(v - flat[0]) <= 1e-12 * max(1.0, abs(flat[0])) for v in flat)
    if uniform and "rhs" not in uc:
        uc["expression"] = f"{lhs} {plan.op} {_fmt(flat[0])}"
    else:
        # The schedule overrides the inline number on every block.
        uc["expression"] = f"{lhs} {plan.op} {plan.rhs_text}"
        uc["rhs"] = [[float(_fmt(v)) for v in r] for r in rhs]
    return uc, True


# ---------------------------------------------------------------------------
# Policy
# ---------------------------------------------------------------------------


def gens_by_key(generators: Iterable[dict[str, Any]]) -> dict[str, dict[str, Any]]:
    """Generators by name and by uid (as strings)."""
    out: dict[str, dict[str, Any]] = {}
    for g in generators:
        out.setdefault(str(g.get("name")), g)
        out.setdefault(str(g.get("uid")), g)
    return out


def _pins(entry: Mapping[str, Any]) -> list[float] | None:
    """The one-stage ``fixed_status`` row of *entry* (``[]`` = no pins,
    ``None`` = an unexpected shape)."""
    if "fixed_status" not in entry:
        return []
    fixed = entry["fixed_status"]
    if (
        isinstance(fixed, list)
        and len(fixed) == 1
        and isinstance(fixed[0], list)
        and fixed[0]
    ):
        return [float(v) for v in fixed[0]]
    return None


def _outside_refs(system: Mapping[str, Any], output_dir: Path | None) -> set[str]:
    """Commitment names read anywhere but the inline user constraints."""
    texts = list(
        strings_in(
            {
                k: v
                for k, v in system.items()
                if k not in ("commitment_array", "user_constraint_array")
            }
        )
    )
    for name in system.get("user_constraint_files", []) or []:
        path = Path(str(name))
        if not path.is_absolute() and output_dir is not None:
            path = output_dir / path
        try:
            texts.append(path.read_text(encoding="utf-8"))
        except OSError:
            logger.warning(
                "--uc-trivial: cannot read user-constraint file %s; its "
                "commitment references are not checked",
                path,
            )
    return referenced_commitment_names(texts)


def stage_block_counts(planning: Mapping[str, Any]) -> list[int]:
    """Blocks per stage of *planning* (``simulation.stage_array``)."""
    sim = planning.get("simulation", {}) or {}
    counts = [int(s.get("count_block", 0)) for s in sim.get("stage_array", []) or []]
    if not counts or not all(counts):
        return [len(sim.get("block_array", []) or [])]
    return counts


def apply_trivial_commitment_policy(
    planning: dict[str, Any],
    *,
    mode: str = "drop",
    output_dir: Path | None = None,
    promote_integer: bool = True,
    small_units: Iterable[str] = (),
) -> TrivialCommitmentReport:
    """Apply the minimum-technical commitment rule to *planning* (in place).

    See the module docstring.  *output_dir* resolves relative
    ``user_constraint_files``; *promote_integer* (False under
    ``--lp-relax``) makes every commitment with a minimum integer;
    *small_units* (generator names the pmin fill skipped as small, see
    :mod:`plexos2gtopt._commitment_pmin`) only labels the drop reason.
    Returns the report (also logged).

    Raises:
        ValueError: on an unknown *mode*.
    """
    if mode not in UC_TRIVIAL_MODES:
        raise ValueError(
            f"unknown --uc-trivial mode {mode!r}; expected {UC_TRIVIAL_MODES}"
        )
    report = TrivialCommitmentReport(mode=mode)
    system = planning.get("system", {}) or {}
    commitments = system.get("commitment_array") or []
    if mode == "keep" or not commitments:
        return report
    model_opts = (planning.get("options", {}) or {}).get("model_options", {}) or {}
    if model_opts.get("uc_formulation") == "power_based":
        logger.info(
            "--uc-trivial drop: skipped, uc_formulation = power_based "
            "(a commitment changes the generation model there)"
        )
        return report
    stage_blocks = stage_block_counts(planning)
    by_key = gens_by_key(system.get("generator_array", []) or [])
    small_units = frozenset(small_units)
    trivial: list[dict[str, Any]] = []
    for c in commitments:
        name = str(c.get("name"))
        if "pmin" in c:
            # A minimum technical (PLEXOS Min Stable Level, or the machine
            # minimum of --commitment-pmin-table): a real, integer
            # commitment, whatever relaxed it.
            if promote_integer and c.get("relax"):
                c.pop("relax")
                report.promoted.append(name)
            continue
        if has_dynamics(c):
            continue
        trivial.append(c)
        gen = by_key.get(str(c.get("generator")))
        gname = str((gen or {}).get("name", c.get("generator")))
        report.drop_reason[name] = DROP_SMALL if gname in small_units else DROP_NO_MIN
    report.trivial = len(trivial)
    if not trivial:
        _log_report(report, len(commitments))
        return report

    outside = _outside_refs(system, output_dir)
    keep: dict[str, list[str]] = {}
    gen_of: dict[str, dict[str, Any] | None] = {}
    for c in trivial:
        name = str(c.get("name"))
        gen = by_key.get(str(c.get("generator")))
        gen_of[name] = gen
        pins = _pins(c)
        reasons = []
        if name in outside:
            reasons.append(REASON_OTHER_REF)
        if (
            pins is None
            or gen is None
            or availability(gen, stage_blocks) is None
            or (pins and split_off_pins(gen, [v == 0.0 for v in pins]) is None)
        ):
            reasons.append(REASON_PMAX)
        if reasons:
            keep[name] = reasons
    candidates = {str(c.get("name")) for c in trivial} - set(keep)

    # Rows referencing a candidate: a row that cannot be rewritten keeps
    # every candidate it references.
    ucs: list[dict[str, Any]] = list(system.get("user_constraint_array", []) or [])
    plans: dict[int, _RowPlan] = {}
    for i, uc in enumerate(ucs):
        hit = referenced_commitment_names(strings_in(uc)) & candidates
        if not hit:
            continue
        plan = _plan_row(uc, candidates, stage_blocks)
        if isinstance(plan, str):
            for n in sorted(hit):
                keep.setdefault(n, []).append(f"{REASON_ROW}:{uc.get('name')} ({plan})")
            continue
        plans[i] = plan
    candidates -= set(keep)

    # Fold the forced-OFF pins of the dropped units (redundant where the
    # pmax is already 0, e.g. solar nights).
    folded_gens: set[str] = set()
    redundant: Counter[str] = Counter()
    real: Counter[str] = Counter()
    examples: dict[str, list[tuple[str, list[int], list[float]]]] = defaultdict(list)
    types: Counter[str] = Counter()
    for c in trivial:
        name = str(c.get("name"))
        if name not in candidates:
            continue
        gen = gen_of[name]
        assert gen is not None  # noqa: S101 - kept above otherwise
        tech = str(gen.get("type") or "unknown")
        pins = _pins(c) or []
        off = [v == 0.0 for v in pins]
        if any(off):
            split = split_off_pins(gen, off)
            assert split is not None  # noqa: S101 - kept above otherwise
            red, rea = split
            pmax_row = (as_tb(gen.get("pmax"), [len(off)]) or [[]])[0]
            if red:
                redundant[tech] += len(red)
            if rea:
                real[tech] += len(rea)
                folded_gens.add(str(gen.get("name")))
                if len(examples[tech]) < _MAX_EXAMPLES:
                    examples[tech].append(
                        (str(gen.get("name")), rea, [pmax_row[b] for b in rea])
                    )
                fold_off_pins_into_pmax(gen, off)
        report.dropped_on_blocks += sum(1 for v in pins if v == 1.0)
        types[tech] += 1
        if not c.get("relax"):
            report.dropped_integer.append(name)

    # Rewrite the rows (availability after the folding).
    avail = {n: availability(gen_of[n], stage_blocks) or [] for n in candidates}
    new_ucs: list[dict[str, Any]] = []
    for i, uc in enumerate(ucs):
        row_plan = plans.get(i)
        if row_plan is None:
            new_ucs.append(uc)
            continue
        row_plan.terms = [t for t in row_plan.terms if t.name in candidates]
        if not row_plan.terms:
            new_ucs.append(uc)
            continue
        row, holds = _apply_row(row_plan, avail)
        report.substituted[str(uc.get("name"))] = len(row_plan.terms)
        if row is None:
            report.dropped_rows[str(uc.get("name"))] = "holds" if holds else "violated"
            continue
        new_ucs.append(row)
    if plans:
        system["user_constraint_array"] = new_ucs

    system["commitment_array"] = [
        c for c in commitments if str(c.get("name")) not in candidates
    ]
    report.dropped = sorted(candidates)
    report.dropped_by_type = dict(types)
    report.redundant_off_blocks = dict(redundant)
    report.folded_off_blocks = dict(real)
    report.folded_examples = dict(examples)
    report.kept = keep
    if folded_gens:
        # A folded unit with no capacity on block 1 cannot carry the PLEXOS
        # initial generation (same rule as for an unavailable unit).
        start_unavailable_units_offline(system)
    _log_report(report, len(commitments))
    return report


def drop_battery_commitments(
    planning: dict[str, Any], *, mode: str = "drop"
) -> dict[str, dict[str, Any]]:
    """``--uc-trivial drop``: no integer variables on batteries.

    A ``Battery`` with ``commitment: true`` (PLEXOS Min Charge / Discharge
    Level → ``pmin_charge`` / ``pmin_discharge``) loses the commitment and
    both minimums: the battery is declared available, LP only.  A
    ``commitment("uc_<bat>_gen" | "uc_<bat>_charge").status`` read by a
    user constraint becomes the availability (1 where ``pmax_discharge`` /
    ``pmax_charge`` > 0), as for the generators; a row that cannot be
    rewritten keeps the battery's commitment.  Returns ``{battery: dropped
    fields}`` (logged); nothing under ``keep``.
    """
    out: dict[str, dict[str, Any]] = {}
    if mode != "drop":
        return out
    system = planning.get("system", {}) or {}
    stage_blocks = stage_block_counts(planning)
    avail: dict[str, list[list[float]]] = {}
    owner: dict[str, str] = {}
    bats = [
        b for b in system.get("battery_array", []) or [] if b.get("commitment") is True
    ]
    for bat in bats:
        name = str(bat.get("name"))
        for suffix, field_name in (
            ("gen", "pmax_discharge"),
            ("charge", "pmax_charge"),
        ):
            pmax = bat.get(field_name)
            bat_avail = availability(
                {"pmax": 1.0 if pmax is None else pmax}, stage_blocks
            )
            if bat_avail is not None:
                avail[f"uc_{name}_{suffix}"] = bat_avail
                owner[f"uc_{name}_{suffix}"] = name
    ucs = list(system.get("user_constraint_array", []) or [])
    keep: set[str] = set()
    plans: dict[int, _RowPlan] = {}
    for i, uc in enumerate(ucs):
        hit = referenced_commitment_names(strings_in(uc)) & set(avail)
        hit |= {
            r
            for r in referenced_commitment_names(strings_in(uc))
            if any(r.startswith(f"uc_{str(b.get('name'))}_") for b in bats)
            and r not in avail
        }
        if not hit:
            continue
        plan = _plan_row(uc, set(avail), stage_blocks)
        if isinstance(plan, str) or not hit <= set(avail):
            why = plan if isinstance(plan, str) else "unknown battery status"
            keep.update(
                str(b.get("name"))
                for b in bats
                if any(r.startswith(f"uc_{b.get('name')}_") for r in hit)
            )
            logger.warning(
                "--uc-trivial drop: user constraint %s (%s) keeps the "
                "battery commitment(s) it reads",
                uc.get("name"),
                why,
            )
            continue
        plans[i] = plan
    new_ucs: list[dict[str, Any]] = []
    substituted = 0
    for i, uc in enumerate(ucs):
        row_plan = plans.get(i)
        if row_plan is None or any(owner[t.name] in keep for t in row_plan.terms):
            new_ucs.append(uc)
            continue
        row, _holds_ok = _apply_row(row_plan, avail)
        substituted += 1
        if row is not None:
            new_ucs.append(row)
    if plans:
        system["user_constraint_array"] = new_ucs
    for bat in bats:
        name = str(bat.get("name"))
        if name in keep:
            continue
        out[name] = {
            k: bat.pop(k)
            for k in ("commitment", "pmin_charge", "pmin_discharge")
            if k in bat
        }
    for name, fields in sorted(out.items()):
        logger.info(
            "--uc-trivial drop: battery %s commitment dropped (no integer "
            "variables on batteries; declared available, LP only): "
            "pmin_charge %s MW, pmin_discharge %s MW -> 0",
            name,
            fields.get("pmin_charge", 0),
            fields.get("pmin_discharge", 0),
        )
    if substituted:
        logger.info(
            "--uc-trivial drop: %d user constraint(s) read a dropped battery "
            "status; replaced by its availability",
            substituted,
        )
    return out


def _by_type(counts: Mapping[str, int]) -> str:
    return ", ".join(
        f"{n} {t}" for t, n in sorted(counts.items(), key=lambda x: (-x[1], x[0]))
    )


def _log_report(report: TrivialCommitmentReport, total: int) -> None:
    if report.promoted:
        logger.info(
            "--uc-trivial drop: %d commitment(s) with a minimum technical made "
            "integer (were relax: true): %s",
            len(report.promoted),
            ", ".join(sorted(report.promoted)),
        )
    logger.info(
        "--uc-trivial drop: %d of %d commitment(s) dropped, declared available "
        "(%s; no cost, ramp, min up/down, start limit or must_run) [%s]; "
        "forced-OFF blocks: %d redundant (pmax already 0) [%s], %d folded "
        "into pmax = 0 [%s]; %d forced-ON block(s) discarded; %d status "
        "reference(s) replaced by availability in %d row(s); %d trivial "
        "commitment(s) kept",
        len(report.dropped),
        total,
        _by_type(report.dropped_by_reason()),
        _by_type(report.dropped_by_type),
        sum(report.redundant_off_blocks.values()),
        _by_type(report.redundant_off_blocks),
        sum(report.folded_off_blocks.values()),
        _by_type(report.folded_off_blocks),
        report.dropped_on_blocks,
        sum(report.substituted.values()),
        len(report.substituted),
        len(report.kept),
    )
    for tech, items in sorted(report.folded_examples.items()):
        for gen, blocks, pmax in items:
            logger.info(
                "--uc-trivial drop: %s %s forced OFF with capacity on %d "
                "block(s), e.g. block %d at %.3g MW -> pmax 0",
                tech,
                gen,
                len(blocks),
                blocks[0] + 1,
                pmax[0],
            )
    if report.dropped_integer:
        logger.info(
            "--uc-trivial drop: %d of them were INTEGER: %s",
            len(report.dropped_integer),
            ", ".join(sorted(report.dropped_integer)),
        )
    for row, n in sorted(report.substituted.items()):
        logger.info(
            "--uc-trivial drop: user constraint %s: %d commitment status "
            "reference(s) replaced by availability",
            row,
            n,
        )
    for row, verdict in sorted(report.dropped_rows.items()):
        log = logger.warning if verdict == "violated" else logger.info
        log(
            "--uc-trivial drop: user constraint %s has no variable left after "
            "the availability substitution; row dropped (the constant row %s "
            "in every block)",
            row,
            "does NOT hold" if verdict == "violated" else "holds",
        )
    for name, why in sorted(report.kept.items()):
        logger.warning("--uc-trivial drop: kept %s: %s", name, "; ".join(why))


__all__ = [
    "drop_battery_commitments",
    "INERT_FIELDS",
    "REASON_OTHER_REF",
    "REASON_PMAX",
    "REASON_ROW",
    "TrivialCommitmentReport",
    "UC_TRIVIAL_MODES",
    "apply_trivial_commitment_policy",
    "as_tb",
    "availability",
    "commitment_is_trivial",
    "fold_off_pins_into_pmax",
    "gens_by_key",
    "referenced_commitment_names",
    "split_off_pins",
    "stage_block_counts",
    "strings_in",
]
