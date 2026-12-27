# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Attach prosumer bundles (rooftop PV, EVs, home / C&I batteries, gensets)
to the buses of a gtopt distribution case.

Recipes (see ``docs/methods/distribution-expansion.md``, "Prosumers"):

* **Prosumer bus.**  With an export or import limit the adopters of a bus
  sit behind a zero-impedance tie ``<bus> → <bus>_pros`` with
  ``tmax_ab`` = import limit and ``tmax_ba`` = export limit (one signed
  lossless flow: no phantom export).  Their share of the bus load moves to
  the prosumer bus.  Without limits everything stays at the grid bus.
* **Rooftop PV** = one aggregated ``Generator`` (``capacity`` = adopters ×
  kW, exogenous) + ``GeneratorProfile`` (e.g. Explorador Solar GLB / 1000
  × performance ratio); curtailment is the profile spillover, priced at
  ``scost``.  Optional inverter fields (``q_capability_pu``,
  ``s_rating_pu``, ``volt_var``).
* **EV cohorts**: ``uncontrolled`` = Demand with the plug-in charging
  profile; ``managed`` = flexible Demand (``lmax`` = plugged × charger,
  ``sink_price: 0``, so idle chargers are not unserved load; ``emin`` =
  daily energy, ``emin_period: day``); ``v2g`` =
  Battery with availability-limited charge / discharge, the driving
  energy as ``offtake`` and the departure state of charge as a per-block
  ``soft_emin``.
* **Batteries**: residential default = ``self_consumption`` (BT1 net
  billing gives no operating signal), passed as a fixed schedule;
  ``optimal`` = native Battery (DSO / VPP policy scenario).  C&I and
  clientes libres: :func:`attach_ci` simulates the customer's tariff rule
  (:mod:`opendss2gtopt.der_schedule`) and passes the fixed schedule.
* **Gensets**: a fixed schedule from the customer simulation, or
  :func:`attach_backup_genset` — a reliability resource available only in
  outage blocks (it reduces ENS; fuel cost and emission factor priced).

Rule modes are never LP bounds: they are simulated per customer and
enter as a forced charge ``Demand`` + discharge ``Generator`` with
``pmin = pmax`` (:func:`fixed_schedule_elements`).
"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from typing import Any

import numpy as np
import numpy.typing as npt

from opendss2gtopt import der_schedule as ds

#: a numeric series: a list, tuple or 1-D numpy array
Series = Sequence[float] | npt.NDArray[np.floating[Any]]

EV_MODES = ("uncontrolled", "managed", "v2g")
BATTERY_MODES = ("none", "self_consumption", "optimal")
CI_MODES = ("none", "peak_shave", "optimal")


def _next_uid(arr: list[dict[str, Any]]) -> int:
    return max((int(e.get("uid", 0)) for e in arr), default=0) + 1


def _r(v: float) -> float:
    return round(float(v), 9)


def _row(planning: dict[str, Any], v: Series) -> list[list[float]]:
    """A per-block series as an STB ``[stage][block]`` schedule, split by
    the case's stages (one inner list per stage)."""
    vals = [_r(x) for x in v]
    stages = planning.get("simulation", {}).get("stage_array") or []
    if len(stages) <= 1:
        return [vals]
    return [
        vals[int(st["first_block"]) : int(st["first_block"]) + int(st["count_block"])]
        for st in stages
    ]


def _stage_values(
    planning: dict[str, Any], fac: np.ndarray, value: float
) -> float | list[float]:
    """``value`` per stage scaled by the stage's adoption (scalar if flat)."""
    if bool(np.all(fac == fac[0])):
        return _r(value * float(fac[0]))
    stages = planning["simulation"]["stage_array"]
    return [_r(value * float(fac[int(st["first_block"])])) for st in stages]


def _stage_factor(
    planning: dict[str, Any], scale: Sequence[float] | None
) -> np.ndarray:
    """Per-block multiplier from a per-stage adoption scale (1 when unset)."""
    n = _nblocks(planning)
    fac = np.ones(n)
    if scale is None:
        return fac
    stages = planning["simulation"]["stage_array"]
    if len(scale) != len(stages):
        raise ValueError(
            f"stage_scale has {len(scale)} values, case has {len(stages)} stages"
        )
    for st, g in zip(stages, scale, strict=True):
        a = int(st["first_block"])
        fac[a : a + int(st["count_block"])] = float(g)
    return fac


