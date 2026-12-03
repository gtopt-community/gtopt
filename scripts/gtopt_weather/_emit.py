# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Write a :class:`~gtopt_weather._build.WeatherSet` for both levels.

Hourly table (``hourly/weather_hourly.parquet``), long:
``scenario, weather_year, time (UTC hour start), location, uid, role,
temperature, ghi, dni, dhi, wind_speed, pv_cf`` (+ ``temperature_raw,
ghi_raw`` with ``keep_raw``).

Block schedules, gtopt long layout ``scenario, stage, block, uid, value``
(int32 keys), the scenario column being the manifest scenario uid:

==========================================  ========================  =============
file                                        locations                 consumer
==========================================  ========================  =============
``GeneratorProfile/weather_pv.<fmt>``        ``pv_plant``, ``pmgd``    transmission
                                                                      / VAD PMGD
``GeneratorProfile/weather_rooftop.<fmt>``   ``rooftop``               VAD prosumers
``Weather/temperature.<fmt>``                all                       demand model
``Weather/temperature_max.<fmt>``            ``feeder``,               derated
                                             ``line_segment``          ratings
``Weather/wind_speed.<fmt>``                 ``feeder``,               ratings
                                             ``line_segment``
``Weather/hdh.<fmt>``, ``Weather/cdh.<fmt>``  ``demand_zone``,         heating /
                                             ``feeder``                cooling demand
==========================================  ========================  =============

