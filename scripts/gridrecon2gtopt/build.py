# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end build: study config -> feeder trees -> gtopt case + stats."""

from __future__ import annotations

import fnmatch
import json
import logging
import re
from dataclasses import dataclass, field, fields, replace
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gtopt_shared.case_csv import store_csv
from gtopt_shared.cli_flags import apply_spill_om_cost
from gridrecon2gtopt.case import (
    BackboneLine,
    CaseOptions,
    Regulator,
    build_case,
    stage_split,
)
from gridrecon2gtopt.electrical import CATALOGUE, allocate_peak, cap_peaks, size_tree
from gridrecon2gtopt.geo import LocalProjection, haversine_m, read_features
from gridrecon2gtopt.sources import read_billing, read_sales, read_transformers
from gridrecon2gtopt.topology import (
    FeederTree,
    Terminal,
    TreeParams,
    build_feeder_tree,
    street_graph,
)

log = logging.getLogger(__name__)


@dataclass
class StudyConfig:  # pylint: disable=too-many-instance-attributes
    """Study configuration (JSON file).

    Data paths are relative to ``data_root``; ``blocks_csv`` and
    ``plants_json`` relative to the config file.
    """

    name: str
    data_root: Path
    transformers: str
    empalme_aggregates: str | None
    streets: str | None
    sales_csv: str
    company_id: int
    sales_comunas: list[str]
    feeders: list[str]
    substations: dict[str, tuple[float, float]]
    feeder_head: dict[str, str] = field(default_factory=dict)
    kv: float = 23.0
    load_factor: float = 0.55
    design_kva_factor: float = 0.6
    #: [min_kva, conductor, max_depth_km] trunk rule (see electrical.size_tree)
    trunk: list[Any] | None = None
    blocks: dict[str, float] = field(
        default_factory=lambda: {"peak": 1.0, "valley": 0.4, "midday": 0.7}
    )
    origin: tuple[float, float] = (-72.07, -45.57)
    #: lines between substations: [a, b, km or null (straight), conductor]
    #: or {a, b, r_ohm, x_ohm, kv, mva, name, taps_km, path, transformer,
    #: tap_min, tap_max} (see :func:`expand_backbone`)
    backbone: list[Any] = field(default_factory=list)
    slack: str | None = None
    #: plants: {name, type, pmax, gcost, bus | near [lon, lat] |
    #: near_substation [lon, lat], vset [p.u.] (a unit that holds its bus
    #: voltage in the AC checks), profile {block: factor} or a column of
    #: ``blocks_csv``} (see :func:`plant_units`)
    plants: list[dict[str, Any]] = field(default_factory=list)
    plants_json: str | None = None
    #: point loads (free clients, e-bus depots, other substations' load):
    #: {name, peak_mw, bus | near_substation [lon, lat] | near [lon, lat],
    #: profile {block: factor} or a column of ``blocks_csv`` (default 1),
    #: power_factor}; demand per block = peak_mw x profile
    point_loads: list[dict[str, Any]] = field(default_factory=list)
    #: gtopt ``ldf_ac_check``: "report" or "slp"
    ac_check: str = "slp"
    #: mixed variant: also the whole-system gtopt ``ac_check``
    #: (``ac_check_lindistflow = "system"``): one AC power
    #: flow of backbone and feeders together on the representative blocks
    system_ac_check: bool = False
    #: substations that may head a feeder (default: all of ``substations``)
    head_candidates: list[str] | None = None
    #: representative blocks: CSV with ``block``, ``hours``, ``demand``
    #: (fraction of the peak) and availability columns; an optional
    #: ``stage`` column (consecutive runs) makes one gtopt stage per value
    #: (e.g. per month), otherwise every block is in one stage
    blocks_csv: str | None = None
    #: reservoir plants: {name, plant (generator name), production_factor
    #: [MW/(m3/s)], emin, emax [hm3], inflow (blocks_csv column, m3/s),
    #: turbine_fmax [m3/s], spillway_cost [USD per m3/s and hour],
    #: cyclic (default true: each stage ends at its start volume)}.  The
    #: plant's ``profile`` is ignored: the turbine sets its output
    hydro_reservoirs: list[dict[str, Any]] = field(default_factory=list)
    #: batteries: gtopt Battery fields (name, bus, pmax_charge,
    #: pmax_discharge, emin, emax, input_efficiency, output_efficiency, ...)
    #: plus ``status`` ("existing" default, or "planned") and ``cyclic``
    #: (default true: each stage ends at its start state of charge).
    #: "planned" ones enter the case only with ``include_planned``
    batteries: list[dict[str, Any]] = field(default_factory=list)
    include_planned: bool = False
    #: "eyp" (CNE EyP2020, ``company_id``) or "billing" (Energía Abierta)
    sales_source: str = "eyp"
    sales_year: int = 2020
    #: [{"feeders": [...], "comunas": [...], "se": [...]}]: each group's
    #: sales are spread over the group's transformers (default: one
    #: group).  ``se`` (EyP sales only) keeps the rows of those primary
    #: substations (``Nombre_SE_primaria``, case-insensitive); with
    #: ``comunas`` too, both filters apply; an empty ``comunas`` list
    #: then means all comunas.
    sales_groups: list[dict[str, Any]] = field(default_factory=list)
    #: ``Descripcion`` value of the transformer layer to keep (None: the
    #: reader's default); "*" keeps every row.
    distributor: str | None = None
    #: candidate-graph knobs of :class:`TreeParams` (snap_max_m, knn,
    #: street_penalty, margin_m, street_islands); unset keys keep the defaults
    tree: dict[str, float] = field(default_factory=dict)
    #: EyP sales only: also spread the free clients' energy carried by
    #: the distribution network (``Tarifa`` "Pe..." = PEAJES_DX tolls and
    #: "No..." = VENTAS_NO_REGULADOS) as dedicated (AT) load
    include_free_clients: bool = False
    #: feeder -> substation patterns: the feeder's transformers are split
    #: by nearest matching substation, one sub-feeder per substation
    feeder_split: dict[str, list[str]] = field(default_factory=dict)
    #: feeder -> {"at_km": d, "tap_min": 0.9, "tap_max": 1.1}
    regulators: dict[str, dict[str, float]] = field(default_factory=dict)
    #: "mixed", "ldf" or "dc_equiv" (see :mod:`gridrecon2gtopt.case`)
    variant: str = "ldf"
    head_tap: list[float] | None = None
    #: rating [MVA] of each boundary (HV/MV transformer) branch ``hd_<sub>``;
    #: unset keeps the case default (30 MVA).  Use the substation's
    #: published HV/MV transformer capacity: the branch carries the whole
    #: substation load, so an under-rated head curtails demand
    head_mva: float | None = None
    #: rating caps of the calibrated peaks (default: none).  A transformer
    #: carries at most ``tx_cap_factor`` x kVA / 1000 MW, a feeder at most
    #: ``feeder_cap_mw``; with ``cap_redistribute`` the excess moves to the
    #: other transformers of the feeder, then to the sibling feeders of the
    #: same head.  What has no room is a data gap: ``cap_leftover`` "head"
    #: places it as one demand per head (``gap_<head>``, MV side, demand
    #: shape of the blocks), "drop" leaves it out; both are reported in
    #: calibration.json ("cap")
    tx_cap_factor: float | None = None
    feeder_cap_mw: float | None = None
    cap_redistribute: bool = True
    cap_leftover: str = "head"
    #: sales growth (default: none), e.g. {"regulated": 1.11, "free": 1.21}:
    #: multiplies the regulated (BT + AT) and the free-client sales energy
    #: of every sales group, to bring an older sales year to the study year
    sales_growth: dict[str, float] = field(default_factory=dict)
    #: per-head calibration targets (default: none).  CSV (relative to the
    #: config file) with a ``head`` column and ``peak_mw`` and / or
    #: ``cap_mw``: a head with ``peak_mw`` gets the calibrated peak of its
    #: feeders scaled to that value, one with only ``cap_mw`` is scaled
    #: down when above it.  Applied before the rating caps, whose
    #: redistribution keeps the head total.  Heads not in the CSV keep the
    #: sales calibration; a listed head with no feeder is reported
    #: (calibration.json "head_targets")
    head_targets: str | None = None
    #: per-head block factors (default: none).  CSV ``head, block, factor``
    #: with every block of the case for each listed head: the transformer,
    #: gap and equivalent demands of that head use these factors instead
    #: of the global ``blocks`` (e.g. the head's own measured load shape)
    head_blocks: str | None = None
    #: write the WGS84 lat / lon of buses and plants (map metadata)
    geo: bool = True
    #: ``model_options.spill_om_cost`` [USD/hm3] of the reservoirs' own
    #: spill (None: the converter default 0.1; 0 = off)
    spill_om_cost: float | None = None
    config_dir: Path = Path()

    @classmethod
    def load(cls, path: Path, data_root: Path | None = None) -> StudyConfig:
        """Read the JSON config; ``data_root`` overrides the file's."""
        raw = json.loads(path.read_text(encoding="utf-8"))
        root = data_root or Path(raw.pop("data_root", "~/data/fuentes")).expanduser()
        raw.pop("data_root", None)
        raw.pop("_comment", None)
        raw["substations"] = {k: tuple(v) for k, v in raw["substations"].items()}
        if "origin" in raw:
            raw["origin"] = tuple(raw["origin"])
        return cls(data_root=root, config_dir=path.parent, **raw)

    def path(self, rel: str) -> Path:
        """Absolute path of a data file."""
        return self.data_root / rel