def _nblocks(planning: dict[str, Any]) -> int:
    return len(planning["simulation"]["block_array"])


def _lmax_series(dem: dict[str, Any], n: int) -> np.ndarray:
    lm = dem.get("lmax", 0.0)
    if isinstance(lm, list):
        if lm and isinstance(lm[0], list):  # [stage][block]: all stages
            flat = np.asarray([x for row in lm for x in row], float)
        else:
            flat = np.asarray(lm, float)
        return np.resize(flat, n)
    return np.full(n, float(lm))


def customers_per_bus(
    planning: dict[str, Any], kw_per_customer: float = 2.0
) -> dict[str, int]:
    """Customers per load bus from the peak demand (``kw_per_customer``
    of coincident peak per customer)."""
    n = _nblocks(planning)
    out: dict[str, int] = {}
    for d in planning["system"].get("demand_array", []):
        peak = float(_lmax_series(d, n).max())
        out[str(d["bus"])] = out.get(str(d["bus"]), 0) + max(
            1, int(round(1000.0 * peak / kw_per_customer))
        )
    return out


def allocate(
    customers: Mapping[str, int],
    share: float,
    *,
    cluster: float | None = None,
    seed: int = 0,
) -> dict[str, int]:
    """Adopters per bus: ``share`` of all customers.

    Uniform (default): the same share at every bus.  ``cluster`` ∈ (0, 1]:
    the adopters fill a random ``cluster`` fraction of the buses first
    (seeded), as neighbourhood adoption does — the same total, more
    concentrated, a harder case for the feeder.
    """
    if not 0.0 <= share <= 1.0:
        raise ValueError("adoption share must be in [0, 1]")
    buses = sorted(customers)
    if cluster is None:
        return {b: int(round(share * customers[b])) for b in buses}
    if not 0.0 < cluster <= 1.0:
        raise ValueError("cluster must be in (0, 1]")
    rng = np.random.default_rng(seed)
    order = list(rng.permutation(buses))
    total = int(round(share * sum(customers.values())))
    out = dict.fromkeys(buses, 0)
    k = max(1, int(round(cluster * len(buses))))
    pool = order[:k] + order[k:]
    for b in pool:
        take = min(total, customers[b])
        out[b] = take
        total -= take
        if total <= 0:
            break
    return out


@dataclass(frozen=True)
class EvCohort:
    """An EV cohort per adopting customer [kWh/day, kW, hours]."""

    kwh_per_day: float = 8.0
    charger_kw: float = 7.0
    arrival: int = 18
    departure: int = 7
    mode: str = "uncontrolled"
    battery_kwh: float = 50.0  # v2g only
    departure_soc: float = 0.8  # v2g only

    def __post_init__(self) -> None:
        if self.mode not in EV_MODES:
            raise ValueError(f"unknown EV mode '{self.mode}'")

    def plugged(self, hour: int) -> bool:
        """True while the car is at home."""
        if self.arrival > self.departure:
            return hour >= self.arrival or hour < self.departure
        return self.arrival <= hour < self.departure

    def uncontrolled_kw(self, n: int) -> np.ndarray:
        """Per-car charging [kW]: full power from arrival until done."""
        out = np.zeros(n)
        for d0 in range(0, n, 24):
            left = self.kwh_per_day
            for k in range(24):
                h = (self.arrival + k) % 24  # a cyclic representative day
                t = d0 + h
                if left <= 0.0 or not self.plugged(h) or t >= n:
                    continue
                p = min(self.charger_kw, left)
                out[t] += p
                left -= p
        return out


@dataclass(frozen=True)
class Adoption:  # pylint: disable=too-many-instance-attributes
    """A residential adoption scenario (shares of customers)."""

    pv_share: float = 0.0
    pv_kw: float = 3.0
    ev_share: float = 0.0
    ev: EvCohort = EvCohort()
    bat_share: float = 0.0
    bat_kwh: float = 10.0
    bat_kw: float = 5.0
    bat_mode: str = "self_consumption"
    export_limit_kw: float | None = None  # per adopter
    import_limit_kw: float | None = None  # per adopter
    cluster: float | None = None
    seed: int = 0
    pv_scost: float = 0.0  # curtailment cost [$/MWh]
    inverter: Mapping[str, Any] = field(default_factory=dict)
    #: per-stage fraction of the adopters in place (adoption path over the
    #: years of a multi-stage case; unset = all adopters in every stage)
    stage_scale: tuple[float, ...] | None = None

    def __post_init__(self) -> None:
        if self.bat_mode not in BATTERY_MODES:
            raise ValueError(f"unknown battery mode '{self.bat_mode}'")


