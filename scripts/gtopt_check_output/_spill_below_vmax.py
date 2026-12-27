# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Post-check: a large reservoir spills while it is not full.

A large reservoir spills only at its maximum level: spill with
``V < vmax`` is a fictitious artefact of the LP (owner rule 2026-12-23).
The spill leaves the generating chain (``plp2gtopt`` routes every
reservoir spill to the sink by default), so it is never profitable below
``vmax``; a hit therefore means the water had no value there (a fixed
trajectory, an end-of-horizon with worthless water, a forced outflow) or a
spill routed into a downstream plant (``--spill-downstream`` /
``--legacy-profile cen``).

Spill = every spill-like outflow of the reservoir: ``Reservoir/drain_sol``
[m³/s], the drain of the reservoir's own junction (``Junction.drain``) and
the spill waterways leaving that junction (``_ver_`` / ``Vert_`` /
``type = "spill"``).  Volume = ``Reservoir/energy_sol`` (end of block).

The reference level is the *effective* vmax: ``emax``, lowered where a
seepage curve would push more water into its receiving junction than the
junction's outlets can carry (the outlet capacity then caps the volume,
e.g. CIPRESES: filtration 20.1 m³/s into Ojos de Agua caps V at
175.85 hm³ < emax = 176.91 hm³; PLP has the same cap).

The blocks of a stage are load-duration blocks, not a time sequence, so
the block volumes inside a stage are an LP bookkeeping path: a stage that
overflows may book its whole spill in one block, dip, and refill.  Each
spilling block below the effective vmax is classified:

* ``pulse`` — a block at or after it in the same stage is at vmax: the
  stage does overflow and only the intra-stage booking is uneven (spill
  switching on and off while ``V < vmax``);
* ``fictitious`` — no block from it to the end of the stage reaches vmax:
  the water was dumped below the crest;
* ``rise`` — a limit on how fast the volume may rise binds
  (``ReservoirDischargeLimit`` with ``applies_to = "net_rise"``, dual not
  zero in the block, or in the stage for a daily or stage limit): the
  limit makes the spill.

An ``emax`` schedule (inline or an input table) is read per block; a
reservoir whose table is not found is named, not checked.  The spill cost is NOT a lever
against these hits: it is only the gates' O&M tie-break (owner rule 2026-12-23).
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from ._reader import get_block_durations, open_dataset
from ._resolve import CaseFields, fields_of, number
from ._seepage_floor import _long_frame

CHECK_ID = "spill_below_vmax"
#: Reservoirs with ``emax`` at or above this [hm³] are "large".
DEFAULT_LARGE_EMAX = 50.0
#: Spill [m³/s] at or below this is zero.
DEFAULT_FLOW_TOL = 1e-3
#: Absolute volume tolerance [hm³] of "full".
DEFAULT_VOL_TOL = 1e-2
#: Relative volume tolerance of "full" (fraction of emax).
DEFAULT_REL_TOL = 1e-4
#: hm³ per (m³/s · h).
HM3_PER_FLOW_HOUR = 0.0036
#: ``|dual|`` of a limit that binds.
DUAL_TOL = 1e-6
#: Hit kinds (see the module docstring).
KIND_FICTITIOUS = "fictitious"
KIND_PULSE = "pulse"
KIND_RISE = "rise"
#: Waterway name markers of a spill arc (spill_om_cost.hpp convention).
_TIME = ("scenario", "stage", "block")
_SPILL_MARKERS = ("_ver_", "_ver", "vert_")


@dataclass(frozen=True)
class SpillBelowVmaxHit:  # pylint: disable=too-many-instance-attributes
    """One block where a large reservoir spills below its maximum level."""

    reservoir: str
    scenario: int
    stage: int
    block: int
    spill: float  # m³/s
    volume: float  # hm³, end of block
    emax: float  # hm³, effective vmax
    spill_hm3: float | None = None
    kind: str = KIND_FICTITIOUS

    @property
    def gap(self) -> float:
        """``vmax − V`` [hm³]."""
        return self.emax - self.volume


def _curve_at(segments: list[dict], volume: float) -> float:
    """The piecewise seepage curve at *volume*: the segment whose start
    volume is the largest one <= *volume* (PLP plpfilemb tramos)."""
    ordered = sorted(segments, key=lambda s: float(s.get("volume") or 0.0))
    seg = ordered[0]
    for cand in ordered:
        if float(cand.get("volume") or 0.0) <= volume + 1e-12:
            seg = cand
    return float(seg.get("constant") or 0.0) + float(seg.get("slope") or 0.0) * volume


