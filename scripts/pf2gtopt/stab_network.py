# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The gtopt-stability network case (``<name>.net.json``) of a DGS export.

gtopt-stability reads a reduced AC mirror of the gtopt planning
(``NetworkCase``: buses, pi branches with an off-nominal ratio at
``bus_a``, generators at their load-flow dispatch, P/Q demands), keyed
by the **same uids** as the planning and the ``*.dyn.json`` side-car.
Values are per unit on ``s_base`` [MVA] (impedances), MW / MVAr
(powers) and kV (voltage metadata):

* line / transformer: ``r = R[Ω]·S_base / kV²`` with the branch's ``kv``
  (the side its impedance is referred to), ``b = Q_charging[MVAr] /
  S_base``, ``tap`` / ``shift`` [deg] at ``bus_a`` (MATPOWER, as in the
  planning);
* bus shunts ``b_shunt`` = ``shunt_q`` [MVAr at 1 p.u., capacitive > 0];
* generators: ``pgen`` = PowerFactory ``pgini`` (the reference unit's is
  only the Newton guess), ``v_set`` when the unit controls voltage,
  else ``qgen`` (a PQ unit).  A synchronous machine (``ElmSym``) carries
  its status explicitly: ``active = true`` (``outserv = 0``; units out of
  service are not converted), so one online at 0 MW (a condenser, a
  reference unit whose P the load flow sets) is not taken for a unit
  left on by mistake (gtopt-stability rule ``status.online_zero_mw``).
  ``pgini`` is the **fallback** of a standalone stability run: the
  integrated path takes P from gtopt's dispatch (operating points,
  integration plan P0-4), so the case
  records one ``pgen_fallback`` repair saying the dispatch is
  PowerFactory's;
* negative loads (embedded generation) are generators here as in the
  planning, under the planning's ``inj_*`` uid (``pgen = -P``,
  ``qgen = -Q``): no uid exists only in this file;
* the network is the **repaired** one (:mod:`pf2gtopt.repairs`): the
  island, the references and the impedance floor are applied before
  the planning is written, so both see the same grid; the slack is the
  planning's reference bus.
"""

from __future__ import annotations

from dataclasses import dataclass, field
from typing import Any

from .gtopt_writer import UidMaps
from .network import Branch, Network


@dataclass
class StabNetwork:
    """The ``NetworkCase`` dict and what was left out of it."""

    case: dict[str, Any]
    generators: set[int] = field(default_factory=set)
    repairs: list[dict[str, Any]] = field(default_factory=list)

    def repair(
        self, element: str, uid: int | None, name: str, kind: str, detail: str = ""
    ) -> None:
        """Record one repair (a ``network_repair_array`` entry)."""
        rec: dict[str, Any] = {"element": element}
        if uid is not None:
            rec["uid"] = uid
        if name:
            rec["name"] = name
        rec["kind"] = kind
        if detail:
            rec["detail"] = detail
        self.repairs.append(rec)


def _pu(value_ohm: float, kv: float, s_base: float) -> float:
    if kv <= 0.0:
        raise ValueError("branch without a voltage level: cannot make per unit")
    return value_ohm * s_base / (kv * kv)


def build_stab_network(
    net: Network,
    maps: UidMaps,
    name: str,
    s_base: float = 100.0,
    repairs: list[dict[str, Any]] | None = None,
) -> StabNetwork:
    """The ``NetworkCase`` (after :func:`build_planning` set the uids).

    ``repairs`` are the :mod:`pf2gtopt.repairs` records of ``net``.
    """
    out = StabNetwork(case={}, repairs=list(repairs or []))
    buses: list[dict[str, Any]] = []
    for key, bus in net.buses.items():
        uid = maps.bus[key]
        item: dict[str, Any] = {"uid": uid, "name": maps.names[("bus", uid)]}
        if bus.reference:
            item["type"] = "slack"
        if bus.kv > 0.0:
            item["voltage"] = bus.kv
        if abs(bus.shunt_q) > 1e-9:
            item["b_shunt"] = bus.shunt_q
        buses.append(item)
    lines = [_branch(br, maps, s_base) for br in net.branches]
    gens: list[dict[str, Any]] = []
    for unit in net.units:
        gen_uid = maps.generator[(unit.pf_class, unit.pf_id)]
        item = {
            "uid": gen_uid,
            "name": maps.names[("generator", gen_uid)],
        }
        if unit.kind == "sync":
            item["active"] = True  # in service (outserv = 0), spinning
        item["bus"] = maps.bus[unit.bus]
        item["pgen"] = unit.p0
        if unit.vset is not None:
            item["v_set"] = unit.vset
        else:
            item["qgen"] = unit.q0
        gens.append(item)
    if gens:
        out.repair(
            "case",
            None,
            name,
            "pgen_fallback",
            f"pgen of {len(gens)} units = PowerFactory pgini (no gtopt "
            "operating point given)",
        )
    demands: list[dict[str, Any]] = []
    for load in net.loads:
        if load.p < 0.0:  # embedded generation: the planning's inj_* unit
            gen_uid = maps.generator[(load.pf_class, load.pf_id)]
            gens.append(
                {
                    "uid": gen_uid,
                    "name": maps.names[("generator", gen_uid)],
                    "bus": maps.bus[load.bus],
                    "pgen": -load.p,
                    "qgen": -load.q,
                }
            )
            continue
        demands.append(
            {
                "uid": load.uid,
                "name": maps.names[("demand", load.uid)],
                "bus": maps.bus[load.bus],
                "p": load.p,
                "q": load.q,
            }
        )
    out.case = {
        "options": {"name": name, "s_base": s_base, "f_base": net.frequency_hz},
        "bus_array": buses,
        "line_array": lines,
        "generator_array": gens,
        "demand_array": demands,
    }
    out.generators = {g["uid"] for g in gens}
    return out


def _branch(br: Branch, maps: UidMaps, s_base: float) -> dict[str, Any]:
    """One ``line_array`` record (per unit on ``s_base``)."""
    item: dict[str, Any] = {
        "uid": br.uid,
        "name": maps.names[("line", br.uid)],
        "bus_a": maps.bus[br.bus_a],
        "bus_b": maps.bus[br.bus_b],
        "r": _pu(br.r_ohm, br.kv, s_base),
        "x": _pu(br.x_ohm, br.kv, s_base),
    }
    if br.charging_mvar > 1e-9:
        item["b"] = br.charging_mvar / s_base
    if abs(br.tap_ratio - 1.0) > 1e-12:
        item["tap"] = br.tap_ratio
    if abs(br.phase_shift_deg) > 1e-12:
        item["shift"] = br.phase_shift_deg
    return item
