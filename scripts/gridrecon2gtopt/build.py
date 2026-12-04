# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""End-to-end build: study config -> feeder trees -> gtopt case + stats."""

from __future__ import annotations

import fnmatch
import json
import logging
import re
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from gridrecon2gtopt.case import (
    BackboneLine,
    CaseOptions,
    Regulator,
    build_case,
)
from gridrecon2gtopt.electrical import CATALOGUE, allocate_peak, size_tree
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
    #: near_substation [lon, lat], profile {block: factor} or a column of
    #: ``blocks_csv``} (see :func:`plant_units`)
    plants: list[dict[str, Any]] = field(default_factory=list)
    plants_json: str | None = None
    #: gtopt ``ldf_ac_check``: "report" or "slp"
    ac_check: str = "slp"
    #: substations that may head a feeder (default: all of ``substations``)
    head_candidates: list[str] | None = None
    #: representative blocks: CSV with ``block``, ``hours``, ``demand``
    #: (fraction of the peak) and availability columns
    blocks_csv: str | None = None
    #: "eyp" (CNE EyP2020, ``company_id``) or "billing" (Energía Abierta)
    sales_source: str = "eyp"
    sales_year: int = 2020
    #: [{"feeders": [...], "comunas": [...]}]: each group's comuna sales
    #: are spread over the group's transformers (default: one group)
    sales_groups: list[dict[str, Any]] = field(default_factory=list)
    #: feeder -> substation patterns: the feeder's transformers are split
    #: by nearest matching substation, one sub-feeder per substation
    feeder_split: dict[str, list[str]] = field(default_factory=dict)
    #: feeder -> {"at_km": d, "tap_min": 0.9, "tap_max": 1.1}
    regulators: dict[str, dict[str, float]] = field(default_factory=dict)
    #: "mixed", "ldf" or "dc_equiv" (see :mod:`gridrecon2gtopt.case`)
    variant: str = "ldf"
    head_tap: list[float] | None = None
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
    return bt, dict(zip(bt["block"].astype(str), bt["demand"].astype(float)))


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
            s = s[s["comuna"].isin(g["comunas"])]
        bt_mwh = float(s.loc[s["level"] == "BT", "mwh"].sum())
        at_mwh = float(s.loc[s["level"] == "AT", "mwh"].sum())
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
                "comunas": g["comunas"],
                "feeders": [str(f) for f in g["feeders"]],
                "sales_bt_mwh": bt_mwh,
                "sales_at_mwh": at_mwh,
                "model_customers": float(d["customers"].sum()),
                "peak_mw": (bt_mwh + at_mwh) / hours,
            }
        )
    info["peak_mw"] = sum(g["peak_mw"] for g in info["groups"])
    info["energy_mwh"] = info["peak_mw"] * hours
    return peak, info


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
    if cfg.plants_json:
        plants += json.loads((cfg.config_dir / cfg.plants_json).read_text("utf-8"))
    gens: list[dict[str, Any]] = []
    profiles: list[dict[str, Any]] = []
    tx_x, tx_y = proj.xy(tx["lon"].to_numpy(), tx["lat"].to_numpy())
    names = list(cfg.substations)
    sxy = np.array([proj.xy(*cfg.substations[s]) for s in names])
    for p in plants:
        if "bus" in p:
            bus = str(p["bus"])
        elif "near_substation" in p:
            px, py = proj.xy(*p["near_substation"])
            bus = names[int(np.argmin(np.hypot(sxy[:, 0] - px, sxy[:, 1] - py)))]
        else:
            px, py = proj.xy(*p["near"])
            tid = str(tx["tx_id"].iloc[int(np.argmin(np.hypot(tx_x - px, tx_y - py)))])
            bus = tx_head[tid] if tx_head is not None else "tx" + tid
        pmax = float(p["pmax"])
        gens.append(
            {
                "name": p["name"],
                "bus": bus,
                "pmin": 0.0,
                "pmax": pmax,
                "capacity": pmax,
                "gcost": float(p.get("gcost", 0.0)),
                "qmin": -0.5 * pmax,
                "qmax": 0.5 * pmax,
            }
        )
        prof = p.get("profile")
        if not prof:
            continue
        if isinstance(prof, str):
            if blocks is None:
                raise ValueError(
                    f"plant {p['name']}: profile {prof!r} needs blocks_csv"
                )
            values = [float(v) for v in blocks[prof]]
        else:
            values = [float(prof.get(b, 1.0)) for b in cfg.blocks]
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{p['name']}_profile",
                "generator": p["name"],
                "profile": [[[round(v, 6) for v in values]]],
            }
        )
    return gens, profiles


def build(  # pylint: disable=too-many-locals
    cfg: StudyConfig, params: TreeParams | None = None
) -> BuildResult:
    """Run the pipeline for the configured feeders."""
    tx = read_transformers(
        cfg.path(cfg.transformers),
        cfg.path(cfg.empalme_aggregates) if cfg.empalme_aggregates else None,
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
        ac_check=cfg.ac_check,
        variant=cfg.variant,
        head_tap=(cfg.head_tap[0], cfg.head_tap[1]) if cfg.head_tap else None,
    )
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
    )
    if profiles:
        planning["system"]["generator_profile_array"] = profiles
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
    for arr, fld, cls in (
        ("demand_array", "lmax", "Demand"),
        ("generator_profile_array", "profile", "GeneratorProfile"),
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
            for i, v in enumerate(vals[0]):
                rows["scenario"].append(1)
                rows["stage"].append(1)
                rows["block"].append(i + 1)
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


def write(result: BuildResult, out: Path, *, parquet: bool = False) -> None:
    """Case JSON + derived inputs (per-transformer, per-feeder, per-segment)."""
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
    (out / "calibration.json").write_text(
        json.dumps(result.calibration, indent=1), encoding="utf-8"
    )
