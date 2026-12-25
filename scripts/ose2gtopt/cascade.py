# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--method cascade``: a multi-level SDDP over network fidelities.

Levels (gtopt ``cascade_options.level_array``, docs/methods/cascade.md;
the shape follows ``plp2gtopt``'s reduced cascade):

* **L0 ``uninodal``**: the full system on one bus (``lossless``), one
  ``head`` aperture; bootstraps the lower bound.
* **L1 ``reduced_transport``**: the PLP-size reduction with corridor
  equivalents (members' limits summed, every element at its group's kept
  bus), pure transport (no Kirchhoff, no losses, ``lossless``), no
  flowgates.  An exact
  relaxation of the full network, so its cuts are inherited for good
  (``inherit_optimality_cuts = -1``).
* **L2 ``reduced_flowgates``**: the reduction the ``--reduce-network``
  options describe (Kron, ``--flowgates FILE``, ``--flowgate-injections``,
  losses; ``lossless`` as the case).  Not a relaxation: the next level inherits its cuts with
  forgetting (``inherit_optimality_cuts = N > 0``).
* **L3 ``full_network``**: the full system, from the inherited cuts, then
  the final simulation.

L1 and L2 are written as ``<name>.L1.json`` / ``<name>.L2.json``
(``CascadeLevel.system_file``: only their ``system``).  A schedule a
reduced level changed is written under its own stem (``L2_tmax_ab`` ->
``Line/L2_tmax_ab.parquet``) and the level's elements point at it; the
schedules it did not change are shared with the full case.
"""

from __future__ import annotations

import copy
import re
from collections import defaultdict
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from gtopt_shared.json_planning import write_planning
from ose2gtopt.builder import CaseBuild, Schedules
from ose2gtopt.writer import line_loss_flags, write_schedules

__all__ = [
    "LEVELS",
    "LEVEL_NAMES",
    "CascadeSpec",
    "cascade_options",
    "copy_build",
    "parse_level_iterations",
    "write_level_system",
]

#: level tags, in cascade order
LEVELS = ("L0", "L1", "L2", "L3")
LEVEL_NAMES = {
    "L0": "uninodal",
    "L1": "reduced_transport",
    "L2": "reduced_flowgates",
    "L3": "full_network",
}
#: levels whose cost-to-go is a lower bound of the full network's
_RELAXATIONS = frozenset({"L0", "L1"})
#: string fields that name things, never a schedule stem
_NOT_STEMS = frozenset({"name", "bus", "bus_a", "bus_b", "expression", "type"})
#: stationarity tolerance per level (plp2gtopt's reduced cascade)
_STATIONARY_TOL = {"L0": 0.05, "L1": 0.04, "L2": 0.03, "L3": 0.02}


@dataclass
class CascadeSpec:
    """Which levels, their iteration caps and the transfer settings."""

    levels: tuple[str, ...] = LEVELS
    #: training-iteration cap per level
    iterations: dict[str, int] = field(default_factory=dict)
    #: ``inherit_optimality_cuts`` after a level that is not a relaxation
    #: (-1 keeps them: not exact, the next level may show LB > UB)
    forget: int = 5
    #: scenarios of the case (aperture counts)
    scenarios: int = 1
    convergence_tol: float = 0.01

    def __post_init__(self) -> None:
        unknown = [lv for lv in self.levels if lv not in LEVELS]
        if unknown or not self.levels:
            raise ValueError(f"cascade levels must be a subset of {LEVELS}")
        if len(set(self.levels)) != len(self.levels):
            raise ValueError("cascade levels repeat")
        self.levels = tuple(lv for lv in LEVELS if lv in self.levels)
        if self.forget < 1 and self.forget != -1:
            raise ValueError(
                f"the cut forgetting must be >= 1 or -1 (keep), got {self.forget}"
            )
        if any(n < 1 for n in self.iterations.values()):
            raise ValueError("cascade iteration caps must be >= 1")

    def reduced(self) -> list[str]:
        """The levels that need a reduced system."""
        return [lv for lv in self.levels if lv in ("L1", "L2")]


def parse_level_iterations(text: str | None, final_cap: int) -> dict[str, int]:
    """``"L0=30,L2=10"`` -> caps, defaults filled.

    Defaults: L0 and L3 ``final_cap`` (the case's ``--max-iterations``),
    L1 and L2 half of it.
    """
    half = max(final_cap // 2, 1)
    caps = {"L0": final_cap, "L1": half, "L2": half, "L3": final_cap}
    for item in (text or "").split(","):
        if not item.strip():
            continue
        level, sep, value = item.partition("=")
        level = level.strip().upper()
        if not sep or level not in LEVELS:
            raise ValueError(f"cascade iterations: expected L0..L3=N, got {item!r}")
        caps[level] = int(value)
    return caps


def _level_sddp(spec: CascadeSpec, level: str) -> dict[str, Any]:
    out: dict[str, Any] = {
        "max_iterations": spec.iterations[level],
        "convergence_tol": spec.convergence_tol,
        "stationary_tol": _STATIONARY_TOL[level],
    }
    n = spec.scenarios
    if level == "L0":
        cap = spec.iterations[level]
        out |= {"min_iterations": min(3, cap), "num_apertures": 1}
        out["aperture_selection_mode"] = "head"
    elif level in ("L1", "L2"):
        out["num_apertures"] = max(n // (4 if level == "L1" else 2), 1)
        out["aperture_selection_mode"] = "strata"
    return out


def _level_model(level: str, base: Mapping[str, Any]) -> dict[str, Any]:
    """``model_options`` of one level.

    Every level states ``lossless``: levels inherit ``model_options``
    cumulatively, so the ``lossless = true`` of the relaxations L0 / L1
    (no fictitious electrical / network losses; water losses such as
    seepage stay) would otherwise carry into L2 / L3, which follow the
    case (``false`` unless the case itself is lossless).
    """
    if level == "L0":
        return {"use_single_bus": True, "lossless": True}
    if level == "L1":
        return {
            "use_single_bus": False,
            "use_kirchhoff": False,
            "use_line_losses": False,
            "lossless": True,
        }
    return {
        "use_single_bus": False,
        "use_kirchhoff": bool(base.get("use_kirchhoff", True)),
        "use_line_losses": bool(base.get("use_line_losses", True)),
        "lossless": bool(base.get("lossless", False)),
    }


def cascade_options(
    spec: CascadeSpec,
    base_options: Mapping[str, Any],
    systems: Mapping[str, str],
) -> dict[str, Any]:
    """``options.cascade_options`` for ``spec``.

    ``systems`` maps L1 / L2 to their ``system_file``.  The first level
    inherits nothing; a level after L0 or L1 (relaxations of every later
    level) keeps their cuts for good; a level after L2 forgets them after
    ``spec.forget`` iterations.
    """
    model = dict(base_options.get("model_options", {}))
    levels: list[dict[str, Any]] = []
    prev: str | None = None
    for uid, level in enumerate(spec.levels, start=1):
        item: dict[str, Any] = {
            "uid": uid,
            "name": LEVEL_NAMES[level],
            "model_options": _level_model(level, model),
        }
        if level in systems:
            item["system_file"] = systems[level]
        item["sddp_options"] = _level_sddp(spec, level)
        if prev is not None:
            item["transition"] = {
                "inherit_optimality_cuts": -1 if prev in _RELAXATIONS else spec.forget
            }
        levels.append(item)
        prev = level
    sddp = dict(base_options.get("sddp_options", {}))
    sddp["max_iterations"] = sum(spec.iterations[lv] for lv in spec.levels)
    return {"model_options": model, "sddp_options": sddp, "level_array": levels}


def copy_build(build: CaseBuild) -> CaseBuild:
    """An independent copy: planning deep-copied, schedule columns copied."""
    cols: dict[tuple[str, str], dict[str, list[Any]]] = defaultdict(
        lambda: defaultdict(list)
    )
    for key, table in build.schedules.cols.items():
        cols[key] = defaultdict(list, {c: list(v) for c, v in table.items()})
    return CaseBuild(
        planning=copy.deepcopy(build.planning),
        schedules=Schedules(cols=cols),
        issues=list(build.issues),
        summary=dict(build.summary),
    )


def _array_name(cls: str) -> str:
    """``UserConstraint`` -> ``user_constraint_array``."""
    return re.sub(r"(?<!^)(?=[A-Z])", "_", cls).lower() + "_array"


def changed_tables(full: Schedules, level: Schedules) -> list[tuple[str, str]]:
    """Tables of ``level`` that are not identical to the full case's."""
    out = []
    for key, table in level.cols.items():
        base = full.cols.get(key)
        if base is None or set(base) != set(table):
            out.append(key)
        elif any(base[c] != table[c] for c in table):
            out.append(key)
    return sorted(out)


def write_level_system(
    full: CaseBuild,
    level: CaseBuild,
    out_dir: str | Path,
    name: str,
    tag: str,
) -> tuple[Path, list[str]]:
    """Write ``<name>.<tag>.json`` (its ``system``) and its own schedules.

    Returns the path and the ``Class/stem`` tables written for the level.
    """
    planning = copy.deepcopy(level.planning)
    line_loss_flags(planning)
    system = planning["system"]
    own = Schedules()
    renamed: list[str] = []
    for cls, fld in changed_tables(full.schedules, level.schedules):
        stem = f"{tag}_{fld}"
        own.cols[(cls, stem)] = level.schedules.cols[(cls, fld)]
        renamed.append(f"{cls}/{stem}")
        for item in system.get(_array_name(cls), []):
            for key, value in item.items():
                if value == fld and key not in _NOT_STEMS:
                    item[key] = stem
    write_schedules(own, out_dir)
    path = write_planning(
        {"system": system}, Path(out_dir) / f"{name}.{tag}.json", credential=False
    )
    return path, renamed


def level_names(levels: Sequence[str]) -> list[str]:
    """Level names in cascade order."""
    return [LEVEL_NAMES[lv] for lv in levels]
