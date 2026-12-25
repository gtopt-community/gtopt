# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Phase-decoupled split of a feeder for gtopt's single-phase LinDistFlow.

gtopt's LinDistFlow is single-phase-equivalent (one squared voltage per
bus).  An unbalanced low-voltage feeder -- single-phase loads spread on
the three phases -- is badly served by the balanced equivalent of
:mod:`opendss2gtopt.network`: it spreads every single-phase load over
three phases and so under-states the drop on the loaded phase about
threefold.  :func:`split_phases` instead writes **one network per
phase**: every bus below the source voltage becomes ``<bus>_a``,
``<bus>_b``, ``<bus>_c``, every line one branch per phase conductor and
every load sits on its own phase.

Each phase branch carries ``3 x Z`` ohm at the line-to-line base
voltage, so the LinDistFlow drop ``2 (3R) P_ph / V_LL^2 = 2 R P_ph /
V_ph^2`` is the per-phase one and the squared voltage of ``<bus>_a``
is the phase-to-neutral voltage of phase A in p.u.  ``Z`` is the
phase's self impedance (``impedance = "self"``, the default:
``Zs = (2 Z1 + Z0) / 3`` for a sequence line code, exact for a
current returning through the neutral) or ``Z1`` (``"pos-seq"``, exact
for balanced currents).  Transformers and other branches without a
phase matrix use ``3 x`` their positive-sequence ohm.

