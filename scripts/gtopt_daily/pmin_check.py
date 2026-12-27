# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Make the minimum generation consistent with the availability.

The phase-0 ``pmax`` comes from the PCP week (forecasts, outages); the
hard ``Generator.pmin`` comes from the PLP base (minimum technical
generation); the commitment ``pmin`` from the PCP.  Merged naively they
contradict: a unit the PCP has out (``pmax = 0``) keeps the PLP
``pmin > 0`` and the LP is infeasible (ANGAMOS_2 on 2026-11-03: 28.36 <=
p <= 0 in the first hour).

Two different fields, never mixed:

* ``Generator.pmin`` -- the unconditional lower bound of the generation
  column, active even when the unit is off;
* ``Commitment.pmin`` -- the conditional floor ``pmin * u``.

Rules (cheap, always on; every entry of the report names the field it
read and the field it wrote):

* a unit WITH a commitment must not carry ``Generator.pmin``: its value
  moves to ``Commitment.pmin`` (all stages; in phase 0 the PCP
  ``Commitment.pmin`` wins when set) and ``Generator.pmin`` is removed;
* a unit WITHOUT a commitment keeps ``Generator.pmin``, clamped in
  phase 0 to ``P = min(Generator.pmax, Generator.capacity)``;
* ``Commitment.pmin`` is clamped to ``P`` per phase-0 hour; units forced
  on while ``P = 0`` are released (``Commitment.fixed_status = 0``);
  ``Commitment.initial_power`` is clamped to ``[0, P(hour 1)]`` and kept
  ramp-feasible.

