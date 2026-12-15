# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""``--topology-override``: connect hydro plants PLP leaves unconnected.

The geographic topology review (internal
``topology_review.csv``) found plants that discharge into another modelled
plant while PLP drains their water to the sea, and plants fed by a canal
PLP drains.  This module re-routes them on the converted planning.  It is
**opt-in** (it changes the network) and never automatic.

Table (``gtopt_shared/data/hydro_network/topology_override.csv`` or a user CSV)
================================================================

``kind``
    ``series``: upstream plant ``plant`` (U) -> downstream ``downstream``
    (D).  ``insert``: plant ``plant`` (P) is put on the canal waterway
    ``waterway`` (W; resolved by name, else by its ``canal_from`` ->
    ``canal_to`` junctions).  ``review``: listed only.
``subtract_inflow``
    ``series`` only: remove U's original inflow series from D's (D's
    series already contains U's water: double counting).
``apply``
    ``false`` rows (check / unverified verdicts) are listed, never applied.
``plant_pf`` / ``downstream_pf``
    Optional real production factors [MW/(m³/s)] (else see below).

What a row does
===============

*Physical units first.*  PLP pasadas mostly carry ``Rendi = 1.0`` with
MW-equivalent inflows (``physical m³/s × real pf``); in plp2gtopt's default
``flow-turbine`` mode they are a ``Turbine.flow`` with no junction.  Every
pasada a row touches is converted: junction ``<P>`` (``drain = true``),
``Flow.junction = <P>``, discharge × ``Rendi / real_pf`` (``1/real_pf``
for ``Rendi = 1``), ``Turbine.junction_a = <P>``,
``production_factor = real_pf``, ``flow`` dropped (the energy
``Rendi·q`` is unchanged).  The real pf comes from the row, then from the
regulation-ponds table's ``real_production_factor``, then from the PLP
``Rendi`` when it is not the 1.0 placeholder; with none the row is
skipped.  Serie / embalse plants already have junctions and m³/s.

*series U -> D.*  U must have no downstream yet (no ``junction_b``, no
waterway leaving its junction), else the row is skipped as a conflict.
``Turbine(U).junction_b = D``; when U's junction is a drain it becomes
``drain = false`` and a spill waterway ``<U>_ver_override`` U -> D
(``fmin = 0``, unbounded) is added.  With ``subtract_inflow`` D's inflow
becomes ``max(D − U_orig, 0)`` per (scenario, stage, block) in m³/s, where
``U_orig`` is U's series after the unit conversion but before any
subtraction (chain A -> B -> C: ``B − A``, ``C − B_orig``) -- only when
D's PLP series is a *total* one: ``D_orig >= U_orig`` in at least
``topology_subtract_min_share`` (default 0.95) of the periods.  Otherwise
D's series is already incremental (intermediate basin, no double count)
and the row is routed without subtraction (``decision = route_only``).
The decision, the share, the D/U ratio statistics and the clipped volume
[hm³] are reported per pair.  SDDP aperture inflows
(``<aperture_directory>/Flow/<name>``) get the same edits.

*insert P on W.*  ``W.junction_b`` becomes ``<P>``; ``Turbine(P)`` and a
spill waterway ``<P>_ver_override`` go to W's original end, so a demand
there keeps its water; P's own inflow is set to 0 (the canal flow already
contains it) and the removed volume is reported -- unless the row says
``own_inflow = keep``: P's PLP series is its own river and the canal
water comes on top (LIRCAY, owner decision, until a river-only series).

Report
======

``<output_dir>/topology_override_report.json`` (and the log): rows
applied / skipped with reasons, the pasada conversions, and the expected
(probability-weighted) inflow volume [hm³] of the forward scenarios::

    after = before + conversion − subtracted + clipped − zeroed

