# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Derive a gtopt case from a base case by adding one new unit.

The derived case is a directory next to (never inside) the base case:

* every entry of the base case directory is **symlinked** into it, so
  every relative path of the base planning (``input_directory``, the
  ``future_cost_array`` cut files, ``sddp_options.aperture_directory``,
  Parquet tables) resolves exactly as in the base;
* the planning JSON is rewritten with the new element appended
  (``generator_array`` for solar / wind / thermal units,
  ``battery_array`` for a BESS);
* ``unit_spec.json`` records the unit, its economics (capex, fixed O&M,
  life, WACC — used by the statistics, never by the LP: the unit is a
  fixed, already-decided capacity) and the provenance of its profile.

The base case directory is never written.

A variable-renewable unit needs an availability profile.  It is copied
from a *donor* generator of the same type (the largest one at the same
bus, else the largest one in the system, or an explicit
``profile_from``), normalised by the donor capacity and averaged over
scenarios; with no donor a constant capacity factor ``cf`` is used (a
documented placeholder).  The profile is written inline as a
``[stage][block]`` ``pmax`` schedule, so the derived case needs no new
input table.

Candidates can also come from a CSV (one derived case per row), e.g. a
BESS siting screen: see :func:`read_candidates_csv`.
"""

from __future__ import annotations

import copy
import csv
import json
import logging
import math
import os
from dataclasses import asdict, dataclass, field, fields
from pathlib import Path
from typing import Any

import numpy as np

from gtopt_shared.case_reader import GtoptCase
from gtopt_shared.case_files import merge_system_files
from gtopt_shared.json_input import load_json, logical_json_path

logger = logging.getLogger(__name__)

#: Unit kinds and the gtopt element they become.
RENEWABLE_KINDS = ("solar", "wind")
THERMAL_KINDS = ("thermal", "gas")
STORAGE_KINDS = ("bess",)
UNIT_KINDS = RENEWABLE_KINDS + THERMAL_KINDS + STORAGE_KINDS

#: Name of the sidecar written into every derived case directory.
SPEC_FILE = "unit_spec.json"


class DeriveCaseError(ValueError):
    """Invalid unit specification or base case."""


@dataclass
class UnitSpec:  # pylint: disable=too-many-instance-attributes
    """One new unit to add to a base case.

    Power in MW, energy in MWh, costs in the case currency: ``gcost`` per
    MWh, ``capex`` overnight per MW (per MWh of energy for
    ``energy_capex``), ``fixed_om`` per MW-year.
    """

    kind: str
    bus: int | str
    capacity: float
    name: str | None = None
    energy: float | None = None  #: BESS energy [MWh]
    gcost: float = 0.0
    efficiency: float = 0.95  #: BESS one-way efficiency (charge = discharge)
    profile_from: int | str | None = None  #: donor generator (uid or name)
    cf: float | None = None  #: constant capacity factor (placeholder)
    capex: float = 0.0
    energy_capex: float = 0.0
    fixed_om: float = 0.0
    life: float = 25.0
    wacc: float = 0.07
    uid: int | None = None
    extra: dict[str, Any] = field(default_factory=dict)

    def validate(self) -> None:
        """Raise :class:`DeriveCaseError` on an inconsistent spec."""
        if self.kind not in UNIT_KINDS:
            raise DeriveCaseError(
                f"unknown unit kind {self.kind!r} (one of {', '.join(UNIT_KINDS)})"
            )
        if self.capacity <= 0:
            raise DeriveCaseError("capacity must be positive")
        if self.kind in STORAGE_KINDS and (self.energy or 0.0) <= 0:
            raise DeriveCaseError("a BESS needs a positive energy [MWh]")
        if not 0.0 < self.efficiency <= 1.0:
            raise DeriveCaseError("efficiency must be in (0, 1]")
        if self.cf is not None and not 0.0 <= self.cf <= 1.0:
            raise DeriveCaseError("cf must be in [0, 1]")

    def default_name(self) -> str:
        """``NEW_<KIND>_<bus>_<capacity>MW``."""
        bus = str(self.bus).replace(" ", "_")
        cap = f"{self.capacity:g}".replace(".", "p")
        return f"NEW_{self.kind.upper()}_{bus}_{cap}MW"


@dataclass
class DerivedCase:
    """Where a derived case was written and what it contains."""

    json_path: Path
    spec: UnitSpec
    uid: int
    bus_uid: int
    bus_name: str
    element: str  #: ``generator_array`` or ``battery_array``
    profile_source: str


# ── base-case helpers ──────────────────────────────────────────────────


def _load(path: Path) -> dict[str, Any]:
    data = load_json(path)
    if not isinstance(data, dict):
        raise DeriveCaseError(f"{path}: not a planning JSON object")
    return data


def _full_case(planning: dict[str, Any], case_dir: str | Path) -> dict[str, Any]:
    """*planning* with its ``system_files`` fragments merged (read-only view)."""
    if not (planning.get("system") or {}).get("system_files"):
        return planning
    # the name of the main file is not needed: fragments resolve from its dir
    return merge_system_files(planning, Path(case_dir) / "case.json")


def resolve_bus(planning: dict[str, Any], ref: int | str) -> tuple[int, str]:
    """``(uid, name)`` of a bus given by uid or name (case-insensitive)."""
    buses = planning.get("system", {}).get("bus_array", []) or []
    key = str(ref).strip()
    for bus in buses:
        if str(bus.get("uid")) == key:
            return int(bus["uid"]), str(bus.get("name", bus["uid"]))
    low = key.lower()
    for bus in buses:
        if str(bus.get("name", "")).lower() == low:
            return int(bus["uid"]), str(bus["name"])
    raise DeriveCaseError(f"bus {ref!r} not found in bus_array")


def next_uid(planning: dict[str, Any]) -> int:
    """One more than the largest uid of any ``system.*_array`` element."""
    top = 0
    for key, arr in (planning.get("system", {}) or {}).items():
        if not key.endswith("_array") or not isinstance(arr, list):
            continue
        for elem in arr:
            if isinstance(elem, dict) and isinstance(elem.get("uid"), int):
                top = max(top, elem["uid"])
    return top + 1


def _names(planning: dict[str, Any]) -> set[str]:
    out: set[str] = set()
    for key, arr in (planning.get("system", {}) or {}).items():
        if key.endswith("_array") and isinstance(arr, list):
            out.update(str(e.get("name")) for e in arr if isinstance(e, dict))
    return out


def _gen_type(gen: dict[str, Any]) -> str:
    return str(gen.get("type", "")).lower()


def pick_donor(
    planning: dict[str, Any], kind: str, bus_uid: int, ref: int | str | None
) -> dict[str, Any] | None:
    """Donor generator for a renewable profile (see module docstring)."""
    gens = planning.get("system", {}).get("generator_array", []) or []
    if ref is not None:
        key = str(ref)
        for gen in gens:
            if key in (str(gen.get("uid")), str(gen.get("name"))):
                return dict(gen)
        raise DeriveCaseError(f"profile donor {ref!r} not in generator_array")
    same = [g for g in gens if _gen_type(g) == kind]
    if not same:
        return None

    def cap(g: Any) -> float:
        v = g.get("capacity")
        return float(v) if isinstance(v, (int, float)) else 0.0

    at_bus = [g for g in same if str(g.get("bus")) == str(bus_uid)]
    return dict(max(at_bus or same, key=cap))


def donor_profile(case: GtoptCase, donor: dict[str, Any]) -> np.ndarray:
    """Per-block availability factor in [0, 1] of a donor generator.

    ``pmax / capacity`` (``capacity`` falls back to the largest pmax),
    averaged over scenarios; gaps read as 0.
    """
    pmax = case.field("Generator", donor, "pmax", default=float("nan"))
    if np.all(np.isnan(pmax)):
        raise DeriveCaseError(f"donor {donor.get('name')!r} has no pmax schedule")
    prof = np.nanmean(pmax, axis=0)
    prof = np.where(np.isnan(prof), 0.0, prof)
    cap = donor.get("capacity")
    scale = float(cap) if isinstance(cap, (int, float)) and cap > 0 else 0.0
    if scale <= 0.0:
        scale = float(np.max(prof)) if np.max(prof) > 0 else 1.0
    return np.clip(prof / scale, 0.0, 1.0)


def _stage_block_list(case: GtoptCase, per_block: np.ndarray) -> list[list[float]]:
    return [
        [round(float(per_block[b]), 6) for b in st.blocks] for st in case.grid.stages
    ]


# ── element builders ───────────────────────────────────────────────────


def _renewable(
    case: GtoptCase, spec: UnitSpec, uid: int, name: str, bus_uid: int
) -> tuple[dict[str, Any], str]:
    donor = None
    if spec.cf is None:
        donor = pick_donor(case.planning, spec.kind, bus_uid, spec.profile_from)
    if donor is not None:
        prof = donor_profile(case, donor)
        source = f"donor {donor.get('name')} (uid {donor.get('uid')})"
    else:
        cf = 0.25 if spec.cf is None else spec.cf
        prof = np.full(case.grid.n_blocks, cf)
        source = f"placeholder: constant capacity factor {cf:g}"
        logger.warning("%s: no %s donor, %s", name, spec.kind, source)
    elem = {
        "uid": uid,
        "name": name,
        "bus": bus_uid,
        "gcost": spec.gcost,
        "capacity": spec.capacity,
        "pmax": _stage_block_list(case, prof * spec.capacity),
        "pmin": 0.0,
        "type": spec.kind,
    }
    return elem, source


def _thermal(spec: UnitSpec, uid: int, name: str, bus_uid: int) -> dict[str, Any]:
    return {
        "uid": uid,
        "name": name,
        "bus": bus_uid,
        "gcost": spec.gcost,
        "capacity": spec.capacity,
        "pmax": spec.capacity,
        "pmin": 0.0,
        "type": spec.kind,
    }


def _bess(spec: UnitSpec, uid: int, name: str, bus_uid: int) -> dict[str, Any]:
    energy = float(spec.energy or 0.0)
    return {
        "uid": uid,
        "name": name,
        "bus": bus_uid,
        "input_efficiency": spec.efficiency,
        "output_efficiency": spec.efficiency,
        "emin": 0.0,
        "emax": energy,
        "capacity": energy,
        "pmax_charge": spec.capacity,
        "pmax_discharge": spec.capacity,
        "discharge_cost": spec.gcost,
    }


def add_unit(
    planning: dict[str, Any], case_dir: str | Path, spec: UnitSpec
) -> tuple[dict[str, Any], DerivedCase]:
    """Return a copy of ``planning`` with the unit added (no file written).

    ``case_dir`` is the base JSON's directory (to read donor profiles).
    The returned :class:`DerivedCase` has an empty ``json_path``.
    """
    spec.validate()
    out = copy.deepcopy(planning)
    # name / uid checks over the case as gtopt reads it (its system_files
    # fragments too); the unit goes into the main JSON
    full = _full_case(out, case_dir)
    bus_uid, bus_name = resolve_bus(full, spec.bus)
    name = spec.name or spec.default_name()
    if name in _names(full):
        raise DeriveCaseError(f"an element named {name!r} already exists")
    uid = spec.uid if spec.uid is not None else next_uid(full)
    system = out.setdefault("system", {})
    source = "n/a"
    if spec.kind in STORAGE_KINDS:
        array = "battery_array"
        elem = _bess(spec, uid, name, bus_uid)
    elif spec.kind in THERMAL_KINDS:
        array = "generator_array"
        elem = _thermal(spec, uid, name, bus_uid)
    else:
        array = "generator_array"
        elem, source = _renewable(
            GtoptCase(planning, case_dir), spec, uid, name, bus_uid
        )
    elem.update(spec.extra)
    used = {e.get("uid") for e in system.get(array, []) or [] if isinstance(e, dict)}
    if uid in used:
        raise DeriveCaseError(f"uid {uid} already used in {array}")
    system.setdefault(array, []).append(elem)
    spec.name = name
    return out, DerivedCase(
        json_path=Path(),
        spec=spec,
        uid=uid,
        bus_uid=bus_uid,
        bus_name=bus_name,
        element=array,
        profile_source=source,
    )


def _mirror(base_dir: Path, out_dir: Path, skip: set[str]) -> None:
    """Symlink every entry of ``base_dir`` into ``out_dir`` (not ``skip``)."""
    for entry in sorted(base_dir.iterdir()):
        if entry.name in skip:
            continue
        link = out_dir / entry.name
        if link.is_symlink() or link.exists():
            if link.is_symlink() and link.resolve() == entry.resolve():
                continue
            raise DeriveCaseError(f"{link} exists and is not the base entry")
        os.symlink(entry.resolve(), link)


def derive_case(
    base_json: str | Path,
    spec: UnitSpec,
    out_dir: str | Path,
    *,
    json_name: str | None = None,
) -> DerivedCase:
    """Write the derived case of ``base_json`` + ``spec`` into ``out_dir``.

    ``out_dir`` is created; it must not be inside the base case directory.
    Returns where the planning JSON was written.
    """
    base_json = Path(base_json).resolve()
    base_dir = base_json.parent
    out = Path(out_dir).resolve()
    if out == base_dir or base_dir in out.parents:
        raise DeriveCaseError("the derived case must be outside the base case dir")
    planning = _load(base_json)
    derived, info = add_unit(planning, base_dir, spec)
    out.mkdir(parents=True, exist_ok=True)
    # The derived JSON is written plain (a .json.zst base gives x.json).
    name = json_name or logical_json_path(base_json).name
    _mirror(base_dir, out, {base_json.name, name, SPEC_FILE})
    system = derived.setdefault("system", {})
    system["name"] = f"{system.get('name', base_json.stem)}+{info.spec.name}"
    json_path = out / name
    with json_path.open("w", encoding="utf-8") as fh:
        json.dump(derived, fh, indent=1)
        fh.write("\n")
    info.json_path = json_path
    write_spec(out / SPEC_FILE, info, base_json)
    logger.info("derived case %s (+%s at %s)", json_path, info.spec.name, info.bus_name)
    return info


def write_spec(path: Path, info: DerivedCase, base_json: Path) -> None:
    """Write the ``unit_spec.json`` sidecar of a derived case."""
    doc = {
        "base_json": base_json.name,
        "unit": asdict(info.spec),
        "uid": info.uid,
        "bus_uid": info.bus_uid,
        "bus_name": info.bus_name,
        "element": info.element,
        "profile_source": info.profile_source,
    }
    with path.open("w", encoding="utf-8") as fh:
        json.dump(doc, fh, indent=2)
        fh.write("\n")


def read_spec(case_dir: str | Path) -> dict[str, Any]:
    """Read the ``unit_spec.json`` sidecar of a derived case directory."""
    return _load(Path(case_dir) / SPEC_FILE)


def spec_from_dict(raw: dict[str, Any]) -> UnitSpec:
    """Build a :class:`UnitSpec` from a mapping (unknown keys -> ``extra``)."""
    names = {f.name for f in fields(UnitSpec)}
    known = {k: v for k, v in raw.items() if k in names and k != "extra"}
    extra = {k: v for k, v in raw.items() if k not in names}
    extra.update(raw.get("extra") or {})
    if "kind" not in known or "bus" not in known or "capacity" not in known:
        raise DeriveCaseError("a unit needs kind, bus and capacity")
    return UnitSpec(**known, extra=extra)


# ── candidate CSV ──────────────────────────────────────────────────────

#: Accepted column names (first match wins) of a candidate CSV.
_COLUMNS: dict[str, tuple[str, ...]] = {
    "bus": ("bus", "bus_uid", "bus_name"),
    "capacity": ("capacity", "power_mw", "capacity_mw", "pmax_mw", "power"),
    "energy": ("energy", "energy_mwh"),
    "kind": ("kind", "type", "unit_type"),
    "name": ("name", "unit_name"),
    "gcost": ("gcost", "vom"),
    "capex": ("capex", "capex_per_mw"),
    "energy_capex": ("energy_capex", "capex_per_mwh"),
    "fixed_om": ("fixed_om", "fom", "fixed_om_per_mw_year"),
    "efficiency": ("efficiency",),
    "life": ("life", "economic_life"),
    "wacc": ("wacc",),
}
_NUMERIC = (
    "capacity",
    "energy",
    "gcost",
    "capex",
    "energy_capex",
    "fixed_om",
    "efficiency",
    "life",
    "wacc",
)


def _cell(row: dict[str, str], key: str) -> str | None:
    for col in _COLUMNS[key]:
        val = row.get(col)
        if val is not None and val.strip() != "":
            return val.strip()
    return None


def _to_float(val: str, what: str, line: int) -> float:
    try:
        out = float(val)
    except ValueError as exc:
        raise DeriveCaseError(f"line {line}: {what} {val!r} is not a number") from exc
    if not math.isfinite(out):
        raise DeriveCaseError(f"line {line}: {what} must be finite")
    return out


def read_candidates_csv(
    path: str | Path, defaults: dict[str, Any] | None = None
) -> list[UnitSpec]:
    """Unit specs from a candidate CSV, one per row.

    Columns (aliases in parentheses): ``bus`` (``bus_uid``, ``bus_name``)
    and ``capacity`` (``power_mw``) are required; ``energy``
    (``energy_mwh``, required for a BESS), ``kind`` (``type``; default
    ``defaults["kind"]`` or ``bess``), ``name``, ``gcost``, ``capex``,
    ``energy_capex``, ``fixed_om``, ``efficiency``, ``life``, ``wacc`` are
    optional; ``defaults`` fills cells the CSV does not set.  A
    ``power_mw`` row with no ``energy`` takes ``defaults["duration_h"]``
    (hours) times the power when set.
    """
    base = dict(defaults or {})
    duration = base.pop("duration_h", None)
    out: list[UnitSpec] = []
    with Path(path).open(encoding="utf-8", newline="") as fh:
        reader = csv.DictReader(fh)
        for line, row in enumerate(reader, start=2):
            raw: dict[str, Any] = dict(base)
            raw.setdefault("kind", "bess")
            for key in _COLUMNS:
                val = _cell(row, key)
                if val is None:
                    continue
                raw[key] = _to_float(val, key, line) if key in _NUMERIC else val
            if "bus" not in raw or "capacity" not in raw:
                raise DeriveCaseError(f"line {line}: bus and capacity are required")
            if isinstance(raw["bus"], str) and raw["bus"].isdigit():
                raw["bus"] = int(raw["bus"])
            raw["kind"] = str(raw["kind"]).lower()
            if (
                raw["kind"] in STORAGE_KINDS
                and raw.get("energy") is None
                and duration is not None
            ):
                raw["energy"] = float(raw["capacity"]) * float(duration)
            spec = spec_from_dict(raw)
            spec.validate()
            out.append(spec)
    if not out:
        raise DeriveCaseError(f"{path}: no candidate rows")
    return out