def fixed_schedule_elements(
    planning: dict[str, Any],
    name: str,
    bus: str,
    charge_mw: Series,
    discharge_mw: Series,
) -> None:
    """A customer-simulated battery / genset as fixed injections: a
    forced ``Demand`` (charge) and a ``Generator`` with ``pmin = pmax``
    (discharge)."""
    sysd = planning["system"]
    gens = sysd.setdefault("generator_array", [])
    dems = sysd.setdefault("demand_array", [])
    if any(v > 0.0 for v in discharge_mw):
        gens.append(
            {
                "uid": _next_uid(gens),
                "name": f"{name}_dis",
                "bus": bus,
                "type": "fixed_schedule",
                "capacity": _r(max(discharge_mw)),
                "pmin": _row(planning, discharge_mw),
                "pmax": _row(planning, discharge_mw),
            }
        )
    if any(v > 0.0 for v in charge_mw):
        dems.append(
            {
                "uid": _next_uid(dems),
                "name": f"{name}_chg",
                "bus": bus,
                "type": "fixed_schedule",
                "forced": True,
                "lmax": _row(planning, charge_mw),
            }
        )


def _prosumer_bus(
    planning: dict[str, Any],
    bus: str,
    import_mw: float | None,
    export_mw: float | None,
    fac: np.ndarray | None = None,
) -> str:
    """Create ``<bus>_pros`` and its zero-impedance tie (once)."""
    sysd = planning["system"]
    pname = f"{bus}_pros"
    buses = sysd["bus_array"]
    if any(b["name"] == pname for b in buses):
        return pname
    grid = next(b for b in buses if b["name"] == bus)
    pb: dict[str, Any] = {"uid": _next_uid(buses), "name": pname}
    for key in ("voltage", "vmin_pu", "vmax_pu"):
        if key in grid:
            pb[key] = grid[key]
    buses.append(pb)
    lines = sysd["line_array"]
    tie: dict[str, Any] = {
        "uid": _next_uid(lines),
        "name": f"{bus}_tie",
        "type": "prosumer_tie",
        "bus_a": bus,
        "bus_b": pname,
        "resistance": 0.0,
        "reactance": 0.0,
    }
    if "voltage" in grid:
        tie["voltage"] = grid["voltage"]
    big = 1e4
    for key, lim in (("tmax_ab", import_mw), ("tmax_ba", export_mw)):
        if lim is None:
            tie[key] = big
        elif fac is None or bool(np.all(fac == 1.0)):
            tie[key] = _r(lim)
        else:  # adopters per stage: the limit grows with them
            tie[key] = _row(planning, lim * fac)
    lines.append(tie)
    return pname


def _move_load_share(
    planning: dict[str, Any], bus: str, pbus: str, frac: float | np.ndarray
) -> np.ndarray:
    """Move ``frac`` of the demands at ``bus`` to ``pbus``; return the
    moved load [MW] per block."""
    n = _nblocks(planning)
    dems = planning["system"]["demand_array"]
    moved = np.zeros(n)
    for d in [d for d in dems if str(d["bus"]) == bus]:
        lm = _lmax_series(d, n)
        d["lmax"] = _row(planning, lm * (1.0 - frac))
        part = lm * frac
        moved += part
        new = {k: v for k, v in d.items() if k not in ("uid", "name", "bus", "lmax")}
        new.update(
            {
                "uid": _next_uid(dems),
                "name": f"{d['name']}_pros",
                "bus": pbus,
                "lmax": _row(planning, part),
            }
        )
        dems.append(new)
    return moved