``before`` is the inflow as PLP gives it (MW-equivalent for pasadas),
``conversion`` the change of the converted pasadas to physical m³/s.
"""

from __future__ import annotations

import json
import logging
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, cast

import numpy as np
import pandas as pd
from gtopt_shared.dataframe import to_wide_layout
from gtopt_shared.hydro_network import (
    DEFAULT_OWN_INFLOW_RATIO_TABLE,
    DEFAULT_REGULATION_PONDS_TABLE,
    DEFAULT_SUBTRACT_MIN_SHARE,
    OverrideRow,
    load_own_inflow_ratio,
    load_real_production_factors,
    load_topology_override,
    resolve_table,
)
from gtopt_shared.hydro_network import series_stats as _series_stats
from gtopt_shared.output_format import format_suffix

_logger = logging.getLogger(__name__)

_M3S_H_TO_HM3 = 3600.0 / 1.0e6
REPORT_NAME = "topology_override_report.json"
_MONTHS = (
    "january",
    "february",
    "march",
    "april",
    "may",
    "june",
    "july",
    "august",
    "september",
    "october",
    "november",
    "december",
)


class _Inflows:
    """Read-modify-write access to the Flow discharge of one planning."""

    def __init__(self, planning: dict[str, Any], options: dict[str, Any]) -> None:
        self.options = options
        out_dir = Path(options.get("output_dir") or ".")
        self.suffix = format_suffix(str(options.get("output_format") or "parquet"))
        self.path = out_dir / "Flow" / f"discharge{self.suffix}"
        self.wide: pd.DataFrame | None = None
        if self.path.is_file():
            raw = self._read(self.path)
            wide = to_wide_layout(raw)
            self.wide = wide if wide is not None else raw
            for col in ("scenario", "stage", "block"):
                if col in self.wide.columns and col in raw.columns:
                    self.wide[col] = self.wide[col].astype(raw[col].dtype)
        self.dirty = False
        sim = planning.get("simulation", {})
        probs = {
            s.get("uid"): float(s.get("probability_factor", 1.0) or 0.0)
            for s in sim.get("scenario_array", [])
        } or {1: 1.0}
        total = sum(probs.values()) or 1.0
        self.prob = {k: v / total for k, v in probs.items()}
        durations = {
            b.get("uid"): float(b.get("duration", 0.0) or 0.0)
            for b in sim.get("block_array", [])
        }
        if self.wide is not None and "block" in self.wide.columns:
            scen = (
                self.wide["scenario"].to_numpy()
                if "scenario" in self.wide.columns
                else np.full(len(self.wide), next(iter(self.prob)))
            )
            dur = self.wide["block"].map(durations).fillna(0.0).to_numpy(float)
        else:
            pairs = [(s, d) for s in self.prob for d in durations.values()]
            scen = np.array([p[0] for p in pairs])
            dur = np.array([p[1] for p in pairs], dtype=float)
        self.scen = scen
        self.weight = (
            dur * _M3S_H_TO_HM3 * np.array([self.prob.get(s, 0.0) for s in scen])
        )
        self.stage_month: dict[Any, int | None] = {
            st.get("uid"): (
                _MONTHS.index(str(st["month"]).lower()) + 1
                if str(st.get("month", "")).lower() in _MONTHS
                else None
            )
            for st in sim.get("stage_array", [])
        }
        sddp = planning.get("options", {}).get("sddp_options", {}) or {}
        ap_dir = sddp.get("aperture_directory")
        self.ap_dir = out_dir / str(ap_dir) / "Flow" if ap_dir else None
        self.ap_cache: dict[str, pd.DataFrame] = {}
        self.ap_dirty: set[str] = set()

    @staticmethod
    def _read(path: Path) -> pd.DataFrame:
        if path.suffix == ".parquet":
            return pd.read_parquet(path)
        return pd.read_csv(path)

    def _col(self, flow: dict[str, Any]) -> str | None:
        if self.wide is None:
            return None
        for col in (f"uid:{flow.get('uid')}", f"{flow.get('name')}:{flow.get('uid')}"):
            if col in self.wide.columns:
                return col
        return None

    def get(self, flow: dict[str, Any] | None) -> np.ndarray | None:
        """The flow's inflow on the row grid [m³/s], or None."""
        if flow is None:
            return None
        value = flow.get("discharge")
        if isinstance(value, (int, float)) and not isinstance(value, bool):
            return np.full(len(self.weight), float(value))
        col = self._col(flow)
        if col is None or self.wide is None:
            return None
        values: np.ndarray = self.wide[col].to_numpy(dtype=float).copy()
        return values

    def set(self, flow: dict[str, Any], values: np.ndarray) -> None:
        """Store ``values`` as the flow's inflow (scalar when constant)."""
        col = self._col(flow)
        if col is None and (
            self.wide is None or len(values) == 0 or np.all(values == values[0])
        ):
            # Without a discharge table every series is a broadcast scalar.
            flow["discharge"] = float(values[0]) if len(values) else 0.0
            return
        wide = cast(pd.DataFrame, self.wide)
        col = col or f"uid:{flow.get('uid')}"
        wide[col] = values
        flow["discharge"] = "discharge"
        self.dirty = True

    def volume(self, values: np.ndarray | None) -> float:
        """Expected volume [hm³] of a series over the horizon."""
        if values is None:
            return 0.0
        return float(np.dot(self.weight, values))

    # -- apertures ---------------------------------------------------------
    def aperture(self, name: str) -> pd.DataFrame | None:
        """The flow's aperture table (stage, block, uid=scenario, value)."""
        if self.ap_dir is None:
            return None
        if name not in self.ap_cache:
            path = self.ap_dir / f"{name}{self.suffix}"
            if not path.is_file():
                return None
            self.ap_cache[name] = self._read(path)
        return self.ap_cache[name]

    def scale_aperture(self, name: str, factor: float) -> None:
        """Multiply the flow's aperture inflows by ``factor``."""
        df = self.aperture(name)
        if df is not None and factor != 1.0:
            df["value"] = df["value"].astype(float) * factor
            self.ap_dirty.add(name)

    def month_of_rows(self) -> np.ndarray | None:
        """Month (1-12) of every row of the discharge grid, or None."""
        if self.wide is None or "stage" not in self.wide.columns:
            return None
        if any(m is None for m in self.stage_month.values()) or not self.stage_month:
            return None
        mapped = self.wide["stage"].map(self.stage_month)
        if mapped.isna().any():
            return None
        result: np.ndarray = mapped.to_numpy(dtype=int)
        return result

    def scale_aperture_by_month(self, name: str, ratio: dict[int, float]) -> None:
        """Multiply the flow's aperture inflows by the ratio of its month."""
        df = self.aperture(name)
        if df is None:
            return
        factor = df["stage"].map(self.stage_month).map(ratio)
        if factor.isna().any():
            raise ValueError(f"aperture table of {name}: a stage has no month ratio")
        df["value"] = df["value"].astype(float) * factor.astype(float)
        self.ap_dirty.add(name)

    def subtract_constant_aperture(self, name: str, value: float) -> None:
        """``name = max(name − value, 0)`` on the aperture table."""
        df = self.aperture(name)
        if df is not None:
            df["value"] = np.maximum(df["value"].astype(float) - value, 0.0)
            self.ap_dirty.add(name)

    def subtract_aperture(self, down: str, orig_up: pd.DataFrame | None) -> None:
        """``down = max(down − orig_up, 0)`` on the aperture tables."""
        df = self.aperture(down)
        if df is None or orig_up is None:
            if df is not None:
                _logger.warning(
                    "topology override: no aperture inflow of the upstream "
                    "plant; aperture inflow of %s not reduced",
                    down,
                )
            return
        keys = [c for c in ("stage", "block", "uid") if c in df.columns]
        merged = df.merge(
            orig_up[[*keys, "value"]].rename(columns={"value": "_up"}),
            on=keys,
            how="left",
        )
        df["value"] = np.maximum(
            df["value"].to_numpy(float) - merged["_up"].fillna(0.0).to_numpy(float),
            0.0,
        )
        self.ap_dirty.add(down)

    def write(self) -> None:
        """Write back the edited discharge and aperture tables."""
        from .aflce_writer import AflceWriter

        writer = AflceWriter(options=self.options)
        if self.dirty and self.wide is not None:
            writer.write_dataframe(self.wide, self.path.parent, "discharge")
        if self.ap_dir is not None:
            for name in sorted(self.ap_dirty):
                writer.write_dataframe(self.ap_cache[name], self.ap_dir, name)