@dataclass
class BuildResult:
    """Everything the validation step needs."""

    planning: dict[str, Any]
    transformers: pd.DataFrame  # per-transformer derived inputs (no customer rows)
    feeders: pd.DataFrame  # per-feeder stats
    segments: pd.DataFrame  # per-segment conductor / length
    calibration: dict[str, Any]


def _slug(s: str) -> str:
    return re.sub(r"[^A-Za-z0-9]+", "", s)


def _path_points(
    a: tuple[float, float], b: tuple[float, float], path: list[Any] | None
) -> list[tuple[float, float]]:
    pts = [tuple(map(float, p)) for p in (path or [])]
    return [a, *pts, b]  # type: ignore[list-item]


def _along(pts: list[tuple[float, float]], frac: float) -> tuple[float, float]:
    """Point at ``frac`` of the polyline length."""
    seg = [haversine_m(*pts[i], *pts[i + 1]) for i in range(len(pts) - 1)]
    total = sum(seg) or 1.0
    target = frac * total
    acc = 0.0
    for i, s in enumerate(seg):
        if acc + s >= target and s > 0:
            t = (target - acc) / s
            return (
                pts[i][0] + t * (pts[i + 1][0] - pts[i][0]),
                pts[i][1] + t * (pts[i + 1][1] - pts[i][1]),
            )
        acc += s
    return pts[-1]


