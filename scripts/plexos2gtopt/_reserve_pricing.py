# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--reserve-pricing``: how a ReserveProvision cost enters the dispatch.

``availability`` (default, clean)
    The general convention of capacity-reserve co-optimisation (PJM / CAISO
    / MISO regulation and spinning capacity, EU FCR / aFRR capacity, the
    Arroyo-Galiana energy-reserve dispatch): the provision cost is the
    unit's availability cost per MW·h held, up AND down, non-negative.  In
    gtopt it is the ``--reserve-provision-cost`` value (``physical`` wear
    cost by technology, 0 without a theta file).  There is NO expected
    activation term: activated energy is zero-mean and already part of
    the demanded energy, settled at the energy price, so it is not priced
    again.  The opportunity cost of holding capacity comes out of the
    co-optimisation itself (headroom rows, minimum load, commitment).
    Planning / SDDP studies, where there are no offers and the goal is
    efficient operation, use this mode.

``cen`` (``--legacy-profile cen``)
    The CEN PCP formulation (Minuta GM-DPRO N 05-2026, sections 6-7,
    https://www.coordinador.cl/wp-content/uploads/2026/06/Minuta_GM-DPRO_No05-2026_Modelacion_y_Asignacion_de_SSCC_CF-ISSCC2026.pdf),
    per MW·h of reserve:

    * up:   ``CP+ = Offer+ + (CPU + CV + CC)·γ+``
    * down: ``CP- = (PCO - CV + CC + Offer-)·γ-`` (no separate down
      availability, C_disp- = 0).

    ``γ`` is the hourly activation factor of the service (CPF / CSF / CTF,
    up / down) from ``Activation_Factors.csv`` [p.u.]; BESS reserves use
    ``SSCC_Activation_BESS.csv`` [%, /100]; the off-line CTF+ uses γ = 1.
    ``CV`` is the unit's variable cost (``gcost + heat_rate · fuel price``);
    for the regulating hydro plants of the minute's Table 3 the opportunity
    cost ``CO`` of their reference reservoir, from the bundle's
    ``Hydro_StoWaterValues.csv`` [USD/CMD] divided by the reservoir plant's
    energy per CMD (``24 · production_factor``).  ``PCO`` (Table 2) only for
    Isla, Curillinque, Loma Alta (× CO Cipreses) and Rucue, Quilleco, Laja I
    (× CO El Toro).  ``CPU`` = start cost / maximum off-line CTF margin, only
    on the off-line CTF+ provisions.  ``CC`` (next-day charging cost of a
    storage unit) is ``--reserve-cen-charge-cost`` [USD/MWh] on BESS
    providers (default 0: the bundle has no next-day charging schedule).
    ``Offer`` is the ``--reserve-provision-cost`` / ``--reserve-offers``
    value already on the provision.

    The down cost of a thermal unit is NEGATIVE (−CV·γ-: an expected fuel
    saving).  Such a provision gets ``allow_negative_cost: true`` and keeps
    (or gets, from the generator's pmax) a finite ``drmax`` / ``urmax`` so
    the credited column stays bounded.
"""

from __future__ import annotations

import csv
import logging
from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

from ._provision_cost import reserve_product

logger = logging.getLogger(__name__)

#: ``--reserve-pricing`` choices; the first is the default.
RESERVE_PRICING_MODES = ("availability", "cen")

#: Minute Table 2: PCO = factor x CO of the reference reservoir.
PCO_FACTORS: dict[str, tuple[str, float]] = {
    "ISLA": ("CIPRESES", 1.365),
    "CURILLINQUE": ("CIPRESES", 1.208),
    "LOMA_ALTA": ("CIPRESES", 1.065),
    "RUCUE": ("ELTORO", 1.289),
    "QUILLECO": ("ELTORO", 1.072),
    "LAJA_I": ("ELTORO", 1.017),
}

#: Minute Table 3: generator-name prefix -> reservoir whose CO is the CV.
CO_RESERVOIR_OF: dict[str, str] = {
    "RALCO_": "RALCO",
    "PANGUE_": "RALCO",
    "ANGOSTURA_": "RALCO",
    "CANUTILLAR_": "CANUTILLAR",
    "CIPRESES_": "CIPRESES",
    "COLBUN_": "COLBUN",
    "EL_TORO_": "ELTORO",
    "ANTUCO_": "ELTORO",
    "PEHUENCHE_": "PEHUENCHE",
    "RAPEL_": "RAPEL",
}

#: Minute section 7.1: CPF factor while there are no statistics.
CPF_DEFAULT_GAMMA = 0.5
#: Max Replacement at or below this is CEN's "not offered" placeholder.
_PLACEHOLDER_MW = 0.01
_HOURS = 24


# ── inputs ──────────────────────────────────────────────────────────────
def read_activation_factors(path: str | Path) -> dict[str, list[float]]:
    """``Activation_Factors.csv`` -> ``{service: 24 hourly γ [p.u.]}``.

    Layout: ``Service,1,...,24``, one row per service (``CPF_RS``,
    ``CPF_LW``, ..., ``CTF_OFF``).
    """
    out: dict[str, list[float]] = {}
    with Path(path).open(newline="", encoding="utf-8-sig") as fh:
        reader = csv.DictReader(fh)
        for row in reader:
            name = (row.get("Service") or "").strip()
            if not name:
                continue
            out[name] = [float(row.get(str(h)) or 0.0) for h in range(1, _HOURS + 1)]
    return out


def read_bess_activation(path: str | Path) -> dict[str, list[float]]:
    """``SSCC_Activation_BESS.csv`` [%] -> ``{zone: 24 hourly γ [p.u.]}``."""
    # pylint: disable=import-outside-toplevel
    from .parsers import _parse_sscc_activation_bess_csv

    return _parse_sscc_activation_bess_csv(Path(path), n_days=1)


@dataclass
class CenPricingInputs:
    """Data of the ``cen`` formulation (see the module docstring)."""

    gamma: Mapping[str, Sequence[float]] = field(default_factory=dict)
    bess_gamma: Mapping[str, Sequence[float]] = field(default_factory=dict)
    water_values: Mapping[str, float] = field(default_factory=dict)
    production_factors: Mapping[str, float] = field(default_factory=dict)
    charge_cost: float = 0.0


@dataclass
class ReservePricingReport:
    """What :func:`apply_reserve_pricing` did (provenance sidecar)."""

    mode: str = "availability"
    priced: int = 0
    negative: int = 0
    caps_added: int = 0
    clamped: int = 0
    negative_blocks: int = 0
    min_cost: float = 0.0
    min_location: str = ""
    cpu: int = 0
    pco: dict[str, float] = field(default_factory=dict)
    co: dict[str, float] = field(default_factory=dict)
    missing_gamma: list[str] = field(default_factory=list)
    charge_cost: float = 0.0

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready view."""
        return {
            "mode": self.mode,
            "priced_provisions": self.priced,
            "negative_cost_provisions": self.negative,
            "caps_added": self.caps_added,
            "clamped_without_cap": self.clamped,
            "negative_blocks": self.negative_blocks,
            "min_cost_usd_per_mwh_h": self.min_cost,
            "min_cost_at": self.min_location,
            "cpu_provisions": self.cpu,
            "pco_usd_per_mwh": self.pco,
            "co_usd_per_mwh": self.co,
            "missing_gamma": self.missing_gamma,
            "charge_cost": self.charge_cost,
        }


# ── schedule helpers ────────────────────────────────────────────────────
def _sched_at(val: Any, stage: int, block: int) -> float | None:
    """Value of a gtopt schedule at (stage index, block-in-stage index).

    Scalar; ``[[...per block...] per stage]``; a flat list is per stage.
    None for a file reference or an empty value.
    """
    if isinstance(val, bool):
        return None
    if isinstance(val, (int, float)):
        return float(val)
    if isinstance(val, list) and val:
        row = val[min(stage, len(val) - 1)]
        if isinstance(row, list):
            return _sched_at(row[min(block, len(row) - 1)], 0, 0) if row else None
        return _sched_at(row, 0, 0)
    return None


def _peak(val: Any) -> float | None:
    if isinstance(val, bool):
        return None
    if isinstance(val, (int, float)):
        return float(val)
    if isinstance(val, list):
        vals = [p for p in map(_peak, val) if p is not None]
        return max(vals, default=None)
    return None


def block_layout(planning: Mapping[str, Any]) -> list[list[tuple[float, float]]]:
    """Per stage, the ``(start hour, duration)`` of each block.

    Blocks follow ``block_array`` order from hour 0 of the horizon.
    """
    sim = planning.get("simulation", {})
    blocks = sim.get("block_array", [])
    starts: list[tuple[float, float]] = []
    t = 0.0
    for blk in blocks:
        dur = float(blk.get("duration", 1.0) or 1.0)
        starts.append((t, dur))
        t += dur
    stages = sim.get("stage_array") or [{"first_block": 0, "count_block": len(blocks)}]
    out: list[list[tuple[float, float]]] = []
    for st in stages:
        first = int(st.get("first_block", 0))
        count = int(st.get("count_block", len(blocks) - first))
        out.append(starts[first : first + count])
    return out


def hourly_mean(profile: Sequence[float], start: float, dur: float) -> float:
    """Duration-weighted mean of a 24-h ``profile`` over ``[start, start+dur)``."""
    if not profile:
        return 0.0
    end = start + dur
    acc = 0.0
    h = int(start)
    while h < end:
        overlap = min(end, h + 1.0) - max(start, float(h))
        if overlap > 0.0:
            acc += overlap * float(profile[h % len(profile)])
        h += 1
    return acc / dur if dur > 0.0 else 0.0


def _emit(values: list[list[float]]) -> float | list[list[float]]:
    flat = [v for row in values for v in row]
    if flat and all(abs(v - flat[0]) < 1e-12 for v in flat):
        return flat[0]
    return values


# ── the CEN terms ───────────────────────────────────────────────────────
#: Minute Table 3 reference plants: reservoir -> generator-name prefix of
#: the plant whose energy per CMD converts the water value to USD/MWh.
REFERENCE_PLANT: dict[str, str] = {
    "RALCO": "RALCO_",
    "CANUTILLAR": "CANUTILLAR_",
    "CIPRESES": "CIPRESES_",
    "COLBUN": "COLBUN_",
    "ELTORO": "EL_TORO_",
    "PEHUENCHE": "PEHUENCHE_",
    "RAPEL": "RAPEL_",
}


def read_production_factors(path: str | Path) -> dict[str, float]:
    """``Hydro_EfficiencyIncr.csv`` -> ``{generator: production factor}``.

    Long layout ``NAME,...,VALUE``; the first positive value per name
    [MW per m3/s].  Covers plants on outage that have no Turbine.
    """
    out: dict[str, float] = {}
    with Path(path).open(newline="", encoding="utf-8-sig") as fh:
        for row in csv.DictReader(fh):
            name = (row.get("NAME") or "").strip()
            try:
                val = float(row.get("VALUE") or 0.0)
            except ValueError:
                continue
            if name and val > 0.0 and name not in out:
                out[name] = val
    return out


def reservoir_co(
    system: Mapping[str, Any],
    water_values: Mapping[str, float],
    production_factors: Mapping[str, float] | None = None,
) -> dict[str, float]:
    """``{reservoir: CO [USD/MWh]}`` of the Table 3 reference reservoirs.

    CO = water value [USD/CMD] / (24 · pf): ``pf`` is the largest
    production factor of the reference plant's units (Turbines, then
    ``production_factors``), so ``24·pf`` is the MWh of one CMD.
    """
    pfs: dict[str, float] = dict(production_factors or {})
    for t in system.get("turbine_array", []):
        val = _peak(t.get("production_factor"))
        if val is not None:
            gen = str(t.get("generator"))
            pfs[gen] = max(pfs.get(gen, 0.0), val)
    out: dict[str, float] = {}
    for res, prefix in REFERENCE_PLANT.items():
        if res not in water_values:
            continue
        pf = max((v for g, v in pfs.items() if g.startswith(prefix)), default=0.0)
        if pf > 0.0:
            out[res] = float(water_values[res]) / (24.0 * pf)
    return out


def co_reservoir(gen_name: str) -> str | None:
    """Reference reservoir of a Table 3 plant (None: not a Table 3 plant)."""
    return next(
        (res for pre, res in CO_RESERVOIR_OF.items() if gen_name.startswith(pre)),
        None,
    )


class _CostModel:
    """CV / PCO / CC / CPU of the generators of one planning dict."""

    def __init__(self, system: Mapping[str, Any], inputs: CenPricingInputs) -> None:
        self.gens = {str(g.get("name")): g for g in system.get("generator_array", [])}
        self.gens.update(
            {str(g.get("uid")): g for g in system.get("generator_array", [])}
        )
        self.fuels = {str(f.get("name")): f for f in system.get("fuel_array", [])}
        self.fuels.update({str(f.get("uid")): f for f in system.get("fuel_array", [])})
        self.bess = {f"{b.get('name')}_gen" for b in system.get("battery_array", [])}
        self.starts = {
            str(c.get("generator")): c.get("startup_cost")
            for c in system.get("commitment_array", [])
        }
        self.co = reservoir_co(system, inputs.water_values, inputs.production_factors)
        self.charge_cost = inputs.charge_cost

    def cv(self, gname: str, s: int, b: int) -> float:
        """Variable cost [USD/MWh]: CO for Table 3 plants, else SRMC."""
        res = co_reservoir(gname)
        if res is not None:
            return self.co.get(res, 0.0)
        gen = self.gens.get(gname)
        if gen is None:
            return 0.0
        cost = _sched_at(gen.get("gcost"), s, b) or 0.0
        fuel = self.fuels.get(str(gen.get("fuel"))) if gen.get("fuel") else None
        if fuel is not None:
            rate = _sched_at(gen.get("heat_rate"), s, b) or 0.0
            cost += rate * (_sched_at(fuel.get("price"), s, b) or 0.0)
        return cost

    def pco(self, gname: str) -> float:
        """Table 2 PCO [USD/MWh] (0 for every other plant)."""
        entry = PCO_FACTORS.get(gname)
        if entry is None:
            return 0.0
        res, factor = entry
        return factor * self.co.get(res, 0.0)

    def cc(self, gname: str) -> float:
        """Charging cost [USD/MWh], storage providers only."""
        return self.charge_cost if gname in self.bess else 0.0

    def cpu(self, gname: str, prov: Mapping[str, Any], s: int, b: int) -> float:
        """Start cost / maximum off-line CTF margin [USD/MW]."""
        margin = _peak(prov.get("urmax")) or 0.0
        start = _sched_at(self.starts.get(gname), s, b) or 0.0
        if margin <= _PLACEHOLDER_MW or start <= 0.0:
            return 0.0
        return start / margin


def _gamma_keys(zones: Sequence[str]) -> tuple[list[str], list[str]]:
    """Activation-factor keys of the up and down side of a provision."""
    prods = sorted({p for p in map(reserve_product, zones) if p})
    bess = any(z.upper().endswith("_BESS") for z in zones)
    suffix = "_BESS" if bess else ""
    up = [f"{p.upper()}_RS{suffix}" for p in prods]
    dn = [f"{p.upper()}_LW{suffix}" for p in prods]
    return up, dn


def _side_active(prov: Mapping[str, Any], side: str, nzones: int) -> bool:
    """True when the ``ur`` / ``dr`` column enters some zone (factor > 0).

    A missing or short ``<side>_zone_factors`` reads 1.0 (the LP default);
    a provision without zones is a standalone offer, always active.
    """
    factors = prov.get(f"{side}_zone_factors") or []
    if nzones == 0:
        return True
    return any(
        (float(factors[i]) if i < len(factors) else 1.0) > 0.0 for i in range(nzones)
    )


def _gamma_at(
    keys: Sequence[str],
    inputs: CenPricingInputs,
    start: float,
    dur: float,
    missing: set[str],
) -> float:
    vals: list[float] = []
    for key in keys:
        prof = inputs.bess_gamma.get(key) if key.endswith("_BESS") else None
        if prof is None:
            prof = inputs.gamma.get(key.removesuffix("_BESS"))
        if prof is None:
            missing.add(key)
            vals.append(CPF_DEFAULT_GAMMA if key.startswith("CPF") else 0.0)
            continue
        vals.append(hourly_mean(prof, start, dur))
    return sum(vals) / len(vals) if vals else 0.0


def apply_reserve_pricing(  # pylint: disable=too-many-locals,too-many-branches
    planning: dict[str, Any],
    *,
    mode: str = "availability",
    inputs: CenPricingInputs | None = None,
) -> ReservePricingReport:
    """Apply ``--reserve-pricing`` in place (after the offer modes).

    ``availability`` leaves the provision costs as written (availability
    cost, >= 0).  ``cen`` rewrites ``urcost`` / ``drcost`` per block with
    the CEN formulation; see the module docstring.
    """
    if mode not in RESERVE_PRICING_MODES:
        raise ValueError(
            f"--reserve-pricing must be one of {', '.join(RESERVE_PRICING_MODES)} "
            f"(got {mode!r})"
        )
    report = ReservePricingReport(mode=mode)
    if mode == "availability":
        return report
    data = inputs if inputs is not None else CenPricingInputs()
    report.charge_cost = data.charge_cost
    system = planning.get("system", {})
    model = _CostModel(system, data)
    report.co = dict(sorted(model.co.items()))
    report.pco = {g: model.pco(g) for g in PCO_FACTORS if g in model.gens}
    layout = block_layout(planning)
    missing: set[str] = set()
    for prov in system.get("reserve_provision_array", []):
        gname = str(prov.get("generator"))
        zones = [str(z) for z in prov.get("reserve_zones") or []]
        up_keys, dn_keys = _gamma_keys(zones)
        offline = bool(prov.get("offline"))
        up_rows: list[list[float]] = []
        dn_rows: list[list[float]] = []
        for s, blocks in enumerate(layout):
            up_row: list[float] = []
            dn_row: list[float] = []
            for b, (start, dur) in enumerate(blocks):
                cv = model.cv(gname, s, b)
                cc = model.cc(gname)
                offer_up = _sched_at(prov.get("urcost"), s, b) or 0.0
                offer_dn = _sched_at(prov.get("drcost"), s, b) or 0.0
                if offline:
                    g_up = 1.0
                    cpu = model.cpu(gname, prov, s, b)
                else:
                    g_up = _gamma_at(up_keys, data, start, dur, missing)
                    cpu = 0.0
                g_dn = _gamma_at(dn_keys, data, start, dur, missing)
                up_row.append(offer_up + (cpu + cv + cc) * g_up)
                dn_row.append((model.pco(gname) - cv + cc + offer_dn) * g_dn)
            up_rows.append(up_row)
            dn_rows.append(dn_row)
        if offline and model.cpu(gname, prov, 0, 0) > 0.0:
            report.cpu += 1
        has_negative = False
        sides = (
            ("urcost", "urmax", up_rows, _side_active(prov, "ur", len(zones))),
            (
                "drcost",
                "drmax",
                dn_rows,
                not offline and _side_active(prov, "dr", len(zones)),
            ),
        )
        for key, cap, rows, active in sides:
            flat = [v for row in rows for v in row]
            if not active or not flat or all(v == 0.0 for v in flat):
                prov.pop(key, None)
                continue
            if min(flat) < 0.0 and prov.get(cap) is None:
                pmax = _peak((model.gens.get(gname) or {}).get("pmax"))
                if pmax is None or pmax <= 0.0:
                    rows = [[max(v, 0.0) for v in row] for row in rows]
                    report.clamped += 1
                else:
                    prov[cap] = pmax
                    report.caps_added += 1
            for s_idx, row in enumerate(rows):
                for b_idx, v in enumerate(row):
                    if v >= 0.0:
                        continue
                    has_negative = True
                    report.negative_blocks += 1
                    if v < report.min_cost:
                        report.min_cost = v
                        report.min_location = (
                            f"{prov.get('name')} {key}[{s_idx}][{b_idx}]"
                        )
            prov[key] = _emit(rows)
        if has_negative:
            # gtopt needs the capability bound on every priced side.
            pmax = _peak((model.gens.get(gname) or {}).get("pmax"))
            for key, cap in (("urcost", "urmax"), ("drcost", "drmax")):
                if key in prov and prov.get(cap) is None and pmax is not None:
                    prov[cap] = pmax
                    report.caps_added += 1
            prov["allow_negative_cost"] = True
            report.negative += 1
        else:
            prov.pop("allow_negative_cost", None)
        report.priced += 1
    report.missing_gamma = sorted(missing)
    logger.info(
        "reserve pricing cen: %d provision(s), %d with a negative cost "
        "(%d cap(s) added from pmax, %d clamped), CPU on %d off-line CTF",
        report.priced,
        report.negative,
        report.caps_added,
        report.clamped,
        report.cpu,
    )
    if report.negative:
        logger.warning(
            "reserve pricing cen: NEGATIVE reserve costs on %d provision(s), "
            "%d block cost(s) < 0, min %.4g USD/MW-h at %s "
            "(allow_negative_cost set).  A negative reserve cost pays the "
            "dispatch to hold reserve: out-of-merit dispatch and depressed "
            "energy prices are expected.  Operator-replica mode only; "
            "planning/SDDP studies use --reserve-pricing availability.",
            report.negative,
            report.negative_blocks,
            report.min_cost,
            report.min_location,
        )
    if report.missing_gamma:
        logger.warning(
            "reserve pricing cen: no activation factor for %s (CPF -> %.1f, "
            "others -> 0)",
            ", ".join(report.missing_gamma),
            CPF_DEFAULT_GAMMA,
        )
    return report


__all__ = [
    "CO_RESERVOIR_OF",
    "CPF_DEFAULT_GAMMA",
    "PCO_FACTORS",
    "RESERVE_PRICING_MODES",
    "CenPricingInputs",
    "ReservePricingReport",
    "apply_reserve_pricing",
    "block_layout",
    "co_reservoir",
    "hourly_mean",
    "read_activation_factors",
    "read_bess_activation",
    "read_production_factors",
    "REFERENCE_PLANT",
    "reservoir_co",
]
