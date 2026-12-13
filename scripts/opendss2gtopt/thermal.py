# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Temperature-driven demand, warming scenarios and derated ratings.

One model for electric heating, heat pumps and air conditioning:

    P(t) = base(t) + share_h · UA·HDH(t) / COP_h(T) + share_c · UA·CDH(t) / EER(T)

with ``HDH = max(0, T_bh − T)`` and ``CDH = max(0, T − T_bc)`` the
heating / cooling degree-hours of the hourly outdoor temperature T, ``UA``
the dwelling heat-loss coefficient [kW/K] (by climate zone and dwelling
type: :data:`ZONE_UA`), and the coefficients of performance falling in
the cold (heat pump) and in the heat (air conditioner, EER).  Resistive
heaters (the subsidised electric heaters of the PPDA wood-stove
replacement programmes) have ``COP = 1``.

Warming: :func:`apply_warming` shifts an hourly series by monthly deltas
(the delta method; the default) and optionally stretches its upper tail
(more intense heat waves).  Deltas per comuna come from the Ministerio
del Medio Ambiente ARClim atlas (CMIP6-based) or the CR2 projections —
the caller supplies them; nothing is bundled.  AC adoption grows with
income and heat (:func:`ac_saturation`, the logistic of Davis & Gertler,
PNAS 112(19):5962, 2015; see also IEA, *The Future of Cooling*, 2018,
and Auffhammer & Mansur, Energy Economics 46:522, 2014).

Ratings: :func:`derated_rating` scales a conductor / transformer rating
with ambient temperature (summer ratings below winter ones); a case can
also hand the hourly temperature to gtopt's own IEEE 738 DLR through
``Line.dlr.critical_spans[].ambient_temperature``.

Scenarios: :func:`weather_scenarios` turns a list of hourly temperature
series with probabilities (weather year × warming pathway) into
per-scenario ``DemandProfile`` and ``Line.dlr`` rating schedules
``[scenario][stage][block]`` for a case;
:func:`weather_scenarios_from_dir` reads them from a ``gtopt_weather``
build (``weather_manifest.json`` + ``Weather/temperature[_max]`` by
location uid).

Flexible heating / cooling (pre-heating, pre-cooling) is a virtual
battery: :func:`thermal_battery` (charge = electric power × COP, the
heat demand as ``Battery.offtake``, energy = the comfort band × the
building heat capacity).