def expand_backbone(cfg: StudyConfig) -> list[BackboneLine]:
    """Backbone branches; adds the tap substations of split lines.

    A dict entry gives the published series impedance ``r_ohm`` /
    ``x_ohm`` at ``kv`` (referred to the case voltage by (case kV / kv)^2,
    i.e. the per-unit value is kept).  With ``taps_km`` the line is cut
    into sections of about that length along ``path`` (lon / lat points
    between the ends, default straight); the cut points become
    substations ``<a>_<b>_t<k>`` that feeders may hang from (rural feeders
    tapped off a subtransmission line).  The impedance is split by length.
    """
    cat = {c.name: c for c in CATALOGUE}
    out: list[BackboneLine] = []
    for entry in cfg.backbone:
        if not isinstance(entry, dict):
            a, b, km, cond = entry
            if km is None:
                km = haversine_m(*cfg.substations[a], *cfg.substations[b]) / 1000.0
            out.append(BackboneLine.from_conductor(a, b, float(km), cat[cond], cfg.kv))
            continue
        a, b = str(entry["a"]), str(entry["b"])
        k = (cfg.kv / float(entry.get("kv", cfg.kv))) ** 2
        r, x = float(entry["r_ohm"]) * k, float(entry["x_ohm"]) * k
        mva = float(entry.get("mva", 30.0))
        name = str(entry.get("name", ""))
        kw: dict[str, Any] = {
            "tap_min": entry.get("tap_min"),
            "tap_max": entry.get("tap_max"),
            "transformer": bool(entry.get("transformer", False)),
        }
        taps_km = entry.get("taps_km")
        if not taps_km:
            out.append(BackboneLine(a, b, r, x, mva, name, **kw))
            continue
        pts = _path_points(cfg.substations[a], cfg.substations[b], entry.get("path"))
        length = sum(haversine_m(*pts[i], *pts[i + 1]) for i in range(len(pts) - 1))
        n = max(1, round(length / 1000.0 / float(taps_km)))
        nodes = [a]
        for i in range(1, n):
            t = f"{_slug(a)}_{_slug(b)}_t{i}"
            cfg.substations[t] = _along(pts, i / n)
            nodes.append(t)
        nodes.append(b)
        for i in range(n):
            out.append(
                BackboneLine(
                    nodes[i],
                    nodes[i + 1],
                    r / n,
                    x / n,
                    mva,
                    f"{name or f'bb_{a}_{b}'}_{i + 1}",
                )
            )
    return out


def _match(cfg: StudyConfig, patterns: list[str]) -> list[str]:
    return [s for s in cfg.substations if any(fnmatch.fnmatch(s, p) for p in patterns)]


def pick_heads(
    tx: pd.DataFrame, cfg: StudyConfig, proj: LocalProjection
) -> dict[str, str]:
    """Feeder -> substation: explicit in the config, else the substation
    nearest to any of the feeder's transformers."""
    heads = dict(cfg.feeder_head)
    cands = cfg.head_candidates or list(cfg.substations)
    sxy = {k: proj.xy(*cfg.substations[k]) for k in cands}
    for fd in tx["feeder"].unique():
        if fd in heads:
            continue
        d = tx[tx["feeder"] == fd]
        x, y = proj.xy(d["lon"].to_numpy(), d["lat"].to_numpy())
        dist = {
            s: float(np.min(np.hypot(x - sx, y - sy))) for s, (sx, sy) in sxy.items()
        }
        heads[fd] = min(dist, key=dist.__getitem__)
    return heads


def split_feeders(
    tx: pd.DataFrame, cfg: StudyConfig, proj: LocalProjection
) -> pd.DataFrame:
    """Relabel the transformers of ``feeder_split`` feeders to
    ``<feeder>_<substation>`` by nearest matching substation."""
    tx = tx.copy()
    tx["sub_feeder"] = tx["feeder"]
    for fd, pats in cfg.feeder_split.items():
        subs = _match(cfg, pats)
        if not subs:
            raise ValueError(f"feeder_split {fd}: no substation matches {pats}")
        m = tx["feeder"] == fd
        x, y = proj.xy(tx.loc[m, "lon"].to_numpy(), tx.loc[m, "lat"].to_numpy())
        sxy = np.array([proj.xy(*cfg.substations[s]) for s in subs])
        d = np.hypot(x[:, None] - sxy[None, :, 0], y[:, None] - sxy[None, :, 1])
        tx.loc[m, "sub_feeder"] = [f"{fd}_{subs[i]}" for i in np.argmin(d, axis=1)]
        for s in subs:
            cfg.feeder_head.setdefault(f"{fd}_{s}", s)
    return tx


def _blocks(cfg: StudyConfig) -> tuple[pd.DataFrame | None, dict[str, float]]:
    if cfg.blocks_csv is None:
        return None, dict(cfg.blocks)
    bt = pd.read_csv(cfg.config_dir / cfg.blocks_csv)
    if bt["block"].astype(str).duplicated().any():
        raise ValueError(f"{cfg.blocks_csv}: duplicate block names")
    return bt, dict(zip(bt["block"].astype(str), bt["demand"].astype(float)))


def _stages(bt: pd.DataFrame | None) -> list[int] | None:
    """Stage uid of each block (``stage`` column of the blocks CSV)."""
    if bt is None or "stage" not in bt.columns:
        return None
    return [int(v) for v in bt["stage"]]


def _equivalent_hours(cfg: StudyConfig, bt: pd.DataFrame | None) -> float:
    """Hours at peak that give the annual energy."""
    if bt is None:
        return 8760.0 * cfg.load_factor
    return float((bt["hours"] * bt["demand"]).sum())