With ``coupled=True`` (``--phase-model coupled``) each phase branch of
a line with a phase matrix also carries its row of ``Z_abc``: the
``ldf_phase`` label and, per other phase conductor of the section, the
mutual ohm ``3 x Z_ph,other`` (same base as the self term).  gtopt's
three-phase LinDistFlow (``model_options.ldf_phase_model = "coupled"``)
adds those terms to the drop rows, so the neutral-shift voltage rise on
the lightly loaded phases is modelled (``Zm (I_b + I_c)`` in the drop of
phase A); without it (``per-phase``) the phases are decoupled.
Transformers and switches stay uncoupled.  Buses at the source voltage
(the MV side, ahead of the delta-wye substation transformer) stay
balanced and carry the total of the three phases.
"""

from __future__ import annotations

import copy
import math
from dataclasses import replace

import numpy as np

from .network import NetBus, NetInjection, Network

PHASES = ("a", "b", "c")
IMPEDANCES = ("self", "pos-seq")


def phase_bus(bus: str, node: int) -> str:
    """Name of the phase copy of *bus* for node 1/2/3."""
    return f"{bus}_{PHASES[node - 1]}"


def _split_set(net: Network) -> set[str]:
    """Buses below the source base voltage (they get one copy per phase)."""
    src_kv = net.buses[net.source_bus].kv if net.source_bus in net.buses else 0.0
    return {
        name
        for name, bus in net.buses.items()
        if name != net.source_bus and (src_kv <= 0.0 or bus.kv < src_kv - 1e-9)
    }


def _line_mutuals(net: Network) -> dict[str, dict[int, dict[int, complex]]]:
    """line name -> {node: {other node: mutual ohm}} from the phase matrices."""
    out: dict[str, dict[int, dict[int, complex]]] = {}
    for pd in net.phase_data.get("lines", []):
        z = np.asarray(pd["r_ohm"], dtype=float) + 1j * np.asarray(
            pd["x_ohm"], dtype=float
        )
        n = z.shape[0]
        nodes = [int(k) for k in pd["nodes1"]][:n]
        out[pd["name"]] = {
            ki: {kj: complex(z[i, j]) for j, kj in enumerate(nodes) if j != i}
            for i, ki in enumerate(nodes)
        }
    return out


def _line_phase_z(net: Network, impedance: str) -> dict[str, dict[int, complex]]:
    """line name -> {node: per-phase ohm} from the phase matrices."""
    out: dict[str, dict[int, complex]] = {}
    for pd in net.phase_data.get("lines", []):
        z = np.asarray(pd["r_ohm"], dtype=float) + 1j * np.asarray(
            pd["x_ohm"], dtype=float
        )
        n = z.shape[0]
        nodes = [int(k) for k in pd["nodes1"]][:n]
        if impedance == "pos-seq" and n > 1:
            zs = np.mean(np.diag(z))
            zm = (np.sum(z) - np.trace(z)) / (n * n - n)
            per = [complex(zs - zm)] * n
        else:
            per = [complex(z[i, i]) for i in range(n)]
        out[pd["name"]] = dict(zip(nodes, per, strict=False))
    return out


def _phases_of(net: Network, bus: str) -> list[int]:
    ph = sorted(k for k in net.buses[bus].phases if k in (1, 2, 3))
    return ph or [1, 2, 3]


def split_phases(
    net: Network, *, impedance: str = "self", coupled: bool = False
) -> Network:
    """The per-phase copy of *net* (see the module docstring)."""
    if impedance not in IMPEDANCES:
        raise ValueError(f"unknown impedance '{impedance}' (expected {IMPEDANCES})")
    if coupled and impedance != "self":
        raise ValueError(
            "coupled phases need the self impedance (pos-seq already folds "
            "the mutual coupling in)"
        )
    mutual = _line_mutuals(net) if coupled else {}
    split = _split_set(net)
    out = Network(
        name=net.name,
        source_bus=net.source_bus,
        source_pu=net.source_pu,
        source_kv=net.source_kv,
        source_r=net.source_r,
        source_x=net.source_x,
        freq=net.freq,
        loadshapes=dict(net.loadshapes),
        phase_data=copy.deepcopy(net.phase_data),
        warnings=list(net.warnings),
    )
    for name, bus in net.buses.items():
        if name in split:
            for k in _phases_of(net, name):
                pname = phase_bus(name, k)
                out.buses[pname] = NetBus(pname, kv=bus.kv, phases={k})
        else:
            out.buses[name] = NetBus(name, kv=bus.kv, phases=set(bus.phases))
    line_z = _line_phase_z(net, impedance)
    for br in net.branches:
        a_split, b_split = br.bus_a in split, br.bus_b in split
        if not a_split and not b_split:
            out.branches.append(replace(br, members=list(br.members)))
            continue
        side = br.bus_b if b_split else br.bus_a
        nodes = sorted(line_z.get(br.name, {}).keys()) or _phases_of(net, side)
        for k in nodes:
            zk = line_z.get(br.name, {}).get(k)
            if zk is None:  # transformer / switch: positive sequence
                # balanced ohm = Z1 x 3/n (phase-count scaling): 3 Z1 per phase
                r, x = br.r * br.nphases, br.x * br.nphases
            else:
                r, x = 3.0 * zk.real, 3.0 * zk.imag
            n = max(1, len(nodes))
            others = mutual.get(br.name, {}).get(k, {}) if zk is not None else {}
            out.branches.append(
                replace(
                    br,
                    name=f"{br.name}_{PHASES[k - 1]}",
                    phase=PHASES[k - 1] if others else None,
                    mutuals=[
                        (f"{br.name}_{PHASES[j - 1]}", 3.0 * zm.real, 3.0 * zm.imag)
                        for j, zm in sorted(others.items())
                        if j in nodes and j in (1, 2, 3)
                    ],
                    bus_a=phase_bus(br.bus_a, k) if a_split else br.bus_a,
                    bus_b=phase_bus(br.bus_b, k) if b_split else br.bus_b,
                    r=float(r),
                    x=float(x),
                    nphases=1,
                    rating_mva=None if br.rating_mva is None else br.rating_mva / n,
                    emerg_mva=None if br.emerg_mva is None else br.emerg_mva / n,
                    charging_mvar=br.charging_mvar / n,
                    members=list(br.members),
                )
            )
    load_nodes = {pd["name"]: pd["nodes"] for pd in net.phase_data.get("loads", [])}
    out.loads = _split_injections(net, net.loads, split, load_nodes)
    out.generators = _split_injections(net, net.generators, split, {})
    out.storages = _split_injections(net, net.storages, split, {})
    out.capacitors = _split_injections(net, net.capacitors, split, {})
    return out


def _split_injections(
    net: Network,
    items: list[NetInjection],
    split: set[str],
    nodes_of: dict[str, list[int]],
) -> list[NetInjection]:
    """Injections on split buses go to their phase(s), shared equally."""
    out: list[NetInjection] = []
    for inj in items:
        if inj.bus not in split:
            out.append(replace(inj, extra=dict(inj.extra)))
            continue
        nodes = [k for k in nodes_of.get(inj.name, []) if k in (1, 2, 3)]
        if not nodes:
            nodes = _phases_of(net, inj.bus)[: max(1, inj.nphases)]
        share = 1.0 / len(nodes)
        for k in nodes:
            extra = dict(inj.extra)
            for key in ("kwh", "pmpp", "qmin", "qmax"):
                if key in extra:
                    extra[key] = extra[key] * share
            if "steps" in extra:
                extra["steps"] = [q * share for q in extra["steps"]]
            if (
                "kv" in extra
                and inj.nphases > 1
                and not str(extra.get("conn", "wye")).startswith("d")
            ):
                # a wye bank's phase unit is rated at the phase voltage:
                # keep the line-to-line rating and finalize_capacitor_ratings
                # would refer it to kV/sqrt(3) a second time (Q / 3)
                extra["kv"] = extra["kv"] / math.sqrt(3.0)
            out.append(
                replace(
                    inj,
                    name=inj.name if len(nodes) == 1 else f"{inj.name}_{PHASES[k - 1]}",
                    bus=phase_bus(inj.bus, k),
                    p_mw=inj.p_mw * share,
                    q_mvar=inj.q_mvar * share,
                    nphases=1,
                    extra=extra,
                )
            )
    return out