# ---------------------------------------------------------------------------
# Applying the rows
# ---------------------------------------------------------------------------


@dataclass
class _Report:
    applied: list[dict[str, Any]] = field(default_factory=list)
    skipped: list[dict[str, Any]] = field(default_factory=list)
    listed: list[dict[str, Any]] = field(default_factory=list)
    conversions: list[dict[str, Any]] = field(default_factory=list)
    pairs: list[dict[str, Any]] = field(default_factory=list)


class _Override:  # pylint: disable=too-many-instance-attributes
    """State of one override pass over a planning."""

    def __init__(
        self,
        planning: dict[str, Any],
        options: dict[str, Any],
        centrals: dict[str, dict[str, Any]],
        real_pf: dict[str, float],
    ) -> None:
        self.system = planning.setdefault("system", {})
        for key in ("junction_array", "waterway_array", "turbine_array", "flow_array"):
            self.system.setdefault(key, [])
        self.centrals = centrals
        self.real_pf = real_pf
        self.inflows = _Inflows(planning, options)
        self.report = _Report()
        self.min_share = DEFAULT_SUBTRACT_MIN_SHARE
        #: ``{plant: {month: ratio}}`` for ``monthly_ratio`` insert rows.
        self.ratios: dict[str, dict[int, float]] = {}
        promoted = options.get("_ror_spec_resolved") or {}
        # Plants already in physical m³/s: --ror-as-reservoirs pasadas.
        self.physical: set[str] = set(promoted)
        self.next_junction_uid = 1 + max(
            (int(j.get("uid", 0)) for j in self.system["junction_array"]), default=0
        )
        self.next_waterway_uid = 1 + max(
            (int(w.get("uid", 0)) for w in self.system["waterway_array"]), default=0
        )

    # -- lookups -----------------------------------------------------------
    def _by_name(self, key: str, name: str) -> dict[str, Any] | None:
        elems: list[dict[str, Any]] = self.system.get(key, [])
        return next((e for e in elems if e.get("name") == name), None)

    def turbine(self, name: str) -> dict[str, Any] | None:
        """Turbine of a plant."""
        return self._by_name("turbine_array", name)

    def _turbine_of(self, name: str) -> dict[str, Any]:
        """Turbine of a plant checked by ``can_physical`` (KeyError if none)."""
        tur = self.turbine(name)
        if tur is None:
            raise KeyError(f"topology override: no turbine {name}")
        return tur

    def junction(self, name: str) -> dict[str, Any] | None:
        """Junction by name."""
        return self._by_name("junction_array", name)

    def flow(self, name: str) -> dict[str, Any] | None:
        """The plant's own inflow (Flow of the same name)."""
        return self._by_name("flow_array", name)

    def intake(self, name: str) -> str | None:
        """Junction the plant's turbine draws from (None for a flow-turbine)."""
        tur = self.turbine(name) or {}
        if tur.get("junction_a") is not None:
            return str(tur["junction_a"])
        if tur.get("waterway") is not None:
            for ww in self.system["waterway_array"]:
                if tur["waterway"] in (ww.get("uid"), ww.get("name")):
                    return str(ww.get("junction_a"))
        return None

    def _pf_for(self, name: str, row_pf: float | None) -> tuple[float, str] | None:
        if row_pf is not None:
            return row_pf, "table row"
        if name in self.real_pf:
            return self.real_pf[name], "regulation ponds table"
        rendi = float((self.centrals.get(name) or {}).get("efficiency", 1.0) or 1.0)
        if rendi != 1.0:
            return rendi, "PLP Rendi (not the 1.0 placeholder)"
        return None

    def _is_pasada(self, name: str) -> bool:
        return (self.centrals.get(name) or {}).get("type") == "pasada"

    def can_physical(self, name: str, row_pf: float | None) -> str | None:
        """Why ``name`` cannot be put in physical junction form (None = ok)."""
        tur = self.turbine(name)
        if tur is None:
            return f"no turbine {name}"
        if tur.get("flow") is None and self.intake(name) is None:
            return f"turbine {name} has no flow nor intake junction"
        if name in self.physical:
            return None
        if self._is_pasada(name) and self._pf_for(name, row_pf) is None:
            return f"pasada {name} has no real production factor"
        if tur.get("flow") is not None and not self._is_pasada(name):
            return f"flow-turbine {name} is not a PLP pasada"
        return None

    def make_physical(self, name: str, row_pf: float | None) -> str:
        """Put ``name`` in junction form with m³/s inflow; return its junction."""
        tur = self._turbine_of(name)
        if name in self.physical or not self._is_pasada(name):
            self.physical.add(name)
            return self.intake(name) or name
        pf, source = self._pf_for(name, row_pf) or (1.0, "PLP Rendi")
        rendi = float((self.centrals.get(name) or {}).get("efficiency", 1.0) or 1.0)
        factor = rendi / pf
        flow = self.flow(name)
        before = self.inflows.get(flow)
        if flow is not None and before is not None:
            self.inflows.set(flow, before * factor)
        if flow is not None:
            self.inflows.scale_aperture(name, factor)
        if tur.get("flow") is not None:
            jname = name
            if self.junction(jname) is None:
                self.system["junction_array"].append(
                    {"uid": self.next_junction_uid, "name": jname, "drain": True}
                )
                self.next_junction_uid += 1
            if flow is not None:
                flow["junction"] = jname
            tur.pop("flow", None)
            tur["junction_a"] = jname
        tur["production_factor"] = pf
        self.physical.add(name)
        vol_before = self.inflows.volume(before)
        conv = {
            "plant": name,
            "plp_rendi": rendi,
            "real_pf": pf,
            "pf_source": source,
            "factor": factor,
            "inflow_before_hm3": vol_before,
            "inflow_after_hm3": vol_before * factor,
        }
        self.report.conversions.append(conv)
        _logger.info(
            "topology override: pasada %s -> junction form, inflow x %.4g "
            "(Rendi %g / real pf %g from %s)",
            name,
            factor,
            rendi,
            pf,
            source,
        )
        return str(tur["junction_a"])

    def _outflows(self, jname: str | None) -> list[dict[str, Any]]:
        """Waterways leaving junction ``jname``."""
        if jname is None:
            return []
        return [
            w for w in self.system["waterway_array"] if w.get("junction_a") == jname
        ]

    def downstream_conflict(self, name: str) -> str | None:
        """Why ``name`` already has a downstream (None = it has none).

        A waterway leaving the plant without ``junction_b`` (water to the
        sea, e.g. a collapsed ``*_ocean`` outflow) is not a downstream: the
        override re-routes it.
        """
        tur = self.turbine(name)
        if tur is None:
            return None
        if tur.get("junction_b") is not None:
            return f"turbine {name} already discharges to {tur['junction_b']}"
        jname = self.intake(name)
        for ww in self._outflows(jname):
            if ww.get("junction_b") is not None:
                return (
                    f"waterway {ww.get('name')} already leaves {jname} "
                    f"for {ww['junction_b']}"
                )
        for rsv in self.system.get("reservoir_array", []):
            if jname is not None and rsv.get("junction") == jname:
                if rsv.get("spill_junction") is not None:
                    return f"reservoir {name} already spills to {rsv['spill_junction']}"
        return None

    def route(self, name: str, jname: str, target: str) -> None:
        """Send ``name``'s turbined flow and spill into junction ``target``.

        A built-in turbine gets ``junction_b``; every waterway leaving the
        plant to the sea (a turbine waterway or a spill outflow) gets
        ``junction_b = target``; a drain junction becomes ``drain = false``
        with a new spill waterway ``<name>_ver_override``.
        """
        tur = self._turbine_of(name)
        if tur.get("waterway") is None:
            tur["junction_b"] = target
        for ww in self._outflows(jname):
            ww["junction_b"] = target
        junction = self.junction(jname)
        if junction is not None and junction.get("drain"):
            junction["drain"] = False
            self.system["waterway_array"].append(
                {
                    "uid": self.next_waterway_uid,
                    "name": f"{name}_ver_override",
                    "junction_a": jname,
                    "junction_b": target,
                    "fmin": 0.0,
                }
            )
            self.next_waterway_uid += 1

    # -- row kinds ---------------------------------------------------------
    def series(self, row: OverrideRow) -> str | None:
        """Apply a series row; return the skip reason or None."""
        for name, pf in (
            (row.plant, row.plant_pf),
            (row.downstream, row.downstream_pf),
        ):
            reason = self.can_physical(name, pf)
            if reason:
                return reason
        conflict = self.downstream_conflict(row.plant)
        if conflict:
            return f"conflict: {conflict}"
        up_j = self.make_physical(row.plant, row.plant_pf)
        down_j = self.make_physical(row.downstream, row.downstream_pf)
        self.route(row.plant, up_j, down_j)
        return None

    def _canal(self, row: OverrideRow) -> dict[str, Any] | None:
        if row.waterway:
            ww = self._by_name("waterway_array", row.waterway)
            if ww is not None:
                return ww
        hits = [
            w
            for w in self.system["waterway_array"]
            if w.get("junction_a") == row.canal_from
            and w.get("junction_b") == row.canal_to
        ]
        gen = [w for w in hits if "_gen_" in str(w.get("name", ""))]
        hits = gen or hits
        return hits[0] if len(hits) == 1 else None

    @staticmethod
    def _fixed_canal_flow(canal: dict[str, Any]) -> float | None:
        """The canal flow [m³/s] when it is fixed data (scalar fmin = fmax),
        None when it is an LP decision variable."""
        fmin, fmax = canal.get("fmin"), canal.get("fmax")
        if isinstance(fmin, (int, float)) and fmin == fmax:
            return float(fmin)
        return None

    def _qmax(self, name: str) -> float | None:
        """Physical Qmax = PLP pmax / turbine production factor."""
        pmax = float((self.centrals.get(name) or {}).get("pmax", 0.0) or 0.0)
        tur = self.turbine(name) or {}
        pf = tur.get("production_factor")
        if pmax <= 0.0 or not isinstance(pf, (int, float)) or pf <= 0.0:
            return None
        return pmax / float(pf)

    def insert(self, row: OverrideRow) -> str | None:
        """Apply an insert row; return the skip reason or None."""
        canal = self._canal(row)
        if canal is None or canal.get("junction_b") is None:
            return f"canal waterway {row.waterway or row.canal_from} not found"
        fixed = None
        if row.own_inflow == "subtract_canal":
            fixed = self._fixed_canal_flow(canal)
            if fixed is None:
                return (
                    f"canal {canal.get('name')} flow is an LP decision variable "
                    f"(fmin {canal.get('fmin')}, fmax {canal.get('fmax')}), not "
                    f"a series: {row.plant}'s generation-derived inflow cannot "
                    "be reduced by it; PLP status quo kept (canal -> "
                    f"{canal.get('junction_b')}, own series = gen / pf)"
                )
        reason = self.can_physical(row.plant, row.plant_pf)
        if reason:
            return reason
        conflict = self.downstream_conflict(row.plant)
        if conflict:
            return f"conflict: {conflict}"
        if row.own_inflow == "monthly_ratio":
            if row.plant not in self.ratios:
                return f"no own_inflow_ratio rows for {row.plant}"
            if self.inflows.month_of_rows() is None:
                return "no stage months for the monthly own-inflow ratio"
        end = str(canal["junction_b"])
        p_j = self.make_physical(row.plant, row.plant_pf)
        canal["junction_b"] = p_j
        self.route(row.plant, p_j, end)
        flow = self.flow(row.plant)
        values = self.inflows.get(flow)
        if fixed is not None:
            self._subtract_canal(row, canal, flow, values, fixed)
            return None
        if row.own_inflow == "monthly_ratio":
            self._monthly_ratio(row, canal, flow, values)
            return None
        if row.own_inflow == "keep":
            kept = self.inflows.volume(values)
            self.report.pairs.append(
                {
                    "kind": "insert",
                    "plant": row.plant,
                    "canal": canal.get("name"),
                    "own_inflow": "keep",
                    "kept_hm3": kept,
                    "zeroed_hm3": 0.0,
                }
            )
            _logger.info(
                "topology override: %s inserted on canal %s; its own PLP "
                "inflow (%.3f hm3) kept, the canal water comes on top",
                row.plant,
                canal.get("name"),
                kept,
            )
            return None
        if flow is not None and values is not None:
            zeroed = self.inflows.volume(values)
            self.inflows.set(flow, np.zeros_like(values))
            ap = self.inflows.aperture(row.plant)
            if ap is not None:
                self.inflows.scale_aperture(row.plant, 0.0)
            self.report.pairs.append(
                {
                    "kind": "insert",
                    "plant": row.plant,
                    "canal": canal.get("name"),
                    "own_inflow": "zero",
                    "zeroed_hm3": zeroed,
                }
            )
            _logger.info(
                "topology override: %s inserted on canal %s; its own inflow "
                "(%.3f hm3) set to 0 (the canal flow already carries it)",
                row.plant,
                canal.get("name"),
                zeroed,
            )
        return None

    def _monthly_ratio(
        self,
        row: OverrideRow,
        canal: dict[str, Any],
        flow: dict[str, Any] | None,
        values: np.ndarray | None,
    ) -> None:
        """own = PLP series × the river-only ratio of the row's month."""
        ratio = self.ratios[row.plant]
        months = cast(np.ndarray, self.inflows.month_of_rows())
        pair: dict[str, Any] = {
            "kind": "insert",
            "plant": row.plant,
            "canal": canal.get("name"),
            "own_inflow": "monthly_ratio",
            "ratio_by_month": {str(m): ratio[m] for m in sorted(ratio)},
            "zeroed_hm3": 0.0,
        }
        if flow is not None and values is not None:
            factor = np.array([ratio[int(m)] for m in months], dtype=float)
            kept = values * factor
            self.inflows.set(flow, kept)
            self.inflows.scale_aperture_by_month(row.plant, ratio)
            pair.update(
                kept_hm3=self.inflows.volume(kept),
                zeroed_hm3=self.inflows.volume(values - kept),
            )
        self.report.pairs.append(pair)
        _logger.info(
            "topology override: %s inserted on canal %s; own inflow = PLP "
            "series x monthly river-only ratio (%.3f hm3 removed as canal water)",
            row.plant,
            canal.get("name"),
            pair["zeroed_hm3"],
        )

    def _subtract_canal(
        self,
        row: OverrideRow,
        canal: dict[str, Any],
        flow: dict[str, Any] | None,
        values: np.ndarray | None,
        fixed: float,
    ) -> None:
        """own = max(0, own - min(canal, Qmax)) through the subtract rule."""
        qmax = self._qmax(row.plant)
        c = min(fixed, qmax) if qmax is not None else fixed
        pair: dict[str, Any] = {
            "kind": "insert",
            "plant": row.plant,
            "canal": canal.get("name"),
            "own_inflow": "subtract_canal",
            "canal_m3s": c,
            "zeroed_hm3": 0.0,
        }
        if flow is None or values is None:
            pair["note"] = f"{row.plant} has no own inflow; nothing subtracted"
            self.report.pairs.append(pair)
            return
        canal_series = np.full(len(values), c)
        pair.update(_series_stats(values, canal_series))
        if pair["share_d_ge_u"] < self.min_share:
            pair.update(decision="route_only", subtracted_hm3=0.0, clipped_hm3=0.0)
        else:
            diff = values - canal_series
            self.inflows.set(flow, np.maximum(diff, 0.0))
            self.inflows.subtract_constant_aperture(row.plant, c)
            pair.update(
                decision="subtract",
                subtracted_hm3=self.inflows.volume(canal_series),
                clipped_hm3=self.inflows.volume(np.maximum(-diff, 0.0)),
            )
        self.report.pairs.append(pair)
        _logger.info(
            "topology override: %s inserted on canal %s; own inflow minus the "
            "canal flow %.3f m3/s: %s (share %.3f, clipped %.3f hm3)",
            row.plant,
            canal.get("name"),
            c,
            pair["decision"],
            pair["share_d_ge_u"],
            pair["clipped_hm3"],
        )

    def subtract(
        self, rows: list[OverrideRow], min_share: float = DEFAULT_SUBTRACT_MIN_SHARE
    ) -> None:
        """Remove each U's original inflow from D's (clipped at 0) -- only
        when D's PLP series is a total one.

        A row is a real double count when ``D_orig >= U_orig`` in at least
        ``min_share`` of the periods (``share_d_ge_u``); otherwise D's PLP
        series is incremental (intermediate basin) and the row is routed
        without subtraction.  Each pair in the report carries the decision
        (``subtract`` / ``route_only``), the share, the volume ratio
        ``D/U`` and the period ratio quantiles, and the clipped hm³.
        """
        originals: dict[str, np.ndarray | None] = {}
        ap_orig: dict[str, pd.DataFrame | None] = {}
        for row in rows:
            for name in (row.plant, row.downstream):
                if name not in originals:
                    originals[name] = self.inflows.get(self.flow(name))
                    ap = self.inflows.aperture(name)
                    ap_orig[name] = ap.copy() if ap is not None else None
        for row in rows:
            up = originals.get(row.plant)
            d_flow = self.flow(row.downstream)
            current = self.inflows.get(d_flow)
            pair: dict[str, Any] = {
                "kind": "subtract",
                "upstream": row.plant,
                "downstream": row.downstream,
            }
            if up is None or d_flow is None or current is None:
                pair["note"] = (
                    f"{row.plant if up is None else row.downstream} has no "
                    "own inflow; nothing subtracted"
                )
                self.report.pairs.append(pair)
                _logger.info("topology override: %s", pair["note"])
                continue
            pair.update(_series_stats(originals.get(row.downstream), up))
            pair["upstream_hm3"] = self.inflows.volume(up)
            pair["downstream_hm3"] = self.inflows.volume(originals.get(row.downstream))
            if pair["share_d_ge_u"] < min_share:
                pair["decision"] = "route_only"
                pair["subtracted_hm3"] = 0.0
                pair["clipped_hm3"] = 0.0
                self.report.pairs.append(pair)
                _logger.info(
                    "topology override: %s: incremental series (D >= U in "
                    "%.1f %% of the periods < %.1f %%), routed without "
                    "subtraction",
                    row.label(),
                    100.0 * pair["share_d_ge_u"],
                    100.0 * min_share,
                )
                continue
            pair["decision"] = "subtract"
            diff = current - up
            clipped = np.maximum(-diff, 0.0)
            self.inflows.set(d_flow, np.maximum(diff, 0.0))
            self.inflows.subtract_aperture(row.downstream, ap_orig.get(row.plant))
            pair["subtracted_hm3"] = self.inflows.volume(up)
            pair["clipped_hm3"] = self.inflows.volume(clipped)
            self.report.pairs.append(pair)
            if pair["clipped_hm3"] > 0.0:
                _logger.warning(
                    "topology override: %s − %s inflow clipped at 0: %.3f hm3",
                    row.downstream,
                    row.plant,
                    pair["clipped_hm3"],
                )


