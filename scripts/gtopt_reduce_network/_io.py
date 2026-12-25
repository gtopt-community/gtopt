# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Load / save gtopt JSON cases and canonicalise SingleId references.

A gtopt case is a JSON object with three top-level keys: ``options``,
``simulation``, ``system``. Inside ``system`` we care about ``bus_array``,
``line_array``, ``generator_array``, ``demand_array``, ``battery_array``,
``junction_array``, ``waterway_array``, ``turbine_array``, ``reservoir_array``
(any may be absent).

Element bus references can be either an ``int`` (uid) or a ``str`` (name); we
canonicalise to uid internally and only re-emit the original form on save.
"""

from __future__ import annotations

import copy
import json
import logging
import os
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from plp2gtopt.compressed_open import compressed_open
from gtopt_shared.case_files import fragment_paths, merge_system_files
from gtopt_shared.json_input import is_json_name, load_json

_logger = logging.getLogger(__name__)

# Reference fields per element kind: (array_name, [bus-ref-field, ...]).
# Only fields that resolve to a *bus* uid go here; junction/waterway refs are
# handled by their own dedicated maps (see _components.py).
_ELEMENT_BUS_REFS: tuple[tuple[str, tuple[str, ...]], ...] = (
    ("generator_array", ("bus",)),
    ("demand_array", ("bus",)),
    ("battery_array", ("bus",)),
    ("turbine_array", ("bus",)),
    ("reserve_provision_array", ("bus",)),
    ("datacenter_array", ("bus",)),
    ("capacitor_array", ("bus",)),
)

#: Arrays whose elements may name a pricing node (``pricing_node``: the
#: Pnode bus whose marginal cost values the element's energy).
PRICING_NODE_ARRAYS: tuple[str, ...] = (
    "generator_array",
    "demand_array",
    "battery_array",
    "datacenter_array",
)


@dataclass(slots=True)
class Case:
    """In-memory view of a gtopt JSON case with a precomputed name→uid map."""

    raw: dict[str, Any]
    bus_uid_by_name: dict[str, int] = field(default_factory=dict)
    bus_name_by_uid: dict[int, str] = field(default_factory=dict)
    #: Resolved ``system_files`` fragments kept external: they touch no
    #: bus / line (so the reduction leaves them valid).  ``save_case``
    #: re-points ``system.system_files`` at them from the output directory.
    fragments: list[Path] = field(default_factory=list)

    @property
    def system(self) -> dict[str, Any]:
        return self.raw.setdefault("system", {})

    @property
    def options(self) -> dict[str, Any]:
        return self.raw.setdefault("options", {})

    @property
    def simulation(self) -> dict[str, Any]:
        return self.raw.setdefault("simulation", {})

    def array(self, name: str) -> list[dict[str, Any]]:
        return self.system.setdefault(name, [])

    def deepcopy(self) -> Case:
        return Case(
            raw=copy.deepcopy(self.raw),
            bus_uid_by_name=dict(self.bus_uid_by_name),
            bus_name_by_uid=dict(self.bus_name_by_uid),
            fragments=list(self.fragments),
        )


#: Arrays whose elements are (or point at) buses and lines: a fragment
#: holding one must be reduced together with the main system.
_NETWORK_ARRAYS = frozenset(
    {"bus_array", "line_array", "user_constraint_array"}
    | {name for name, _ in _ELEMENT_BUS_REFS}
    | {"pricing_node_array"}
)
_NETWORK_REF = re.compile(r"\b(?:line|bus)\s*\(")


def _fragment_touches_network(path: Path, input_dir: Path) -> bool:
    """True when the fragment at *path* has bus / line elements or rules."""
    system = load_json(path).get("system") or {}
    if any(system.get(key) for key in _NETWORK_ARRAYS):
        return True
    for name in system.get("user_constraint_files") or []:
        for root in (input_dir, path.parent):
            pampl = root / str(name)
            if pampl.is_file():
                text = pampl.read_text(encoding="utf-8", errors="replace")
                if _NETWORK_REF.search(text):
                    return True
                break
    return False


def load_case(path: str | Path, *, inline_fragments: bool = False) -> Case:
    """Load a gtopt case JSON (optionally compressed) into a Case.

    The case's ``system.system_files`` fragments are part of the case: a
    missing one is an error.  Fragments that touch no bus / line (e.g. the
    irrigation agreements of plp2gtopt) stay external, and the reduced
    case names the same files; otherwise -- or with *inline_fragments*
    (the hydro reduction, which rewrites junctions) -- every fragment is
    merged into the case, so no reduction works on a partial case.
    """
    if is_json_name(path):
        # x.json / x.json.gz / x.json.zst, plain first (gtopt's precedence).
        raw = load_json(path)
    else:
        with compressed_open(Path(path), encoding="utf-8", errors="strict") as f:
            raw = json.load(f)
    if not isinstance(raw, dict):
        raise ValueError(f"{path}: expected top-level JSON object, got {type(raw)}")
    fragments: list[Path] = []
    if (raw.get("system") or {}).get("system_files"):
        fragments = fragment_paths(raw, path)
        base = Path(path).resolve().parent
        input_dir = base / str((raw.get("options") or {}).get("input_directory", "."))
        touch = [f for f in fragments if _fragment_touches_network(f, input_dir)]
        # nested fragments: kept external they would be named twice
        nested = len(fragments) != len(raw["system"]["system_files"])
        if inline_fragments or touch or nested:
            _logger.info(
                "%s: system_files %s merged into the case (%s)",
                path,
                ", ".join(f.name for f in fragments),
                "hydro reduction"
                if inline_fragments
                else f"{', '.join(f.name for f in touch)} touch the network"
                if touch
                else "nested fragments",
            )
            raw = merge_system_files(raw, path)
            fragments = []
    case = Case(raw=raw, fragments=fragments)
    _index_buses(case)
    return case


def save_case(case: Case, path: str | Path, *, indent: int | None = 2) -> None:
    """Write a Case back to JSON. No automatic compression — pass a .json path.

    External fragments (``Case.fragments``) are named relative to the
    output file's directory.
    """
    p = Path(path)
    p.parent.mkdir(parents=True, exist_ok=True)
    raw = case.raw
    if case.fragments:
        out_dir = p.parent.resolve()
        raw = dict(raw)
        raw["system"] = dict(raw.get("system") or {})
        raw["system"]["system_files"] = [
            os.path.relpath(f, out_dir).replace(os.sep, "/") for f in case.fragments
        ]
    with p.open("w", encoding="utf-8") as f:
        json.dump(raw, f, indent=indent, ensure_ascii=False)


def _index_buses(case: Case) -> None:
    case.bus_uid_by_name.clear()
    case.bus_name_by_uid.clear()
    for bus in case.array("bus_array"):
        if "uid" not in bus:
            raise ValueError(f"bus missing uid: {bus}")
        uid = int(bus["uid"])
        case.bus_name_by_uid[uid] = str(bus.get("name", f"bus_{uid}"))
        if "name" in bus:
            name = str(bus["name"])
            if name in case.bus_uid_by_name and case.bus_uid_by_name[name] != uid:
                raise ValueError(
                    f"duplicate bus name {name!r} maps to uids "
                    f"{case.bus_uid_by_name[name]} and {uid}"
                )
            case.bus_uid_by_name[name] = uid


def resolve_bus_ref(case: Case, ref: int | str | None) -> int | None:
    """Resolve a SingleId-style bus reference (int or str) to a bus uid."""
    if ref is None:
        return None
    if isinstance(ref, bool):  # bool is int subclass; reject
        raise TypeError(f"bus ref must not be bool: {ref!r}")
    if isinstance(ref, int):
        if ref not in case.bus_name_by_uid:
            raise KeyError(f"bus uid {ref} not in bus_array")
        return ref
    if isinstance(ref, str):
        try:
            return case.bus_uid_by_name[ref]
        except KeyError as exc:
            raise KeyError(f"bus name {ref!r} not in bus_array") from exc
    raise TypeError(f"unsupported bus ref type: {type(ref)}")


def iter_bus_referencing_elements(
    case: Case,
) -> list[tuple[str, dict[str, Any], str]]:
    """Yield (array_name, element_dict, field_name) for every bus ref."""
    out: list[tuple[str, dict[str, Any], str]] = []
    for arr_name, fields in _ELEMENT_BUS_REFS:
        for elem in case.array(arr_name):
            for field_name in fields:
                if field_name in elem:
                    out.append((arr_name, elem, field_name))
    return out


# --- Schedule-field classification ----------------------------------------


def classify_schedule_field(value: Any) -> str:
    """Classify a gtopt schedule field as ``scalar``, ``array``, or ``file``.

    gtopt accepts three shapes for fields like ``pmax`` / ``lmax`` /
    ``tmax_ab``:

    * scalar number (int / float)
    * 2-D nested list ``[[values per block] per stage]``
    * filename string (resolved against ``input_directory``)

    Unknown shapes are reported as ``"unknown"``.
    """
    if isinstance(value, bool):
        return "unknown"
    if isinstance(value, (int, float)):
        return "scalar"
    if isinstance(value, str):
        return "file"
    if isinstance(value, list):
        return "array"
    return "unknown"


def aggregate_scalar(values: list[float], *, rule: str) -> float:
    """Combine a list of scalar field values according to ``rule``.

    Supported rules: ``"sum"`` (capacities), ``"max"`` (cost-like), ``"min"``
    (binding cap), ``"mean"`` (rate-like).
    """
    if not values:
        raise ValueError("cannot aggregate empty list")
    if rule == "sum":
        return float(sum(values))
    if rule == "max":
        return float(max(values))
    if rule == "min":
        return float(min(values))
    if rule == "mean":
        return float(sum(values) / len(values))
    raise ValueError(f"unknown aggregation rule: {rule!r}")
