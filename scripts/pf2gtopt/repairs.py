# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network repairs shared by the gtopt planning and the stability case.

gtopt and gtopt-stability must see **one** network (integration plan
D3, issue #957): a repair applied to the stability case only would make
gtopt optimise one grid and the simulator integrate another.  So the
repairs run on the extracted :class:`~pf2gtopt.network.Network`
*before* either output is written, and both writers read the repaired
network.  Every repair is an explicit option and is recorded per element
(the side-car ``network_repair_array``, ``pf2gtopt_stab_repairs.csv``,
the report, and the ``description`` of the repaired planning element):

* ``island`` (``--stab-island``): ``main`` keeps the energised island
  with the most buses (gtopt-stability simulates one AC island) and
  drops every other bus, branch, unit and load from **both** outputs;
  ``all`` keeps everything;
* one reference per kept island: the PowerFactory reference of highest
  voltage stays (``reference_theta`` in the planning, the slack of the
  stability case), the others are demoted (``reference_demoted``); an
  island without one gets the bus of its largest unit
  (``reference_added``);
* ``z_min`` / ``z_min_tap`` (``--stab-z-min`` / ``--stab-z-min-tap``,
  p.u. on ``s_base``): a branch with a smaller ``|z|`` gets ``r = 0``,
  ``x = z_min`` (converted to ohm at the branch's kV for the planning);
  0 disables it.
"""

from __future__ import annotations

from collections import Counter
from dataclasses import dataclass, field
from typing import Any

from .network import Branch, Network
from .topology import islands


@dataclass(frozen=True)
class RepairOptions:
    """Which repairs to apply."""

    island: str = "main"  # main | all
    z_min: float = 1e-4
    z_min_tap: float = 1e-3
    s_base: float = 100.0


@dataclass
class Repair:
    """One repaired element (``uid`` resolved once the planning is built)."""

    element: str  # bus | line | generator | demand
    kind: str
    name: str
    detail: str = ""
    obj: Any = None  # the kept Bus / Branch (its planning uid), else None

    def record(self) -> dict[str, Any]:
        """The ``network_repair_array`` entry."""
        rec: dict[str, Any] = {"element": self.element}
        uid = getattr(self.obj, "uid", 0)
        if uid:
            rec["uid"] = uid
        if self.name:
            rec["name"] = self.name
        rec["kind"] = self.kind
        if self.detail:
            rec["detail"] = self.detail
        return rec


@dataclass
class RepairResult:
    """The repairs applied and their counts per kind."""

    repairs: list[Repair] = field(default_factory=list)
    counts: Counter[str] = field(default_factory=Counter)

    def add(self, rep: Repair) -> None:
        """Record one repair."""
        self.repairs.append(rep)
        self.counts[f"{rep.element} {rep.kind}"] += 1

    def records(self) -> list[dict[str, Any]]:
        """``network_repair_array`` entries (planning uids filled in)."""
        return [r.record() for r in self.repairs]

    def descriptions(self) -> dict[int, str]:
        """``id(obj)`` -> planning ``description`` text of kept elements."""
        out: dict[int, list[str]] = {}
        for r in self.repairs:
            if r.obj is not None:
                text = f"repair {r.kind}" + (f": {r.detail}" if r.detail else "")
                out.setdefault(id(r.obj), []).append(text)
        return {k: "; ".join(v) for k, v in out.items()}


def main_island(net: Network) -> set[str]:
    """Bus keys of the energised island with the most buses."""
    comp = islands(set(net.buses), [(br.bus_a, br.bus_b) for br in net.branches])
    energised = {comp[u.bus] for u in net.units if u.bus in comp}
    sizes = Counter(c for c in comp.values() if c in energised)
    if not sizes:
        sizes = Counter(comp.values())
    best = max(sizes, key=lambda c: (sizes[c], c))
    return {b for b, c in comp.items() if c == best}


def _drop_outside(net: Network, keep: set[str], res: RepairResult) -> None:
    for key in [k for k in net.buses if k not in keep]:
        res.add(Repair("bus", "outside_island", net.buses.pop(key).name))
    kept_br = []
    for br in net.branches:
        if br.bus_a in keep and br.bus_b in keep:
            kept_br.append(br)
        else:
            res.add(Repair("line", "outside_island", br.name, br.pf_class))
    net.branches[:] = kept_br
    kept_u = []
    for u in net.units:
        if u.bus in keep:
            kept_u.append(u)
        else:
            res.add(Repair("generator", "outside_island", u.name, u.pf_class))
    net.units[:] = kept_u
    kept_l = []
    for ld in net.loads:
        if ld.bus in keep:
            kept_l.append(ld)
        else:
            res.add(Repair("demand", "outside_island", ld.name, ld.pf_class))
    net.loads[:] = kept_l


def _one_reference(net: Network, res: RepairResult) -> None:
    """One reference bus per island (and its reference unit)."""
    comp = islands(set(net.buses), [(br.bus_a, br.bus_b) for br in net.branches])
    for c in sorted(set(comp.values())):
        members = [k for k, ci in comp.items() if ci == c]
        refs = [k for k in members if net.buses[k].reference]
        units = [u for u in net.units if comp.get(u.bus) == c]
        if refs:
            chosen = max(refs, key=lambda k: (net.buses[k].kv, k))
        elif units:
            chosen = max(units, key=lambda u: (u.p0, u.name)).bus
            net.buses[chosen].reference = True
            res.add(
                Repair(
                    "bus",
                    "reference_added",
                    net.buses[chosen].name,
                    "island without a reference: bus of its largest unit",
                    net.buses[chosen],
                )
            )
        else:
            continue
        for k in refs:
            if k != chosen:
                net.buses[k].reference = False
                res.add(
                    Repair(
                        "bus",
                        "reference_demoted",
                        net.buses[k].name,
                        f"one reference per island (kept {net.buses[chosen].name})",
                        net.buses[k],
                    )
                )
        ref_units = [u for u in units if u.bus == chosen]
        if ref_units and not any(u.reference for u in ref_units):
            max(ref_units, key=lambda u: (u.p0, u.name)).reference = True
        for u in units:
            if u.reference and u.bus != chosen:
                u.reference = False


def _z_floor(br: Branch, opt: RepairOptions, res: RepairResult) -> None:
    if br.kv <= 0.0:
        return
    zb = br.kv * br.kv / opt.s_base
    tapped = abs(br.tap_ratio - 1.0) > 1e-12 or abs(br.phase_shift_deg) > 1e-12
    floor = opt.z_min_tap if tapped else opt.z_min
    z = abs(complex(br.r_ohm, br.x_ohm)) / zb
    if floor <= 0.0 or z >= floor:
        return
    detail = (
        f"|z| {z:.3g} p.u. (r {br.r_ohm:.6g}, x {br.x_ohm:.6g} ohm) -> "
        f"x {floor:g} p.u. = {floor * zb:.6g} ohm at {br.kv:g} kV, "
        f"s_base {opt.s_base:g} MVA"
        + (f" (tap {br.tap_ratio:.4g}, shift {br.phase_shift_deg:g})" if tapped else "")
    )
    br.r_ohm, br.x_ohm = 0.0, floor * zb
    res.add(Repair("line", "z_floor", br.name, detail, br))


def repair_network(net: Network, opt: RepairOptions) -> RepairResult:
    """Apply the repairs to ``net`` in place (before any writer runs)."""
    if opt.island not in ("main", "all"):
        raise ValueError(f"island '{opt.island}': expected main or all")
    res = RepairResult()
    if opt.island == "main" and net.buses:
        _drop_outside(net, main_island(net), res)
    _one_reference(net, res)
    for br in net.branches:
        if br.note.startswith("line-data: "):
            res.add(
                Repair("line", "line_data", br.name, br.note[len("line-data: ") :], br)
            )
        elif br.note.startswith("tie"):
            res.add(
                Repair(
                    "line",
                    "missing_impedance_tie",
                    br.name,
                    "--missing-impedance tie",
                    br,
                )
            )
        _z_floor(br, opt, res)
    return res