def _outlet_capacity(system: dict, junction: str) -> float | None:
    """Total ``fmax`` [m³/s] of the outlets of *junction*; ``None`` when an
    outlet is unbounded, the junction drains or a turbine leaves it."""
    for jun in system.get("junction_array", []) or []:
        if jun.get("name") == junction and jun.get("drain"):
            return None
    if any(
        t.get("junction_a") == junction for t in system.get("turbine_array", []) or []
    ):
        return None
    cap = 0.0
    found = False
    for way in system.get("waterway_array", []) or []:
        if way.get("junction_a") != junction:
            continue
        fmax = number(way.get("fmax"))
        if fmax is None:
            return None
        cap += fmax
        found = True
    return cap if found else None


def seepage_vmax(system: dict, reservoir: dict, emax: float) -> float:
    """Effective vmax [hm³] of *reservoir*: ``emax`` lowered to the volume
    where a seepage curve reaches the capacity of its receiving junction's
    outlets (the seepage row then caps the storage)."""
    name = reservoir.get("name")
    uid = reservoir.get("uid")
    ways = {
        w.get("name"): w for w in system.get("waterway_array", []) or [] if "name" in w
    }
    best = emax
    for seep in system.get("reservoir_seepage_array", []) or []:
        if seep.get("reservoir") not in (name, uid):
            continue
        segments = seep.get("segments") or []
        way = ways.get(seep.get("waterway"))
        if not segments or way is None:
            continue
        cap = _outlet_capacity(system, str(way.get("junction_b")))
        if cap is None or _curve_at(segments, emax) <= cap + 1e-9:
            continue
        ordered = sorted(segments, key=lambda s: float(s.get("volume") or 0.0))
        for k, seg in enumerate(ordered):
            v0 = float(seg.get("volume") or 0.0)
            v1 = (
                float(ordered[k + 1].get("volume") or 0.0)
                if k + 1 < len(ordered)
                else emax
            )
            slope = float(seg.get("slope") or 0.0)
            const = float(seg.get("constant") or 0.0)
            if const + slope * max(v1, v0) <= cap or slope <= 0.0:
                continue
            best = min(best, max(v0, (cap - const) / slope))
            break
    return best


def large_reservoirs(
    planning: dict,
    large_emax: float = DEFAULT_LARGE_EMAX,
    fields: CaseFields | None = None,
) -> tuple[dict[int, dict], list[str]]:
    """``({uid: planning row}, unknown names)`` of the large reservoirs:
    those whose largest ``emax`` of the horizon is >= *large_emax*.  A
    reservoir whose ``emax`` table is not found is named instead."""
    fields = fields or CaseFields(planning)
    out: dict[int, dict] = {}
    unknown: list[str] = []
    for rsv in planning.get("system", {}).get("reservoir_array", []) or []:
        emax = rsv.get("emax")
        if emax is None:
            continue
        uid = int(rsv["uid"])
        largest = fields.largest("Reservoir", uid, emax)
        if largest is None:
            unknown.append(str(rsv.get("name", uid)))
        elif largest >= large_emax:
            out[uid] = rsv
    return out, unknown


def _effective_vmax(
    system: dict, large: dict[int, dict], fields: CaseFields, cells: pd.DataFrame
) -> np.ndarray:
    """:func:`seepage_vmax` of every row, at the ``emax`` of its block."""
    rows = cells.assign(**{c: 1 for c in _TIME if c not in cells.columns})
    emax = fields.at("Reservoir", {u: r["emax"] for u, r in large.items()}, rows)
    out = np.array(emax)
    uids = cells["uid"].to_numpy()
    for uid, rsv in large.items():
        mine = uids == uid
        for value in np.unique(emax[mine & ~np.isnan(emax)]):
            out[mine & (emax == value)] = seepage_vmax(system, rsv, float(value))
    return out


def _is_spill_way(way: dict) -> bool:
    if way.get("type") == "spill":
        return True
    low = str(way.get("name", "")).lower()
    return any(m in low for m in _SPILL_MARKERS)


