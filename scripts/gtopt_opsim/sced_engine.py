# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Adapter to the real dispatch engine: ``gtopt_sced`` (SCED + 1-min AGC).

Coded against the engine interface of the internal sub-hourly dispatch
analysis, section 6.1::

    up  = Upstream(GtoptCase.load(case), upstream_out)
    eng = ScedEngine(up, ScedConfig(interval_minutes, horizon, binding=1), work, gtopt)
    res = eng.dispatch(minute, Snapshot(...))      # -> DispatchResult
    res.base_points, res.bands, res.prices, res.status, res.fallback, res.wall_s
    units = units_from_dispatch(base, bands, ramps, offers, price, current)
    allocate(units, need, minutes, mode)          # -> AgcResult

* ``dispatch(snapshot)`` -> one window at ``snapshot.minute``; the
  measured snapshot goes in as a ``gtopt_sced.snapshot.Snapshot``
  (demand, gen_avail, gen_mw, status, ACE, and -- ``send_offers`` -- the
  units' marginal costs as offers); the binding base points become the
  set points (reached at the period end with ``base_profile = ramp``),
  the binding LMPs the prices, the engine's bands (ramp room) the
  regulation bands (``band_source``); an engine fallback (``status`` not
  optimal) is a miss and the simulator's own fallback applies;
* ``regulate(snapshot)`` -> ``units_from_dispatch`` + ``allocate`` of the
  regulation still missing (``need_mw`` minus what the units already
  deliver above their base points).

``gen_mw_mode`` picks the measured outputs sent as ``gen_mw`` (the
window's initial power): ``telemetry`` sends every unit's SCADA value;
``consistent`` (default) only the renewables and the units the previous
optimal window had on -- a unit the upstream schedule pins off but that
still runs in the simulation (or the reverse) would otherwise start the
window from an output its pinned status forbids within the ramp limits,
and the window LP is infeasible; ``none`` sends no outputs (the engine
carries its own state).

Unit, demand and bus names of the scenario must be the case's names.
``gtopt_sced`` is imported lazily: the simulator works without it.
"""

from __future__ import annotations

from collections.abc import Sequence
from dataclasses import replace
from pathlib import Path
from typing import Any

from gtopt_opsim.config import UnitSpec
from gtopt_opsim.engine import EngineResult, EngineSnapshot

_EPS = 1e-6
#: Where the regulation bands come from.
BAND_SOURCES = ("engine", "scenario", "min")
#: Which measured outputs go to the engine as ``gen_mw``.
GEN_MW_MODES = ("telemetry", "consistent", "none")


def sced_available() -> bool:
    """Whether the ``gtopt_sced`` engine interface can be imported."""
    try:
        import importlib

        for mod in ("gtopt_sced.agc", "gtopt_sced.sced", "gtopt_sced.snapshot"):
            importlib.import_module(mod)
    except ImportError:
        return False
    return True


class ScedEngine:
    """``gtopt_sced`` behind the :class:`~gtopt_opsim.engine.DispatchEngine` API."""

    name = "sced"

    def __init__(
        self,
        case_path: str | Path,
        upstream_out: str | Path,
        work_dir: str | Path,
        gtopt_bin: str,
        units: Sequence[UnitSpec],
        *,
        interval_minutes: int = 5,
        horizon: int = 12,
        agc_mode: str = "economic",
        band_source: str = "engine",
        send_offers: bool = False,
        gen_mw_mode: str = "consistent",
        sced_options: dict[str, Any] | None = None,
    ) -> None:
        """Load the case and its solved upstream run."""
        if band_source not in BAND_SOURCES:
            raise ValueError(f"band_source must be one of {BAND_SOURCES}")
        if gen_mw_mode not in GEN_MW_MODES:
            raise ValueError(f"gen_mw_mode must be one of {GEN_MW_MODES}")
        try:
            from gtopt_sced import agc as agc_mod
            from gtopt_sced import sced as sced_mod
            from gtopt_shared.case_reader import GtoptCase
        except ImportError as exc:
            raise RuntimeError(
                "engine.kind = sced needs the gtopt_sced package "
                "(not available in this installation)"
            ) from exc
        self._agc = agc_mod
        self.units = {u.name: u for u in units}
        self.agc_mode = agc_mode
        self.band_source = band_source
        self.send_offers = send_offers
        self.gen_mw_mode = gen_mw_mode
        #: Units on (base point > 0) in the last optimal window.
        self._on: set[str] = set()
        cfg = sced_mod.ScedConfig(
            interval_minutes=interval_minutes,
            horizon=horizon,
            binding=1,
            **(sced_options or {}),
        )
        up = sced_mod.Upstream(GtoptCase.load(case_path), upstream_out)
        self.engine = sced_mod.ScedEngine(up, cfg, Path(work_dir), gtopt_bin)

    def _bands(
        self, name: str, p: float, engine_band: tuple[float, float] | None
    ) -> tuple[float, float]:
        u = self.units.get(name)
        if u is None or u.renewable or not u.agc:
            return 0.0, 0.0
        own = (
            max(0.0, min(u.reg_up, u.pmax - p)),
            max(0.0, min(u.reg_down, p - u.pmin)),
        )
        eng = engine_band or (0.0, 0.0)
        if self.band_source == "engine":
            return eng
        if self.band_source == "scenario":
            return own
        return min(own[0], eng[0]), min(own[1], eng[1])

    def _gen_mw(self, snap: EngineSnapshot) -> dict[str, float]:
        """The ``gen_mw`` sent to the engine (``gen_mw_mode``)."""
        if self.gen_mw_mode == "telemetry":
            return dict(snap.gen_mw)
        if self.gen_mw_mode == "none":
            return {}
        keep: dict[str, float] = {}
        for name, mw in snap.gen_mw.items():
            u = self.units.get(name)
            if (u is not None and u.renewable) or name in self._on:
                keep[name] = mw
        return keep

    def dispatch(self, snap: EngineSnapshot) -> EngineResult:
        """One SCED window at ``snap.minute``."""
        offers = None
        if self.send_offers:
            offers = {
                n: u.marginal_cost(snap.gen_mw.get(n, u.pmin))
                for n, u in self.units.items()
                if not u.renewable
            }
        res = self.engine.dispatch(
            snap.minute, replace(snap, gen_mw=self._gen_mw(snap)).to_sced(offers)
        )
        info = {"obj": res.obj, "solve_s": res.solve_s, "engine_wall_s": res.wall_s}
        if res.fallback or res.status != "optimal":
            return EngineResult(status=str(res.status), info=info)
        self._on = {n for n, mw in res.base_points.items() if mw > _EPS}
        setpoints: dict[str, float] = {}
        up: dict[str, float] = {}
        down: dict[str, float] = {}
        for name, mw in res.base_points.items():
            u = self.units.get(name)
            if u is not None and u.renewable:
                # Not curtailed -> no cap (pmax); curtailed -> cap at the base point.
                avail = snap.gen_avail.get(name, mw)
                setpoints[name] = u.pmax if mw >= avail - _EPS else mw
            else:
                setpoints[name] = mw
            up[name], down[name] = self._bands(name, mw, res.bands.get(name))
        return EngineResult(
            setpoints=setpoints,
            reg_up=up,
            reg_down=down,
            prices=dict(res.prices),
            pf={n: u.pf for n, u in self.units.items() if u.agc},
            info=info,
        )

    def regulate(self, snap: EngineSnapshot) -> EngineResult:
        """1-min AGC of the engine around the base points."""
        names = sorted(snap.base)
        units = self._agc.units_from_dispatch(
            {n: snap.base[n] for n in names},
            {n: (snap.reg_up.get(n, 0.0), snap.reg_down.get(n, 0.0)) for n in names},
            {n: self.units[n].ramp_up for n in names},
            {n: self.units[n].marginal_cost(snap.base[n]) for n in names},
            {n: snap.prices.get(self.units[n].bus, 0.0) for n in names},
            current={n: snap.gen_mw.get(n, snap.base[n]) for n in names},
        )
        # need_mw is the total regulation wanted around the base points;
        # the engine allocates a change from the present outputs.
        deployed = sum(u.current - u.base for u in units if u.online)
        res = self._agc.allocate(
            units, snap.need_mw - deployed, snap.period_s / 60.0, self.agc_mode
        )
        new = res.setpoints(units)
        return EngineResult(
            regulation={u.name: new[u.name] - u.base for u in units},
            info={"unserved": res.unserved, "cost": res.cost},
        )
