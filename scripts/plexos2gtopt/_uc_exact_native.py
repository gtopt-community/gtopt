# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""PLEXOS user constraints that one gtopt field states exactly.

``--plexos-native-ucs all`` (default) runs :func:`promote_exact_rows` on the
assembled gtopt system, after ``--uc-fuel-variants``, the reserve policy and
``--auxiliary-ucs``: every reference and rating is final there.  A row is
replaced only when the element makes the same rows (or the same bounds) in
the LP:

* ``status = 0`` in every block: the unit never runs.  Its commitment (or its
  place in a fuel-variant configuration) goes, its ``pmax`` becomes 0 MW and
  its terms leave the other rows.  A unit that starts the horizon on, or that
  something else uses, gets ``Commitment.fixed_status = 0`` instead.
* ``startup <= 0`` in every block: ``Commitment.max_starts = 0``.
* ``Σ status <= 1``: ``Plant.uniq_mutex`` (one row per block, as here).  Only
  when the commitments name their generators by uid: ``PlantLP`` does not find
  the status of a generator given by name, and makes no row then.
* ``Σ generation <= R``, one value for every block: ``Plant.pmax``.
* ``± flow <= R`` on one line: ``Line.security_limit_ab`` / ``_ba``.  The
  post-contingency rating of the line must not change with it; where it
  would (N-1 at the normal rating), or where the line cannot take the field,
  the row becomes a ``Flowgate`` of one line, which N-1 does not read.
* ``-status(machine) + Σ status(configurations) = 0``:
  ``Commitment.status_sum``.  PLEXOS writes a gas or steam turbine as a
  shadow generator of 0.01 MW whose commitment carries the start cost and
  the minimum times, while the configurations carry the energy.  The
  commitment of that shadow becomes a *machine commitment* and the generator
  goes, unless something else uses it.  This is the one change that is not
  exact to the last digit: 0.01 MW per machine leave the balance (the report
  gives the MW).