def convert_pond_pasadas(
    planning: dict[str, Any],
    names: list[str],
    options: dict[str, Any],
    central_parser: Any,
    real_pf: dict[str, float],
) -> list[dict[str, Any]]:
    """Put the flow-driven PLP pasadas ``names`` in junction form (the
    ``make_physical`` conversion of the override: intake junction, inflow
    × Rendi / real pf, ``production_factor = real pf``) so a regulation
    pond has an intake.  Plants already in junction form (no
    ``Turbine.flow``: serie plants, earlier override conversions,
    ``--ror-as-reservoirs`` promotions) are left alone.  Raise
    ``ValueError`` when a plant cannot be converted (no real pf): the
    ponds were requested, so a pond is never dropped silently.  Returns
    the conversion records."""
    centrals = {
        str(c.get("name")): c for c in getattr(central_parser, "centrals", None) or []
    }
    ov = _Override(planning, options, centrals, real_pf)
    failed: list[str] = []
    for name in names:
        tur = ov.turbine(name)
        if tur is None or tur.get("flow") is None or not ov._is_pasada(name):
            continue
        reason = ov.can_physical(name, None)
        if reason:
            failed.append(f"{name}: {reason}")
            continue
        ov.make_physical(name, None)
    if failed:
        raise ValueError(
            "regulation_ponds = cyclic: pond plant(s) cannot get an intake "
            f"junction: {'; '.join(failed)}"
        )
    ov.inflows.write()
    return ov.report.conversions