def attach_prosumers(  # pylint: disable=too-many-locals,too-many-branches,too-many-statements
    planning: dict[str, Any],
    adoption: Adoption,
    pv_profile: Series,
    *,
    customers: Mapping[str, int] | None = None,
) -> dict[str, Any]:
    """Attach the residential bundles of ``adoption`` to every load bus.

    ``pv_profile`` is the per-kW PV output [p.u.] per block.  Customer
    counts default to :func:`customers_per_bus`.  Returns a summary dict
    (adopters per bus and totals); modifies ``planning`` in place.
    """
    n = _nblocks(planning)
    fac = _stage_factor(planning, adoption.stage_scale)
    pv = np.resize(np.asarray(pv_profile, dtype=float), n)
    cust = dict(customers or customers_per_bus(planning))
    sysd = planning["system"]
    gens = sysd.setdefault("generator_array", [])
    gprof = sysd.setdefault("generator_profile_array", [])
    dems = sysd.setdefault("demand_array", [])
    pv_n = allocate(
        cust, adoption.pv_share, cluster=adoption.cluster, seed=adoption.seed
    )
    ev_n = allocate(
        cust, adoption.ev_share, cluster=adoption.cluster, seed=adoption.seed + 1
    )
    bat_n = allocate(
        cust, adoption.bat_share, cluster=adoption.cluster, seed=adoption.seed
    )
    hours = [h % 24 for h in range(n)]
    summary: dict[str, Any] = {"pv_mw": 0.0, "ev": 0, "bat_mwh": 0.0, "buses": {}}
    for bus in sorted(cust):
        npv, nev, nbat = pv_n[bus], ev_n[bus], bat_n[bus]
        if npv + nev + nbat == 0:
            continue
        summary["buses"][bus] = {"pv": npv, "ev": nev, "bat": nbat}
        site = bus
        adopters = max(npv, nbat)
        if adopters and (
            adoption.export_limit_kw is not None or adoption.import_limit_kw is not None
        ):
            exp_mw = (
                None
                if adoption.export_limit_kw is None
                else adopters * adoption.export_limit_kw / 1000.0
            )
            imp_mw = (
                None
                if adoption.import_limit_kw is None
                else adopters * adoption.import_limit_kw / 1000.0
            )
            site = _prosumer_bus(planning, bus, imp_mw, exp_mw, fac)
            _move_load_share(planning, bus, site, fac * adopters / max(cust[bus], 1))
        if npv:
            cap = npv * adoption.pv_kw / 1000.0
            g: dict[str, Any] = {
                "uid": _next_uid(gens),
                "name": f"pv_{bus}",
                "bus": site,
                "type": "pv",
                "gcost": 0.0,
                "capacity": _r(cap),
                "pmax": _r(cap),
            }
            g.update(adoption.inverter)
            gens.append(g)
            prof: dict[str, Any] = {
                "uid": _next_uid(gprof),
                "name": f"pv_{bus}_profile",
                "generator": g["name"],
                "profile": [_row(planning, pv * fac)],
            }
            if adoption.pv_scost:
                prof["scost"] = adoption.pv_scost
            gprof.append(prof)
            summary["pv_mw"] += cap
        if nev:
            _attach_ev(planning, bus, nev, adoption.ev, hours, fac)
            summary["ev"] += nev
        if nbat and adoption.bat_mode != "none":
            summary["bat_mwh"] += nbat * adoption.bat_kwh / 1000.0
            if adoption.bat_mode == "optimal":
                bats = sysd.setdefault("battery_array", [])
                e_mwh = nbat * adoption.bat_kwh / 1000.0
                p_mw = nbat * adoption.bat_kw / 1000.0
                e_lo = e_mwh * float(fac.min())
                bats.append(
                    {
                        "uid": _next_uid(bats),
                        "name": f"bess_{bus}",
                        "bus": site,
                        "type": "home_battery",
                        "emax": (
                            _r(e_mwh)
                            if adoption.stage_scale is None
                            else _row(planning, e_mwh * fac)
                        ),
                        "capacity": _r(e_mwh),
                        "eini": _r(0.5 * e_lo),
                        "efin": _r(0.5 * e_lo),
                        "pmax_charge": (
                            _r(p_mw)
                            if adoption.stage_scale is None
                            else _row(planning, p_mw * fac)
                        ),
                        "pmax_discharge": (
                            _r(p_mw)
                            if adoption.stage_scale is None
                            else _row(planning, p_mw * fac)
                        ),
                        "input_efficiency": 0.95,
                        "output_efficiency": 0.95,
                    }
                )
            else:
                # self-consumption on the average adopter's own profiles
                base = sum(
                    (_lmax_series(d, n) for d in dems if str(d["bus"]) in (bus, site)),
                    np.zeros(n),
                )
                per_load = 1000.0 * base / max(cust[bus], 1)
                spec = ds.BatterySpec(
                    e_max=adoption.bat_kwh, p_max=adoption.bat_kw, soc0=0.1
                )
                sch = ds.self_consumption(per_load, pv * adoption.pv_kw, spec)
                fixed_schedule_elements(
                    planning,
                    f"bess_{bus}",
                    site,
                    fac * nbat * sch.charge / 1000.0,
                    fac * nbat * sch.discharge / 1000.0,
                )
    summary["pv_mw"] = _r(summary["pv_mw"])
    summary["bat_mwh"] = _r(summary["bat_mwh"])
    return summary