def calibrate(
    cfg: StudyConfig, tx: pd.DataFrame, hours: float
) -> tuple[dict[str, float], dict[str, Any]]:
    """Peak MW per transformer from the comuna sales.

    Per sales group: the BT energy is spread by customers, the AT energy
    by kVA of the dedicated transformers; peak = energy / ``hours``
    (``hours`` = equivalent hours at peak of the demand shape).
    """
    groups = cfg.sales_groups or [
        {"feeders": list(cfg.feeders), "comunas": list(cfg.sales_comunas)}
    ]
    peak: dict[str, float] = {}
    info: dict[str, Any] = {"equivalent_hours": hours, "groups": []}
    for g in groups:
        if cfg.sales_source == "billing":
            s = read_billing(cfg.path(cfg.sales_csv), cfg.sales_year, g["comunas"])
        else:
            s = read_sales(cfg.path(cfg.sales_csv), cfg.company_id)
            if g.get("se"):
                names = {str(n).strip().upper() for n in g["se"]}
                s = s[s["se"].astype(str).str.strip().str.upper().isin(names)]
                if g.get("comunas"):
                    s = s[s["comuna"].isin(g["comunas"])]
            else:
                s = s[s["comuna"].isin(g["comunas"])]
        bt_mwh = float(s.loc[s["level"] == "BT", "mwh"].sum())
        at_mwh = float(s.loc[s["level"] == "AT", "mwh"].sum())
        reg = float(cfg.sales_growth.get("regulated", 1.0))
        bt_mwh *= reg
        at_mwh *= reg
        free_mwh = 0.0
        if cfg.include_free_clients and cfg.sales_source != "billing":
            free_mwh = float(s.loc[s["level"].isin(["Pe", "No"]), "mwh"].sum())
            free_mwh *= float(cfg.sales_growth.get("free", 1.0))
            at_mwh += free_mwh
        d = tx[tx["feeder"].isin([str(f) for f in g["feeders"]])]
        peak.update(
            allocate_peak(
                dict(zip(d["tx_id"], d["kva"].astype(float))),
                dict(zip(d["tx_id"], d["customers"].astype(float))),
                bt_peak_mw=bt_mwh / hours,
                at_peak_mw=at_mwh / hours,
            )
        )
        info["groups"].append(
            {
                "comunas": list(g.get("comunas", [])),
                "se": list(g.get("se", [])),
                "feeders": [str(f) for f in g["feeders"]],
                "sales_bt_mwh": bt_mwh,
                "sales_at_mwh": at_mwh,
                "sales_free_mwh": free_mwh,
                "model_customers": float(d["customers"].sum()),
                "peak_mw": (bt_mwh + at_mwh) / hours,
            }
        )
    if cfg.sales_growth:
        unknown = set(cfg.sales_growth) - {"regulated", "free"}
        if unknown:
            raise ValueError(f"sales_growth: unknown keys {sorted(unknown)}")
        info["sales_growth"] = dict(cfg.sales_growth)
    info["peak_mw"] = sum(g["peak_mw"] for g in info["groups"])
    info["energy_mwh"] = info["peak_mw"] * hours
    return peak, info


def _apply_caps(
    cfg: StudyConfig,
    tx: pd.DataFrame,
    peak: dict[str, float],
    heads: dict[str, str],
) -> tuple[dict[str, float], dict[str, float], dict[str, Any]]:
    """Rating caps of the calibrated peaks (see ``StudyConfig.tx_cap_factor``)."""
    if cfg.cap_leftover not in ("head", "drop"):
        raise ValueError(
            f"cap_leftover must be 'head' or 'drop', got {cfg.cap_leftover!r}"
        )
    ids = [str(t) for t in tx["tx_id"]]
    feeder_of = dict(zip(ids, tx["sub_feeder"].astype(str)))
    res = cap_peaks(
        {t: float(peak.get(t, 0.0)) for t in ids},
        dict(zip(ids, tx["kva"].astype(float))),
        feeder_of,
        {f: heads[f] for f in set(feeder_of.values())},
        tx_cap_factor=cfg.tx_cap_factor,
        feeder_cap_mw=cfg.feeder_cap_mw,
        redistribute=cfg.cap_redistribute,
    )
    info = {
        "tx_cap_factor": cfg.tx_cap_factor,
        "feeder_cap_mw": cfg.feeder_cap_mw,
        "redistribute": cfg.cap_redistribute,
        "leftover": cfg.cap_leftover,
        "capped_transformers": res.capped_transformers,
        "capped_feeders": sorted(res.capped_feeders, key=str),
        "moved_in_feeder_mw": round(res.moved_in_feeder_mw, 6),
        "moved_to_siblings_mw": round(res.moved_to_siblings_mw, 6),
        "gap_mw": {h: round(v, 6) for h, v in sorted(res.leftover.items())},
        "gap_total_mw": round(sum(res.leftover.values()), 6),
    }
    return res.peak, res.leftover, info


def _read_head_csv(cfg: StudyConfig, rel: str, need: set[str]) -> pd.DataFrame:
    """A per-head CSV of the config (``head`` column as str)."""
    df = pd.read_csv(cfg.config_dir / rel, dtype={"head": str})
    missing = need - set(df.columns)
    if missing:
        raise ValueError(f"{rel}: missing columns {sorted(missing)}")
    return df


def apply_head_targets(
    cfg: StudyConfig,
    tx: pd.DataFrame,
    peak: dict[str, float],
    heads: dict[str, str],
) -> tuple[dict[str, float], dict[str, Any]]:
    """Scale the calibrated peaks per head (see ``StudyConfig.head_targets``)."""
    if not cfg.head_targets:
        raise ValueError("head_targets is not set")
    df = _read_head_csv(cfg, cfg.head_targets, {"head"})
    if not {"peak_mw", "cap_mw"} & set(df.columns):
        raise ValueError(f"{cfg.head_targets}: needs peak_mw and / or cap_mw")
    if df["head"].duplicated().any():
        raise ValueError(f"{cfg.head_targets}: duplicated head")
    head_of = dict(zip(tx["tx_id"], tx["sub_feeder"].astype(str).map(heads)))
    total: dict[str, float] = {}
    for t, h in head_of.items():
        total[h] = total.get(h, 0.0) + float(peak.get(t, 0.0))
    factor: dict[str, float] = {}
    rows: dict[str, dict[str, float]] = {}
    no_feeders: dict[str, float] = {}
    for r in df.to_dict("records"):
        h = str(r["head"])
        target = r.get("peak_mw")
        cap = r.get("cap_mw")
        target = None if target is None or pd.isna(target) else float(target)
        cap = None if cap is None or pd.isna(cap) else float(cap)
        if (target is not None and target < 0.0) or (cap is not None and cap < 0.0):
            raise ValueError(f"{cfg.head_targets}: negative value for {h}")
        now = total.get(h, 0.0)
        if h not in total:
            if target is not None:
                no_feeders[h] = target
            continue
        if target is not None:
            f = target / now if now > 0.0 else 1.0
        elif cap is not None and now > cap:
            f = cap / now
        else:
            f = 1.0
        factor[h] = f
        rows[h] = {"before_mw": round(now, 6), "after_mw": round(now * f, 6)}
    out = {t: p * factor.get(head_of.get(t, ""), 1.0) for t, p in peak.items()}
    info = {
        "file": cfg.head_targets,
        "heads": rows,
        "no_feeders_mw": no_feeders,
        "before_mw": round(sum(total.values()), 6),
        "after_mw": round(sum(out.values()), 6),
    }
    return out, info


