# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""The closed loop: truth -> SCADA -> engine -> set points -> physics.

Per simulation step ``t`` (``options.step_s``):

1. scenario events due at ``t`` (trips, derates, line trips, load steps,
   engine outages, SCADA freezes);
2. truth: actual demand and renewable availability (profiles + error
   models, or a replayed record);
3. SCADA records the truth; measurements and set points cross the
   telemetry transport (``scada.transport``: in memory, IEC 104 or DNP3);
4. engine call when due (every ``engine.period_s``): a snapshot of the
   *measured* state (aged by the SCADA latency, noisy) goes through the
   :class:`~gtopt_opsim.engine.EngineAdapter`; the result is applied
   ``latency`` later, a miss triggers the fallback (``hold`` the last
   set points or ``participation`` factors);
5. results that became available are applied: the base points move to
   the new set points (``step``) or ramp to them over the period
   (``ramp``, the ramping base point of RTD / SCED instructions);
6. AGC every ``agc.cycle_s``: ACE from the measured frequency, PI on the
   filtered ACE, the request allocated inside the regulation bands
   (participation factors, merit order, or the engine's 1-min AGC);
7. the state at ``t`` is logged; the physics advances to ``t + step``.
"""

from __future__ import annotations

import copy
import math
from collections.abc import Callable
from dataclasses import dataclass, field, replace
from typing import Any

import numpy as np

from gtopt_opsim.config import ConfigError, DemandSpec, Scenario, UnitSpec
from gtopt_opsim.engine import (
    CallRecord,
    DispatchEngine,
    EdUnit,
    EngineAdapter,
    EngineResult,
    EngineSnapshot,
    ParticipationEngine,
    allocate_merit,
    allocate_pro_rata,
    economic_dispatch,
    make_stub,
)
from gtopt_opsim.events import Event, parse_events
from gtopt_opsim.network import DcNetwork
from gtopt_opsim.physics import Frequency, Plant, frequency_response
from gtopt_opsim.processes import Profile, TruthSeries
from gtopt_opsim.replay import ReplaySource
from gtopt_opsim.scada import Scada
from gtopt_opsim.telemetry import TelemetryAdapter, make_telemetry

_EPS = 1e-9
Row = dict[str, Any]


@dataclass(slots=True)
class SimLogs:
    """Raw per-step logs (lists of rows)."""

    system: list[Row] = field(default_factory=list)
    units: list[Row] = field(default_factory=list)
    engine: list[Row] = field(default_factory=list)
    lines: list[Row] = field(default_factory=list)
    events: list[Row] = field(default_factory=list)
    telemetry: list[Row] = field(default_factory=list)  # link failures


@dataclass(slots=True)
class SimResult:
    """Logs plus the constants the metrics need."""

    logs: SimLogs
    bias_mw_per_0p1hz: float
    base_mva: float
    scenario: Scenario
    events: list[Event]
    calls: list[CallRecord]
    #: link counters of a protocol transport (empty: ``emulated``)
    telemetry: dict[str, Any] = field(default_factory=dict)


@dataclass(slots=True)
class _Pending:
    record: CallRecord
    snap: EngineSnapshot


class Simulator:
    """One closed-loop run of a scenario."""

    def __init__(
        self,
        scenario: Scenario,
        engine: DispatchEngine | None = None,
        clock: Callable[[], float] | None = None,
        telemetry: TelemetryAdapter | None = None,
    ) -> None:
        """Build the truth, the plant, the measurement chain and the engine.

        ``telemetry`` replaces the transport of ``scada.transport``
        (tests inject a transport with faults).
        """
        sc = copy.deepcopy(scenario)
        self.sc = sc
        self.opts = sc.options
        self.plant = Plant(sc.units, sc.system.f0_hz)
        self.events = parse_events(sc.events)
        self._validate_events()
        self.profiles = {
            k: Profile(v, sc.options.start_s) for k, v in sc.profiles.items()
        }
        self.replay = (
            ReplaySource.from_path(
                sc.replay.path,
                time_unit=sc.replay.time_unit,
                interpolation=sc.replay.interpolation,
            )
            if sc.replay is not None
            else None
        )
        self.truth: dict[str, TruthSeries] = {}
        if self.replay is None:
            series: list[DemandSpec | UnitSpec] = [
                *sc.demands,
                *(u for u in sc.units if u.renewable),
            ]
            for spec in series:
                assert spec.profile is not None  # noqa: S101 - checked by Scenario
                self.truth[spec.name] = TruthSeries(
                    spec.name, self.profiles[spec.profile], sc.options.seed
                )
        if engine is None:
            if sc.engine.kind == "sced":
                raise ConfigError(
                    "engine.kind = sced needs an engine object "
                    "(gtopt_opsim.sced_engine.ScedEngine, CLI --sced-case)"
                )
            engine = make_stub(sc.engine.kind, sc.units, sc.engine)
        self.engine: DispatchEngine = engine
        kwargs = {} if clock is None else {"clock": clock}
        self.adapter = EngineAdapter(self.engine, sc.engine, **kwargs)
        self.fallback_engine = ParticipationEngine(sc.units, sc.engine)
        self.network = DcNetwork(sc.network) if sc.network.check == "dc" else None
        self.scada = Scada(sc.scada, sc.options.seed)
        self.telemetry: TelemetryAdapter = (
            telemetry if telemetry is not None else make_telemetry(sc)
        )
        self._delivered: dict[str, float] = {}  # last values that crossed the link
        n = len(sc.units)
        self.load_offset: dict[str, float] = {}
        self.base_from = np.zeros(n)
        self.base_to = np.zeros(n)
        self.base_t0 = 0.0
        self.base_t1 = 0.0
        self.reg_up = np.array([u.reg_up if u.agc else 0.0 for u in sc.units])
        self.reg_down = np.array([u.reg_down if u.agc else 0.0 for u in sc.units])
        self.pf = np.array([u.pf if u.agc else 0.0 for u in sc.units])
        self.prices: dict[str, float] = {}
        self.offset = np.zeros(n)
        self.agc_need = 0.0
        self.ace_f = 0.0
        self.ace_int = 0.0
        self.pending: list[_Pending] = []
        self.engine_down_until = -math.inf
        self.shed_frac = 0.0
        self._last_ufls = -math.inf
        self.logs = SimLogs()
        self.freq: Frequency | None = None
        self.bias = 0.0

    # ── set-up ───────────────────────────────────────────────────────

    def _validate_events(self) -> None:
        units = {u.name for u in self.sc.units}
        demands = {d.name for d in self.sc.demands}
        lines = {ln.name for ln in self.sc.network.lines}
        for ev in self.events:
            if ev.action in ("trip", "restore", "derate") and ev.target not in units:
                raise ConfigError(f"event {ev.action}: unknown unit {ev.target!r}")
            if ev.action == "load_step" and ev.target not in demands:
                raise ConfigError(f"event load_step: unknown demand {ev.target!r}")
            if ev.action.startswith("line_") and (
                self.sc.network.check == "none" or ev.target not in lines
            ):
                raise ConfigError(
                    f"event {ev.action}: unknown line {ev.target!r} "
                    "(needs network.check = dc)"
                )

    def _truth(self, t: float) -> tuple[dict[str, float], dict[str, float]]:
        """Actual demand and renewable availability at ``t``."""
        demand, avail = {}, {}
        for d in self.sc.demands:
            if self.replay is not None:
                v = self.replay.value("demand", d.name, t)
            else:
                v = self.truth[d.name].advance(t)
            demand[d.name] = max(0.0, v + self.load_offset.get(d.name, 0.0))
        for u in self.sc.units:
            if u.renewable:
                if self.replay is not None:
                    avail[u.name] = self.replay.value("renewable", u.name, t)
                else:
                    avail[u.name] = self.truth[u.name].advance(t)
        return demand, avail

    def _initial_dispatch(
        self, demand: dict[str, float], avail: dict[str, float]
    ) -> np.ndarray:
        """Balanced start: explicit p0 kept, the rest in merit order."""
        p0 = np.zeros(len(self.sc.units))
        net = sum(demand.values())
        free = []
        for i, u in enumerate(self.sc.units):
            if not u.online:
                continue
            if u.renewable:
                net -= min(avail[u.name], u.pmax)
            elif u.p0 is not None:
                p0[i] = u.p0
                net -= u.p0
            else:
                free.append(EdUnit(u.name, u.cost[1], u.cost[2], u.pmin, u.pmax))
        out, _ = economic_dispatch(free, net)
        for name, mw in out.items():
            p0[self.plant.index[name]] = mw
        return p0

    # ── engine ───────────────────────────────────────────────────────

    def _forecast(self, name: str, t: float, measured: float) -> float:
        spec_profile = None
        specs: list[DemandSpec | UnitSpec] = [*self.sc.demands, *self.sc.units]
        for spec in specs:
            if spec.name == name:
                spec_profile = spec.profile
        if spec_profile is not None and spec_profile in self.profiles:
            return self.profiles[spec_profile].forecast(t)
        return measured  # replay without a profile: persistence

    def _measure(self, t: float) -> dict[str, float]:
        """Measured values as the control centre receives them.

        The emulated chain (latency, noise, drop-outs) gives the RTU
        values; they cross the telemetry transport (unchanged with
        ``emulated``).  A failed read keeps the last delivered values
        (stale telemetry); signals outside the point map come from the
        emulated chain directly.
        """
        meas = self.scada.measure(t)
        self.telemetry.publish(t, meas)
        got = self.telemetry.read_snapshot(t)
        if got is None:
            self._log_link(t, "read", "failed", "")
            got = self._delivered
        else:
            self._delivered = got
        if not got:
            return meas
        out = dict(meas)
        out.update(got)
        return out

    def _log_link(self, t: float, op: str, status: str, units: str) -> None:
        health = self.telemetry.health()
        self.logs.telemetry.append(
            {
                "time_s": t,
                "op": op,
                "status": status,
                "units": units,
                "reconnects": health.reconnects,
                "error": health.last_error,
            }
        )

    def _deliver(self, t: float, res: EngineResult, snap: EngineSnapshot) -> str:
        """Send the set points over the transport, apply what the field took.

        Units whose set point was refused or not delivered keep their
        base point (``hold``).  When nothing could be delivered and
        ``engine.fallback = participation``, the participation dispatch
        is sent instead.  Returns the fallback applied (``""``: none).
        """
        sent = self.telemetry.write_setpoints(t, res.setpoints)
        lost = sorted(name for name, v in sent.items() if v is None)
        applied = replace(
            res, setpoints={n: v for n, v in sent.items() if v is not None}
        )
        if not lost:
            self._apply_dispatch(t, applied)
            return ""
        self._log_link(t, "write", "not applied", ",".join(lost))
        if len(lost) == len(sent) and self.sc.engine.fallback == "participation":
            fb = self.fallback_engine.dispatch(snap)
            sent = self.telemetry.write_setpoints(t, fb.setpoints)
            fb.setpoints = {n: v for n, v in sent.items() if v is not None}
            if fb.setpoints:
                self._apply_dispatch(t, fb)
                return "participation"
        self._apply_dispatch(t, applied)
        return "hold"

    def _snapshot(self, t: float, period: float) -> EngineSnapshot:
        meas = self._measure(t)
        snap = EngineSnapshot(
            time_s=t,
            minute=(self.opts.start_s + t) / 60.0,
            period_s=period,
            frequency_hz=meas["freq"],
            forecast_step_s=self.sc.engine.period_s,
        )
        for key, value in meas.items():
            kind, _, name = key.partition(":")
            if kind == "line":
                snap.line_status[name] = value
            elif kind in ("demand", "gen_avail", "gen_mw", "status"):
                getattr(snap, kind)[name] = value
        snap.ace["area"] = -10.0 * self.bias * (meas["freq"] - self.sc.system.f0_hz)
        n_fc = int(math.ceil(self.sc.engine.horizon_s / self.sc.engine.period_s))
        for name, measured in [*snap.demand.items(), *snap.gen_avail.items()]:
            snap.forecast[name] = [
                self._forecast(name, t + k * self.sc.engine.period_s, measured)
                for k in range(n_fc + 1)
            ]
        return snap

    def _call_engine(self, t: float) -> None:
        snap = self._snapshot(t, self.sc.engine.period_s)
        forced = "engine outage" if t < self.engine_down_until else ""
        rec = self.adapter.call("dispatch", snap, forced_failure=forced)
        self.pending.append(_Pending(rec, snap))

    def _call_regulate(self, t: float, need: float) -> None:
        snap = self._snapshot(t, self.sc.agc.engine_period_s)
        snap.need_mw = need
        base = self.base_at(t)
        for i, u in enumerate(self.sc.units):
            if u.agc and not u.renewable:
                snap.base[u.name] = float(base[i])
                snap.reg_up[u.name] = float(self.reg_up[i])
                snap.reg_down[u.name] = float(self.reg_down[i])
        snap.prices = dict(self.prices)
        forced = "engine outage" if t < self.engine_down_until else ""
        rec = self.adapter.call(
            "regulate",
            snap,
            deadline_s=self.sc.agc.engine_period_s,
            forced_failure=forced,
        )
        self.pending.append(_Pending(rec, snap))

    def base_at(self, t: float) -> np.ndarray:
        """Base points at ``t`` (step or ramp towards the last set points)."""
        if self.base_t1 <= self.base_t0 + _EPS:
            return np.array(self.base_to, dtype=float)
        w = min(1.0, max(0.0, (t - self.base_t0) / (self.base_t1 - self.base_t0)))
        return np.asarray(self.base_from + w * (self.base_to - self.base_from))

    def _apply_dispatch(self, t: float, res: EngineResult) -> None:
        start = self.base_at(t)
        target = start.copy()
        for name, mw in res.setpoints.items():
            if name in self.plant.index:
                target[self.plant.index[name]] = mw
        self.base_from, self.base_to = start, target
        self.base_t0 = t
        ramp = self.sc.engine.base_profile == "ramp"
        self.base_t1 = t + (self.sc.engine.period_s if ramp else 0.0)
        for name, i in self.plant.index.items():
            if name in res.reg_up and self.sc.units[i].agc:
                self.reg_up[i] = res.reg_up[name]
            if name in res.reg_down and self.sc.units[i].agc:
                self.reg_down[i] = res.reg_down[name]
            if name in res.pf and self.sc.units[i].agc:
                self.pf[i] = res.pf[name]
        self.prices.update(res.prices)

    def _process_pending(self, t: float) -> None:
        due = [p for p in self.pending if p.record.available_at <= t + _EPS]
        self.pending = [p for p in self.pending if p.record.available_at > t + _EPS]
        for p in due:
            rec = p.record
            fallback = ""
            if rec.kind == "dispatch":
                if rec.result is not None:
                    fallback = self._deliver(t, rec.result, p.snap)
                elif self.sc.engine.fallback == "participation":
                    fallback = "participation"
                    self._apply_dispatch(t, self.fallback_engine.dispatch(p.snap))
                else:
                    fallback = "hold"
            elif rec.result is not None:
                self.offset = self._offsets_from(rec.result.regulation)
            else:
                fallback = "participation"
                self.offset = self._allocate(self.agc_need, "participation")
            self.logs.engine.append(
                {
                    "time_s": rec.time_s,
                    "kind": rec.kind,
                    "status": rec.status,
                    "wall_s": rec.wall_s,
                    "latency_s": rec.latency_s,
                    "deadline_s": rec.deadline_s,
                    "missed": rec.missed,
                    "fallback": fallback,
                    "applied_s": t,
                    "price": (
                        float(np.mean(list(rec.result.prices.values())))
                        if rec.result is not None and rec.result.prices
                        else math.nan
                    ),
                    "error": rec.error,
                }
            )

    # ── AGC ──────────────────────────────────────────────────────────

    def _offsets_from(self, moves: dict[str, float]) -> np.ndarray:
        out = np.zeros(len(self.sc.units))
        for name, mw in moves.items():
            i = self.plant.index[name]
            out[i] = min(self.reg_up[i], max(-self.reg_down[i], mw))
        return out

    def _agc_units(self) -> list[int]:
        return [
            i
            for i, u in enumerate(self.sc.units)
            if u.agc and not u.renewable and self.plant.online[i]
        ]

    def _allocate(self, need: float, mode: str) -> np.ndarray:
        idx = self._agc_units()
        names = [self.sc.units[i].name for i in idx]
        up = {n: float(self.reg_up[i]) for n, i in zip(names, idx, strict=True)}
        dn = {n: float(self.reg_down[i]) for n, i in zip(names, idx, strict=True)}
        if mode == "economic":
            base = self.base_to
            costs = {
                n: self.sc.units[i].marginal_cost(float(base[i]))
                - self.prices.get(self.sc.units[i].bus, 0.0)
                for n, i in zip(names, idx, strict=True)
            }
            moves = allocate_merit(need, costs, up, dn)
        else:
            pf = {n: float(self.pf[i]) for n, i in zip(names, idx, strict=True)}
            moves = allocate_pro_rata(need, pf, up, dn)
        return self._offsets_from(moves)

    def _agc(self, t: float, next_regulate: float) -> float:
        """One AGC cycle; returns the next time the engine AGC is due."""
        agc = self.sc.agc
        meas = self._measure(t)
        ace = -10.0 * self.bias * (meas["freq"] - self.sc.system.f0_hz)
        a = 1.0 - math.exp(-agc.cycle_s / agc.filter_s) if agc.filter_s > 0 else 1.0
        self.ace_f += a * (ace - self.ace_f)
        idx = self._agc_units()
        band_up = float(sum(self.reg_up[i] for i in idx))
        band_dn = float(sum(self.reg_down[i] for i in idx))
        trial = self.ace_int + self.ace_f * agc.cycle_s
        need = -(agc.kp * self.ace_f + agc.ki * trial)
        # Anti-windup: stop integrating once the bands are exhausted.
        if not (need > band_up + _EPS or need < -band_dn - _EPS):
            self.ace_int = trial
        need = -(agc.kp * self.ace_f + agc.ki * self.ace_int)
        self.agc_need = need
        if agc.allocation == "engine":
            if t >= next_regulate - _EPS:
                self._call_regulate(t, need)
                next_regulate += agc.engine_period_s
        else:
            self.offset = self._allocate(need, agc.allocation)
        return next_regulate

    # ── events ───────────────────────────────────────────────────────

    def _apply_event(self, t: float, ev: Event) -> None:
        if ev.action == "trip":
            self.plant.trip(ev.target)
            self.offset[self.plant.index[ev.target]] = 0.0
        elif ev.action == "restore":
            self.plant.restore(ev.target)
            i = self.plant.index[ev.target]
            p = self.plant.p_sched[i]
            self.base_from[i] = self.base_to[i] = p
        elif ev.action == "derate":
            self.plant.derate(ev.target, ev.params["pmax"])
            self.sc.unit(ev.target).pmax = float(
                self.plant.pmax[self.plant.index[ev.target]]
            )
        elif ev.action in ("line_trip", "line_restore"):
            assert self.network is not None  # noqa: S101 - checked at init
            self.network.set_in_service(ev.target, ev.action == "line_restore")
        elif ev.action == "load_step":
            self.load_offset[ev.target] = (
                self.load_offset.get(ev.target, 0.0) + ev.params["mw"]
            )
        elif ev.action == "engine_outage":
            self.engine_down_until = t + ev.params["duration"]
        else:  # scada_freeze
            self.scada.freeze(t + ev.params["duration"])
        self.logs.events.append(
            {
                "time_s": t,
                "event_s": ev.t_s,
                "action": ev.action,
                "target": ev.target,
                "params": ",".join(f"{k}={v:g}" for k, v in sorted(ev.params.items())),
            }
        )

    # ── main loop ────────────────────────────────────────────────────

    def _scada_values(
        self, demand: dict[str, float], avail: dict[str, float]
    ) -> dict[str, float]:
        assert self.freq is not None  # noqa: S101 - set in run()
        p = self.plant.output()
        vals = {f"demand:{k}": v for k, v in demand.items()}
        vals.update({f"gen_avail:{k}": v for k, v in avail.items()})
        for i, name in enumerate(self.plant.names):
            vals[f"gen_mw:{name}"] = float(p[i])
            vals[f"status:{name}"] = float(self.plant.online[i])
        if self.network is not None:
            for name, on in self.network.in_service.items():
                vals[f"line:{name}"] = float(on)
        vals["freq"] = self.freq.hz
        return vals

    def _advance(self, t: float, dt: float, load: float) -> tuple[Any, float, float]:
        assert self.freq is not None  # noqa: S101 - set in run()
        cmd = self.base_at(t) + self.offset
        rep = self.plant.move_setpoints(t, dt, cmd)
        n_sub = max(1, int(math.ceil(dt / self.opts.substep_s - 1e-9)))
        h = dt / n_sub
        imb_sum, df_min = 0.0, self.freq.df
        ufls = self.sc.system.ufls_hz
        for k in range(n_sub):
            served = load * (1.0 - self.shed_frac)
            imb_sum += self.freq.advance(float(np.sum(self.plant.output())), served, h)
            self.plant.governors(self.freq.df, h)
            df_min = min(df_min, self.freq.df)
            tk = t + (k + 1) * h
            if (
                ufls is not None
                and self.freq.hz < ufls
                and tk - self._last_ufls >= 1.0
                and self.shed_frac < 0.5
            ):
                self.shed_frac = min(0.5, self.shed_frac + self.sc.system.ufls_fraction)
                self._last_ufls = tk
        return rep, imb_sum / n_sub, df_min

    def run(self) -> SimResult:
        """Simulate ``options.duration_s``; return the logs.

        The telemetry transport is open for the duration of the run.
        """
        self.telemetry.start()
        try:
            result = self._run()
            if self.telemetry.name != "emulated":
                result.telemetry = self.telemetry.health().as_dict()
        finally:
            self.telemetry.close()
        return result

    def _run(self) -> SimResult:
        dt = self.opts.step_s
        n_steps = int(round(self.opts.duration_s / dt))
        demand, avail = self._truth(0.0)
        self.plant.avail = np.array([avail.get(n, 0.0) for n in self.plant.names])
        p0 = self._initial_dispatch(demand, avail)
        self.plant.initialise(p0)
        self.base_from = self.plant.output().copy()
        for i, u in enumerate(self.sc.units):
            if u.renewable:
                self.base_from[i] = u.pmax  # cap = not curtailed
        self.base_to = self.base_from.copy()
        # Inverter-based units add no inertia: default base = synchronous units.
        sync = self.plant.online & ~self.plant.renewable
        base_mva = self.sc.system.base_mva or float(np.sum(self.plant.pmax[sync]))
        self.freq = Frequency(self.sc.system, base_mva)
        load0 = sum(demand.values())
        self.bias = (
            self.sc.system.bias_mw_per_0p1hz
            or -max(frequency_response(self.plant, self.sc.system, load0), 1.0) / 10.0
        )
        next_engine, next_agc, next_reg = 0.0, 0.0, 0.0
        contingency_at = math.inf
        ev_k = 0
        for step in range(n_steps):
            t = step * dt
            while ev_k < len(self.events) and self.events[ev_k].t_s <= t + _EPS:
                self._apply_event(t, self.events[ev_k])
                if self.events[ev_k].action == "trip" and self.sc.engine.call_on_trip:
                    # Contingency dispatch once SCADA reports the trip.
                    contingency_at = min(contingency_at, t + self.sc.scada.latency_s)
                ev_k += 1
            if step:
                demand, avail = self._truth(t)
            self.plant.avail = np.array([avail.get(n, 0.0) for n in self.plant.names])
            self.scada.record(t, self._scada_values(demand, avail))
            if t >= next_engine - _EPS:
                self._call_engine(t)
                next_engine += self.sc.engine.period_s
                if t >= contingency_at - _EPS:
                    contingency_at = math.inf
            elif t >= contingency_at - _EPS:
                self._call_engine(t)
                contingency_at = math.inf
            self._process_pending(t)
            if self.sc.agc.enabled and t >= next_agc - _EPS:
                next_reg = self._agc(t, next_reg)
                next_agc += self.sc.agc.cycle_s
                self._process_pending(t)
            load = sum(demand.values())
            log_now = step % self.opts.log_every == 0
            p_out = self.plant.output()
            cost_rate = self.plant.cost_rate()
            base = self.base_at(t)
            df0 = self.freq.df
            rep, imbalance, df_min = self._advance(t, dt, load)
            if log_now:
                self._log(t, dt, demand, avail, p_out, base, cost_rate, df0, rep)
                self.logs.system[-1]["imbalance_mw"] = imbalance
                self.logs.system[-1]["df_min_hz"] = df_min
        return SimResult(
            logs=self.logs,
            bias_mw_per_0p1hz=self.bias,
            base_mva=base_mva,
            scenario=self.sc,
            events=self.events,
            calls=self.adapter.records,
        )

    def _log(
        self,
        t: float,
        dt: float,
        demand: dict[str, float],
        avail: dict[str, float],
        p_out: np.ndarray,
        base: np.ndarray,
        cost_rate: float,
        df: float,
        rep: Any,
    ) -> None:
        load = sum(demand.values())
        ren = self.plant.renewable
        avail_arr = np.array([avail.get(n, 0.0) for n in self.plant.names])
        on = self.plant.online
        shed = load * self.shed_frac
        idx = self._agc_units()
        self.logs.system.append(
            {
                "time_s": t,
                "dt_s": dt,
                "freq_hz": self.sc.system.f0_hz + df,
                "df_hz": df,
                "ace_mw": -10.0 * self.bias * df,
                "ace_filtered_mw": self.ace_f,
                "agc_need_mw": self.agc_need,
                "reg_deployed_mw": float(np.sum(self.offset)),
                "reg_band_up_mw": float(sum(self.reg_up[i] for i in idx)),
                "reg_band_down_mw": float(sum(self.reg_down[i] for i in idx)),
                "governor_mw": float(np.sum(self.plant.gov)),
                "demand_mw": load,
                "shed_mw": shed,
                "gen_mw": float(np.sum(p_out)),
                "base_total_mw": float(np.sum(np.where(ren | ~on, 0.0, base))),
                "renewable_avail_mw": float(np.sum(np.where(ren & on, avail_arr, 0.0))),
                "renewable_mw": float(np.sum(np.where(ren, p_out, 0.0))),
                "curtailed_mw": float(
                    np.sum(np.where(ren & on, avail_arr - p_out, 0.0))
                ),
                "cost_rate": cost_rate + shed * self.sc.system.voll,
                "ramp_limited_units": int(np.sum(rep.ramp_limited)),
                "ramp_shortfall_mw": float(np.sum(rep.shortfall)),
            }
        )
        if self.opts.log_units:
            for i, name in enumerate(self.plant.names):
                self.logs.units.append(
                    {
                        "time_s": t,
                        "unit": name,
                        "p_mw": float(p_out[i]),
                        "base_mw": float(base[i]),
                        "reg_mw": float(self.offset[i]),
                        "governor_mw": float(self.plant.gov[i]),
                        "online": bool(on[i]),
                        "ramp_limited": bool(rep.ramp_limited[i]),
                        "shortfall_mw": float(rep.shortfall[i]),
                    }
                )
        if self.network is not None:
            inj: dict[str, float] = {}
            for i, u in enumerate(self.sc.units):
                inj[u.bus] = inj.get(u.bus, 0.0) + float(p_out[i])
            for d in self.sc.demands:
                inj[d.bus] = inj.get(d.bus, 0.0) - demand[d.name] * (
                    1.0 - self.shed_frac
                )
            res = self.network.flows(inj)
            for ln in self.sc.network.lines:
                flow = res.flows.get(ln.name, math.nan)
                in_service = self.network.in_service[ln.name]
                over = abs(flow) - ln.rating if in_service and not res.islanded else 0.0
                self.logs.lines.append(
                    {
                        "time_s": t,
                        "line": ln.name,
                        "flow_mw": flow,
                        "rating_mw": ln.rating,
                        "in_service": in_service,
                        "islanded": res.islanded,
                        "overload_mw": max(0.0, over) if math.isfinite(over) else 0.0,
                    }
                )
