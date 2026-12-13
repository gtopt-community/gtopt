# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Overlay the PCP week (a ``plexos2gtopt --horizon-mode hourly`` case) on phase 0.

The base (PLP) case keeps the topology, the hydro model and the costs for
the whole horizon.  From the PCP case of day D the builder takes, for the
hourly phase 0 only (documented rules, all reported):

=====================  ======================================================
item                   rule
=====================  ======================================================
unit commitment        every PCP ``Commitment`` whose generator maps to a base
                       generator is copied (scalars as is; per-block
                       schedules such as ``fixed_status`` / ``pmin`` go to
                       ``Commitment/<field>.parquet`` rows of the phase-0
                       stages only).  Commitments are enforced only on
                       chronological stages, i.e. phase 0.
generator availability ``pmax`` of every mapped generator in phase 0 = the PCP
                       hourly ``pmax`` (forecasts, outages); ``--phase0-pmax
                       plp`` keeps the base values.
demand                 ``pcp-shape`` (default): every base demand is scaled
                       hour by hour by PCP total load / base total load;
                       ``plp`` keeps the base values.
inflows                ``plp`` (default): scenario mean of the base inflows
                       (consistent hydro model); ``pcp``: PCP hourly inflows
                       on the base flows at the same junction.
initial states         reservoir ``eini`` = PCP ``eini`` converted to base
                       volume units (ratio of ``flow_conversion_rate``),
                       clamped into the base bounds; battery ``eini`` = PCP
                       ``eini`` clamped likewise.  Unmatched base reservoirs
                       keep their base ``eini`` (reported: they start from
                       the base start date, not day D).