def _attach_ev(
    planning: dict[str, Any],
    bus: str,
    nev: int,
    ev: EvCohort,
    hours: Sequence[int],
    fac: np.ndarray,
) -> None:
    sysd = planning["system"]
    dems = sysd["demand_array"]
    n = len(fac)
    avail = np.array([1.0 if ev.plugged(h) else 0.0 for h in hours])
    if ev.mode == "uncontrolled":
        dems.append(
            {
                "uid": _next_uid(dems),
                "name": f"ev_{bus}",
                "bus": bus,
                "type": "ev",
                "lmax": _row(planning, fac * nev * ev.uncontrolled_kw(n) / 1000.0),
            }
        )
    elif ev.mode == "managed":
        dems.append(
            {
                "uid": _next_uid(dems),
                "name": f"ev_{bus}",
                "bus": bus,
                "type": "ev",
                "sink_price": 0.0,
                "lmax": _row(planning, fac * nev * ev.charger_kw * avail / 1000.0),
                "emin": _stage_values(planning, fac, nev * ev.kwh_per_day / 1000.0),
                "emin_period": "day",
            }
        )
    else:  # v2g
        away = 1.0 - avail
        drive = away * (ev.kwh_per_day / max(away.sum() / max(n / 24, 1), 1.0))
        e_max = nev * ev.battery_kwh / 1000.0
        dep = np.array(
            [
                ev.departure_soc * e_max if h == (ev.departure - 1) % 24 else 0.0
                for h in hours
            ]
        )
        bats = sysd.setdefault("battery_array", [])
        bats.append(
            {
                "uid": _next_uid(bats),
                "name": f"v2g_{bus}",
                "bus": bus,
                "type": "v2g",
                "emax": _r(e_max),
                "capacity": _r(e_max),
                "eini": _r(0.5 * e_max),
                "efin": _r(0.5 * e_max),
                "pmax_charge": _row(
                    planning, fac * nev * ev.charger_kw * avail / 1000.0
                ),
                "pmax_discharge": _row(
                    planning, fac * nev * ev.charger_kw * avail / 1000.0
                ),
                "input_efficiency": 0.92,
                "output_efficiency": 0.92,
                "offtake": _row(planning, fac * nev * drive / 1000.0),
                "soft_emin": _row(planning, fac * dep),
                "soft_emin_cost": 500.0,
            }
        )


@dataclass(frozen=True)
class CiCustomer:  # pylint: disable=too-many-instance-attributes
    """A C&I customer or cliente libre at a bus [kW]."""

    name: str
    bus: str
    load_kw: tuple[float, ...]
    pv_kw: tuple[float, ...] = ()
    battery: ds.BatterySpec | None = None
    genset: ds.GensetSpec | None = None
    export_limit_kw: float | None = None
    battery_capex: float = 0.0  # $ (payback check)
    genset_capex: float = 0.0