def head_block_factors(cfg: StudyConfig, blocks: list[str]) -> dict[str, list[float]]:
    """Per-head block factors (see ``StudyConfig.head_blocks``)."""
    if not cfg.head_blocks:
        raise ValueError("head_blocks is not set")
    df = _read_head_csv(cfg, cfg.head_blocks, {"head", "block", "factor"})
    df["block"] = df["block"].astype(str)
    out: dict[str, list[float]] = {}
    for h, g in df.groupby("head"):
        f = dict(zip(g["block"], g["factor"].astype(float)))
        if sorted(f) != sorted(blocks) or len(g) != len(blocks):
            raise ValueError(
                f"{cfg.head_blocks}: head {h} needs exactly the blocks {blocks}"
            )
        if any(v < 0.0 for v in f.values()):
            raise ValueError(f"{cfg.head_blocks}: negative factor for {h}")
        out[str(h)] = [f[b] for b in blocks]
    return out


def _reshape_demands(
    demands: list[dict[str, Any]],
    owner: dict[str, tuple[str, float]],
    per_head: dict[str, list[float]],
) -> int:
    """Rewrite ``lmax`` of the demands whose (head, peak) is in ``owner``."""
    n = 0
    for d in demands:
        hp = owner.get(d["name"])
        if hp is None or hp[0] not in per_head:
            continue
        d["lmax"] = [[round(hp[1] * f, 6) for f in per_head[hp[0]]]]
        n += 1
    return n


def _regulator(tree: FeederTree, at_km: float) -> str | None:
    """Child node of the trunk segment crossing ``at_km`` from the head
    (trunk = the branch with the largest downstream kVA)."""
    down = tree.downstream_kva()
    depth = tree.depth_km()
    children: dict[str, list[str]] = {}
    for a, b, _ in tree.edges:
        children.setdefault(a, []).append(b)
    n = tree.head
    while children.get(n):
        nxt = max(children[n], key=lambda c: down.get(c, 0.0))
        if depth.get(nxt, 0.0) >= at_km:
            return nxt
        n = nxt
    return None


def _place(  # pylint: disable=too-many-arguments,too-many-positional-arguments
    p: dict[str, Any],
    tx: pd.DataFrame,
    proj: LocalProjection,
    names: list[str],
    sxy: np.ndarray,
    txy: tuple[np.ndarray, np.ndarray],
    tx_head: dict[str, str] | None,
) -> str:
    """Bus of a plant / point load: ``bus``, else the nearest substation
    (``near_substation``), else the nearest modelled transformer
    (``near``; its head substation when feeders are equivalents)."""
    if "bus" in p:
        return str(p["bus"])
    if "near_substation" in p:
        px, py = proj.xy(*p["near_substation"])
        return names[int(np.argmin(np.hypot(sxy[:, 0] - px, sxy[:, 1] - py)))]
    if "near" not in p:
        raise ValueError(f"{p.get('name')}: needs bus, near_substation or near")
    px, py = proj.xy(*p["near"])
    tid = str(tx["tx_id"].iloc[int(np.argmin(np.hypot(txy[0] - px, txy[1] - py)))])
    return tx_head[tid] if tx_head is not None else "tx" + tid


def _block_values(
    cfg: StudyConfig, what: str, prof: Any, blocks: pd.DataFrame | None
) -> list[float]:
    """Per-block factors of a ``profile`` (dict, blocks_csv column, None)."""
    if not prof:
        return [1.0] * len(cfg.blocks)
    if isinstance(prof, str):
        if blocks is None:
            raise ValueError(f"{what}: profile {prof!r} needs blocks_csv")
        return [float(v) for v in blocks[prof]]
    return [float(prof.get(b, 1.0)) for b in cfg.blocks]


def point_load_demands(
    cfg: StudyConfig,
    tx: pd.DataFrame,
    proj: LocalProjection,
    blocks: pd.DataFrame | None,
    tx_head: dict[str, str] | None = None,
) -> list[dict[str, Any]]:
    """gtopt demands (without uid) of the config's ``point_loads``."""
    if not cfg.point_loads:
        return []
    tx_x, tx_y = proj.xy(tx["lon"].to_numpy(), tx["lat"].to_numpy())
    names = list(cfg.substations)
    sxy = np.array([proj.xy(*cfg.substations[s]) for s in names])
    out = []
    for p in cfg.point_loads:
        peak = float(p["peak_mw"])
        if peak < 0.0:
            raise ValueError(f"point load {p['name']}: negative peak_mw")
        f = _block_values(cfg, f"point load {p['name']}", p.get("profile"), blocks)
        out.append(
            {
                "name": str(p["name"]),
                "bus": _place(p, tx, proj, names, sxy, (tx_x, tx_y), tx_head),
                "lmax": stage_split([round(peak * v, 6) for v in f], _stages(blocks)),
                "power_factor": float(p.get("power_factor", 0.95)),
            }
        )
    return out