=====================  ======================================================
"""

from __future__ import annotations

from collections.abc import Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.dataframe import int32_table

from gtopt_daily.names import NameMap, match_names

PHASE0_DEMAND_MODES = ("pcp-shape", "plp")
PHASE0_INFLOW_MODES = ("plp", "pcp")
PHASE0_PMAX_MODES = ("pcp", "plp")
#: Volume frame of the PCP -> base reservoir eini mapping.  ``auto``: detect
#: per reservoir whether the base holds the useful band or the total volume;
#: a useful-band base takes ``eini_total - vmin_total`` with ``vmin_total``
#: from ``--volume-offsets`` (operator / Infotecnica data), never from the
#: PLEXOS band.  ``plexos-band``: as ``auto`` but the offset defaults to the
#: PCP ``emin`` (comparison only).  ``total``: the PCP volume as is (the
#: behaviour before the frame check).
VOLUME_FRAMES = ("auto", "plexos-band", "total")
#: Relative band tolerance of the useful-frame detection.
BAND_REL_TOL = 0.05

#: Commitment fields never copied (identity / provenance).
_COMMIT_SKIP = frozenset({"uid", "name", "generator", "description"})


@dataclass(frozen=True)
class OverlayOptions:
    """Phase-0 overlay rules."""

    demand: str = "pcp-shape"
    inflows: str = "plp"
    pmax: str = "pcp"
    commitments: bool = True
    initial_states: bool = True
    volume_frame: str = "auto"
    #: ``{reservoir: total volume at the useful-band floor}`` [base units]
    volume_offsets: Mapping[str, float] = field(default_factory=dict)


@dataclass
class OverlayReport:
    """What the overlay did, for the build report."""

    maps: dict[str, NameMap] = field(default_factory=dict)
    conflicts: list[dict[str, Any]] = field(default_factory=list)
    notes: list[str] = field(default_factory=list)
    counts: dict[str, int] = field(default_factory=dict)

    def to_json(self) -> dict[str, Any]:
        """JSON-able form."""
        return {
            "name_maps": {k: v.summary() for k, v in self.maps.items()},
            "conflicts": self.conflicts,
            "notes": self.notes,
            "counts": self.counts,
        }


def hourly_values(value: Any, n_hours: int) -> np.ndarray | None:
    """PCP inline value as *n_hours* hourly values (``None`` if not inline).

    Accepts a scalar, a 1-D list (per block) or a 2-D ``[stage][block]``
    list of the single-stage hourly PCP case.
    """
    if value is None or isinstance(value, (bool, str)):
        return None
    if isinstance(value, (int, float)):
        return np.full(n_hours, float(value))
    if isinstance(value, list):
        flat: list[Any] = []
        for item in value:
            if isinstance(item, list):
                flat.extend(item)
            else:
                flat.append(item)
        if len(flat) < n_hours:
            return None
        arr = np.array(flat[:n_hours], dtype=float)
        return arr
    return None


def _names_by_uid(elements: Sequence[Mapping[str, Any]]) -> dict[int, str]:
    return {int(e["uid"]): str(e["name"]) for e in elements}


def _fk_name(value: Any, by_uid: Mapping[int, str]) -> str:
    if isinstance(value, (int, np.integer)) and not isinstance(value, bool):
        return by_uid.get(int(value), str(value))
    return str(value)


def _phase0_keys(n_hours: int) -> pd.DataFrame:
    """``stage`` / ``block`` uids of the phase-0 hours (24 per stage)."""
    h = np.arange(n_hours)
    return pd.DataFrame({"stage": h // 24 + 1, "block": h + 1})


def _replace_rows(path: Path, new: pd.DataFrame, n_hours: int) -> int:
    """Replace the phase-0 rows of *path* for the uids present in *new*."""
    table = pq.read_table(path)
    df = table.to_pandas()
    phase0_stages = set(range(1, n_hours // 24 + 1))
    uids = set(new["uid"].unique().tolist())
    keep = ~(df["stage"].isin(phase0_stages) & df["uid"].isin(uids))
    if "scenario" in df.columns and "scenario" not in new.columns:
        scen = pd.DataFrame({"scenario": sorted(df["scenario"].unique())})
        new = scen.merge(new, how="cross")
    out = pd.concat([df[keep], new[df.columns]], ignore_index=True)
    idx = [c for c in ("scenario", "stage", "block", "uid") if c in out.columns]
    out = out.sort_values(idx, kind="stable").reset_index(drop=True)
    pq.write_table(
        int32_table(
            pa.Table.from_pandas(out, schema=table.schema, preserve_index=False)
        ),
        path,
        compression="zstd",
    )
    return int((~keep).sum())


def _long_rows(uid: int, values: np.ndarray) -> pd.DataFrame:
    keys = _phase0_keys(len(values))
    keys["uid"] = uid
    keys["value"] = values
    return keys


def overlay_pmax(
    pcp: Mapping[str, Any],
    base_sys: dict[str, Any],
    gen_map: NameMap,
    in_dir: Path,
    n_hours: int,
    report: OverlayReport,
) -> None:
    """PCP hourly ``pmax`` onto the phase-0 rows of ``Generator/pmax``."""
    path = in_dir / "Generator" / "pmax.parquet"
    base_by_name = {g["name"]: g for g in base_sys["generator_array"]}
    rows = []
    scalar_base = []
    for g in pcp["system"]["generator_array"]:
        tgt = gen_map.get(g["name"])
        if tgt is None:
            continue
        vals = hourly_values(g.get("pmax"), n_hours)
        if vals is None:
            continue
        bg = base_by_name[tgt]
        if not (isinstance(bg.get("pmax"), str) and bg["pmax"] == "pmax"):
            scalar_base.append(tgt)
            continue
        rows.append(_long_rows(int(bg["uid"]), vals))
    if scalar_base:
        report.notes.append(
            f"{len(scalar_base)} mapped generators have a scalar base pmax; "
            "their phase-0 pmax stays the base value"
        )
    if rows and path.exists():
        n = _replace_rows(path, pd.concat(rows, ignore_index=True), n_hours)
        report.counts["phase0_pmax_generators"] = len(rows)
        report.counts["phase0_pmax_rows_replaced"] = n


def overlay_demand(
    pcp: Mapping[str, Any], in_dir: Path, n_hours: int, report: OverlayReport
) -> None:
    """Scale base demands hour by hour to the PCP system load."""
    pcp_tot = np.zeros(n_hours)
    for d in pcp["system"]["demand_array"]:
        vals = hourly_values(d.get("lmax"), n_hours)
        if vals is None:
            report.notes.append(f"PCP demand {d['name']}: lmax not inline, skipped")
            continue
        pcp_tot += vals
    path = in_dir / "Demand" / "lmax.parquet"
    df = pq.read_table(path).to_pandas()
    p0 = df[df["stage"] <= n_hours // 24]
    base_tot = p0.groupby("block")["value"].sum().reindex(range(1, n_hours + 1))
    base_arr = base_tot.fillna(0.0).to_numpy()
    with np.errstate(divide="ignore", invalid="ignore"):
        factor = np.where(
            base_arr > 0, pcp_tot / np.where(base_arr > 0, base_arr, 1), 1.0
        )
    new = p0.assign(value=p0["value"].to_numpy() * factor[p0["block"].to_numpy() - 1])
    _replace_rows(path, new[["stage", "block", "uid", "value"]], n_hours)
    report.counts["phase0_demand_rows"] = len(new)
    report.conflicts.append(
        {
            "item": "phase-0 system load",
            "rule": "pcp-shape: base demands scaled to the PCP hourly total",
            "pcp_MWh": float(pcp_tot.sum()),
            "base_MWh": float(base_arr.sum()),
            "ratio": float(pcp_tot.sum() / base_arr.sum()) if base_arr.sum() else None,
            "factor_min": float(factor.min()),
            "factor_max": float(factor.max()),
        }
    )


def overlay_inflows(
    pcp: Mapping[str, Any],
    base_sys: dict[str, Any],
    in_dir: Path,
    n_hours: int,
    report: OverlayReport,
) -> None:
    """PCP hourly inflows onto the base flows of the same junction."""
    junc_by_uid = _names_by_uid(base_sys.get("junction_array", []))
    base_by_junc: dict[str, list[dict[str, Any]]] = {}
    for f in base_sys.get("flow_array", []):
        jname = _fk_name(f.get("junction"), junc_by_uid)
        base_by_junc.setdefault(jname, []).append(f)
    pcp_flows = [f for f in pcp["system"].get("flow_array", []) if f.get("junction")]
    jmap = match_names(
        "flow_junction", [str(f["junction"]) for f in pcp_flows], list(base_by_junc)
    )
    report.maps["flow_junction"] = jmap
    rows = []
    for f in pcp_flows:
        tgt = jmap.get(str(f["junction"]))
        vals = hourly_values(f.get("discharge"), n_hours)
        if tgt is None or vals is None:
            continue
        cands = [b for b in base_by_junc[tgt] if b.get("discharge") == "discharge"]
        if len(cands) != 1:
            report.notes.append(
                f"inflow at {tgt}: {len(cands)} base flows, PCP inflow skipped"
            )
            continue
        rows.append(_long_rows(int(cands[0]["uid"]), vals))
    if rows:
        _replace_rows(
            in_dir / "Flow" / "discharge.parquet",
            pd.concat(rows, ignore_index=True),
            n_hours,
        )
    report.counts["phase0_inflows_overlaid"] = len(rows)


def overlay_commitments(
    pcp: Mapping[str, Any],
    gen_map: NameMap,
    base_sys: dict[str, Any],
    in_dir: Path,
    n_hours: int,
    report: OverlayReport,
) -> list[dict[str, Any]]:
    """Base-side ``commitment_array`` from the PCP commitments."""
    base_uid = {g["name"]: int(g["uid"]) for g in base_sys["generator_array"]}
    out: list[dict[str, Any]] = []
    sched: dict[str, list[pd.DataFrame]] = {}
    skipped = []
    for uid, c in enumerate(pcp["system"].get("commitment_array", []), start=1):
        tgt = gen_map.get(str(c["generator"]))
        if tgt is None:
            skipped.append(str(c["generator"]))
            continue
        new: dict[str, Any] = {
            "uid": uid,
            "name": f"uc_{tgt}",
            "generator": base_uid[tgt],
        }
        for k, v in c.items():
            if k in _COMMIT_SKIP:
                continue
            if isinstance(v, list):
                vals = hourly_values(v, n_hours)
                if vals is None:
                    report.notes.append(f"commitment {tgt}.{k}: short schedule dropped")
                    continue
                sched.setdefault(k, []).append(_long_rows(uid, vals))
                new[k] = k
            else:
                new[k] = v
        new["description"] = f"PCP commitment of {c['generator']} (gtopt_daily)"
        out.append(new)
    for k, frames in sched.items():
        df = pd.concat(frames, ignore_index=True)
        dst = in_dir / "Commitment" / f"{k}.parquet"
        dst.parent.mkdir(parents=True, exist_ok=True)
        pq.write_table(
            int32_table(pa.Table.from_pandas(df, preserve_index=False)),
            dst,
            compression="zstd",
        )
    report.counts["commitments"] = len(out)
    report.counts["commitments_unmapped"] = len(skipped)
    if skipped:
        report.conflicts.append(
            {
                "item": "PCP commitments without a base generator",
                "rule": "dropped",
                "generators": sorted(skipped),
            }
        )
    return out


def _clamp(v: float, lo: Any, hi: Any) -> float:
    if isinstance(lo, (int, float)) and not isinstance(lo, bool):
        v = max(v, float(lo))
    if isinstance(hi, (int, float)) and not isinstance(hi, bool):
        v = min(v, float(hi))
    return v


def load_volume_offsets(path: Path | None) -> dict[str, float]:
    """``{reservoir: vmin_total}`` from a ``reservoir,vmin_total[,source]`` CSV."""
    if path is None:
        return {}
    df = pd.read_csv(path)
    missing = {"reservoir", "vmin_total"} - set(df.columns)
    if missing:
        raise ValueError(f"{path}: missing columns {sorted(missing)}")
    return {
        str(r): float(v) for r, v in zip(df["reservoir"], df["vmin_total"], strict=True)
    }


def _first_value(value: Any) -> float | None:
    """First numeric value of a scalar / ``[stage][block]`` PCP field."""
    if isinstance(value, bool):
        return None
    if isinstance(value, (int, float)):
        return float(value)
    if isinstance(value, list) and value:
        return _first_value(value[0])
    return None


def map_reservoir_eini(  # noqa: PLR0912
    pcp_res: Mapping[str, Any],
    base_res: Mapping[str, Any],
    frame: str = "auto",
    offset: float | None = None,
) -> dict[str, Any]:
    """Map the PCP day-D volume onto the base reservoir's volume frame.

    PCP (PLEXOS) volumes are totals, ``[emin_p, emax_p]`` the operating band.
    A base reservoir whose ``emin`` is 0 and whose ``emax`` equals the PCP band
    (``emax_p - emin_p``, within :data:`BAND_REL_TOL`) holds the USEFUL band
    (e.g. a regulation pond: ANGOSTURA 6.41 hm3 of a ~112 hm3 reservoir), so
    its initial volume is ``eini_p - offset`` with *offset* the total volume
    at the band floor (operator data; ``plexos-band`` falls back to
    ``emin_p``).  Without an offset the base ``eini`` is kept and flagged.
    Otherwise the base holds totals and ``eini_p`` is used as is.  Volumes
    are converted by the ratio of the ``flow_conversion_rate`` (PCP
    m3/s-day -> base hm3).  A value outside the base bounds is clamped and
    flagged ``warning`` (never silently).
    """
    if frame not in VOLUME_FRAMES:
        raise ValueError(f"volume frame {frame!r} not in {VOLUME_FRAMES}")
    p_fcr = float(pcp_res.get("flow_conversion_rate", 0.0036))
    b_fcr = float(base_res.get("flow_conversion_rate", 0.0036))
    conv = b_fcr / p_fcr
    eini_t = float(pcp_res["eini"]) * conv
    emin_p = _first_value(pcp_res.get("emin"))
    emax_p = _first_value(pcp_res.get("emax"))
    b_emin, b_emax = base_res.get("emin"), base_res.get("emax")
    entry: dict[str, Any] = {
        "pcp_eini_converted": eini_t,
        "base_eini": base_res.get("eini"),
    }
    band = None
    if emin_p is not None and emax_p is not None:
        entry["pcp_emin_converted"] = emin_p * conv
        entry["pcp_emax_converted"] = emax_p * conv
        band = (emax_p - emin_p) * conv
        entry["pcp_band"] = band
    num = (int, float)
    if isinstance(b_emax, num) and not isinstance(b_emax, bool):
        entry["base_emax"] = float(b_emax)
    used_frame = "total"
    value: float | None = eini_t
    base_useful = (
        isinstance(b_emin, num)
        and not isinstance(b_emin, bool)
        and abs(float(b_emin)) <= 1e-9
    )
    if (
        frame in ("auto", "plexos-band")
        and emin_p is not None
        and emin_p > 0.0
        and base_useful
    ):
        b_max = entry.get("base_emax")
        if band is not None and b_max is not None and b_max > 0.0:
            rel = abs(band - b_max) / b_max
            entry["band_rel_diff"] = rel
            if rel <= BAND_REL_TOL:
                used_frame = "useful"
                if offset is None and frame == "plexos-band":
                    offset = emin_p * conv
                    entry["offset_source"] = "PLEXOS band floor (comparison)"
                elif offset is not None:
                    entry["offset_source"] = "--volume-offsets"
                if offset is None:
                    keep = base_res.get("eini")
                    value = float(keep) if isinstance(keep, num) else None
                    entry["warning"] = (
                        "useful-band base: no total-volume offset (operator / "
                        "Infotecnica) given, base eini kept; the PLEXOS band is "
                        "not used as the offset"
                    )
                else:
                    entry["offset_total"] = offset
                    value = eini_t - offset
            else:
                entry["warning"] = (
                    f"base emin = 0 but the base emax {b_max:.6g} differs from "
                    f"the PCP band {band:.6g} by {100 * rel:.1f} %: total frame "
                    "kept, check the volume convention"
                )
    entry["frame"] = used_frame
    entry["value"] = value
    if value is None:
        entry["used"] = None
        return entry
    clamped = _clamp(value, b_emin, b_emax)
    entry["used"] = clamped
    if abs(clamped - value) > 1e-9 * max(1.0, abs(value)):
        msg = (
            f"eini {value:.6g} ({used_frame} frame) outside the base bounds, "
            f"clamped to {clamped:.6g}"
        )
        entry["warning"] = (
            (entry["warning"] + "; " + msg) if "warning" in entry else msg
        )
    return entry


def overlay_initial_states(
    pcp: Mapping[str, Any],
    base_sys: dict[str, Any],
    aliases: Mapping[str, Mapping[str, str]],
    report: OverlayReport,
    frame: str = "auto",
    offsets: Mapping[str, float] | None = None,
) -> None:
    """Day-D reservoir volumes and battery charge from the PCP case."""
    pres = pcp["system"].get("reservoir_array", [])
    bres = base_sys.get("reservoir_array", [])
    rmap = match_names(
        "reservoir",
        [r["name"] for r in pres],
        [r["name"] for r in bres],
        aliases.get("reservoir"),
    )
    report.maps["reservoir"] = rmap
    by_name = {r["name"]: r for r in bres}
    for r in pres:
        tgt = rmap.get(r["name"])
        if tgt is None or not isinstance(r.get("eini"), (int, float)):
            continue
        b = by_name[tgt]
        entry = {
            "item": f"reservoir {tgt} eini",
            "rule": (
                "PCP eini x base_fcr / pcp_fcr in the base volume frame "
                "(useful = eini - emin when the base holds the PCP band)"
            ),
            **map_reservoir_eini(r, b, frame, (offsets or {}).get(tgt)),
        }
        report.conflicts.append(entry)
        if "warning" in entry:
            report.notes.append(f"WARNING: reservoir {tgt}: {entry['warning']}")
        if entry["used"] is not None:
            b["eini"] = entry["used"]
    report.notes.extend(
        f"reservoir {n}: no PCP state, keeps the base eini (base start date)"
        for n in rmap.unmatched_target
    )
    pbat = pcp["system"].get("battery_array", [])
    bbat = base_sys.get("battery_array", [])
    bmap = match_names("battery", [b["name"] for b in pbat], [b["name"] for b in bbat])
    report.maps["battery"] = bmap
    bby = {b["name"]: b for b in bbat}
    n = 0
    for b in pbat:
        tgt = bmap.get(b["name"])
        if tgt is None or not isinstance(b.get("eini"), (int, float)):
            continue
        bb = bby[tgt]
        bb["eini"] = _clamp(float(b["eini"]), bb.get("emin"), bb.get("emax"))
        n += 1
    report.counts["battery_eini_set"] = n


def _bus_conflicts(
    pcp: Mapping[str, Any],
    base_sys: dict[str, Any],
    gen_map: NameMap,
    bus_map: NameMap,
) -> list[dict[str, Any]]:
    """Mapped generators whose PCP bus maps to another base bus."""
    bus_by_uid = _names_by_uid(base_sys.get("bus_array", []))
    base_bus = {
        g["name"]: _fk_name(g.get("bus"), bus_by_uid)
        for g in base_sys["generator_array"]
    }
    diffs = []
    for g in pcp["system"]["generator_array"]:
        tgt = gen_map.get(g["name"])
        if tgt is None or g.get("bus") is None:
            continue
        pbus = bus_map.get(str(g["bus"]))
        if pbus is not None and pbus != base_bus.get(tgt):
            diffs.append(f"{tgt}: PCP {g['bus']} vs base {base_bus.get(tgt)}")
    if not diffs:
        return []
    return [
        {
            "item": "generator bus differs (PCP vs base)",
            "rule": "base topology kept",
            "count": len(diffs),
            "examples": diffs[:50],
        }
    ]


def apply_overlay(
    pcp: Mapping[str, Any],
    base_sys: dict[str, Any],
    in_dir: Path,
    n_hours: int,
    options: OverlayOptions,
    aliases: Mapping[str, Mapping[str, str]],
) -> OverlayReport:
    """Apply every enabled overlay rule; mutate *base_sys*; return the report."""
    for opt, allowed, val in (
        ("demand", PHASE0_DEMAND_MODES, options.demand),
        ("inflows", PHASE0_INFLOW_MODES, options.inflows),
        ("pmax", PHASE0_PMAX_MODES, options.pmax),
    ):
        if val not in allowed:
            raise ValueError(f"phase-0 {opt} mode {val!r} not in {allowed}")
    blocks = pcp["simulation"]["block_array"]
    if len(blocks) < n_hours or any(
        abs(float(b.get("duration", 1.0)) - 1.0) > 1e-9 for b in blocks[:n_hours]
    ):
        raise ValueError(
            f"the PCP case needs at least {n_hours} one-hour blocks "
            "(convert it with plexos2gtopt --horizon-mode hourly --horizon-days 7)"
        )
    report = OverlayReport()
    bus_by_uid = _names_by_uid(base_sys.get("bus_array", []))
    report.maps["bus"] = match_names(
        "bus",
        [b["name"] for b in pcp["system"].get("bus_array", [])],
        list(bus_by_uid.values()),
        aliases.get("bus"),
    )
    gen_map = match_names(
        "generator",
        [g["name"] for g in pcp["system"]["generator_array"]],
        [g["name"] for g in base_sys["generator_array"]],
        aliases.get("generator"),
    )
    report.maps["generator"] = gen_map
    report.conflicts.extend(_bus_conflicts(pcp, base_sys, gen_map, report.maps["bus"]))
    if options.pmax == "pcp":
        overlay_pmax(pcp, base_sys, gen_map, in_dir, n_hours, report)
    if options.demand == "pcp-shape":
        overlay_demand(pcp, in_dir, n_hours, report)
    if options.inflows == "pcp":
        overlay_inflows(pcp, base_sys, in_dir, n_hours, report)
    if options.commitments:
        base_sys["commitment_array"] = overlay_commitments(
            pcp, gen_map, base_sys, in_dir, n_hours, report
        )
    if options.initial_states:
        overlay_initial_states(
            pcp,
            base_sys,
            aliases,
            report,
            options.volume_frame,
            options.volume_offsets,
        )
    return report