def _total_volume(ov: _Override) -> float:
    return sum(ov.inflows.volume(ov.inflows.get(f)) for f in ov.system["flow_array"])


def apply_topology_override(
    planning: dict[str, Any],
    path: str | Path,
    options: dict[str, Any],
    central_parser: Any = None,
) -> dict[str, Any]:
    """Apply the override table to ``planning`` (and its inflow tables).

    Returns the report dict, also written to
    ``<output_dir>/topology_override_report.json``.
    """
    rows = load_topology_override(path)
    centrals: dict[str, dict[str, Any]] = {}
    if central_parser is not None:
        for central in getattr(central_parser, "centrals", None) or []:
            centrals[str(central.get("name"))] = central
    real_pf = load_real_production_factors(DEFAULT_REGULATION_PONDS_TABLE)
    pond_path, explicit = resolve_table(
        options.get("regulation_ponds_table"), DEFAULT_REGULATION_PONDS_TABLE
    )
    if pond_path is not None and explicit:
        real_pf.update(load_real_production_factors(pond_path))

    raw_share = options.get("topology_subtract_min_share")
    min_share = DEFAULT_SUBTRACT_MIN_SHARE if raw_share is None else float(raw_share)
    if not 0.0 <= min_share <= 1.0:
        raise ValueError(f"topology_subtract_min_share {min_share} outside [0, 1]")
    ov = _Override(planning, options, centrals, real_pf)
    ov.min_share = min_share
    if any(r.apply and r.own_inflow == "monthly_ratio" for r in rows):
        ratio_path = options.get("own_inflow_ratio_table") or (
            DEFAULT_OWN_INFLOW_RATIO_TABLE
        )
        ov.ratios = load_own_inflow_ratio(ratio_path)
    before = _total_volume(ov)
    to_subtract: list[OverrideRow] = []
    for row in rows:
        entry = {"row": row.label(), "verdict": row.verdict, "note": row.note}
        if not row.apply:
            ov.report.listed.append(entry)
            continue
        reason = ov.series(row) if row.kind == "series" else ov.insert(row)
        if reason is not None:
            ov.report.skipped.append({**entry, "reason": reason})
            _logger.info("topology override: skipped %s: %s", row.label(), reason)
            continue
        ov.report.applied.append(entry)
        _logger.info("topology override: applied %s", row.label())
        if row.kind == "series" and row.subtract_inflow:
            to_subtract.append(row)

    conversion = sum(
        c["inflow_after_hm3"] - c["inflow_before_hm3"] for c in ov.report.conversions
    )
    ov.subtract(to_subtract, min_share)
    ov.inflows.write()
    after = _total_volume(ov)
    subtracted = sum(p.get("subtracted_hm3", 0.0) for p in ov.report.pairs)
    clipped = sum(p.get("clipped_hm3", 0.0) for p in ov.report.pairs)
    zeroed = sum(p.get("zeroed_hm3", 0.0) for p in ov.report.pairs)
    expected = before + conversion - subtracted + clipped - zeroed
    balance = {
        "unit": "hm3 (expected over the forward scenarios, physical m3/s "
        "for converted pasadas)",
        "before_hm3": before,
        "conversion_hm3": conversion,
        "subtracted_hm3": subtracted,
        "clipped_hm3": clipped,
        "zeroed_hm3": zeroed,
        "after_hm3": after,
        "residual_hm3": after - expected,
    }
    report = {
        "table": str(path),
        "applied": ov.report.applied,
        "skipped": ov.report.skipped,
        "not_applied_review": ov.report.listed,
        "pasada_conversions": ov.report.conversions,
        "inflow_edits": ov.report.pairs,
        "subtract_decisions": {
            "min_share": min_share,
            "subtract": [
                p.get("downstream") or p.get("plant")
                for p in ov.report.pairs
                if p.get("decision") == "subtract"
            ],
            "route_only": [
                p.get("downstream") or p.get("plant")
                for p in ov.report.pairs
                if p.get("decision") == "route_only"
            ],
        },
        "water_balance": balance,
    }
    _logger.info(
        "topology override: %d applied, %d skipped, %d listed for review "
        "(not applied): %s",
        len(ov.report.applied),
        len(ov.report.skipped),
        len(ov.report.listed),
        ", ".join(e["row"] for e in ov.report.listed),
    )
    _logger.info(
        "topology override water balance [hm3]: before %.3f + conversion "
        "%.3f − subtracted %.3f + clipped %.3f − zeroed %.3f = after %.3f "
        "(residual %.3g)",
        before,
        conversion,
        subtracted,
        clipped,
        zeroed,
        after,
        balance["residual_hm3"],
    )
    out_dir = options.get("output_dir")
    if out_dir is not None:
        target = Path(out_dir) / REPORT_NAME
        target.parent.mkdir(parents=True, exist_ok=True)
        with open(target, "w", encoding="utf-8") as fh:
            json.dump(report, fh, indent=2)
            fh.write("\n")
    return report