def plant_units(
    cfg: StudyConfig,
    tx: pd.DataFrame,
    proj: LocalProjection,
    blocks: pd.DataFrame | None,
    tx_head: dict[str, str] | None = None,
) -> tuple[list[dict[str, Any]], list[dict[str, Any]]]:
    """Generators (without uid) and their per-block availability profiles.

    ``bus``: on that substation; ``near_substation``: on the nearest
    substation; ``near``: on the bus of the nearest modelled transformer
    (an embedded plant on a feeder), or on its feeder's head substation
    when ``tx_head`` is given (feeders reduced to equivalents).
    """
    plants = list(cfg.plants)
    reservoir_plants = {str(r["plant"]) for r in cfg.hydro_reservoirs}
    if cfg.plants_json:
        plants += json.loads((cfg.config_dir / cfg.plants_json).read_text("utf-8"))
    gens: list[dict[str, Any]] = []
    profiles: list[dict[str, Any]] = []
    tx_x, tx_y = proj.xy(tx["lon"].to_numpy(), tx["lat"].to_numpy())
    names = list(cfg.substations)
    sxy = np.array([proj.xy(*cfg.substations[s]) for s in names])
    for p in plants:
        bus = _place(p, tx, proj, names, sxy, (tx_x, tx_y), tx_head)
        pmax = float(p["pmax"])
        where = p.get("near") or p.get("near_substation")
        geo = (
            {"lat": round(float(where[1]), 7), "lon": round(float(where[0]), 7)}
            if cfg.geo and where
            else {}
        )
        gens.append(
            {
                "name": p["name"],
                "bus": bus,
                **geo,
                "pmin": 0.0,
                "pmax": pmax,
                "capacity": pmax,
                "gcost": float(p.get("gcost", 0.0)),
                "qmin": -0.5 * pmax,
                "qmax": 0.5 * pmax,
                # voltage set point of a unit that holds its bus [p.u.]
                **({"vset": float(p["vset"])} if "vset" in p else {}),
            }
        )
        prof = p.get("profile")
        if not prof or p["name"] in reservoir_plants:
            continue
        values = _block_values(cfg, f"plant {p['name']}", prof, blocks)
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{p['name']}_profile",
                "generator": p["name"],
                "profile": [
                    stage_split([round(v, 6) for v in values], _stages(blocks))
                ],
            }
        )
    return gens, profiles


def hydro_arrays(
    cfg: StudyConfig, blocks: pd.DataFrame | None, generators: set[str]
) -> dict[str, list[dict[str, Any]]]:
    """gtopt hydro elements of the config's ``hydro_reservoirs``: per
    reservoir one junction (the lake), the reservoir, the natural inflow
    (a ``blocks_csv`` column, m3/s) and a turbine that releases into the
    downstream (unmodelled) water body.  Spill leaves through the
    reservoir's spillway, priced at ``spillway_cost``."""
    out: dict[str, list[dict[str, Any]]] = {
        k: []
        for k in ("junction_array", "reservoir_array", "flow_array", "turbine_array")
    }
    for i, r in enumerate(cfg.hydro_reservoirs, start=1):
        name = str(r["name"])
        if r["plant"] not in generators:
            raise ValueError(f"reservoir {name}: unknown plant {r['plant']!r}")
        if blocks is None or r["inflow"] not in blocks.columns:
            raise ValueError(
                f"reservoir {name}: inflow {r['inflow']!r} needs blocks_csv"
            )
        emin, emax = float(r.get("emin", 0.0)), float(r["emax"])
        if not 0.0 <= emin < emax:
            raise ValueError(f"reservoir {name}: needs 0 <= emin < emax")
        inflow = [round(float(v), 6) for v in blocks[r["inflow"]]]
        if min(inflow) < 0.0:
            raise ValueError(f"reservoir {name}: negative inflow")
        geo = (
            {"lat": round(float(r["near"][1]), 7), "lon": round(float(r["near"][0]), 7)}
            if cfg.geo and r.get("near")
            else {}
        )
        out["junction_array"].append({"uid": i, "name": f"j_{name}", **geo})
        rsv: dict[str, Any] = {
            "uid": i,
            "name": name,
            "junction": f"j_{name}",
            "capacity": emax,
            "emin": emin,
            "emax": emax,
            "spillway_cost": float(r.get("spillway_cost", 0.0)),
            **geo,
        }
        if r.get("cyclic", True):
            rsv["use_state_variable"] = False
        elif "eini" in r:
            rsv["eini"] = float(r["eini"])
        out["reservoir_array"].append(rsv)
        out["flow_array"].append(
            {
                "uid": i,
                "name": f"inflow_{name}",
                "junction": f"j_{name}",
                "direction": 1,
                "discharge": [stage_split(inflow, _stages(blocks))],
            }
        )
        out["turbine_array"].append(
            {
                "uid": i,
                "name": f"t_{name}",
                "junction_a": f"j_{name}",
                "generator": str(r["plant"]),
                "production_factor": float(r["production_factor"]),
                **(
                    {"capacity": float(r["turbine_fmax"])}
                    if r.get("turbine_fmax") is not None
                    else {}
                ),
            }
        )
    return {k: v for k, v in out.items() if v}


#: Battery keys handled by :func:`battery_array` (not gtopt fields)
_BATTERY_META = ("status", "cyclic", "source")


def battery_array(cfg: StudyConfig, buses: set[str]) -> list[dict[str, Any]]:
    """gtopt batteries of the config (``planned`` ones only with
    ``include_planned``); a cyclic battery ends each stage at its start
    state of charge (``use_state_variable`` and ``daily_cycle`` false)."""
    out: list[dict[str, Any]] = []
    for b in cfg.batteries:
        status = str(b.get("status", "existing"))
        if status not in ("existing", "planned"):
            raise ValueError(f"battery {b.get('name')}: unknown status {status!r}")
        if status == "planned" and not cfg.include_planned:
            continue
        if b.get("bus") not in buses:
            raise ValueError(f"battery {b.get('name')}: unknown bus {b.get('bus')!r}")
        bat = {k: v for k, v in b.items() if k not in _BATTERY_META}
        if b.get("cyclic", True):
            bat["use_state_variable"] = False
            bat["daily_cycle"] = False
        out.append({"uid": len(out) + 1, **bat})
    return out