Every coefficient default here is INDICATIVE (order of magnitude for
Chilean dwellings); a study must pass its own.
"""

from __future__ import annotations

import json
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import numpy.typing as npt

from gtopt_shared.committed_csv import resolve_csv_path

#: a numeric series: a list, tuple or 1-D numpy array
Series = Sequence[float] | npt.NDArray[np.floating[Any]]

FloatArray = npt.NDArray[np.float64]

#: Indicative heat-loss coefficient UA [kW/K] of a ~70 m² dwelling per
#: Chilean thermal zone (OGUC art. 4.1.10 zonificación térmica, 1 = north
#: coast … 7 = far south), for a pre-2007 house; newer stock is lower.
ZONE_UA: dict[int, float] = {
    1: 0.20,
    2: 0.22,
    3: 0.24,
    4: 0.26,
    5: 0.28,
    6: 0.30,
    7: 0.32,
}


@dataclass(frozen=True)
class HeatPump:
    """Air-source heat pump / resistive heater, COP linear in T."""

    cop_ref: float = 3.2  # COP at t_ref
    t_ref: float = 7.0  # °C
    slope: float = 0.08  # COP per °C
    cop_min: float = 1.0  # resistive backup floor

    def cop(self, t: FloatArray) -> FloatArray:
        """Coefficient of performance at outdoor temperature ``t``."""
        return np.maximum(self.cop_min, self.cop_ref + self.slope * (t - self.t_ref))


RESISTIVE = HeatPump(cop_ref=1.0, slope=0.0)


@dataclass(frozen=True)
class AirConditioner:
    """Split AC, EER falling linearly with the heat."""

    eer_ref: float = 3.0  # at t_ref
    t_ref: float = 35.0
    slope: float = 0.05  # EER lost per °C above t_ref
    eer_min: float = 1.5

    def eer(self, t: FloatArray) -> FloatArray:
        """Energy-efficiency ratio at outdoor temperature ``t``."""
        return np.maximum(self.eer_min, self.eer_ref - self.slope * (t - self.t_ref))


@dataclass(frozen=True)
class Segment:  # pylint: disable=too-many-instance-attributes
    """A customer segment of one bus: households and their equipment."""

    households: float
    ua: float = ZONE_UA[4]  # kW/K per household
    heat_share: float = 0.0  # households heating electrically
    cool_share: float = 0.0  # households with AC
    t_heat: float = 15.0  # heating base temperature [°C]
    t_cool: float = 24.0  # cooling base temperature [°C]
    heater: HeatPump = HeatPump()
    ac: AirConditioner = AirConditioner()
    heat_kw_max: float = 3.0  # electric rating per heating household
    cool_kw_max: float = 2.5  # electric rating per AC household


def degree_hours(t: Series, base: float, *, heating: bool) -> FloatArray:
    """Heating (``base − T``) or cooling (``T − base``) degree-hours ≥ 0."""
    x = np.asarray(t, dtype=float)
    return np.maximum(0.0, base - x) if heating else np.maximum(0.0, x - base)


def heating_kw(seg: Segment, t: Series) -> FloatArray:
    """Electric heating load of the segment [kW]."""
    x = np.asarray(t, dtype=float)
    q = seg.ua * degree_hours(x, seg.t_heat, heating=True)
    per = np.minimum(q / seg.heater.cop(x), seg.heat_kw_max)
    return seg.households * seg.heat_share * per


def cooling_kw(seg: Segment, t: Series) -> FloatArray:
    """Electric cooling load of the segment [kW]."""
    x = np.asarray(t, dtype=float)
    q = seg.ua * degree_hours(x, seg.t_cool, heating=False)
    per = np.minimum(q / seg.ac.eer(x), seg.cool_kw_max)
    return seg.households * seg.cool_share * per


def load_kw(seg: Segment, t: Series, base: Series) -> FloatArray:
    """Total load: base + heating + cooling [kW]."""
    return np.asarray(base, dtype=float) + heating_kw(seg, t) + cooling_kw(seg, t)


def apply_warming(
    t: Series,
    months: Sequence[int],
    delta: Mapping[int, float] | float,
    *,
    heatwave_quantile: float | None = None,
    heatwave_scale: float = 0.0,
) -> FloatArray:
    """Delta-method warming of an hourly series.

    ``delta`` [K] is one value or one per month (1–12).  With
    ``heatwave_quantile`` q and ``heatwave_scale`` α the hours above the
    q-quantile of the shifted series get an extra ``α·(T − T_q)``: more
    intense heat waves, the mean of the rest unchanged.
    """
    x = np.asarray(t, dtype=float)
    m = np.asarray(months, dtype=int)
    if x.shape != m.shape:
        raise ValueError("temperature and months differ in length")
    if isinstance(delta, Mapping):
        d = np.array([float(delta.get(int(k), 0.0)) for k in m])
    else:
        d = np.full_like(x, float(delta))
    y = x + d
    if heatwave_quantile is not None and heatwave_scale != 0.0:
        tq = float(np.quantile(y, heatwave_quantile))
        y = y + heatwave_scale * np.maximum(0.0, y - tq)
    return y


def ac_saturation(
    income: float,
    cdd: float,
    *,
    a: float = -6.0,
    b_income: float = 0.25,
    b_cdd: float = 0.004,
    cap: float = 0.95,
) -> float:
    """AC ownership share as a logistic in income [thousand $/year] and
    annual cooling degree-days (Davis & Gertler 2015 functional form;
    the coefficients here are placeholders to calibrate)."""
    z = a + b_income * income + b_cdd * cdd
    return float(cap / (1.0 + np.exp(-z)))


def derated_rating(
    rating: float,
    t_amb: Series,
    *,
    t_ref: float = 25.0,
    t_max: float = 75.0,
) -> FloatArray:
    """Ambient-derated rating: ``rating·√((t_max − T)/(t_max − t_ref))``
    (steady heat balance with convective cooling ∝ ΔT, I²R heating; the
    rating is nominal at ``t_ref``).  For a transformer use its hot-spot
    margin as ``t_max`` (e.g. ~ 65 K rise + 30 °C average ambient)."""
    x = np.asarray(t_amb, dtype=float)
    return rating * np.sqrt(np.clip((t_max - x) / (t_max - t_ref), 0.0, None))


@dataclass(frozen=True)
class WeatherScenario:
    """One hourly outdoor temperature series and its probability."""

    name: str
    temperature: tuple[float, ...]
    probability: float = 1.0
    uid: int | None = None  # gtopt scenario uid (default: position + 1)


def weather_scenarios(  # pylint: disable=too-many-locals
    planning: dict[str, Any],
    scenarios: Sequence[WeatherScenario],
    segments: Mapping[str, Segment],
    *,
    base_kw: Mapping[str, Series] | None = None,
    derate_lines: Mapping[str, float] | None = None,
    t_ref: float = 25.0,
    t_max: float = 75.0,
    demand_temperature: Mapping[str, Sequence[Series]] | None = None,
    line_temperature: Mapping[str, Sequence[Series]] | None = None,
) -> dict[str, Any]:
    """Per-scenario temperature-driven demand and line ratings.

    For every demand named in ``segments`` the ``lmax`` becomes the peak
    over all scenarios [MW] and a ``DemandProfile`` carries the
    per-scenario shape ``[scenario][stage][block]``; for every line in
    ``derate_lines`` (name → nominal rating [MW]) a ``dlr`` block with
    precomputed per-scenario ratings is set.  The scenario array is
    replaced by ``scenarios`` (probabilities as given).  ``base_kw`` per
    demand (default: the demand's own lmax × 1000) is the non-thermal
    load.  Blocks are the case's blocks, one per hour, in stage order.
    ``demand_temperature`` / ``line_temperature`` (name → one series per
    scenario) override the scenario temperature for that demand or line
    (a location of its own, as :func:`weather_scenarios_from_dir` reads).
    Returns the modified planning (in place).
    """
    sim = planning["simulation"]
    sysd = planning["system"]
    stages = sim["stage_array"]
    nblk = sum(int(s["count_block"]) for s in stages)
    dtemp = dict(demand_temperature or {})
    ltemp = dict(line_temperature or {})
    for sc in scenarios:
        if len(sc.temperature) != nblk:
            raise ValueError(
                f"scenario {sc.name}: {len(sc.temperature)} hours, case has {nblk}"
            )
    for name, series in [*dtemp.items(), *ltemp.items()]:
        if len(series) != len(scenarios) or any(len(x) != nblk for x in series):
            raise ValueError(f"{name}: temperature needs {len(scenarios)} x {nblk}")
    sim["scenario_array"] = [
        {
            "uid": sc.uid if sc.uid is not None else i + 1,
            "name": sc.name,
            "probability_factor": sc.probability,
        }
        for i, sc in enumerate(scenarios)
    ]

    def by_stage(series: FloatArray) -> list[list[float]]:
        out = []
        for st in stages:
            a = int(st["first_block"])
            out.append(
                [round(float(v), 9) for v in series[a : a + int(st["count_block"])]]
            )
        return out

    demands = {d["name"]: d for d in sysd.get("demand_array", [])}
    profiles = sysd.setdefault("demand_profile_array", [])
    for name, seg in segments.items():
        dem = demands[name]
        if base_kw is not None and name in base_kw:
            base = np.asarray(base_kw[name], dtype=float)
        else:
            lm = dem["lmax"]
            flat = np.asarray(
                lm[0] if isinstance(lm, list) else [lm] * nblk, dtype=float
            )
            base = 1000.0 * np.resize(flat, nblk)
        temps = dtemp.get(name) or [sc.temperature for sc in scenarios]
        loads = [load_kw(seg, t, base) / 1000.0 for t in temps]
        peak = max(float(x.max()) for x in loads) or 1.0
        dem["lmax"] = round(peak, 9)
        profiles.append(
            {
                "uid": len(profiles) + 1,
                "name": f"{name}_thermal",
                "demand": name,
                "profile": [by_stage(x / peak) for x in loads],
            }
        )
    if derate_lines:
        lines = {ln["name"]: ln for ln in sysd.get("line_array", [])}
        for name, rating in derate_lines.items():
            ln = lines[name]
            temps = ltemp.get(name) or [sc.temperature for sc in scenarios]
            ratings = [
                by_stage(derated_rating(rating, t, t_ref=t_ref, t_max=t_max))
                for t in temps
            ]
            ln["dlr"] = {
                "limit_mode": "min",
                "critical_spans": [{"rating": ratings}],
            }
    return planning


WEATHER_MANIFEST = "weather_manifest.json"


def read_weather_schedule(
    weather_dir: str | Path, field: str, *, cls: str = "Weather"
) -> dict[int, dict[int, FloatArray]]:
    """A ``gtopt_weather`` block schedule (``<cls>/<field>.parquet|csv``,
    long ``scenario, stage, block, uid, value``) as
    ``{scenario uid: {location uid: values in (stage, block) order}}``."""
    import pandas as pd  # pylint: disable=import-outside-toplevel

    base = Path(weather_dir) / cls
    path = next(
        (
            p
            for p in (
                base / f"{field}.parquet",
                resolve_csv_path(base / f"{field}.csv"),
            )
            if p.exists()
        ),
        None,
    )
    if path is None:
        raise FileNotFoundError(f"no {cls}/{field}.parquet|csv in {weather_dir}")
    df = pd.read_parquet(path) if path.suffix == ".parquet" else pd.read_csv(path)
    df = df.sort_values(["scenario", "uid", "stage", "block"])
    out: dict[int, dict[int, FloatArray]] = {}
    for (scen, uid), g in df.groupby(["scenario", "uid"], sort=True):
        out.setdefault(int(scen), {})[int(uid)] = g["value"].to_numpy(dtype=float)
    return out


def weather_scenarios_from_dir(  # pylint: disable=too-many-arguments
    planning: dict[str, Any],
    weather_dir: str | Path,
    segments: Mapping[str, tuple[Segment, int]],
    *,
    base_kw: Mapping[str, Series] | None = None,
    derate_lines: Mapping[str, tuple[float, int]] | None = None,
    rating_field: str = "temperature_max",
    t_ref: float = 25.0,
    t_max: float = 75.0,
) -> str:
    """:func:`weather_scenarios` on a ``gtopt_weather`` build directory.

    The scenarios (uid, name, probability) come from its
    ``weather_manifest.json``; each demand in ``segments`` (name →
    (segment, location uid)) reads ``Weather/temperature`` at its
    location, each line in ``derate_lines`` (name → (rating, location
    uid)) ``Weather/<rating_field>``.  The schedules must be built on the
    case's blocks (``gtopt_weather build --planning`` or the same
    layout).  Returns the manifest id (record it with the study).
    """
    wdir = Path(weather_dir)
    man = json.loads((wdir / WEATHER_MANIFEST).read_text(encoding="utf-8"))
    temp = read_weather_schedule(wdir, "temperature")
    rate = read_weather_schedule(wdir, rating_field) if derate_lines else {}
    scen = man["scenarios"]
    uids = [int(s["uid"]) for s in scen]
    missing = [u for u in uids if u not in temp]
    if missing:
        raise ValueError(f"Weather/temperature lacks scenarios {missing}")

    def series(
        table: dict[int, dict[int, FloatArray]], loc: int, what: str
    ) -> list[FloatArray]:
        try:
            return [table[u][loc] for u in uids]
        except KeyError as exc:
            raise ValueError(f"{what}: no location uid {loc}") from exc

    first = next(iter(segments.values()), None)
    ref_loc = first[1] if first else next(iter(temp[uids[0]]))
    ref = series(temp, ref_loc, "scenario temperature")
    scenarios = [
        WeatherScenario(
            str(s.get("name") or f"s{u}"),
            tuple(float(v) for v in t),
            float(s.get("probability", 1.0)),
            uid=u,
        )
        for s, u, t in zip(scen, uids, ref, strict=True)
    ]
    weather_scenarios(
        planning,
        scenarios,
        {n: seg for n, (seg, _) in segments.items()},
        base_kw=base_kw,
        derate_lines={n: r for n, (r, _) in (derate_lines or {}).items()},
        t_ref=t_ref,
        t_max=t_max,
        demand_temperature={
            n: series(temp, loc, n) for n, (_, loc) in segments.items()
        },
        line_temperature={
            n: series(rate, loc, n) for n, (_, loc) in (derate_lines or {}).items()
        },
    )
    return str(man.get("manifest_id", ""))


def thermal_battery(  # pylint: disable=too-many-arguments
    name: str,
    bus: str,
    seg: Segment,
    t: Series,
    *,
    mode: str = "heat",
    band_k: float = 2.0,
    c_kwh_per_k: float = 3.0,
    uid: int = 1,
) -> dict[str, Any]:
    """Pre-heating / pre-cooling as a virtual ``Battery`` [MW, MWh].

    The building heat capacity ``C`` [kWh/K] times the comfort band [K]
    is the storage; the heat (or heat-gain) demand at mid-band is the
    ``offtake``; the electric charge enters with ``input_efficiency`` =
    COP (EER) per block; there is no discharge.  Linear approximation:
    the losses are taken at mid-band temperature.
    """
    x = np.asarray(t, dtype=float)
    n_hh = seg.households * (seg.heat_share if mode == "heat" else seg.cool_share)
    if mode == "heat":
        q = seg.ua * degree_hours(x, seg.t_heat, heating=True)
        eff = seg.heater.cop(x)
        p_max = seg.heat_kw_max
    elif mode == "cool":
        q = seg.ua * degree_hours(x, seg.t_cool, heating=False)
        eff = seg.ac.eer(x)
        p_max = seg.cool_kw_max
    else:
        raise ValueError(f"unknown thermal mode '{mode}'")
    e_max = n_hh * c_kwh_per_k * band_k / 1000.0
    return {
        "uid": uid,
        "name": name,
        "bus": bus,
        "type": f"thermal_{mode}",
        "emin": 0.0,
        "emax": round(e_max, 9),
        "capacity": round(e_max, 9),
        "eini": round(0.5 * e_max, 9),
        "efin": round(0.5 * e_max, 9),
        "annual_standing_loss": 0.0,
        "input_efficiency": [[round(float(v), 6) for v in eff]],
        "output_efficiency": 1.0,
        "pmax_charge": round(n_hh * p_max / 1000.0, 9),
        "pmax_discharge": 0.0,
        "offtake": [[round(float(v) * n_hh / 1000.0, 9) for v in q]],
    }
