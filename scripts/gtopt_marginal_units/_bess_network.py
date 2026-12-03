# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Network context and bus matching for the BESS siting screen.

* :func:`network_context` — per bus of a gtopt case: adjacent lines and
  how often they bind (``|flow| ≥ binding_frac · tmax``), and the battery
  capacity already at the bus and one line away (saturation risk).
* :func:`match_buses` — maps the buses of one price source (e.g. CEN
  ``P.AZUCAR______220``) onto the buses of a gtopt case (``PAzucar220``)
  by a normalised substation key plus voltage, with a fuzzy fallback.
"""

from __future__ import annotations

import difflib
import logging
import re
import unicodedata
from pathlib import Path
from typing import Any, Iterable, Mapping, Optional

import numpy as np
import pandas as pd

from gtopt_check_output._reader import read_table

_LOG = logging.getLogger("gtopt_marginal_units.bess_screen")


def _num(v: Any) -> Optional[float]:
    if isinstance(v, (int, float)) and not isinstance(v, bool):
        return float(v)
    return None


def _ref_uid(ref: Any, by_name: Mapping[str, int]) -> Optional[int]:
    if isinstance(ref, bool) or ref is None:
        return None
    if isinstance(ref, int):
        return ref
    if isinstance(ref, str):
        return by_name.get(ref)
    return None


def battery_capacity_by_bus(
    planning: Mapping[str, Any], extra: Iterable[Mapping[str, Any]] = ()
) -> pd.DataFrame:
    """Battery MW / MWh per bus uid (case batteries + ``extra`` overlay)."""
    system = planning.get("system", {})
    by_name = {
        str(b.get("name")): int(b["uid"]) for b in system.get("bus_array", []) or []
    }
    rows = []
    for bat in [*(system.get("battery_array", []) or []), *extra]:
        bus = _ref_uid(bat.get("bus"), by_name)
        if bus is None:
            continue
        mw = _num(bat.get("pmax_discharge")) or _num(bat.get("pmax")) or 0.0
        mwh = _num(bat.get("emax")) or _num(bat.get("capacity")) or 0.0
        rows.append({"uid": bus, "bess_mw": mw, "bess_mwh": mwh, "n_bess": 1})
    if not rows:
        return pd.DataFrame(columns=["uid", "bess_mw", "bess_mwh", "n_bess"])
    return pd.DataFrame(rows).groupby("uid", as_index=False).sum()


def network_context(
    planning: Mapping[str, Any],
    output_dir: Optional[Path] = None,
    *,
    extra_batteries: Iterable[Mapping[str, Any]] = (),
    binding_frac: float = 0.98,
) -> pd.DataFrame:
    """Per-bus network indicators of a gtopt case (keyed by ``uid``)."""
    system = planning.get("system", {})
    buses = system.get("bus_array", []) or []
    by_name = {str(b.get("name")): int(b["uid"]) for b in buses}
    lines = []
    for ln in system.get("line_array", []) or []:
        a = _ref_uid(ln.get("bus_a"), by_name)
        b = _ref_uid(ln.get("bus_b"), by_name)
        if a is None or b is None:
            continue
        cap = _num(ln.get("tmax_ab")) or _num(ln.get("tmax"))
        lines.append({"line": int(ln["uid"]), "a": a, "b": b, "tmax": cap})
    ldf = pd.DataFrame(lines, columns=["line", "a", "b", "tmax"])

    binding = _binding_share(planning, output_dir, ldf, binding_frac)
    bat = battery_capacity_by_bus(planning, extra_batteries)
    bat_mw = {int(u): float(v) for u, v in zip(bat["uid"], bat["bess_mw"])}
    bat_mwh = {int(u): float(v) for u, v in zip(bat["uid"], bat["bess_mwh"])}

    rows = []
    for b in buses:
        uid = int(b["uid"])
        adj = ldf[(ldf["a"] == uid) | (ldf["b"] == uid)]
        neigh = set(adj["a"]).union(adj["b"]) - {uid}
        shares = [binding.get(int(x), np.nan) for x in adj["line"]]
        here_mw = bat_mw.get(uid, 0.0)
        near_mw = here_mw + sum(bat_mw.get(int(n), 0.0) for n in neigh)
        rows.append(
            {
                "uid": uid,
                "n_lines": len(adj),
                "neighbours": len(neigh),
                "max_line_binding_share": (
                    float(np.nanmax(shares))
                    if shares and not np.all(np.isnan(shares))
                    else np.nan
                ),
                "bess_mw_at_bus": here_mw,
                "bess_mwh_at_bus": bat_mwh.get(uid, 0.0),
                "bess_mw_nearby": near_mw,
            }
        )
    out = pd.DataFrame(rows)
    out["uid"] = out["uid"].astype("Int64")
    return out


def _binding_share(
    planning: Mapping[str, Any],
    output_dir: Optional[Path],
    lines: pd.DataFrame,
    frac: float,
) -> dict[int, float]:
    """Line uid → weighted share of (scenario, block) hours at its limit."""
    if output_dir is None or lines.empty:
        return {}
    df = read_table(Path(output_dir), "Line/flowp_sol")
    if df is None:
        df = read_table(Path(output_dir), "Line/flow_sol")
    if df is None or df.empty:
        return {}
    if not ("uid" in df.columns and "value" in df.columns):
        keys = [c for c in ("scenario", "stage", "block") if c in df.columns]
        uid_cols = [c for c in df.columns if str(c).startswith("uid:")]
        df = df.melt(id_vars=keys, value_vars=uid_cols, var_name="uid")
        df["uid"] = df["uid"].str.split(":").str[1]
    df["uid"] = df["uid"].astype(int)
    sim = planning.get("simulation", {})
    dur = {
        int(b.get("uid", i + 1)): float(b.get("duration", 1.0))
        for i, b in enumerate(sim.get("block_array", []) or [])
    }
    scen = sim.get("scenario_array", []) or []
    prob = {
        int(s.get("uid", i + 1)): float(s.get("probability_factor", 1.0) or 1.0)
        for i, s in enumerate(scen)
    }
    cap = lines.set_index("line")["tmax"]
    df = df[df["uid"].isin(cap.dropna().index)]
    if df.empty:
        return {}
    w = df["block"].map(dur).fillna(1.0) if "block" in df else 1.0
    if "scenario" in df:
        w = w * df["scenario"].map(prob).fillna(1.0)
    at_limit = df["value"].abs() >= frac * df["uid"].map(cap)
    tmp = pd.DataFrame({"uid": df["uid"], "w": w, "hit": at_limit * w})
    g = tmp.groupby("uid")[["w", "hit"]].sum()
    return {int(k): float(v) for k, v in (g["hit"] / g["w"]).items()}


# ---------------------------------------------------------------------------
# Bus matching
# ---------------------------------------------------------------------------

_SUFFIX = re.compile(r"(_bp\d+|_aux.*|auxs?$|_exp|_crca|_desf|_[iv]+)$", re.I)
_PREFIX = (("nueva", "n"), ("nva", "n"), ("new", "n"))


def substation_key(name: str) -> str:
    """Normalised substation key: ASCII, lower case, no kV, no separators."""
    text = unicodedata.normalize("NFKD", str(name)).encode("ascii", "ignore").decode()
    text = re.sub(r"_+\d{2,3}$", "", text)  # CEN "ANCOA_________500"
    text = _SUFFIX.sub("", text)
    text = re.sub(r"\d+$", "", text)  # gtopt "Ancoa500"
    text = _SUFFIX.sub("", text)
    key = re.sub(r"[^a-z0-9]", "", text.lower())
    for long, short in _PREFIX:
        if key.startswith(long) and len(key) > len(long) + 2:
            key = short + key[len(long) :]
            break
    return key


def match_buses(
    source: pd.DataFrame,
    target: pd.DataFrame,
    *,
    cutoff: float = 0.85,
) -> pd.DataFrame:
    """Best ``source`` bus for every ``target`` bus.

    Both frames have ``bus`` and ``kv`` (and optionally ``name``).  Rules,
    in order: same key and kV (``exact``); same key, nearest kV
    (``key_only``); difflib ratio ≥ ``cutoff`` on the key with the same kV
    (``fuzzy``).  Returns ``target_bus, source_bus, method, score``.
    """
    src = source.assign(key=[substation_key(b) for b in source["bus"]])
    by_key: dict[str, pd.DataFrame] = dict(iter(src.groupby("key")))
    keys = list(by_key)
    rows = []
    for t in target.itertuples(index=False):
        tkey = substation_key(getattr(t, "name", t.bus) or t.bus)
        tkv = float(t.kv) if pd.notna(t.kv) else np.nan
        match, method, score = None, "none", 0.0
        cand = by_key.get(tkey)
        if cand is not None:
            same = (
                cand[np.isclose(cand["kv"].astype(float), tkv)]
                if pd.notna(tkv)
                else cand.iloc[0:0]
            )
            if not same.empty:
                match, method, score = same.iloc[0]["bus"], "exact", 1.0
            else:
                diff = (cand["kv"].astype(float) - tkv).abs() if pd.notna(tkv) else None
                pick = (
                    cand.loc[diff.idxmin()]
                    if diff is not None and diff.notna().any()
                    else cand.iloc[0]
                )
                match, method, score = pick["bus"], "key_only", 0.9
        else:
            close = difflib.get_close_matches(tkey, keys, n=3, cutoff=cutoff)
            for ck in close:
                cand = by_key[ck]
                same = (
                    cand[np.isclose(cand["kv"].astype(float), tkv)]
                    if pd.notna(tkv)
                    else cand
                )
                if not same.empty:
                    match = same.iloc[0]["bus"]
                    method = "fuzzy"
                    score = difflib.SequenceMatcher(None, tkey, ck).ratio()
                    break
        rows.append(
            {"target_bus": t.bus, "source_bus": match, "method": method, "score": score}
        )
    return pd.DataFrame(rows, columns=["target_bus", "source_bus", "method", "score"])