def tree_params(knobs: dict[str, float]) -> TreeParams:
    """:class:`TreeParams` from a config ``tree`` block (typed, checked)."""
    base = TreeParams()
    unknown = set(knobs) - {f.name for f in fields(base)}
    if unknown:
        raise ValueError(f"unknown tree parameters: {sorted(unknown)}")
    return TreeParams(**{k: type(getattr(base, k))(v) for k, v in knobs.items()})


def build(  # pylint: disable=too-many-locals
    cfg: StudyConfig, params: TreeParams | None = None
) -> BuildResult:
    """Run the pipeline for the configured feeders (``params`` overrides
    the config's ``tree`` knobs)."""
    if params is None and cfg.tree:
        params = tree_params(cfg.tree)
    kw = {"company": cfg.distributor} if cfg.distributor is not None else {}
    tx = read_transformers(
        cfg.path(cfg.transformers),
        cfg.path(cfg.empalme_aggregates) if cfg.empalme_aggregates else None,
        **kw,
    )
    tx = tx[tx["feeder"].isin(cfg.feeders)].reset_index(drop=True)
    proj = LocalProjection(*cfg.origin)
    backbone = expand_backbone(cfg)
    sg = (
        street_graph(read_features(cfg.path(cfg.streets)), proj)
        if cfg.streets
        else None
    )
    tx = split_feeders(tx, cfg, proj)
    heads = pick_heads(tx.assign(feeder=tx["sub_feeder"]), cfg, proj)
    bt, factors = _blocks(cfg)
    peak, cal = calibrate(cfg, tx, _equivalent_hours(cfg, bt))
    gaps: dict[str, float] = {}
    if cfg.head_targets:
        peak, cal["head_targets"] = apply_head_targets(cfg, tx, peak, heads)
    if cfg.tx_cap_factor or cfg.feeder_cap_mw:
        peak, gaps, cal["cap"] = _apply_caps(cfg, tx, peak, heads)
    tx["peak_mw"] = tx["tx_id"].map(peak).fillna(0.0)
    trees: list[FeederTree] = []
    segs = {}
    regs: list[Regulator] = []
    frows, srows = [], []
    for fd in sorted(tx["sub_feeder"].unique(), key=str):
        d = tx[tx["sub_feeder"] == fd]
        x, y = proj.xy(d["lon"].to_numpy(), d["lat"].to_numpy())
        terms = [
            Terminal(r.tx_id, float(xi), float(yi), float(r.kva), float(r.customers))
            for r, xi, yi in zip(d.itertuples(), x, y)
        ]
        hx, hy = proj.xy(*cfg.substations[heads[fd]])
        tree = build_feeder_tree(fd, (float(hx), float(hy)), terms, sg, params)
        seg = size_tree(
            tree,
            cfg.kv,
            cfg.design_kva_factor,
            trunk=(float(cfg.trunk[0]), str(cfg.trunk[1]), float(cfg.trunk[2]))
            if cfg.trunk
            else None,
        )
        rc = cfg.regulators.get(fd)
        if rc is not None:
            child = _regulator(tree, float(rc["at_km"]))
            if child is not None:
                regs.append(
                    Regulator(
                        fd,
                        child,
                        float(rc.get("tap_min", 0.9)),
                        float(rc.get("tap_max", 1.1)),
                    )
                )
        trees.append(tree)
        segs[fd] = seg
        frows.append(
            {
                "feeder": fd,
                "head": heads[fd],
                "transformers": len(d),
                "kva": float(d["kva"].sum()),
                "customers": float(d["customers"].sum()),
                "peak_mw": float(d["peak_mw"].sum()),
                "mv_km": tree.length_km,
                "buses": len(tree.xy),
                "max_depth_km": max(tree.depth_km().values()),
            }
        )
        srows += [
            {
                "feeder": fd,
                "parent": s.parent,
                "child": s.child,
                "km": s.km,
                "conductor": s.conductor.name,
                "downstream_kva": s.downstream_kva,
                "design_kva": s.design_kva,
            }
            for s in seg
        ]
    durations = (
        dict(zip(bt["block"].astype(str), bt["hours"].astype(float)))
        if bt is not None
        else None
    )
    opts = CaseOptions(
        name=cfg.name,
        kv=cfg.kv,
        blocks=factors,
        durations=durations,
        stages=_stages(bt),
        ac_check=cfg.ac_check,
        system_ac_check=cfg.system_ac_check,
        variant=cfg.variant,
        head_tap=(cfg.head_tap[0], cfg.head_tap[1]) if cfg.head_tap else None,
        geo=cfg.geo,
    )
    if cfg.head_mva:
        opts = replace(opts, head_mva=float(cfg.head_mva))
    tx_head = (
        dict(zip(tx["tx_id"], tx["sub_feeder"].map(heads)))
        if cfg.variant == "dc_equiv"
        else None
    )
    gens, profiles = plant_units(cfg, tx, proj, bt, tx_head)
    planning = build_case(
        trees,
        segs,
        peak,
        heads,
        opts,
        backbone=backbone,
        slack=cfg.slack,
        generators=gens,
        regulators=regs,
        positions=cfg.substations,
        to_lonlat=proj.lonlat,
    )
    if profiles:
        planning["system"]["generator_profile_array"] = profiles
    planning["system"].update(hydro_arrays(cfg, bt, {g["name"] for g in gens}))
    # Reservoir-gate spill O&M tie-break [USD/hm3], on top of each
    # reservoir's configured ``spillway_cost``.
    apply_spill_om_cost(planning["options"]["model_options"], cfg.spill_om_cost)
    bats = battery_array(cfg, {b["name"] for b in planning["system"]["bus_array"]})
    if bats:
        planning["system"]["battery_array"] = bats
    loads = point_load_demands(cfg, tx, proj, bt, tx_head)
    if loads:
        system = planning["system"]
        known = {b["name"] for b in system["bus_array"]}
        for d in loads:
            if d["bus"] not in known:
                raise ValueError(f"point load {d['name']}: unknown bus {d['bus']}")
            system["demand_array"].append({"uid": len(system["demand_array"]) + 1, **d})
        cal["point_loads_peak_mw"] = round(
            sum(float(p["peak_mw"]) for p in cfg.point_loads), 6
        )
    if gaps and cfg.cap_leftover == "head":
        system = planning["system"]
        known = {b["name"] for b in system["bus_array"]}
        for h, mw in sorted(gaps.items()):
            bus = f"{h}_mv" if f"{h}_mv" in known else h
            system["demand_array"].append(
                {
                    "uid": len(system["demand_array"]) + 1,
                    "name": f"gap_{_slug(h)}",
                    "bus": bus,
                    "lmax": stage_split(
                        [round(mw * f, 6) for f in factors.values()], opts.stages
                    ),
                    "power_factor": opts.power_factor,
                }
            )
    if cfg.head_blocks:
        per_head = head_block_factors(cfg, list(factors))
        owner = {
            f"d{t}": (heads[str(f)], float(peak.get(t, 0.0)))
            for t, f in zip(tx["tx_id"], tx["sub_feeder"])
        }
        owner.update({f"gap_{_slug(h)}": (h, mw) for h, mw in gaps.items()})
        if cfg.variant == "dc_equiv":
            eq: dict[str, float] = {}
            for t, f in zip(tx["tx_id"], tx["sub_feeder"]):
                h = heads[str(f)]
                eq[h] = eq.get(h, 0.0) + float(peak.get(t, 0.0))
            owner.update({f"eq_{h}": (h, mw) for h, mw in eq.items()})
        n = _reshape_demands(planning["system"]["demand_array"], owner, per_head)
        cal["head_blocks"] = {
            "file": cfg.head_blocks,
            "heads": sorted(per_head),
            "demands": n,
            "unused_heads": sorted(set(per_head) - set(heads.values())),
        }
    cal["regulators"] = [r.__dict__ for r in regs]
    return BuildResult(planning, tx, pd.DataFrame(frows), pd.DataFrame(srows), cal)


