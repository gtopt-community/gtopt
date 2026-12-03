# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Climate / drought / fire scenario attributes of a stochastic VAD.

A *realisation* is one weather year (historical or projected, e.g. a
year x SSP pathway with ARClim deltas), carrying together its
temperature, drought index (SPEI-12) and fire-weather level, so their
correlations hold by construction.  The models that turn the weather
into numbers live elsewhere; this module only applies **named
per-scenario multipliers** to a VAD case:

* ``demand``: multiplier of ``Demand.lmax`` (heating/cooling,
  irrigation ``1 + beta max(0, -SPEI) season daytime``, ...);
* ``generator_profile``: multiplier of a ``GeneratorProfile`` (run-of-
  river PMGD ``Q(h)/Q_mean``, smoke on PV, ...);
* ``line_rating``: multiplier of the static line rating ``tmax_ab``
  (heat derating; 0 = de-energised, e.g. a PSPS shut-off).

Each rule maps a selector to a scalar or a ``[stage][block]`` schedule
on the VAD grid.  Selectors: an element name, ``type:<type>``, a glob
(``pmgd_*``) or ``*``; the first matching rule wins, in file order.

File format (JSON)::

    {"dimension": "climate", "link": "hydrology",
     "realisations": [
       {"name": "1998_ssp245", "probability": 0.05, "hydrology": 1998,
        "keep": true,
        "features": {"peak_temp_c": 36.1, "spei12": -2.1, "fwi_blocks": 40},
        "demand": {"type:irrigation": 1.4, "*": 1.03},
        "generator_profile": {"pmgd_*": 0.55},
        "line_rating": {"*": 0.93, "l_ridge": [[1.0, 0.0, ...], ...]}}]}

**Scenario tree** (:func:`joint_tree`): with ``link`` set and the
transmission scenarios carrying the same field (``hydrology``), a
transmission scenario pairs with the realisations of its own year (the
dry hydrology year *is* the drought year), probability
``p_t x p_r / sum p_r(same year)``; transmission scenarios with no
matching realisation get the probability-weighted average realisation.
Without a link the tree is the product ``p_t x p_r`` (independence).

**How gtopt applies them** (no C++ change; every schedule used is
indexed by (scenario, stage, block)):

* demand: ``lmax`` becomes ``L x max_s m_s`` and a ``DemandProfile``
  caps the served load at ``L x m_s`` in scenario ``s``.  gtopt then
  charges the gap ``L (max m - m_s)`` as unserved energy: a constant
  that :func:`climate_offset` returns and the reports remove;
* generator profiles are multiplied row by row (existing profiles only);
* line ratings use ``Line.dlr`` with one critical span whose
  precomputed ``rating`` [MW] is ``tmax_ab x m`` and ``limit_mode =
  min``.  Expandable lines are skipped (a precomputed MW rating would
  also cap the reinforcement); a rating *factor* on the installed
  capacity would need a C++ change.