def attach_ci(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    cust: CiCustomer,
    tariff: ds.Tariff,
    cal: ds.Calendar,
    *,
    mode: str = "optimal",
    max_payback: float | None = None,
) -> dict[str, Any]:
    """C&I bundle: load + PV + battery / genset at a prosumer bus.

    The customer's schedule comes from its tariff (``peak_shave`` on the
    first billing peak, or ``optimal`` = the customer's bill-minimising
    MILP) and enters gtopt as fixed injections.  With ``max_payback``
    [years] the storage / genset is installed only if the monthly bill
    saving pays its capex back in time (adoption driven by the demand
    charge).  Returns the bills and the decision.
    """
    if mode not in CI_MODES:
        raise ValueError(f"unknown C&I mode '{mode}'")
    load = np.asarray(cust.load_kw, dtype=float)
    pv = np.asarray(cust.pv_kw, dtype=float) if cust.pv_kw else np.zeros_like(load)
    base = ds.bill(load - pv, tariff, cal)
    sch: ds.Schedule | None = None
    if mode == "peak_shave" and (cust.battery or cust.genset):
        sch = ds.peak_shave(
            load, pv, cal, tariff.peaks[0], battery=cust.battery, genset=cust.genset
        )
    elif mode == "optimal" and (cust.battery or cust.genset):
        sch = ds.optimal_under_tariff(
            load,
            pv,
            cal,
            tariff,
            battery=cust.battery,
            genset=cust.genset,
            export_limit=cust.export_limit_kw,
        )
    after = sch.bill(tariff, cal, cust.genset) if sch else base
    saving = base["total"] - after["total"]
    payback = ds.payback_years(saving, cust.battery_capex + cust.genset_capex)
    adopt = sch is not None and (max_payback is None or payback <= max_payback)
    site = cust.bus
    if cust.export_limit_kw is not None:
        site = _prosumer_bus(planning, cust.bus, None, cust.export_limit_kw / 1000.0)
    dems = planning["system"].setdefault("demand_array", [])
    dems.append(
        {
            "uid": _next_uid(dems),
            "name": cust.name,
            "bus": site,
            "type": "ci",
            "lmax": _row(planning, load / 1000.0),
        }
    )
    if cust.pv_kw:
        cap = float(pv.max())
        gens = planning["system"].setdefault("generator_array", [])
        gens.append(
            {
                "uid": _next_uid(gens),
                "name": f"{cust.name}_pv",
                "bus": site,
                "type": "pv",
                "gcost": 0.0,
                "capacity": _r(cap / 1000.0),
                "pmax": _row(planning, pv / 1000.0),
            }
        )
    if adopt and sch is not None:
        fixed_schedule_elements(
            planning,
            f"{cust.name}_bess",
            site,
            sch.charge / 1000.0,
            sch.discharge / 1000.0,
        )
        if cust.genset is not None and float(sch.genset.max()) > 0.0:
            fixed_schedule_elements(
                planning,
                f"{cust.name}_genset",
                site,
                np.zeros_like(load),
                sch.genset / 1000.0,
            )
            gens = planning["system"]["generator_array"]
            gen = gens[-1]
            gen["type"] = "genset"
            if cust.genset.emission_factor:
                gen["emission_rate"] = _r(cust.genset.emission_factor * 1000.0)
    return {
        "bill_before": base,
        "bill_after": after,
        "saving": saving,
        "payback_years": payback,
        "adopted": adopt,
        "schedule": sch if adopt else None,
    }


def attach_backup_genset(  # pylint: disable=too-many-arguments
    planning: dict[str, Any],
    name: str,
    bus: str,
    kw: float,
    fuel_cost_per_mwh: float,
    outage_blocks: Sequence[int],
    *,
    emission_factor: float = 0.0,
) -> dict[str, Any]:
    """Backup genset as a VAD reliability resource: available only in the
    ``outage_blocks`` (block indices where the customer's supply is
    interrupted), dispatched at its fuel cost to reduce ENS.  A max-hours
    cap is implied by the outage set (or add a user constraint)."""
    n = _nblocks(planning)
    avail = np.zeros(n)
    avail[list(outage_blocks)] = kw / 1000.0
    gens = planning["system"].setdefault("generator_array", [])
    g: dict[str, Any] = {
        "uid": _next_uid(gens),
        "name": name,
        "bus": bus,
        "type": "genset",
        "gcost": _r(fuel_cost_per_mwh),
        "capacity": _r(kw / 1000.0),
        "pmax": _row(planning, avail),
    }
    if emission_factor:
        g["emission_rate"] = _r(emission_factor)
    gens.append(g)
    return g


def pv_profile_from_glb(
    glb_w_m2: Series, performance_ratio: float = 0.8
) -> list[float]:
    """Per-kW PV output from plane-of-array irradiance (Explorador Solar
    ``GLB``, W/m²): ``PR · GLB / 1000`` clipped to [0, 1]."""
    g = np.asarray(glb_w_m2, dtype=float)
    return [float(v) for v in np.clip(performance_ratio * g / 1000.0, 0.0, 1.0)]