def externalize(planning: dict[str, Any], out: Path) -> None:
    """Move the per-block demand ``lmax`` and profile arrays to Parquet
    schedules (long format: scenario, stage, block, uid, value) under
    ``<out>/<name>/``; the JSON keeps the file names."""
    import pyarrow as pa  # pylint: disable=import-outside-toplevel
    import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

    name = planning["system"]["name"]
    sysd = planning["system"]
    stages = [s["uid"] for s in planning["simulation"]["stage_array"]]
    for arr, fld, cls in (
        ("demand_array", "lmax", "Demand"),
        ("generator_profile_array", "profile", "GeneratorProfile"),
        ("flow_array", "discharge", "Flow"),
    ):
        rows: dict[str, list[Any]] = {
            "scenario": [],
            "stage": [],
            "block": [],
            "uid": [],
            "value": [],
        }
        for el in sysd.get(arr, []):
            vals = el[fld]
            while isinstance(vals[0], list) and isinstance(vals[0][0], list):
                vals = vals[0]
            if len(vals) != len(stages):
                raise ValueError(f"{arr} {el['name']}: {len(vals)} stage rows")
            block = 0
            for st, row in zip(stages, vals):
                for v in row:
                    block += 1
                    rows["scenario"].append(1)
                    rows["stage"].append(st)
                    rows["block"].append(block)
                    rows["uid"].append(el["uid"])
                    rows["value"].append(float(v))
            el[fld] = fld
        if not rows["uid"]:
            continue
        d = out / name / cls
        d.mkdir(parents=True, exist_ok=True)
        table = pa.table(
            {
                "scenario": pa.array(rows["scenario"], pa.int16()),
                "stage": pa.array(rows["stage"], pa.int16()),
                "block": pa.array(rows["block"], pa.int16()),
                "uid": pa.array(rows["uid"], pa.int32()),
                "value": pa.array(rows["value"], pa.float64()),
            }
        )
        pq.write_table(table, d / f"{fld}.parquet", compression="zstd")
    planning["options"]["input_directory"] = name
    planning["options"]["input_format"] = "parquet"


def write(
    result: BuildResult,
    out: Path,
    *,
    parquet: bool = False,
    compress_csv: str | None = None,
) -> None:
    """Case JSON + derived inputs (per-transformer, per-feeder, per-segment).

    The derived CSV tables follow ``--compress-csv`` (*compress_csv*, else
    the process-wide mode of :mod:`gtopt_shared.case_csv`): >= 4 KiB raw
    is written as ``<name>.csv.zst``.
    """
    out.mkdir(parents=True, exist_ok=True)
    name = result.planning["system"]["name"]
    if parquet:
        externalize(result.planning, out)
    (out / f"{name}.json").write_text(
        json.dumps(result.planning, indent=1), encoding="utf-8"
    )
    keep = [
        "tx_id",
        "feeder",
        "sub_feeder",
        "lon",
        "lat",
        "kva",
        "customers",
        "peak_mw",
        "dg_kw",
        "hosting",
    ]
    result.transformers[[c for c in keep if c in result.transformers]].to_csv(
        out / "transformers.csv", index=False
    )
    result.feeders.to_csv(out / "feeders.csv", index=False)
    result.segments.to_csv(out / "segments.csv", index=False)
    for table in ("transformers", "feeders", "segments"):
        store_csv(out / f"{table}.csv", compress_csv)
    (out / "calibration.json").write_text(
        json.dumps(result.calibration, indent=1), encoding="utf-8"
    )