Only hard rows count.  A row with one of these shapes that stays is
reported with the reason (``left``).
"""

from __future__ import annotations

import dataclasses
import logging
import math
import re
from collections.abc import Callable, Iterator, Mapping, Sequence
from typing import Any

from ._uc_native import NativeReport, parse_linear
from ._uc_simplify import Row, Terms, format_terms, read_row

logger = logging.getLogger(__name__)

#: ``--plexos-native-ucs`` choices; the first is the default.
NATIVE_UC_MODES = ("all", "ramps", "none")

#: Largest output [MW] of a generator that only stands for a machine.
SHADOW_MW = 0.01
#: Commitment fields about the output: a machine commitment has none.
_OUTPUT_FIELDS = (
    "generator",
    "pmin",
    "initial_power",
    "ramp_up",
    "ramp_down",
    "startup_ramp",
    "shutdown_ramp",
)
#: Fields that give the output a cost or a rule: the generator stays.
_OUTPUT_RULES = (
    "noload_fuel",
    "prohibited_zones",
    "reserve_ramp_minutes",
    "startup_trajectory",
    "shutdown_trajectory",
    "uc_formulation",
    "wear_hour_cost",
    "wear_load_cost",
)
#: Costs of a configuration and of its only member that add up.
_MEMBER_COSTS = ("startup_cost", "noload_cost")
#: Fields that let a generator produce above its ``pmax``.
_EXPANSION_FIELDS = ("capacity", "expmod", "expcap", "capmax")

UserConstraint = dict[str, Any]


@dataclasses.dataclass(frozen=True)
class Gate:
    """What a ``commitment("...")`` name stands for."""

    entry: dict[str, Any]  #: the Commitment
    member: dict[str, Any] | None = None  #: its member, in a configuration

    @property
    def generator(self) -> str | int | None:
        """Its generator; ``None``: a demand, battery or whole configuration."""
        if self.member is None and any(
            self.entry.get(k) is not None for k in ("demand", "battery", "members")
        ):
            return None
        return (self.member or self.entry).get("generator")


class _Promoter:
    """One run over the user constraints of a system."""

    def __init__(
        self,
        system: dict[str, Any],
        constraints: Sequence[UserConstraint],
        report: NativeReport,
        model_options: Mapping[str, Any],
        selected: Callable[[Mapping[str, Any]], bool],
        flowgates: bool,
    ) -> None:
        self.system = system
        self.flowgates = flowgates
        self.rows = list(constraints)
        self.report = report
        self.model_options = model_options
        self.selected = selected
        self.generators = {
            str(g.get("name")): g for g in system.get("generator_array") or []
        }
        self.uids = {g.get("uid"): n for n, g in self.generators.items()}
        self.lines = {str(ln.get("name")): ln for ln in system.get("line_array") or []}
        self.gates: dict[str, Gate] = {}
        for c in system.get("commitment_array") or []:
            self.gates[str(c.get("name"))] = Gate(c)
            for m in c.get("members") or []:
                name = m.get("name") or f"{c.get('name')}:{m.get('generator')}"
                self.gates[str(name)] = Gate(c, m)

    # ── rows ──────────────────────────────────────────────────────────────

    def _candidates(self) -> Iterator[tuple[UserConstraint, Row]]:
        """The hard, active, written rows (a copy: a pass edits the list)."""
        for uc in list(self.rows):
            row = read_row(uc) if self.selected(uc) else None
            if row is not None and row.terms:
                yield uc, row

    def _generator(self, gate: Gate | None) -> str | None:
        """The name of the generator of ``gate``, when the case has it."""
        ref = gate.generator if gate else None
        name = ref if isinstance(ref, str) else self.uids.get(ref)
        return name if name in self.generators else None

    def _done(self, uc: UserConstraint, target: str) -> None:
        self.rows = [u for u in self.rows if u is not uc]
        self.report.exact.append({"name": str(uc["name"]), "target": target})
        logger.info("user constraint %s -> native %s", uc["name"], target)

    def _left(self, uc: UserConstraint, kind: str, reason: str) -> None:
        self.report.left.append(
            {"name": str(uc["name"]), "kind": kind, "reason": reason}
        )
        logger.info("user constraint %s stays (%s): %s", uc["name"], kind, reason)

    # ── status = 0 ────────────────────────────────────────────────────────

    def units_off(self) -> None:
        """``status = 0`` in every block."""
        for uc, row in self._candidates():
            name = _single(row.terms, "commitment", "status")
            if name is None or any(row.rhs) or not (row.equality or _positive(row)):
                continue
            gate = self.gates.get(name)
            gen = self.generators.get(self._generator(gate) or "")
            if gate is None or gen is None:
                self._left(uc, "status", f"{name} is not the status of one generator")
                continue
            reason = self._cannot_remove(name, gate, gen, uc)
            if not reason:
                self._remove_unit(name, gate, gen, uc)
                self._done(uc, f"Generator({gen['name']}).pmax = 0, no commitment")
            elif gate.member is None and self._can_pin(gate.entry):
                gate.entry["fixed_status"] = 0.0
                self._done(uc, f"Commitment({name}).fixed_status = 0 ({reason})")
            else:
                self._left(uc, "status", reason)

    @staticmethod
    def _can_pin(entry: Mapping[str, Any]) -> bool:
        """No schedule to overwrite, no minimum up time still running."""
        if entry.get("fixed_status") is not None or entry.get("must_run"):
            return False
        hours = float(entry.get("initial_hours") or 0.0)
        started = float(entry.get("initial_status") or 0.0) >= 0.5
        return not started or hours >= float(entry.get("min_up_time") or 0.0)

    def _cannot_remove(
        self, name: str, gate: Gate, gen: Mapping[str, Any], row: UserConstraint
    ) -> str:
        """Why the unit must stay in the case; empty: it can go."""
        if gate.member is None and float(gate.entry.get("initial_status") or 0.0) > 0.0:
            return "the unit is on before the first block"
        if gate.entry.get("fixed_status") is not None or gate.entry.get("must_run"):
            return "the unit has a commitment schedule"
        if gate.member is not None and len(gate.entry["members"]) == 1:
            return "it is the only variant of its configuration"
        if any(gen.get(f) is not None for f in _EXPANSION_FIELDS):
            return "the capacity of the generator is not a plain pmax"
        if gen.get("pmin"):
            return "the generator has a minimum output"
        names = {name, str(gen["name"])}
        for key, entries in self.system.items():
            if not key.endswith("_array") or key in (
                "generator_array",
                "commitment_array",
                "plant_array",
                "user_constraint_array",
            ):
                continue
            for entry in entries or []:
                if names & set(_strings(entry)):
                    return f"{key.removesuffix('_array')} {entry.get('name')} uses it"
        for other in self.rows:
            if other is not row and _names(other, name):
                if self._without(other, name) is None:
                    return f"its term cannot leave the row {other.get('name')}"
        return ""

    @staticmethod
    def _without(
        uc: UserConstraint, name: str, kind: str = "commitment"
    ) -> UserConstraint | bool | None:
        """``uc`` without the terms of ``kind("name")``.

        ``True``: nothing is left and the row holds; ``None``: not possible.
        """
        row = parse_linear(str(uc.get("expression", "")))
        if row is None:
            return None
        terms = {k: c for k, c in row.terms.items() if k[:2] != (kind, name)}
        if terms:
            return {
                **uc,
                "expression": f"{format_terms(terms)} {row.op} {row.rhs:.15g}",
            }
        if uc.get("active") is False:
            return True
        plain = read_row(uc)
        if plain is None:
            return None
        holds = all(v == 0.0 if plain.equality else v >= 0.0 for v in plain.rhs)
        return True if holds else None

    def _remove_unit(
        self, name: str, gate: Gate, gen: dict[str, Any], row: UserConstraint
    ) -> None:
        if gate.member is not None:
            gate.entry["members"] = [
                m for m in gate.entry["members"] if m is not gate.member
            ]
        else:
            self.system["commitment_array"] = [
                c for c in self.system["commitment_array"] if c is not gate.entry
            ]
        del self.gates[name]
        gen["pmax"] = 0.0
        rows = []
        for uc in self.rows:
            new: UserConstraint | bool | None = uc
            if uc is not row and _names(uc, name):
                new = self._without(uc, name)
            if isinstance(new, dict):
                rows.append(new)
            else:
                logger.info("user constraint %s: only units that are off", uc["name"])
        self.rows = rows

    # ── startup <= 0 ──────────────────────────────────────────────────────

    def no_starts(self) -> None:
        """``startup <= 0`` in every block."""
        for uc, row in self._candidates():
            name = _single(row.terms, "commitment", "startup")
            if name is None or not _positive(row) or min(row.rhs) != 0.0:
                continue
            gate = self.gates.get(name)
            if any(row.rhs):
                free = sum(1 for v in row.rhs if v > 0.0)
                self._left(
                    uc,
                    "startup",
                    f"starts are allowed in {free} of {len(row.rhs)} blocks and "
                    "Commitment.max_starts has one value per window",
                )
            elif gate is None or gate.member is not None:
                self._left(uc, "startup", f"{name} is not a whole commitment")
            elif gate.entry.get("min_starts"):
                self._left(uc, "startup", "the commitment has a minimum of starts")
            else:
                gate.entry["max_starts"] = 0
                gate.entry.setdefault("starts_scope", "horizon")
                self._done(uc, f"Commitment({name}).max_starts = 0")

    # ── plants ────────────────────────────────────────────────────────────

    def exclusive_configurations(self) -> None:
        """``Σ status <= 1``."""
        for uc, row in self._candidates():
            scale = _common(row.terms, "commitment", "status")
            if row.equality or scale is None or len(row.terms) < 2:
                continue
            if any(abs(v - scale) > 1e-9 * scale for v in row.rhs):
                continue  # not an exclusivity row
            names = [name for _, name, _ in row.terms]
            gates = [self.gates.get(n) for n in names]
            gens = [g for g in map(self._generator, gates) if g is not None]
            if len(gens) < len(gates):
                self._left(uc, "exclusive", "a status is not the one of a generator")
                continue
            plant = self._plant(gens, str(uc["name"]))
            plant["uniq_mutex"] = True
            self._done(uc, f"Plant({plant['name']}).uniq_mutex")

    def generation_caps(self) -> None:
        """``Σ generation <= R``."""
        for uc, row in self._candidates():
            scale = _common(row.terms, "generator", "generation")
            if row.equality or scale is None:
                continue
            limits = {v / scale for v in row.rhs}
            names = [name for _, name, _ in row.terms]
            if any(n not in self.generators for n in names):
                self._left(uc, "generation", "a generator is not in the case")
            elif len(limits) > 1:
                self._left(uc, "generation", "Plant.pmax has one value for all blocks")
            elif min(limits) < 0.0 or not math.isfinite(min(limits)):
                self._left(uc, "generation", "the limit is not a power")
            else:
                limit = limits.pop()
                plant = self._plant(names, str(uc["name"]))
                plant["pmax"] = min(limit, float(plant.get("pmax", math.inf)))
                self._done(uc, f"Plant({plant['name']}).pmax = {limit:.15g} MW")

    def _plant(self, generators: list[str], name: str) -> dict[str, Any]:
        """The Plant of exactly these generators (a new one if needed)."""
        plants: list[dict[str, Any]] = self.system.setdefault("plant_array", [])
        for p in plants:
            if set(p.get("generator_names") or ()) == set(generators):
                return p
        used = {str(p.get("name")) for p in plants}
        while name in used:
            name += "_row"
        uid = max((int(p["uid"]) for p in plants), default=0) + 1
        plants.append({"uid": uid, "name": name, "generator_names": generators})
        return plants[-1]

    # ── lines ─────────────────────────────────────────────────────────────

    def line_limits(self) -> None:
        """``± flow <= R`` on one line."""
        for uc, row in self._candidates():
            name = _single(row.terms, "line", "flow")
            if name is None or row.equality:
                continue
            line = self.lines.get(name)
            if line is None:
                self._left(uc, "line", "the line is not in the case")
                continue
            coef = next(iter(row.terms.values()))
            limits = [v / abs(coef) for v in row.rhs]
            way, back = ("ab", "ba") if coef > 0.0 else ("ba", "ab")
            reason = self._line_reason(line, way, limits)
            if reason and self.flowgates:
                target = self._flowgate(name, way, limits, str(uc["name"]))
                self._done(uc, f"{target} ({reason})")
                continue
            if reason:
                self._left(uc, "line", reason)
                continue
            if self._contingency_mode() != "off":
                # The smaller base-case limit must not become the
                # post-contingency one.
                rating = str(self.model_options.get("contingency_rating") or "ste")
                line[f"{rating}_rating_{way}"] = line[f"tmax_{way}"]
                line[f"{rating}_rating_{back}"] = line[f"tmax_{back}"]
            line[f"security_limit_{way}"] = _schedule(limits)
            self._done(uc, f"Line({name}).security_limit_{way}")

    def _flowgate(self, line: str, way: str, limits: Sequence[float], name: str) -> str:
        """Limit ``line`` with a flowgate of its own."""
        gates: list[dict[str, Any]] = self.system.setdefault("flowgate_array", [])
        key = "max_flow" if way == "ab" else "min_flow"
        used = {str(g.get("name")) for g in gates}
        label = name
        while label in used:
            label += "_row"
        gates.append(
            {
                "uid": max((int(g["uid"]) for g in gates), default=0) + 1,
                "name": label,
                "description": f"PLEXOS {name}",
                "lines": [line],
                key: _schedule([v if way == "ab" else -v for v in limits]),
            }
        )
        return f"Flowgate({label}).{key}"

    def _contingency_mode(self) -> str:
        return str(self.model_options.get("contingency_mode") or "off")

    def _line_reason(
        self, line: Mapping[str, Any], way: str, limits: Sequence[float]
    ) -> str:
        """Why the limit cannot be a field of the line; empty: it can."""
        if min(limits) < 0.0:
            return "the row forces a flow"
        if line.get("overload_penalty") is not None:
            return "the line has a priced overload band"
        if line.get(f"security_limit_{way}") is not None:
            return "the line already has a security limit"
        if line.get("tmax_ab") is None or line.get("tmax_ba") is None:
            return "the line has no rating"
        mode = self._contingency_mode()
        if mode == "off" or line.get("monitored") is False:
            return ""
        if mode not in ("report", "preventive"):
            return f"contingency_mode = {mode} uses the normal rating"
        if str(self.model_options.get("contingency_rating") or "ste") == "normal":
            return (
                "N-1 limits the line at its normal rating, which the smaller "
                "limit would also cut"
            )
        if any(line.get(f"{r}_rating_{w}") for r in ("ste", "lte") for w in _WAYS):
            return "the line has its own emergency rating"
        return ""

    # ── machines ──────────────────────────────────────────────────────────

    def machines(self) -> None:
        """``-status(machine) + Σ status(configurations) = 0``."""
        for uc, row in self._candidates():
            split = machine_terms(row)
            if split is None:
                continue
            machine, terms = split
            gate = self.gates.get(machine)
            reason = self._machine_reason(machine, gate, terms)
            if gate is None or reason:
                self._left(uc, "machine", reason)
                continue
            gate.entry["status_sum"] = self._status_sum(terms)
            target = f"Commitment({gate.entry['name']}).status_sum"
            gen = self.generators.get(self._generator(gate) or "")
            if gen is None:
                self._done(uc, target)
                continue
            why = self._cannot_drop(machine, gate, gen, uc)
            if why:
                self._done(uc, f"{target} (generator {gen['name']} stays: {why})")
                continue
            output = max(_numbers(gen["pmax"]))
            # (first: the next call may rename the rows)
            self._done(
                uc,
                f"Commitment({machine}).status_sum, no generator {gen['name']} "
                f"({output:g} MW)",
            )
            self._drop_generator(machine, gate, gen)

    def _machine_reason(
        self, machine: str, gate: Gate | None, terms: Mapping[str, float]
    ) -> str:
        """Why the status cannot be a sum; empty: it can."""
        if gate is None:
            return f"{machine} is not a commitment of the case"
        entry = gate.entry
        if entry.get("demand") is not None or entry.get("battery") is not None:
            return f"{machine} is not the commitment of a unit"
        if gate.member is not None and len(entry["members"]) > 1:
            return f"{machine} is one of several variants of {entry['name']}"
        if entry.get("status_sum"):
            return f"{machine} already has a sum"
        for name in terms:
            other = self.gates.get(name)
            if other is None:
                return f"{name} is not a commitment of the case"
            if other.entry is entry:
                return f"{name} is a variant of the same unit as {machine}"
            if other.entry.get("status_sum"):
                return f"{name} is a machine itself"
        own = {machine, str(entry["name"])}
        if any(own & _sum_names(c) for c in self.system.get("commitment_array") or []):
            return f"{machine} is a term of another machine"
        return ""

    def _status_sum(self, terms: Mapping[str, float]) -> list[dict[str, Any]]:
        """The terms; all the members of a configuration are that one."""
        out: dict[str, float] = {}
        for name, coef in terms.items():
            gate = self.gates[name]
            if gate.member is not None:
                config = str(gate.entry["name"])
                members = [
                    str(m.get("name") or f"{config}:{m.get('generator')}")
                    for m in gate.entry["members"]
                ]
                if all(terms.get(m) == coef for m in members):
                    name = config
            out[name] = coef
        return [
            {"commitment": n, **({} if c == 1.0 else {"coefficient": c})}
            for n, c in out.items()
        ]

    def _cannot_drop(
        self, name: str, gate: Gate, gen: Mapping[str, Any], row: UserConstraint
    ) -> str:
        """Why the generator of a machine stays; empty: it can go."""
        entry, member = gate.entry, gate.member
        peaks = _numbers(gen.get("pmax"))
        if not peaks or max(peaks) > SHADOW_MW * (1.0 + 1e-9):
            return "it has a real output"
        if any(gen.get(f) is not None for f in _EXPANSION_FIELDS):
            return "its capacity is not a plain pmax"
        if any(entry.get(f) for f in _OUTPUT_RULES):
            return "its commitment has rules for the output"
        if member is not None and any(
            entry.get(f)
            and member.get(f)
            and not (_plain(entry[f]) and _plain(member[f]))
            for f in _MEMBER_COSTS
        ):
            return "its costs are schedules"
        gen_name = str(gen["name"])
        names = {name, str(entry["name"]), gen_name}
        for key, entries in self.system.items():
            if not key.endswith("_array") or key in (
                "generator_array",
                "commitment_array",
                "user_constraint_array",
            ):
                continue
            for item in entries or []:
                if names & set(_strings(item)):
                    return f"{key.removesuffix('_array')} {item.get('name')} uses it"
        for other in self.rows:
            if (
                other is not row
                and _refers(other, "generator", gen_name)
                and not (
                    other.get("active") is False
                    and self._without(other, gen_name, "generator") is not None
                )
            ):
                return f"the row {other.get('name')} reads its output"
        return ""

    def _drop_generator(self, name: str, gate: Gate, gen: dict[str, Any]) -> None:
        """Make ``gate`` a machine commitment called ``name``."""
        entry = gate.entry
        if gate.member is not None:
            # A configuration with one variant: its share is the status.
            for field in _MEMBER_COSTS:
                own, extra = entry.get(field), gate.member.get(field)
                if own and extra:
                    entry[field] = float(own) + float(extra)
                elif extra:
                    entry[field] = extra
            old = str(entry["name"])
            self.rows = [
                {**uc, "expression": _rename(str(uc["expression"]), old, name)}
                if _names(uc, old)
                else uc
                for uc in self.rows
            ]
            del entry["members"]
            self.gates.pop(old, None)
            entry.pop("startup_cost_mode", None)
            entry["name"] = name
        for field in _OUTPUT_FIELDS:
            entry.pop(field, None)
        entry["description"] = (
            f"Machine commitment of the PLEXOS shadow unit '{gen['name']}': the "
            "status is the sum of its configurations"
        )
        self.gates[name] = Gate(entry)
        self.system["generator_array"] = [
            g for g in self.system["generator_array"] if g is not gen
        ]
        gen_name = str(gen["name"])
        del self.generators[gen_name]
        # only inactive rows still read its output (_cannot_drop)
        rows = []
        for uc in self.rows:
            new: UserConstraint | bool | None = uc
            if _refers(uc, "generator", gen_name):
                new = self._without(uc, gen_name, "generator")
            if isinstance(new, dict):
                rows.append(new)
        self.rows = rows

    # ── rows the statuses keep ────────────────────────────────────────────

    def implied_rows(self) -> None:
        """``Σ c x <= R`` on statuses, starts and stops with ``Σ c <= R``.

        They are left when the terms of the units that are off leave a row.
        """
        for uc, row in self._candidates():
            top = sum(row.terms.values())
            if (
                _positive(row)
                and all(k == "commitment" for k, _, _ in row.terms)
                and all(a in ("status", "startup", "shutdown") for _, _, a in row.terms)
                and top <= min(row.rhs)
            ):
                self.rows = [u for u in self.rows if u is not uc]
                self.report.never_binding.append(
                    {
                        "name": str(uc["name"]),
                        "reason": f"its statuses are at most 1, so the sum is at "
                        f"most {top:g}",
                    }
                )


def machine_terms(row: Row) -> tuple[str, dict[str, float]] | None:
    """``machine = Σ coef status(others)`` of an equality row of statuses.

    The machine is the only term with its sign; with two terms, the
    negative one (the PLEXOS form).
    """
    if not row.equality or any(row.rhs) or len(row.terms) < 2:
        return None
    if any((k, a) != ("commitment", "status") for k, _, a in row.terms):
        return None
    minus = {n: c for (_, n, _), c in row.terms.items() if c < 0.0}
    plus = {n: c for (_, n, _), c in row.terms.items() if c > 0.0}
    one, others = (minus, plus) if len(minus) == 1 else (plus, minus)
    if len(one) != 1 or not others:
        return None
    ((machine, own),) = one.items()
    return machine, {n: abs(c / own) for n, c in others.items()}


_WAYS = ("ab", "ba")


def _positive(row: Row) -> bool:
    """An inequality ``Σ c x <= rhs`` with every ``c > 0``."""
    return not row.equality and all(c > 0.0 for c in row.terms.values())


def _single(terms: Terms, kind: str, attr: str) -> str | None:
    """The only element of ``terms``, when it is ``kind(...).attr``."""
    if len(terms) != 1:
        return None
    ((k, name, a),) = terms
    return name if (k, a) == (kind, attr) else None


def _common(terms: Terms, kind: str, attr: str) -> float | None:
    """The one positive coefficient of a sum of ``kind(...).attr``."""
    coefs = set(terms.values())
    if len(coefs) != 1 or any((k, a) != (kind, attr) for k, _, a in terms):
        return None
    coef = coefs.pop()
    return coef if coef > 0.0 else None


def _strings(value: Any) -> Iterator[str]:
    """Every string of a JSON value."""
    if isinstance(value, str):
        yield value
    elif isinstance(value, Mapping):
        for v in value.values():
            yield from _strings(v)
    elif isinstance(value, (list, tuple)):
        for v in value:
            yield from _strings(v)


def _reference(kind: str, name: str) -> str:
    """Pattern of ``kind("name")`` (either quote)."""
    return rf"\b{kind}\(\s*[\"']{re.escape(name)}[\"']\s*\)"


def _refers(uc: Mapping[str, Any], kind: str, name: str) -> bool:
    """``uc`` uses ``kind("name")``."""
    return re.search(_reference(kind, name), str(uc.get("expression", ""))) is not None


def _names(uc: Mapping[str, Any], commitment: str) -> bool:
    """``uc`` uses ``commitment("...")``."""
    return _refers(uc, "commitment", commitment)


def _rename(expression: str, old: str, new: str) -> str:
    """``commitment("old")`` as ``commitment("new")``."""
    return re.sub(
        _reference("commitment", old), lambda _m: f'commitment("{new}")', expression
    )


def _sum_names(commitment: Mapping[str, Any]) -> set[str]:
    """The commitments of its ``status_sum``."""
    return {str(t["commitment"]) for t in commitment.get("status_sum") or ()}


def _plain(value: Any) -> bool:
    """One number, not a schedule."""
    return isinstance(value, (int, float)) and not isinstance(value, bool)


def _numbers(value: Any) -> list[float]:
    """The numbers of a scalar or nested-list schedule (none: a file)."""
    if isinstance(value, list):
        return [x for v in value for x in _numbers(v)]
    return [float(value)] if _plain(value) else []


def _schedule(values: Sequence[float]) -> float | list[list[float]]:
    """A gtopt field: one number, or one stage of hourly values."""
    return values[0] if len(values) == 1 else [list(values)]


def promote_exact_rows(
    system: dict[str, Any],
    constraints: Sequence[UserConstraint],
    report: NativeReport,
    *,
    model_options: Mapping[str, Any] | None = None,
    selected: Callable[[Mapping[str, Any]], bool] = lambda _uc: True,
    flowgates: bool = True,
) -> list[UserConstraint]:
    """The rows that stay; ``system`` gets the fields of the others.

    ``selected``: the row is written, and hard (``--pampl-uc-*``);
    ``flowgates``: a line limit may be a flowgate (``--line-group-limits``).
    """
    run = _Promoter(
        system, constraints, report, model_options or {}, selected, flowgates
    )
    report.mode = NATIVE_UC_MODES[0]
    run.units_off()
    run.machines()
    run.no_starts()
    run.exclusive_configurations()
    run.generation_caps()
    run.line_limits()
    run.implied_rows()
    logger.info(
        "user constraints: %d -> %d (%d written as native fields, %d of a native "
        "shape kept)",
        len(constraints),
        len(run.rows),
        len(report.exact),
        len(report.left),
    )
    return run.rows


__all__ = ["NATIVE_UC_MODES", "SHADOW_MW", "machine_terms", "promote_exact_rows"]