def _other_spill_paths(
    results_dir: Path, planning: dict, uids: set[int]
) -> list[pd.DataFrame]:
    """Junction drains and spill waterways of the reservoirs' junctions, as
    long frames keyed by the RESERVOIR uid."""
    system = planning.get("system", {})
    by_junction: dict[Any, int] = {}
    for rsv in system.get("reservoir_array", []) or []:
        if int(rsv.get("uid", -1)) in uids and rsv.get("junction") is not None:
            by_junction[rsv["junction"]] = int(rsv["uid"])
    frames: list[pd.DataFrame] = []
    jmap = {
        int(j["uid"]): by_junction.get(j.get("name"), by_junction.get(j.get("uid")))
        for j in system.get("junction_array", []) or []
        if j.get("drain") and "uid" in j
    }
    jmap = {k: v for k, v in jmap.items() if v is not None}
    if jmap:
        ds = open_dataset(results_dir, "Junction/drain_sol")
        if ds is not None:
            df = _long_frame(ds, set(jmap))
            df["uid"] = df["uid"].map(jmap)
            frames.append(df)
    wmap = {
        int(w["uid"]): by_junction.get(w.get("junction_a"))
        for w in system.get("waterway_array", []) or []
        if "uid" in w and _is_spill_way(w)
    }
    wmap = {k: v for k, v in wmap.items() if v is not None}
    if wmap:
        ds = open_dataset(results_dir, "Waterway/flow_sol")
        if ds is not None:
            df = _long_frame(ds, set(wmap))
            df["uid"] = df["uid"].map(wmap)
            frames.append(df)
    return frames


def _block_order(planning: dict) -> dict[int, int]:
    blocks = planning.get("simulation", {}).get("block_array", []) or []
    return {int(b.get("uid", k)): k for k, b in enumerate(blocks)}


def _rise_limited(
    results_dir: Path, planning: dict, large: dict[int, dict]
) -> set[tuple[int, ...]]:
    """``(uid, scenario, stage, block)`` where a limit on the rise of a
    large reservoir binds; without the block for a daily or stage limit."""
    refs = {str(k): u for u, r in large.items() for k in (u, r.get("name"))}
    limits = {
        int(row.get("uid", 0)): (refs[str(row.get("reservoir"))], row.get("period"))
        for row in planning["system"].get("reservoir_discharge_limit_array", []) or []
        if row.get("applies_to") == "net_rise" and str(row.get("reservoir")) in refs
    }
    dataset = open_dataset(results_dir, "ReservoirDischargeLimit/dvol_dual")
    if not limits or dataset is None:
        return set()
    frame = _long_frame(dataset, set(limits))
    frame = frame[frame["value"].abs() > DUAL_TOL]
    out: set[tuple[int, ...]] = set()
    for row in frame.itertuples(index=False):
        uid, period = limits[int(row.uid)]
        time = [int(getattr(row, c, 0) or 0) for c in _TIME]
        out.add((uid, *(time if period == "block" else time[:2])))
    return out


def detect_spill_below_vmax(  # pylint: disable=too-many-arguments,too-many-locals
    results_dir: Path,
    planning: dict,
    *,
    large_emax: float = DEFAULT_LARGE_EMAX,
    flow_tol: float = DEFAULT_FLOW_TOL,
    vol_tol: float = DEFAULT_VOL_TOL,
    rel_tol: float = DEFAULT_REL_TOL,
) -> tuple[list[SpillBelowVmaxHit], list[str], str | None]:
    """Return ``(hits, skipped reservoirs, skip_reason)``; ``skip_reason``
    is ``None`` when the check ran."""
    fields = fields_of(planning, results_dir)
    large, skipped = large_reservoirs(planning, large_emax, fields)
    if not large:
        return [], skipped, f"no reservoir with emax >= {large_emax:g} hm³"
    uids = set(large)
    parts = _other_spill_paths(results_dir, planning, uids)
    drain_ds = open_dataset(results_dir, "Reservoir/drain_sol")
    if drain_ds is not None:
        parts.append(_long_frame(drain_ds, uids))
    if not parts:
        return (
            [],
            skipped,
            "no reservoir spill in the output (Reservoir/drain_sol, junction "
            "drain or spill waterway)",
        )
    energy_ds = open_dataset(results_dir, "Reservoir/energy_sol")
    if energy_ds is None:
        return [], skipped, "no reservoir volume in the output (Reservoir/energy_sol)"
    drain = pd.concat(parts, ignore_index=True)
    key = [c for c in ("scenario", "stage", "block", "uid") if c in drain.columns]
    drain = drain.groupby(key, as_index=False)["value"].sum()
    if not (drain["value"] > flow_tol).any():
        return [], skipped, None
    energy = _long_frame(energy_ds, uids)
    cells = energy.merge(drain, on=key, how="left", suffixes=("_v", "_q"))
    cells["value_q"] = cells["value_q"].fillna(0.0)
    cells["vmax"] = _effective_vmax(planning.get("system", {}), large, fields, cells)
    tol = (cells["vmax"] * rel_tol).clip(lower=vol_tol)
    # A level that is not known counts as full: it is not judged.
    cells["full"] = ~(cells["value_v"] < cells["vmax"] - tol)
    order = _block_order(planning)
    if "block" in cells.columns:
        cells["_pos"] = cells["block"].map(lambda b: order.get(int(b), int(b)))
    else:
        cells["_pos"] = 0
    group = [c for c in ("uid", "scenario", "stage") if c in cells.columns]
    cells = cells.sort_values([*group, "_pos"], ascending=False, ignore_index=True)
    # Full at this block or at any later block of the same stage.
    cells["full_later"] = cells.groupby(group)["full"].cummax()
    hours = get_block_durations(planning)
    rise = _rise_limited(results_dir, planning, large)
    hits: list[SpillBelowVmaxHit] = []
    for row in cells[(cells["value_q"] > flow_tol) & ~cells["full"]].itertuples(
        index=False
    ):
        block = int(getattr(row, "block", 0) or 0)
        dur = hours.get(block)
        spill = float(row.value_q)
        cell = (
            int(row.uid),
            int(getattr(row, "scenario", 0) or 0),
            int(getattr(row, "stage", 0) or 0),
            block,
        )
        kind = KIND_PULSE if bool(row.full_later) else KIND_FICTITIOUS
        if cell in rise or cell[:3] in rise:
            kind = KIND_RISE
        hits.append(
            SpillBelowVmaxHit(
                reservoir=str(large[int(row.uid)].get("name", row.uid)),
                scenario=cell[1],
                stage=cell[2],
                block=block,
                spill=spill,
                volume=float(row.value_v),
                emax=float(row.vmax),
                spill_hm3=(
                    spill * float(dur) * HM3_PER_FLOW_HOUR
                    if isinstance(dur, (int, float))
                    else None
                ),
                kind=kind,
            )
        )
    hits.sort(
        key=lambda h: (h.kind != KIND_FICTITIOUS, -(h.spill_hm3 or 0.0), -h.spill)
    )
    return hits, skipped, None