Every remaining ``Generator.pmin > P`` row of the horizon is reported
(``pmin_conflicts``); the builder does not guess further.
"""

from __future__ import annotations

import re
from collections.abc import Collection, Mapping
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pyarrow as pa
import pyarrow.parquet as pq

from gtopt_shared.battery_loss import LITHIUM_ANNUAL_STANDING_LOSS
from gtopt_shared.dataframe import int32_table
from gtopt_shared.uc_times import initial_min_up_time

_KEYS = ["stage", "block", "uid"]
#: Rows listed in the report per check (the count is always complete).
MAX_LISTED = 50


def _is_num(v: Any) -> bool:
    return isinstance(v, (int, float)) and not isinstance(v, bool)


def _read(path: Path) -> pd.DataFrame | None:
    return pq.read_table(path).to_pandas() if path.exists() else None


def _write_like(path: Path, df: pd.DataFrame) -> None:
    schema = pq.read_schema(path)
    pq.write_table(
        int32_table(
            pa.Table.from_pandas(df[schema.names], schema=schema, preserve_index=False)
        ),
        path,
        compression="zstd",
    )


def _pmax_table(system: dict[str, Any], in_dir: Path) -> pd.DataFrame | None:
    """Long ``stage, block, uid, pmax`` (min over scenarios).

    The effective upper bound is ``min(pmax, capacity)``; a ``capacity``
    schedule is folded in here, a scalar capacity in :func:`_with_pmax`.
    """
    del system  # scalar fields are applied in _with_pmax
    frames = []
    for field in ("pmax", "capacity"):
        df = _read(in_dir / "Generator" / f"{field}.parquet")
        if df is not None and "stage" in df.columns and "block" in df.columns:
            frames.append(df[[*_KEYS, "value"]])
    if not frames:
        return None
    return (
        pd.concat(frames, ignore_index=True)
        .groupby(_KEYS, as_index=False)["value"]
        .min()
        .rename(columns={"value": "pmax"})
    )


def _scalar(system: dict[str, Any], field: str) -> dict[int, float]:
    return {
        int(g["uid"]): float(g[field])
        for g in system.get("generator_array", [])
        if _is_num(g.get(field))
    }


def _with_pmax(
    df: pd.DataFrame, pmax: pd.DataFrame | None, scalar: dict[int, float], uid: str
) -> pd.DataFrame:
    """*df* (``stage, block, <uid>``) with a ``pmax`` column (NaN = unbounded)."""
    if pmax is not None:
        df = df.merge(
            pmax.rename(columns={"uid": uid}), on=["stage", "block", uid], how="left"
        )
    else:
        df = df.assign(pmax=float("nan"))
    df["pmax"] = df["pmax"].fillna(df[uid].map(scalar))
    return df


def _scalar_upper(system: dict[str, Any]) -> dict[int, float]:
    """Scalar ``min(pmax, capacity)`` per generator (where numeric)."""
    out = _scalar(system, "pmax")
    for uid, cap in _scalar(system, "capacity").items():
        out[uid] = min(out.get(uid, cap), cap)
    return out


def _cap_rows(df: pd.DataFrame, system: dict[str, Any], uid: str) -> pd.DataFrame:
    """Apply the scalar capacity on top of a merged ``pmax`` column."""
    cap = df[uid].map(_scalar(system, "capacity"))
    df["pmax"] = df["pmax"].where(cap.isna() | (df["pmax"] <= cap), cap)
    return df


def _rows(
    df: pd.DataFrame, names: dict[int, str], uid: str, field: str
) -> list[dict[str, Any]]:
    return [
        {
            "field": field,
            "name": names.get(int(r[uid]), str(r[uid])),
            "stage": int(r["stage"]),
            "block": int(r["block"]),
            "pmin": float(r["pmin"]),
            "pmax": float(r["pmax"]),
        }
        for _, r in df.head(MAX_LISTED).iterrows()
    ]


def reconcile_pmin(
    system: dict[str, Any],
    in_dir: Path,
    n_hours: int,
    all_keys: list[tuple[int, int]] | None = None,
) -> dict[str, Any]:
    """Apply the module rules in *in_dir*; return the report section.

    *all_keys* are the ``(stage, block)`` uids of the whole horizon (block
    uids numbered 1.. in time order, phase 0 = the first *n_hours*); without
    them only phase 0 is reconciled.
    """
    keys = all_keys or [(h // 24 + 1, h + 1) for h in range(n_hours)]
    # phase-0 stages: those of the first n_hours blocks (one per day, or
    # one for the whole week with --phase0-stages week)
    stage_of = {int(b): int(s) for s, b in keys}
    p0 = {stage_of[b] for b in range(1, n_hours + 1) if b in stage_of}
    names = {int(g["uid"]): str(g["name"]) for g in system["generator_array"]}
    pmax = _pmax_table(system, in_dir)
    smax = _scalar_upper(system)
    committed: dict[int, int] = {}
    for c in system.get("commitment_array", []):
        g = _gen_uid(system, c.get("generator"))
        if g is not None:
            committed[int(c["uid"])] = g
    rep: dict[str, Any] = {
        "generator_pmin_units": [],
        "generator_pmin_cleaned_thermal": [],
        "generator_pmin_moved_to_commitment": [],
        "generator_pmin_dropped_thermal": [],
        "generator_pmin_unclassified": [],
        "generator_pmin_scalar_to_schedule": [],
        "generator_pmin_fixed_off": [],
        "generator_pmin_fixed_off_rows": 0,
        "generator_pmin_clamped": [],
        "generator_pmin_clamped_rows": 0,
        "commitment_pmin_clamped": [],
        "commitment_pmin_clamped_rows": 0,
        "commitment_forced_on_released": [],
        "commitment_initial_power_clamped": [],
        "commitment_initial_ramp_adjusted": [],
        "pmin_conflicts": [],
        "pmin_conflict_rows": 0,
        "scalar_pmin_conflicts": [],
    }
    gpath = in_dir / "Generator" / "pmin.parquet"
    on_uc = set(committed.values())
    rep["generator_pmin_units"] = _pmin_units(system, _read(gpath), on_uc, p0)
    # thermal: cleaned (the PCP commitment data carry the minimum)
    _move_pmin_to_commitments(system, in_dir, n_hours, keys, rep)
    _drop_thermal_pmin(system, in_dir, on_uc, rep)
    # hydro (and unclassified): kept, clamped block by block
    _scalar_pmin_to_schedule(system, gpath, keys, rep)
    gp = _read(gpath)
    if gp is not None and not gp.empty:
        key = gp[_KEYS].copy()
        key["pmin"] = gp["value"]
        chk = _cap_rows(_with_pmax(key, pmax, smax, "uid"), system, "uid")
        off = _fixed_off(system, in_dir, n_hours, stage_of)
        if not off.empty:
            off = off.drop_duplicates(_KEYS)
            m = chk[_KEYS].astype("int64").merge(off, on=_KEYS, how="left")["off"]
            hit = m.eq(True).to_numpy() & (chk["pmin"] > 0).to_numpy()
            rep["generator_pmin_fixed_off"] = _rows(
                chk[hit], names, "uid", "Generator.pmin vs Commitment.fixed_status=0"
            )
            rep["generator_pmin_fixed_off_rows"] = int(hit.sum())
            chk.loc[hit, "pmax"] = 0.0
        over = (chk["pmin"] > chk["pmax"] + 1e-9).to_numpy()
        rep["generator_pmin_clamped_rows"] = int(over.sum())
        rep["generator_pmin_clamped"] = _rows(chk[over], names, "uid", "Generator.pmin")
        gp.loc[over, "value"] = chk.loc[over, "pmax"].to_numpy()
        _write_like(gpath, gp)
        chk["pmin"] = gp["value"].to_numpy()
        bad = chk[chk["pmin"] > chk["pmax"] + 1e-9]
        rep["pmin_conflict_rows"] = len(bad)
        rep["pmin_conflicts"] = _rows(bad, names, "uid", "Generator.pmin")

    # -- scalar Generator.pmin left (no horizon keys) ----------------------
    if pmax is not None:
        for uid, v in _scalar(system, "pmin").items():
            lo = pmax[(pmax["uid"] == uid) & (pmax["pmax"] < v - 1e-9)]
            if len(lo):
                rep["scalar_pmin_conflicts"].append(
                    {
                        "field": "Generator.pmin",
                        "name": names.get(uid, str(uid)),
                        "pmin": v,
                        "rows": len(lo),
                        "first_stage": int(lo["stage"].min()),
                    }
                )

    # -- commitments: pmin, forced status, initial power (all blocks) -----
    if committed:
        stages = np.array([k[0] for k in sorted(keys, key=lambda k: k[1])])
        _reconcile_commitments(system, in_dir, stages, pmax, smax, rep)
    return rep


def _gen_uid(system: dict[str, Any], ref: Any) -> int | None:
    """Generator uid of a ``Commitment.generator`` reference (uid or name).

    The PLP base refers by uid; the PCP base (``--base pcp``) keeps the
    PCP's name references, which must be checked just the same.
    """
    if isinstance(ref, bool):
        return None
    if isinstance(ref, int):
        return ref
    if isinstance(ref, str):
        for g in system["generator_array"]:
            if g.get("name") == ref:
                return int(g["uid"])
    return None


def _gen(system: dict[str, Any], uid: int) -> dict[str, Any]:
    for g in system["generator_array"]:
        if int(g["uid"]) == uid:
            return g
    return {}


def _scalar_pmin_to_schedule(
    system: dict[str, Any],
    gpath: Path,
    keys: list[tuple[int, int]],
    rep: dict[str, Any],
) -> None:
    """Scalar ``Generator.pmin > 0`` -> per-block schedule, so it can be
    clamped block by block (maintenance) and governed by the PCP in phase 0."""
    new_rows = []
    for g in system["generator_array"]:
        v = g.get("pmin")
        if _is_num(v) and float(v) > 0.0:
            k = pd.DataFrame(keys, columns=["stage", "block"])
            k["uid"] = int(g["uid"])
            k["value"] = float(v)
            new_rows.append(k)
            g["pmin"] = "pmin"
            rep["generator_pmin_scalar_to_schedule"].append(
                {"field": "Generator.pmin", "name": str(g["name"]), "pmin": float(v)}
            )
    if not new_rows:
        return
    add = pd.concat(new_rows, ignore_index=True)
    old = _read(gpath)
    if old is not None:
        add = add.astype({c: old[c].dtype for c in add.columns if c in old})
        _write_like(gpath, pd.concat([old, add], ignore_index=True))
    else:
        gpath.parent.mkdir(parents=True, exist_ok=True)
        add = add.astype({"stage": "int32", "block": "int32", "uid": "int32"})
        pq.write_table(
            int32_table(pa.Table.from_pandas(add, preserve_index=False)),
            gpath,
            compression="zstd",
        )


def _pmin_units(
    system: dict[str, Any], gp: pd.DataFrame | None, on_uc: set[int], p0: set[int]
) -> list[dict[str, Any]]:
    """Every unit carrying ``Generator.pmin > 0`` before the cleaning."""
    out: list[dict[str, Any]] = [
        {
            "field": "Generator.pmin",
            "name": str(g["name"]),
            "type": g.get("type"),
            "committed_in_phase0": int(g["uid"]) in on_uc,
            "scalar": float(g["pmin"]),
        }
        for g in system["generator_array"]
        if _is_num(g.get("pmin")) and float(g["pmin"]) > 0.0
    ]
    if gp is None:
        return out
    pos = gp[gp["value"] > 0]
    for uid, rows in pos.groupby("uid"):
        g = _gen(system, int(uid))
        later = rows[~rows["stage"].isin(p0)]
        out.append(
            {
                "field": "Generator.pmin",
                "name": str(g.get("name", uid)),
                "type": g.get("type"),
                "committed_in_phase0": int(uid) in on_uc,
                "blocks": len(rows),
                "min": float(rows["value"].min()),
                "max": float(rows["value"].max()),
                "later_phases_mean": float(later["value"].mean())
                if len(later)
                else 0.0,
            }
        )
    return out


def _upper(
    gen: int,
    n_hours: int,
    pmax: pd.DataFrame | None,
    smax: dict[int, float],
    cap: dict[int, float],
) -> np.ndarray:
    """Effective ``min(pmax, capacity)`` of *gen* on blocks ``1..n_hours``."""
    up = np.full(n_hours, smax.get(gen, np.inf), dtype=float)
    if pmax is not None:
        rows = pmax[(pmax["uid"] == gen) & (pmax["block"] <= n_hours)]
        idx = rows["block"].to_numpy(dtype=int) - 1
        up[idx] = rows["pmax"].to_numpy(dtype=float)
    return np.minimum(up, cap.get(gen, np.inf))


def _sched(
    df: pd.DataFrame | None, cuid: int, n_hours: int, scalar: Any
) -> np.ndarray | None:
    """Values of a commitment field on blocks ``1..n_hours`` (``None`` = unset)."""
    if _is_num(scalar):
        return np.full(n_hours, float(scalar))
    if df is None or not isinstance(scalar, str):
        return None
    rows = df[(df["uid"] == cuid) & (df["block"] <= n_hours)]
    if rows.empty:
        return None
    out = np.full(n_hours, np.nan)
    out[rows["block"].to_numpy(dtype=int) - 1] = rows["value"].to_numpy(dtype=float)
    return out


def _put_sched(
    tables: dict[str, pd.DataFrame],
    field: str,
    cuid: int,
    vals: np.ndarray,
    stages: np.ndarray,
) -> None:
    """Replace the rows of commitment *cuid* on blocks ``1..len(vals)``."""
    h = np.arange(len(vals))
    new = pd.DataFrame(
        {"stage": stages, "block": h + 1, "uid": cuid, "value": vals}
    ).dropna(subset=["value"])
    old = tables.get(field)
    if old is not None:
        old = old[(old["uid"] != cuid) | (old["block"] > len(vals))]
        new = new.astype({c: old[c].dtype for c in new.columns if c in old})
        new = pd.concat([old, new], ignore_index=True)
    tables[field] = new.sort_values(["stage", "block", "uid"], kind="stable")


def _reconcile_commitments(
    system: dict[str, Any],
    in_dir: Path,
    stages: np.ndarray,
    pmax: pd.DataFrame | None,
    smax: dict[int, float],
    rep: dict[str, Any],
) -> None:
    """Commitment pmin / forced status / initial power vs the available pmax.

    Per commitment and block of the horizon (*stages* = stage uid of block
    uids ``1..n``), with ``P`` = min(Generator.pmax, Generator.capacity):

    * ``pmin`` (scalar or schedule) is clamped to ``P``; a clamped scalar
      becomes a schedule;
    * a unit forced on (``must_run`` or ``fixed_status = 1``) while
      ``P = 0`` is released in those hours (``fixed_status = 0``);
    * ``initial_power`` is clamped to ``[0, P(hour 1)]`` and raised to
      ``pmin(hour 1) - ramp_up`` when the unit is on and forced on in
      hour 1 (``must_run``, ``fixed_status = 1``, or the min up carry-over
      of :func:`carry_on_first_hour`), so the first-hour ramp rows are
      feasible.
    """
    n_hours = len(stages)
    cap = _scalar(system, "capacity")
    gens = {int(g["uid"]): g for g in system["generator_array"]}
    tables: dict[str, pd.DataFrame] = {}
    for field in ("pmin", "fixed_status"):
        df = _read(in_dir / "Commitment" / f"{field}.parquet")
        if df is not None:
            tables[field] = df
    touched: set[str] = set()
    rows_clamped = 0
    released: list[dict[str, Any]] = []
    initial: list[dict[str, Any]] = []
    ramp: list[dict[str, Any]] = []
    for c in system.get("commitment_array", []):
        gen = _gen_uid(system, c.get("generator"))
        if gen is None or gen not in gens:
            continue
        cuid = int(c["uid"])
        up = _upper(gen, n_hours, pmax, smax, cap)
        lo = _sched(tables.get("pmin"), cuid, n_hours, c.get("pmin"))
        if lo is not None:
            over = lo > up + 1e-9
            if over.any():
                rows_clamped += int(over.sum())
                first = int(np.argmax(over))
                rep["commitment_pmin_clamped"].append(
                    {
                        "field": "Commitment.pmin",
                        "name": str(c["name"]),
                        "blocks": int(over.sum()),
                        "first_block": first + 1,
                        "pmin": float(lo[first]),
                        "pmax": float(up[first]),
                    }
                )
                _put_sched(tables, "pmin", cuid, np.minimum(lo, up), stages)
                c["pmin"] = "pmin"
                touched.add("pmin")
                lo = np.minimum(lo, up)
        fs = _sched(tables.get("fixed_status"), cuid, n_hours, c.get("fixed_status"))
        forced = np.zeros(n_hours, dtype=bool)
        if c.get("must_run"):
            forced[:] = True
        if fs is not None:
            # gtopt pins u only for a value in [0, 1] (rounded at 0.5);
            # anything else (-1, the "free" sentinel) leaves must_run
            pinned = np.isfinite(fs) & (fs >= 0.0) & (fs <= 1.0)
            forced = np.where(pinned, fs >= 0.5, forced)
        dead = forced & (up <= 1e-9)
        if dead.any():
            new_fs = np.where(dead, 0.0, fs if fs is not None else np.nan)
            if c.get("must_run"):
                new_fs = np.where(np.isnan(new_fs), 1.0, new_fs)
            _put_sched(tables, "fixed_status", cuid, new_fs, stages)
            c["fixed_status"] = "fixed_status"
            touched.add("fixed_status")
            released.append(
                {
                    "field": "Commitment.fixed_status",
                    "name": str(c["name"]),
                    "blocks": int(dead.sum()),
                    "first_block": int(np.argmax(dead)) + 1,
                    "must_run": bool(c.get("must_run")),
                }
            )
            forced &= ~dead
        ip = c.get("initial_power")
        if _is_num(ip):
            top = float(up[0]) if np.isfinite(up[0]) else float(ip)
            new_ip = min(max(float(ip), 0.0), top)
            ru = c.get("ramp_up")
            on0 = _is_num(c.get("initial_status")) and float(c["initial_status"]) > 0.5
            need = float(lo[0]) if lo is not None and not np.isnan(lo[0]) else 0.0
            forced0 = bool(forced[0]) or carry_on_first_hour(c)
            if forced0 and on0 and _is_num(ru) and need - new_ip > float(ru) + 1e-9:
                ramp.append(
                    {
                        "field": "Commitment.initial_power",
                        "name": str(c["name"]),
                        "initial_power": new_ip,
                        "pmin_hour1": need,
                        "ramp_up": float(ru),
                    }
                )
                new_ip = min(need - float(ru), top)
            if abs(new_ip - float(ip)) > 1e-9:
                initial.append(
                    {
                        "field": "Commitment.initial_power",
                        "name": str(c["name"]),
                        "initial_power": float(ip),
                        "new": new_ip,
                    }
                )
                c["initial_power"] = new_ip
    for field in touched:
        path = in_dir / "Commitment" / f"{field}.parquet"
        df = tables[field]
        if path.exists():
            _write_like(path, df)
        else:
            path.parent.mkdir(parents=True, exist_ok=True)
            pq.write_table(
                int32_table(pa.Table.from_pandas(df, preserve_index=False)),
                path,
                compression="zstd",
            )
    rep["commitment_pmin_clamped_rows"] = rows_clamped
    rep["commitment_forced_on_released"] = released
    rep["commitment_initial_power_clamped"] = initial
    rep["commitment_initial_ramp_adjusted"] = ramp


def carry_on_first_hour(c: dict[str, Any]) -> bool:
    """True when the min up carry-over keeps the unit on in hour 1.

    gtopt keeps an online unit ON over the first ``min_up_time -
    initial_hours`` hours (``initial_hours`` = hours already ON at t = 0;
    unset = no carry-over), so the first-hour ramp from ``initial_power``
    must reach ``pmin`` exactly as for a must-run unit.  With minimum up
    times by start type: the one of ``initial_start_type``, else the longest.
    """
    on0 = _is_num(c.get("initial_status")) and float(c["initial_status"]) >= 0.5
    hours = c.get("initial_hours")
    if not on0 or not isinstance(hours, (int, float)):
        return False
    return abs(float(hours)) < initial_min_up_time(c) - 1e-9


def _stage1_bound(
    elem: dict[str, Any], field: str, in_dir: Path, cls: str
) -> float | None:
    """First-stage value of a storage bound (scalar or schedule)."""
    v = elem.get(field)
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return float(v)
    if isinstance(v, str):
        df = _read(in_dir / cls / f"{v}.parquet")
        if df is not None and "stage" in df.columns:
            rows = df[(df["uid"] == int(elem["uid"])) & (df["stage"] == 1)]
            if not rows.empty:
                return float(
                    rows["value"].max() if field == "emin" else rows["value"].min()
                )
    return None


def reconcile_initial_states(
    system: dict[str, Any], in_dir: Path
) -> list[dict[str, Any]]:
    """Clamp reservoir / battery ``eini`` into the first-stage ``[emin, emax]``.

    With hourly phase-0 blocks a start above ``emax`` may not be drainable
    in the first hour (PILMAIQUEN on 2026-11-03: eini 331.06 hm3 > emax
    289.68 hm3, at most 26.7 hm3/h out), which the long PLP blocks hid.
    Returns one row per clamped element.
    """
    out: list[dict[str, Any]] = []
    for arr, cls in (("reservoir_array", "Reservoir"), ("battery_array", "Battery")):
        for e in system.get(arr, []):
            e0 = e.get("eini")
            if not _is_num(e0):
                continue
            lo = _stage1_bound(e, "emin", in_dir, cls)
            hi = _stage1_bound(e, "emax", in_dir, cls)
            new = float(e0)
            if hi is not None:
                new = min(new, hi)
            if lo is not None:
                new = max(new, lo)
            if abs(new - float(e0)) > 1e-9:
                out.append(
                    {
                        "class": cls,
                        "name": str(e["name"]),
                        "eini": float(e0),
                        "new": new,
                    }
                )
                e["eini"] = new
    return out


def _move_pmin_to_commitments(
    system: dict[str, Any],
    in_dir: Path,
    n_hours: int,
    all_keys: list[tuple[int, int]] | None,
    rep: dict[str, Any],
) -> None:
    """Clean ``Generator.pmin`` of committed thermal units.

    The PCP commitment data carry the minimum (``Commitment.pmin``,
    ``must_run``, ``fixed_status``); the PLP value is carried into
    ``Commitment.pmin`` only when the PCP has none for the unit (reported
    in ``generator_pmin_moved_to_commitment``), else just removed
    (``generator_pmin_cleaned_thermal``).
    """
    gens = {int(g["uid"]): g for g in system["generator_array"]}
    first: dict[int, dict[str, Any]] = {}
    for c in system.get("commitment_array", []):
        g = _gen_uid(system, c.get("generator"))
        if g is not None and g in gens and g not in first:
            first[g] = c
    gpath = in_dir / "Generator" / "pmin.parquet"
    cpath = in_dir / "Commitment" / "pmin.parquet"
    gp = _read(gpath)
    cp = _read(cpath)
    keys = pd.DataFrame(all_keys or [], columns=["stage", "block"])
    new_rows: list[pd.DataFrame] = []
    drop_gen: set[int] = set()
    for guid, c in first.items():
        g = gens[guid]
        if is_hydro(g):
            continue  # hydro keeps Generator.pmin (minimum downstream flow)
        if not g.get("type"):
            continue  # unclassified: handled (kept, listed) by the drop step
        gv = g.get("pmin")
        if _is_num(gv) and float(gv) > 0.0:
            vals = keys.assign(gval=float(gv))
        elif isinstance(gv, str) and gp is not None:
            rows = gp[gp["uid"] == guid][["stage", "block", "value"]]
            vals = rows.rename(columns={"value": "gval"})
            if not keys.empty:
                vals = keys.merge(vals, on=["stage", "block"], how="left")
            if not (vals["gval"].fillna(0.0) > 0.0).any():
                vals = None
        else:
            vals = None
        if gv is not None:
            g.pop("pmin", None)
            drop_gen.add(guid)
        if vals is None:
            continue
        cuid = int(c["uid"])
        cv = c.get("pmin")
        has_pcp = _is_num(cv) or (
            isinstance(cv, str) and cp is not None and bool((cp["uid"] == cuid).any())
        )
        if has_pcp:
            rep["generator_pmin_cleaned_thermal"].append(
                {
                    "field": "Generator.pmin",
                    "name": str(g["name"]),
                    "type": g.get("type"),
                    "pmin": float(gv) if _is_num(gv) else "schedule",
                    "minimum_from": "PCP Commitment.pmin",
                }
            )
            continue
        out = vals.copy()
        out["value"] = out["gval"]
        out = out.dropna(subset=["value"])
        out["uid"] = cuid
        new_rows.append(out[["stage", "block", "uid", "value"]])
        c["pmin"] = "pmin"
        rep["generator_pmin_moved_to_commitment"].append(
            {
                "read": "Generator.pmin",
                "write": "Commitment.pmin",
                "name": str(g["name"]),
                "generator_pmin": float(gv) if _is_num(gv) else "schedule",
                "note": "PCP has no Commitment.pmin for this unit",
            }
        )
    if gp is not None and drop_gen:
        _write_like(gpath, gp[~gp["uid"].isin(drop_gen)])
    if new_rows:
        add = pd.concat(new_rows, ignore_index=True)
        if cp is not None:
            moved = set(add["uid"])
            keep = cp[~(cp["uid"].isin(moved) & (cp["block"] > n_hours))]
            add = add.astype({k: cp[k].dtype for k in add.columns if k in cp})
            both = pd.concat([keep, add], ignore_index=True)
            both = both.drop_duplicates(["stage", "block", "uid"], keep="last")
            _write_like(cpath, both.sort_values(_KEYS, kind="stable"))
        else:
            cpath.parent.mkdir(parents=True, exist_ok=True)
            add = add.astype({"stage": "int32", "block": "int32", "uid": "int32"})
            pq.write_table(
                int32_table(
                    pa.Table.from_pandas(add.sort_values(_KEYS), preserve_index=False)
                ),
                cpath,
                compression="zstd",
            )


#: PLP central types mapped by plp2gtopt (embalse / serie / pasada) and the
#: PLEXOS hydro categories all carry ``hydro`` in ``Generator.type``.
_HYDRO_TAG = "hydro"


def _drop_thermal_pmin(
    system: dict[str, Any], in_dir: Path, committed: set[int], rep: dict[str, Any]
) -> None:
    """Remove ``Generator.pmin`` of uncommitted thermal (non-hydro) units.

    Without a commitment the unit is a continuous relaxation: a hard floor
    would make it a hidden must-run.  Units without a ``type`` keep their
    ``Generator.pmin`` and are listed in ``generator_pmin_unclassified``.
    """
    gpath = in_dir / "Generator" / "pmin.parquet"
    gp = _read(gpath)
    drop: set[int] = set()
    for g in system["generator_array"]:
        uid, v = int(g["uid"]), g.get("pmin")
        if uid in committed or v is None or is_hydro(g):
            continue
        if isinstance(v, str):
            has = gp is not None and bool((gp.loc[gp["uid"] == uid, "value"] > 0).any())
            value: float | str = "schedule"
        else:
            has, value = _is_num(v) and float(v) > 0.0, v
        if not has:
            continue
        entry = {"field": "Generator.pmin", "name": str(g["name"]), "pmin": value}
        if not g.get("type"):
            rep["generator_pmin_unclassified"].append(entry)
            continue
        g.pop("pmin")
        drop.add(uid)
        rep["generator_pmin_dropped_thermal"].append({**entry, "type": g["type"]})
    if gp is not None and drop:
        _write_like(gpath, gp[~gp["uid"].isin(drop)])


def is_hydro(gen: dict[str, Any]) -> bool:
    """Hydro unit by its source type (``Generator.type``), never by name."""
    return _HYDRO_TAG in str(gen.get("type") or "").lower()


def _fixed_off(
    system: dict[str, Any],
    in_dir: Path,
    n_hours: int,
    stage_of: dict[int, int] | None = None,
) -> pd.DataFrame:
    """Phase-0 ``(stage, block, generator uid)`` rows fixed off by a commitment.

    *stage_of* maps a block uid to its stage uid (default: 24 blocks per
    stage).
    """
    fs = _read(in_dir / "Commitment" / "fixed_status.parquet")
    rows = []
    for c in system.get("commitment_array", []):
        g, v = _gen_uid(system, c.get("generator")), c.get("fixed_status")
        if g is None:
            continue
        if _is_num(v) and float(v) < 0.5:
            rows.append(pd.DataFrame({"block": np.arange(1, n_hours + 1), "uid": g}))
        elif isinstance(v, str) and fs is not None:
            r = fs[(fs["uid"] == c["uid"]) & (fs["block"] <= n_hours)]
            r = r[(r["value"] >= 0.0) & (r["value"] < 0.5)]  # -1 = free
            rows.append(pd.DataFrame({"block": r["block"].to_numpy(), "uid": g}))
    if not rows:
        return pd.DataFrame(columns=["stage", "block", "uid", "off"])
    out = pd.concat(rows, ignore_index=True).astype("int64")
    if stage_of:
        out["stage"] = out["block"].map(stage_of).astype("int64")
    else:
        out["stage"] = (out["block"] - 1) // 24 + 1
    out["off"] = True
    return out


def _charge_sources(system: dict[str, Any]) -> dict[str, str]:
    """Battery name -> generator bounding its charge.

    ``Battery.charge_source`` (uid or name) and the PLP
    ``<battery>_charge_source`` user constraints.
    """
    out = {}
    for u in system.get("user_constraint_array", []):
        name = str(u.get("name", ""))
        m = re.search(r"generator\('([^']+)'\)", str(u.get("expression", "")))
        if name.endswith("_charge_source") and m:
            out[name[: -len("_charge_source")]] = m.group(1)
    gen_name = {
        g.get("uid"): str(g.get("name")) for g in system.get("generator_array", [])
    }
    for bat in system.get("battery_array", []):
        src = bat.get("charge_source")
        if isinstance(src, str):
            out[str(bat.get("name"))] = src
        elif isinstance(src, int) and src in gen_name:
            out[str(bat.get("name"))] = gen_name[src]
    return out


def _charge_cap(
    system: dict[str, Any], in_dir: Path, bat: dict[str, Any], src: str | None
) -> tuple[pd.DataFrame | None, float]:
    """Per-block charge capability ``min(pmax_charge, source pmax)``.

    Returns ``(stage, block, cap)`` rows (``None`` without any schedule) and
    the scalar capability that applies where no row exists.
    """
    uid = int(bat["uid"])
    v = bat.get("pmax_charge")
    scal = float(v) if isinstance(v, (int, float)) else np.inf
    frames = []
    if isinstance(v, str):
        pc = _read(in_dir / "Battery" / "pmax_charge.parquet")
        if pc is not None:
            r = pc[pc["uid"] == uid]
            frames.append(r[["stage", "block", "value"]])
    if src is not None:
        gens = {str(g["name"]): g for g in system["generator_array"]}
        g = gens.get(src)
        if g is not None:
            gu = int(g["uid"])
            gs = _scalar_upper(system).get(gu, np.inf)
            scal = min(scal, gs)
            pm = _pmax_table(system, in_dir)
            if pm is not None:
                r = pm[pm["uid"] == gu].rename(columns={"pmax": "value"})
                frames.append(r[["stage", "block", "value"]])
    if not frames:
        return None, scal
    cap = (
        pd.concat(frames, ignore_index=True)
        .groupby(["stage", "block"], as_index=False)["value"]
        .min()
    )
    cap["value"] = np.minimum(cap["value"], scal)
    return cap, scal


def reconcile_battery_close(
    system: dict[str, Any],
    in_dir: Path,
    n_stages: int,
    default_loss: float = LITHIUM_ANNUAL_STANDING_LOSS,
    apply: bool = True,
    hold: Mapping[str, Collection[int]] | None = None,
    close_no_loss: Collection[str] = (),
    n_pinned: int = 0,
) -> list[dict[str, Any]]:
    """Batteries whose daily-cycle close cannot hold; optionally no loss there.

    A battery's daily-cycle stage closes with ``efin == eini``.  The charge
    capability is ``min(Battery.pmax_charge, pmax of the plant bounding the
    charge)`` (``<battery>_charge_source`` user constraints).  The close is
    infeasible with a standing loss when

    * the capability is 0 on every block of a stage (BAT_CHACA, out in
      phase 0; BAT_CRISTALES_FV, its PV plant out): ``reason = no_charge``;
    * stage 1 starts full: ``eini > emax * (1 - loss/8760)^m`` with ``m``
      trailing hours without charge (BAT_DESIERTO_DE_ATACAMA_FV, eini =
      emax, PV gone at night): ``reason = eini_full``.

    With *apply* ``Battery.annual_standing_loss`` becomes a per-stage
    schedule that is 0 in those stages (a stop-gap until gtopt can relax
    the close per stage); otherwise the batteries are only returned.

    Two sets get the 0 without *apply*: *hold*, ``{battery: stages}`` whose
    hard SoC rows cannot hold with the loss (``reason = soc_hold``), and
    *close_no_loss*, batteries that were lossless in the source case: they
    keep 0 in the conflicting stages among the first *n_pinned* (the stages
    chained to ``eini``), so the daily close stays feasible.
    """
    hold = hold or {}
    sources = _charge_sources(system)
    out: list[dict[str, Any]] = []
    rows = []
    for bat in system.get("battery_array", []):
        name = str(bat["name"])
        held = set(hold.get(name, ()))
        e0 = bat.get("eini")
        pinned = _is_num(e0) and float(e0) > 0.0
        if not pinned and not held:
            continue
        loss = bat.get("annual_standing_loss", default_loss)
        if not _is_num(loss) or float(loss) <= 0.0:
            continue
        uid = int(bat["uid"])
        cap, scal = _charge_cap(system, in_dir, bat, sources.get(name))
        dead: set[int] = set()
        reason = "no_charge"
        if not pinned:
            pass
        elif cap is None:
            if scal <= 0.0:
                dead = set(range(1, n_stages + 1))
        else:
            mx = cap.groupby("stage")["value"].max()
            dead = {int(st) for st in mx[mx <= 0.0].index}
            emax = bat.get("emax")
            s1 = cap[cap["stage"] == 1].sort_values("block")["value"].to_numpy()
            if 1 not in dead and _is_num(emax) and len(s1):
                tail = len(s1) - int(np.flatnonzero(s1 > 0.0)[-1]) - 1
                reach = float(emax) * (1.0 - float(loss) / 8760.0) ** tail
                if tail and float(e0) > reach + 1e-9:
                    dead.add(1)
                    reason = "eini_full" if not dead - {1} else "no_charge+eini_full"
        if dead:
            zero = set(dead) if apply else set()
            if not apply and name in close_no_loss:
                zero = {st for st in dead if st <= n_pinned}
            out.append(
                {
                    "field": "Battery.annual_standing_loss" if zero else "Battery.eini",
                    "name": name,
                    "eini": float(e0),
                    "reason": reason,
                    "stages_without_charge": len(dead),
                    "first_stage": min(dead),
                    "stages_without_loss": len(zero),
                }
            )
        else:
            zero = set()
        if held:
            out.append(
                {
                    "field": "Battery.annual_standing_loss",
                    "name": name,
                    "reason": "soc_hold",
                    "first_stage": min(held),
                    "stages_without_loss": len(held),
                }
            )
        zero |= held
        if not zero:
            continue
        st = np.arange(1, n_stages + 1)
        rows.append(
            pd.DataFrame(
                {
                    "stage": st,
                    "uid": uid,
                    "value": np.where(np.isin(st, list(zero)), 0.0, float(loss)),
                }
            )
        )
        bat["annual_standing_loss"] = "annual_standing_loss"
    if rows:
        df = pd.concat(rows, ignore_index=True).astype(
            {"stage": "int32", "uid": "int32"}
        )
        path = in_dir / "Battery" / "annual_standing_loss.parquet"
        path.parent.mkdir(parents=True, exist_ok=True)
        pq.write_table(
            int32_table(pa.Table.from_pandas(df, preserve_index=False)),
            path,
            compression="zstd",
        )
    return out