Block value = mean over the block's hours of the local 8760 h year of
the scenario's weather year (``temperature_max``: maximum).  HDH / CDH
are the mean heating / cooling degree-hours per hour of the block,
``max(T_base − T, 0)`` and ``max(T − T_base, 0)``.  The temperature is
shifted by the scenario's warming at each stage's calendar year (the
hourly table carries the warming of the build's warming year).
``Weather/*`` are not gtopt input classes: they are the files the
distribution and demand tools read (uid = location uid).
"""

from __future__ import annotations

import json
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

import numpy as np
import numpy.typing as npt

from dlr2gtopt import _typical as dty
from gtopt_weather._build import WeatherSet, local_year_index
from gtopt_weather._locations import DEMAND_ROLES, RATING_ROLES

FloatArray = npt.NDArray[np.float64]

FORMATS = ("parquet", "csv")


@dataclass(frozen=True)
class StageCalendar:
    """Calendar year of each stage uid (for the warming pathway)."""

    years: dict[int, int]

    def year(self, stage: int, default: int) -> int:
        """Calendar year of ``stage``."""
        return self.years.get(stage, default)


def monthly_stages(
    first_month: int, stages: int, start_year: int, first_stage: int = 1
) -> tuple[list[tuple[int, int]], StageCalendar]:
    """Consecutive monthly stages: ``(stage, month)`` and their years."""
    pairs = dty.stage_months(first_month, stages, first_stage)
    years = {
        st: start_year + (first_month - 1 + k) // 12 for k, (st, _) in enumerate(pairs)
    }
    return pairs, StageCalendar(years)


def write_hourly(ws: WeatherSet, path: Path, fmt: str = "parquet") -> Path:
    """The long hourly table of every scenario and location."""
    import pandas as pd  # pylint: disable=import-outside-toplevel

    frames = []
    for sw in ws.scenarios:
        n_t, n_l = len(sw.times), len(ws.locations)
        cols: dict[str, Any] = {
            "scenario": np.full(n_t * n_l, sw.scenario.uid, dtype=np.int32),
            "weather_year": np.full(
                n_t * n_l, sw.scenario.weather_year, dtype=np.int32
            ),
            "time": np.repeat(np.array(sw.times, dtype="datetime64[s]"), n_l),
            "location": np.tile([x.name for x in ws.locations], n_t),
            "uid": np.tile(np.array([x.uid for x in ws.locations], np.int32), n_t),
            "role": np.tile([x.role for x in ws.locations], n_t),
        }
        for k, v in sw.data.items():
            cols[k] = v.reshape(-1)
        for k, v in ws.raw.get(sw.scenario.uid, {}).items():
            cols[f"{k}_raw"] = v.reshape(-1)
        pv = np.full((n_t, n_l), np.nan)
        for j, loc in enumerate(ws.locations):
            if loc.name in sw.pv_cf:
                pv[:, j] = sw.pv_cf[loc.name]
        cols["pv_cf"] = pv.reshape(-1)
        frames.append(pd.DataFrame(cols))
    out = path.with_suffix("." + fmt)
    dty.write_frame(pd.concat(frames, ignore_index=True), out)
    return out


def block_matrix(
    hourly: FloatArray,
    hoy: npt.NDArray[np.int64],
    specs: Sequence[dty.BlockSpec],
    stat: str = "mean",
) -> FloatArray:
    """(blocks, locations) from (hours, locations) through the 8760 index."""
    year = hourly[hoy]
    out = np.empty((len(specs), hourly.shape[1]))
    for i, sp in enumerate(specs):
        if sp.hours.size == 0:
            raise ValueError(f"stage {sp.stage} block {sp.block} has no hours")
        vals = year[sp.hours]
        out[i] = vals.max(axis=0) if stat == "max" else vals.mean(axis=0)
    return out


def _long(
    scen: int, specs: Sequence[dty.BlockSpec], values: FloatArray, uids: Sequence[int]
) -> Any:
    import pandas as pd  # pylint: disable=import-outside-toplevel

    n_b, n_p = values.shape
    return pd.DataFrame(
        {
            "scenario": np.full(n_b * n_p, scen, dtype=np.int32),
            "stage": np.repeat(np.array([s.stage for s in specs], np.int32), n_p),
            "block": np.repeat(np.array([s.block for s in specs], np.int32), n_p),
            "uid": np.tile(np.asarray(uids, dtype=np.int32), n_b),
            "value": values.reshape(-1),
        }
    )


def _stage_shift(
    ws: WeatherSet, specs: Sequence[dty.BlockSpec], cal: StageCalendar, k: int
) -> FloatArray:
    """Per-block temperature shift: the warming at the stage year minus
    the warming already in the hourly series (the build's year)."""
    sw = ws.scenarios[k]
    w = sw.scenario.warming
    wy = ws.provenance.get("warming_year")
    base = w.base_year if wy is None else int(wy)
    tc = dty.typical_calendar()
    out = np.zeros(len(specs))
    for i, sp in enumerate(specs):
        month = (
            int(sp.month) if sp.month else int(np.bincount(tc.month[sp.hours]).argmax())
        )
        yr = cal.year(sp.stage, base)
        out[i] = w.delta(yr, month) - w.delta(base, month)
    return out


def write_schedules(  # pylint: disable=too-many-locals
    ws: WeatherSet,
    specs: Sequence[dty.BlockSpec],
    out_dir: Path,
    *,
    calendar: StageCalendar | None = None,
    utc_offset: float = -4.0,
    fmt: str = "parquet",
    hdh_base: float = 15.0,
    cdh_base: float = 22.0,
) -> list[tuple[Path, str]]:
    """Every block schedule; returns ``(path, kind)`` of each file."""
    import pandas as pd  # pylint: disable=import-outside-toplevel

    if fmt not in FORMATS:
        raise ValueError(f"format must be one of {FORMATS}")
    cal = calendar or StageCalendar({})
    locs = ws.locations
    groups: dict[str, list[int]] = {
        "pv": [j for j, x in enumerate(locs) if x.role in ("pv_plant", "pmgd")],
        "rooftop": [j for j, x in enumerate(locs) if x.role == "rooftop"],
        "all": list(range(len(locs))),
        "rating": [j for j, x in enumerate(locs) if x.role in RATING_ROLES],
        "demand": [j for j, x in enumerate(locs) if x.role in DEMAND_ROLES],
    }
    frames: dict[str, list[Any]] = {}
    for k, sw in enumerate(ws.scenarios):
        hoy = local_year_index(sw.times, utc_offset)
        uid = sw.scenario.uid
        shift = _stage_shift(ws, specs, cal, k)[:, None]
        temp = sw.data["temperature"]

        def add(
            name: str, cols: list[int], values: FloatArray, scen: int = uid
        ) -> None:
            if cols:
                frames.setdefault(name, []).append(
                    _long(scen, specs, values[:, cols], [locs[j].uid for j in cols])
                )

        add(
            "Weather/temperature", groups["all"], block_matrix(temp, hoy, specs) + shift
        )
        add(
            "Weather/temperature_max",
            groups["rating"],
            block_matrix(temp, hoy, specs, "max") + shift,
        )
        if "wind_speed" in sw.data:
            add(
                "Weather/wind_speed",
                groups["rating"],
                block_matrix(sw.data["wind_speed"], hoy, specs),
            )
        add(
            "Weather/hdh",
            groups["demand"],
            _dh(temp, hoy, specs, shift, hdh_base, heat=True),
        )
        add(
            "Weather/cdh",
            groups["demand"],
            _dh(temp, hoy, specs, shift, cdh_base, heat=False),
        )
        if groups["pv"] or groups["rooftop"]:
            pv = np.zeros_like(temp)
            for j, loc in enumerate(locs):
                if loc.name in sw.pv_cf:
                    pv[:, j] = sw.pv_cf[loc.name]
            pvb = np.clip(block_matrix(pv, hoy, specs), 0.0, 1.0)
            add("GeneratorProfile/weather_pv", groups["pv"], pvb)
            add("GeneratorProfile/weather_rooftop", groups["rooftop"], pvb)
    written: list[tuple[Path, str]] = []
    for name, parts in frames.items():
        path = out_dir / f"{name}.{fmt}"
        dty.write_frame(pd.concat(parts, ignore_index=True), path)
        written.append((path, name))
    for prefix, cols in (
        ("weather_pv", groups["pv"]),
        ("weather_rooftop", groups["rooftop"]),
    ):
        if cols:
            snippet = {
                "generator_profile_array": [
                    {
                        "uid": locs[j].uid,
                        "name": f"{locs[j].name}_weather_profile",
                        "generator": locs[j].element,
                        "profile": prefix,
                    }
                    for j in cols
                ]
            }
            p = out_dir / f"{prefix}_generator_profiles.json"
            p.write_text(json.dumps(snippet, indent=2) + "\n", encoding="utf-8")
            written.append((p, "snippet"))
    return written


def _dh(
    temp: FloatArray,
    hoy: npt.NDArray[np.int64],
    specs: Sequence[dty.BlockSpec],
    shift: FloatArray,
    base: float,
    *,
    heat: bool,
) -> FloatArray:
    """Mean degree-hours per hour of each block, with the block's shift."""
    year = temp[hoy]
    out = np.empty((len(specs), temp.shape[1]))
    for i, sp in enumerate(specs):
        t = year[sp.hours] + shift[i]
        out[i] = (
            np.maximum(base - t, 0.0).mean(axis=0)
            if heat
            else np.maximum(t - base, 0.0).mean(axis=0)
        )
    return out