def summarize(hits: list[SpillBelowVmaxHit]) -> pd.DataFrame:
    """Per reservoir: blocks, total hm³ and max m³/s of the hits."""
    if not hits:
        return pd.DataFrame(columns=["reservoir", "blocks", "spill_hm3", "max_m3s"])
    df = pd.DataFrame(
        {
            "reservoir": [h.reservoir for h in hits],
            "spill_hm3": [h.spill_hm3 or 0.0 for h in hits],
            "spill": [h.spill for h in hits],
        }
    )
    out = df.groupby("reservoir", as_index=False).agg(
        blocks=("spill", "size"),
        spill_hm3=("spill_hm3", "sum"),
        max_m3s=("spill", "max"),
    )
    return out.sort_values("spill_hm3", ascending=False, ignore_index=True)


def format_hits(
    hits: list[SpillBelowVmaxHit], top_n: int = 5, kind: str | None = None
) -> str:
    """One-line summary: per-reservoir totals and the largest cells (of
    one *kind* when given)."""
    if kind is not None:
        hits = [h for h in hits if h.kind == kind]
    per = summarize(hits)
    totals = ", ".join(
        f"{r.reservoir} {int(r.blocks)} block(s) {r.spill_hm3:.4g} hm³ "
        f"(max {r.max_m3s:.4g} m³/s)"
        for r in per.itertuples(index=False)
    )
    shown = ", ".join(
        f"{h.reservoir} sc{h.scenario}/st{h.stage}/b{h.block} "
        f"{h.spill:.4g} m³/s at V={h.volume:.5g} < vmax={h.emax:.5g} hm³"
        for h in hits[:top_n]
    )
    more = f" (+{len(hits) - top_n} more)" if len(hits) > top_n else ""
    what = {
        KIND_FICTITIOUS: "spills below its maximum level with no block of the "
        "stage reaching it afterwards (fictitious spill)",
        KIND_PULSE: "spills below its maximum level while a later block of "
        "the same stage is full (intra-stage spill pulse)",
        KIND_RISE: "spills below its maximum level because a limit on the "
        "rise of its volume binds",
    }.get(kind or "", "spills below its maximum level")
    return (
        f"{len(hits)} block(s) where a large reservoir {what}: {totals}; "
        f"largest: {shown}{more}"
    )


def as_rows(hits: list[SpillBelowVmaxHit]) -> list[dict[str, Any]]:
    """Plain dict rows (for JSON indicators)."""
    return [
        {
            "reservoir": h.reservoir,
            "scenario": h.scenario,
            "stage": h.stage,
            "block": h.block,
            "spill_m3s": h.spill,
            "volume_hm3": h.volume,
            "vmax_hm3": h.emax,
            "spill_hm3": h.spill_hm3,
            "kind": h.kind,
        }
        for h in hits
    ]