"""

from __future__ import annotations

import fnmatch
import json
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

import numpy as np

KINDS = ("demand", "generator_profile", "line_rating")
CLIMATE_TAG = "_climate"


@dataclass
class Realisation:
    """One weather year with its multipliers."""

    name: str
    probability: float
    link: Any = None
    keep: bool = False
    features: dict[str, float] = field(default_factory=dict)
    rules: dict[str, dict[str, Any]] = field(default_factory=dict)


@dataclass
class ClimateSet:
    """A dimension of realisations."""

    dimension: str
    link: str | None
    realisations: list[Realisation]


def load_climate(path: str | Path) -> ClimateSet:
    """Read a realisation file (see the module doc)."""
    d = json.loads(Path(path).read_text(encoding="utf-8"))
    link = d.get("link")
    reals = []
    for r in d["realisations"]:
        reals.append(
            Realisation(
                name=str(r["name"]),
                probability=float(r.get("probability", 1.0)),
                link=r.get(link) if link else None,
                keep=bool(r.get("keep", False)),
                features={k: float(v) for k, v in r.get("features", {}).items()},
                rules={k: dict(r[k]) for k in KINDS if k in r},
            )
        )
    if not reals:
        raise ValueError(f"{path}: no realisations")
    return ClimateSet(str(d.get("dimension", "climate")), link, reals)


def load_manifest(path: str | Path) -> dict[str, Any]:
    """A ``gtopt_weather`` ``weather_manifest.json`` (file or build dir)."""
    p = Path(path)
    if p.is_dir():
        p = p / "weather_manifest.json"
    d = json.loads(p.read_text(encoding="utf-8"))
    if not d.get("scenarios"):
        raise ValueError(f"{p}: no scenarios")
    return dict(d)


def climate_from_manifest(
    manifest: dict[str, Any], rules: dict[str, dict[str, Any]] | None = None
) -> ClimateSet:
    """Realisations = the manifest's weather scenarios (uid, probability).

    *rules* maps a scenario (its uid, name or weather year, in that
    order of precedence; ``default`` last) to the multiplier entries of
    the realisation file (``demand``, ``generator_profile``,
    ``line_rating``, ``features``, ``keep``).  The realisations link to
    the price scenarios by ``hydrology_year`` (the same calendar year).
    """
    rules = rules or {}
    reals = []
    for sc in manifest["scenarios"]:
        r = {}
        for key in (str(sc["uid"]), str(sc.get("name")), str(sc["weather_year"])):
            if key in rules:
                r = rules[key]
                break
        else:
            r = rules.get("default", {})
        hy = sc.get("hydrology_year")
        reals.append(
            Realisation(
                name=str(sc.get("name") or f"w{sc['weather_year']}"),
                probability=float(sc["probability"]),
                link=hy if hy is not None else sc["weather_year"],
                keep=bool(r.get("keep", False)),
                features={k: float(v) for k, v in r.get("features", {}).items()},
                rules={k: dict(r[k]) for k in KINDS if k in r},
            )
        )
    return ClimateSet("weather", "hydrology_year", reals)


def manifest_links(manifest: dict[str, Any], trans_uids: list[int]) -> list[Any]:
    """Hydrology year of every transmission scenario (by manifest uid).

    A transmission build and a VAD build ``--from-manifest`` share the
    scenario uids; a uid absent from the manifest gets ``None`` (mean
    weather).
    """
    hy = {
        int(s["uid"]): (
            s["hydrology_year"]
            if s.get("hydrology_year") is not None
            else s.get("weather_year")
        )
        for s in manifest["scenarios"]
    }
    return [hy.get(int(u)) for u in trans_uids]


@dataclass
class JointScenario:
    """One leaf: a transmission scenario (index) and realisation weights."""

    name: str
    probability: float
    price: int  # transmission scenario index
    weights: dict[int, float]  # realisation index -> weight (sum 1)
    keep: bool = False


def joint_tree(
    trans_probs: list[float],
    trans_links: list[Any],
    cs: ClimateSet | None,
    *,
    use_price: bool = True,
    use_climate: bool = True,
) -> list[JointScenario]:
    """Scenario tree of price x climate (see the module doc).

    ``use_price = False`` collapses the prices to their mean (one
    "price" index of -1); ``use_climate = False`` uses the mean weather.
    """
    tp = np.asarray(trans_probs, dtype=float)
    tp = tp / tp.sum()
    if cs is None or not use_climate:
        mean_w = _mean_weights(cs) if cs is not None else {}
        if not use_price:
            return [JointScenario("mean", 1.0, -1, mean_w)]
        return [
            JointScenario(f"t{t + 1}", float(pt), t, mean_w) for t, pt in enumerate(tp)
        ]
    rp = np.asarray([r.probability for r in cs.realisations], dtype=float)
    rp = rp / rp.sum()
    out: list[JointScenario] = []
    if not use_price:
        return [
            JointScenario(r.name, float(rp[i]), -1, {i: 1.0}, r.keep)
            for i, r in enumerate(cs.realisations)
        ]
    linked = cs.link is not None and any(v is not None for v in trans_links)
    for t, pt in enumerate(tp):
        if linked:
            idx = [
                i
                for i, r in enumerate(cs.realisations)
                if r.link is not None and str(r.link) == str(trans_links[t])
            ]
            if not idx:
                out.append(JointScenario(f"t{t + 1}", float(pt), t, _mean_weights(cs)))
                continue
            tot = float(rp[idx].sum())
            for i in idx:
                r = cs.realisations[i]
                out.append(
                    JointScenario(
                        f"t{t + 1}_{r.name}",
                        float(pt * rp[i] / tot),
                        t,
                        {i: 1.0},
                        r.keep,
                    )
                )
        else:
            for i, r in enumerate(cs.realisations):
                out.append(
                    JointScenario(
                        f"t{t + 1}_{r.name}", float(pt * rp[i]), t, {i: 1.0}, r.keep
                    )
                )
    return out


def _mean_weights(cs: ClimateSet | None) -> dict[int, float]:
    if cs is None:
        return {}
    rp = np.asarray([r.probability for r in cs.realisations], dtype=float)
    rp = rp / rp.sum()
    return {i: float(v) for i, v in enumerate(rp)}


def _match(rules: dict[str, Any], el: dict[str, Any]) -> Any:
    name = str(el.get("name", ""))
    for sel, val in rules.items():
        if sel in (name, "*"):
            return val
        if sel.startswith("type:") and el.get("type") == sel[5:]:
            return val
        if any(c in sel for c in "*?[") and fnmatch.fnmatchcase(name, sel):
            return val
    return None


def _flat(value: Any, counts: list[int]) -> np.ndarray:
    """A scalar or ``[stage][block]`` multiplier on the VAD grid."""
    n = sum(counts)
    if value is None:
        return np.ones(n)
    if not isinstance(value, list):
        return np.full(n, float(value))
    out: list[float] = []
    for k, c in enumerate(counts):
        row = value[min(k, len(value) - 1)]
        if not isinstance(row, list):
            out += [float(row)] * c
        else:
            if len(row) != c:
                raise ValueError(f"multiplier row of stage {k + 1}: {len(row)} != {c}")
            out += [float(v) for v in row]
    return np.asarray(out)


def multipliers(
    cs: ClimateSet,
    scen: list[JointScenario],
    kind: str,
    el: dict[str, Any],
    counts: list[int],
) -> np.ndarray | None:
    """``(n_scenarios, n_blocks)`` multiplier of one element (None: all 1)."""
    per_real = []
    for r in cs.realisations:
        v = _match(r.rules.get(kind, {}), el)
        per_real.append(_flat(v, counts))
    real = np.asarray(per_real)
    if np.allclose(real, 1.0):
        return None
    out = np.zeros((len(scen), sum(counts)))
    for s, sc in enumerate(scen):
        for i, w in sc.weights.items():
            out[s] += w * real[i]
    return out


def _rows(counts: list[int], flat: np.ndarray) -> list[list[float]]:
    rows, k = [], 0
    for c in counts:
        rows.append([round(float(v), 9) for v in flat[k : k + c]])
        k += c
    return rows


def _sched(value: Any, counts: list[int]) -> np.ndarray:
    """A scalar / ``[stage][block]`` schedule as a flat array."""
    return _flat(value, counts)


def _next(arr: list[dict[str, Any]]) -> int:
    """Next uid (generator and demand profiles share one uid space)."""
    return max([int(e["uid"]) for e in arr] + [0]) + 1


def apply_climate(
    planning: dict[str, Any],
    cs: ClimateSet,
    scen: list[JointScenario],
    counts: list[int],
) -> None:
    """Apply the multipliers to a planning with ``len(scen)`` scenarios."""
    system = planning["system"]
    ns = len(scen)
    dprof = system.setdefault("demand_profile_array", [])
    profiled = {str(p["demand"]) for p in dprof}
    for d in system.get("demand_array", []):
        if d.get("type") == "export":
            continue
        m = multipliers(cs, scen, "demand", d, counts)
        if m is None:
            continue
        if str(d["name"]) in profiled:
            raise ValueError(f"demand '{d['name']}' already has a DemandProfile")
        base = _sched(d.get("lmax", 0.0), counts)
        top = base * m.max(axis=0)
        cap = float(top.max())
        if cap <= 0.0:
            continue
        d["lmax"] = _rows(counts, top)
        d["capacity"] = cap
        dprof.append(
            {
                "uid": _next(dprof + system.get("generator_profile_array", [])),
                "name": f"{d['name']}{CLIMATE_TAG}",
                "demand": d["name"],
                "profile": [_rows(counts, base * m[s] / cap) for s in range(ns)],
            }
        )
    if not dprof:
        del system["demand_profile_array"]
    for p in system.get("generator_profile_array", []):
        gen = next(
            (
                g
                for g in system.get("generator_array", [])
                if g["name"] == p["generator"]
            ),
            {"name": p["generator"]},
        )
        m = multipliers(cs, scen, "generator_profile", gen, counts)
        if m is None:
            continue
        prof = p["profile"]
        p["profile"] = [
            _rows(counts, _flat(prof[min(s, len(prof) - 1)], counts) * m[s])
            for s in range(ns)
        ]
    for ln in system.get("line_array", []):
        m = multipliers(cs, scen, "line_rating", ln, counts)
        if m is None or "expcap" in ln or ln.get("tmax_ab") is None:
            continue
        base = _sched(ln["tmax_ab"], counts)
        ln["dlr"] = {
            "limit_mode": "min",
            "critical_spans": [
                {"rating": [_rows(counts, base * m[s]) for s in range(ns)]}
            ],
        }


def climate_offset(
    planning: dict[str, Any], counts: list[int], weights: list[float]
) -> float:
    """Constant unserved cost of the climate demand profiles.

    *weights* is ``duration x discount`` of every VAD block.
    """
    system = planning["system"]
    scen = planning["simulation"].get("scenario_array") or [{"probability_factor": 1}]
    p = np.asarray([float(s.get("probability_factor", 1.0)) for s in scen])
    p = p / p.sum()
    default_fc = float(
        planning.get("options", {})
        .get("model_options", {})
        .get("demand_fail_cost", 1000.0)
    )
    w = np.asarray(weights, dtype=float)
    dem = {str(d["name"]): d for d in system.get("demand_array", [])}
    total = 0.0
    for pr in system.get("demand_profile_array", []):
        if not str(pr["name"]).endswith(CLIMATE_TAG):
            continue
        d = dem[str(pr["demand"])]
        lmax = _sched(d["lmax"], counts)
        fc = _sched(d["fcost"], counts) if "fcost" in d else np.full(len(w), default_fc)
        cap = float(d["capacity"])
        for s, ps in enumerate(p):
            served = cap * _flat(pr["profile"][s], counts)
            total += float(ps) * float((w * fc * np.maximum(0.0, lmax - served)).sum())
    return total


def features(cs: ClimateSet, scen: list[JointScenario]) -> np.ndarray:
    """``(n_scenarios, n_features)`` standardised realisation features."""
    names = sorted({k for r in cs.realisations for k in r.features})
    if not names:
        return np.zeros((len(scen), 0))
    real = np.asarray(
        [[r.features.get(k, 0.0) for k in names] for r in cs.realisations]
    )
    sd = real.std(axis=0)
    sd[sd == 0] = 1.0
    real = (real - real.mean(axis=0)) / sd
    out = np.zeros((len(scen), len(names)))
    for s, sc in enumerate(scen):
        for i, w in sc.weights.items():
            out[s] += w * real[i]
    return out
