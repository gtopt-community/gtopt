# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Scenario configuration of the operation simulator.

A scenario is a JSON document (or the equivalent ``dict``)::

    {
      "options":  {...SimOptions...},
      "system":   {...SystemSpec...},
      "scada":    {...ScadaOptions...},
      "agc":      {...AgcOptions...},
      "engine":   {...EngineOptions...},
      "units":    [{...UnitSpec...}, ...],
      "demands":  [{...DemandSpec...}, ...],
      "profiles": {"name": {...ProfileSpec...}, ...},
      "network":  {"buses": [...], "lines": [{...LineSpec...}, ...]},
      "events":   ["10:00 trip ccgt", ...],
      "replay":   {"path": "truth.csv", "interpolation": "linear"}
    }

Every section and every key is optional except ``units`` and
``demands``; every behaviour has a switch (``SimOptions``,
``AgcOptions``, ...) and the defaults reproduce a plain closed loop:
4-s physics, 5-min engine, 4-s AGC with participation factors.
Times are seconds from the scenario origin; ``start_s`` places the
origin in the day (profiles and the engine's minute counter use it).
"""

from __future__ import annotations

import copy
import json
import math
from dataclasses import dataclass, field, fields
from datetime import datetime
from pathlib import Path
from typing import Any

#: Kinds of truth profile (``ProfileSpec.kind``).
PROFILE_KINDS = ("constant", "points", "solar", "daily")
#: Interpolation of ``points`` profiles and replayed series.
INTERPOLATIONS = ("linear", "hold")
#: Engine fallbacks when a call misses its deadline / fails.
FALLBACKS = ("hold", "participation")
#: How engine set points are followed inside an engine period.
BASE_PROFILES = ("step", "ramp")
#: How the engine call latency is obtained.
LATENCY_MODES = ("fixed", "measured")
#: Who allocates regulation inside the AGC cycle.
AGC_ALLOCATIONS = ("participation", "economic", "engine")
#: Built-in engines.
ENGINES = ("merit", "participation", "sced")
#: Network checks.
NETWORK_CHECKS = ("none", "dc")
#: Forecast correction of the stub engine.
CORRECTIONS = ("none", "persist")
#: Telemetry transports between the field (truth) and the control centre.
TRANSPORTS = ("emulated", "iec104", "dnp3")
#: DNP3 control sequences for the analog-output set points.
DNP3_CONTROLS = ("select_operate", "direct_operate")
#: Keys of a telemetry point map.
POINT_MAP_KEYS = ("measurements", "setpoints")
#: Measurement prefixes carried as binary (single-point) telemetry.
BINARY_PREFIXES = ("status:", "line:")
#: Hosts the in-process mock stations may bind to (localhost only).
LOOPBACK_HOSTS = ("127.0.0.1", "localhost", "::1")


class ConfigError(ValueError):
    """Invalid scenario."""


def _check(cond: bool, msg: str) -> None:
    if not cond:
        raise ConfigError(msg)


def _from_dict(cls: Any, data: dict[str, Any] | None, where: str) -> Any:
    """Build a dataclass, rejecting unknown keys (typos must not pass)."""
    data = dict(data or {})
    known = {f.name for f in fields(cls)}
    unknown = sorted(set(data) - known)
    _check(not unknown, f"{where}: unknown key(s) {unknown}")
    try:
        return cls(**data)
    except TypeError as exc:  # missing required key / wrong signature
        raise ConfigError(f"{where}: {exc}") from exc


@dataclass(slots=True)
class SimOptions:
    """Time stepping and outputs."""

    step_s: float = 4.0  # physics / logging step
    substep_s: float = 0.1  # integration step of frequency + governors
    duration_s: float = 3600.0
    start_s: float = 0.0  # time of day of t = 0 [s after midnight]
    seed: int = 0
    log_units: bool = True  # per-unit rows in units.parquet
    log_every: int = 1  # write every n-th step to the per-step logs

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.step_s > 0.0, "options.step_s must be > 0")
        _check(
            0.0 < self.substep_s <= self.step_s,
            "options.substep_s must be in (0, step_s]",
        )
        _check(self.duration_s >= self.step_s, "options.duration_s < step_s")
        _check(self.log_every >= 1, "options.log_every must be >= 1")


@dataclass(slots=True)
class SystemSpec:
    """Aggregated single-area dynamics (Kundur ch. 11; NERC BAL-001)."""

    f0_hz: float = 50.0
    inertia_s: float = 5.0  # H on base_mva [s]
    base_mva: float | None = None  # default: sum of online pmax at t = 0
    load_damping: float = 1.0  # D [% load / % frequency]
    bias_mw_per_0p1hz: float | None = None  # B < 0; default -beta / 10
    epsilon1_hz: float = 0.02  # CPS1 / BAAL target (RMS 1-min freq error)
    epsilon10_hz: float = 0.0063  # CPS2-like L10
    ufls_hz: float | None = None  # under-frequency load shedding threshold
    ufls_fraction: float = 0.05  # load fraction shed per UFLS stage
    voll: float = 1000.0  # $/MWh for shed load

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.f0_hz > 0.0, "system.f0_hz must be > 0")
        _check(self.inertia_s > 0.0, "system.inertia_s must be > 0")
        _check(self.load_damping >= 0.0, "system.load_damping must be >= 0")
        _check(
            self.bias_mw_per_0p1hz is None or self.bias_mw_per_0p1hz < 0.0,
            "system.bias_mw_per_0p1hz must be negative (NERC sign)",
        )
        _check(self.epsilon1_hz > 0.0, "system.epsilon1_hz must be > 0")
        _check(self.epsilon10_hz > 0.0, "system.epsilon10_hz must be > 0")
        _check(
            0.0 < self.ufls_fraction <= 1.0, "system.ufls_fraction must be in (0, 1]"
        )


def _check_point_map(
    points: dict[str, Any], where: str, lo: int, hi: int, *, one_space: bool
) -> None:
    """Shape of a point map: ``{measurements: {key: addr}, setpoints: {...}}``.

    ``one_space``: measurements and set points share one address space
    (IEC 104 information object addresses); otherwise (DNP3) analog
    inputs, binary inputs and analog outputs are separate index spaces.
    """
    _check(isinstance(points, dict), f"{where} must be an object")
    unknown = sorted(set(points) - set(POINT_MAP_KEYS))
    _check(not unknown, f"{where}: unknown key(s) {unknown}")
    spaces: dict[str, set[int]] = {}
    for part in POINT_MAP_KEYS:
        table = points.get(part, {})
        _check(isinstance(table, dict), f"{where}.{part} must be an object")
        for key, addr in table.items():
            _check(bool(key), f"{where}.{part}: empty signal name")
            _check(
                isinstance(addr, int)
                and not isinstance(addr, bool)
                and lo <= addr <= hi,
                f"{where}.{part}.{key}: address must be an integer in [{lo}, {hi}]",
            )
            if one_space:
                space = "all"
            elif part == "setpoints":
                space = "outputs"
            else:
                space = "binary" if key.startswith(BINARY_PREFIXES) else "analog"
            used = spaces.setdefault(space, set())
            _check(addr not in used, f"{where}: address {addr} used twice")
            used.add(addr)


def _check_endpoint(where: str, host: str, port: int, serve: bool) -> None:
    _check(isinstance(host, str) and bool(host), f"{where}.host must be set")
    _check(0 <= port <= 65535, f"{where}.port must be in [0, 65535]")
    if serve:
        _check(
            host in LOOPBACK_HOSTS,
            f"{where}: the in-process mock station binds to localhost only "
            f"(host must be one of {LOOPBACK_HOSTS})",
        )
    else:
        _check(port > 0, f"{where}: an external station needs port > 0")


@dataclass(slots=True)
class Iec104Options:
    """IEC 60870-5-104 client (controlling station) and in-process mock.

    Timers and windows of IEC 60870-5-104 clause 5 (defaults of the
    standard: t0 = 30 s, t1 = 15 s, t2 = 10 s, t3 = 20 s, k = 12,
    w = 8).  They bound protocol administration only (connection set-up,
    confirmations, keep-alive); the dispatch engine never runs under them.
    """

    host: str = "127.0.0.1"
    port: int = 0  # 0 = ephemeral port of the in-process mock (serve)
    serve: bool = True  # run the mock controlled station fed by the truth
    common_address: int = 1  # ASDU common address of the station
    originator_address: int = 0
    k: int = 12  # max unacknowledged I-frames sent
    w: int = 8  # acknowledge after w received I-frames
    t0_s: float = 30.0  # connection establishment
    t1_s: float = 15.0  # send / test APDU confirmation
    t2_s: float = 10.0  # acknowledgement without data
    t3_s: float = 20.0  # idle -> TESTFR
    retries: int = 2  # reconnect + retry of a failed read / command
    select_before_operate: bool = False  # set point: select, then execute
    command_termination: bool = True  # ACTTERM after a set point
    spontaneous: bool = True  # station sends changed values (COT 3)
    time_tagged: bool = True  # spontaneous values carry CP56Time2a
    time_base: str = "2026-01-01T00:00:00"  # calendar date of the day origin
    points: dict[str, Any] = field(default_factory=dict)

    def __post_init__(self) -> None:
        """Validate."""
        where = "scada.iec104"
        _check_endpoint(where, self.host, self.port, self.serve)
        _check(
            1 <= self.common_address <= 65534,
            f"{where}.common_address must be in [1, 65534]",
        )
        _check(
            0 <= self.originator_address <= 255,
            f"{where}.originator_address must be in [0, 255]",
        )
        _check(1 <= self.k <= 32767, f"{where}.k must be in [1, 32767]")
        _check(1 <= self.w <= self.k, f"{where}.w must be in [1, k]")
        _check(
            min(self.t0_s, self.t1_s, self.t2_s, self.t3_s) > 0.0,
            f"{where}: timers must be > 0",
        )
        _check(self.t2_s < self.t1_s, f"{where}: t2 must be < t1")
        _check(self.retries >= 0, f"{where}.retries must be >= 0")
        try:
            year = datetime.fromisoformat(self.time_base).year
        except (TypeError, ValueError) as exc:
            raise ConfigError(f"{where}.time_base: {exc}") from exc
        # CP56Time2a carries the year as 0..99 (2000-2099); keep a margin
        # for runs that cross the end of a year.
        _check(2000 <= year <= 2098, f"{where}.time_base: year in 2000..2098")
        _check_point_map(self.points, f"{where}.points", 1, 0xFFFFFF, one_space=True)

    def epoch(self) -> datetime:
        """The calendar time of the day origin (``t = -options.start_s``)."""
        return datetime.fromisoformat(self.time_base)


@dataclass(slots=True)
class Dnp3Options:
    """DNP3 (IEEE 1815) master over TCP and in-process mock outstation."""

    host: str = "127.0.0.1"
    port: int = 0  # 0 = ephemeral port of the in-process mock (serve)
    serve: bool = True  # run the mock outstation fed by the truth
    master_address: int = 1
    outstation_address: int = 10
    connect_timeout_s: float = 30.0
    response_timeout_s: float = 5.0  # application response
    select_timeout_s: float = 5.0  # outstation: SELECT -> OPERATE window
    retries: int = 2  # reconnect + retry of a failed poll / command
    control: str = "select_operate"  # select_operate | direct_operate
    points: dict[str, Any] = field(default_factory=dict)

    def __post_init__(self) -> None:
        """Validate."""
        where = "scada.dnp3"
        _check_endpoint(where, self.host, self.port, self.serve)
        for name in ("master_address", "outstation_address"):
            _check(
                0 <= getattr(self, name) <= 0xFFEF,
                f"{where}.{name} must be in [0, 65519]",
            )
        _check(
            self.master_address != self.outstation_address,
            f"{where}: master and outstation addresses must differ",
        )
        _check(
            min(
                self.connect_timeout_s,
                self.response_timeout_s,
                self.select_timeout_s,
            )
            > 0.0,
            f"{where}: timeouts must be > 0",
        )
        _check(self.retries >= 0, f"{where}.retries must be >= 0")
        _check(
            self.control in DNP3_CONTROLS,
            f"{where}.control must be one of {DNP3_CONTROLS}",
        )
        _check_point_map(self.points, f"{where}.points", 0, 0xFFFF, one_space=False)


@dataclass(slots=True)
class ScadaOptions:
    """Measurement chain from the truth to the engine snapshot."""

    latency_s: float = 2.0  # age of the values in a snapshot
    noise_mw: float = 0.0  # std dev, MW values (relative: noise_rel)
    noise_rel: float = 0.0  # std dev as a fraction of the value
    noise_hz: float = 0.0  # std dev of the frequency measurement
    dropout: float = 0.0  # probability a value is stale (last good kept)
    transport: str = "emulated"  # emulated | iec104 | dnp3
    iec104: dict[str, Any] = field(default_factory=dict)
    dnp3: dict[str, Any] = field(default_factory=dict)

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.latency_s >= 0.0, "scada.latency_s must be >= 0")
        _check(
            min(self.noise_mw, self.noise_rel, self.noise_hz) >= 0.0,
            "scada noise must be >= 0",
        )
        _check(0.0 <= self.dropout < 1.0, "scada.dropout must be in [0, 1)")
        _check(
            self.transport in TRANSPORTS,
            f"scada.transport must be one of {TRANSPORTS}",
        )
        self.iec104_options()
        self.dnp3_options()

    def iec104_options(self) -> Iec104Options:
        """The ``iec104`` section as a dataclass."""
        opts: Iec104Options = _from_dict(Iec104Options, self.iec104, "scada.iec104")
        return opts

    def dnp3_options(self) -> Dnp3Options:
        """The ``dnp3`` section as a dataclass."""
        opts: Dnp3Options = _from_dict(Dnp3Options, self.dnp3, "scada.dnp3")
        return opts

    def point_map(self) -> dict[str, Any]:
        """The explicit point map of the selected transport (empty: automatic)."""
        if self.transport == "iec104":
            return self.iec104_options().points
        if self.transport == "dnp3":
            return self.dnp3_options().points
        return {}


@dataclass(slots=True)
class AgcOptions:
    """Secondary control (the EMS AGC loop)."""

    enabled: bool = True
    cycle_s: float = 4.0  # AGC cycle (4 s in most ISOs)
    allocation: str = "participation"  # participation | economic | engine
    engine_period_s: float = 60.0  # allocation = engine: 1-min engine AGC
    kp: float = 0.3  # proportional gain on filtered ACE [-]
    ki: float = 0.01  # integral gain [1/s]
    filter_s: float = 8.0  # ACE low-pass time constant [s]

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.cycle_s > 0.0, "agc.cycle_s must be > 0")
        _check(
            self.allocation in AGC_ALLOCATIONS,
            f"agc.allocation must be one of {AGC_ALLOCATIONS}",
        )
        _check(self.engine_period_s > 0.0, "agc.engine_period_s must be > 0")
        _check(self.kp >= 0.0 and self.ki >= 0.0, "agc gains must be >= 0")
        _check(self.filter_s >= 0.0, "agc.filter_s must be >= 0")


@dataclass(slots=True)
class EngineOptions:
    """How and when the dispatch engine is called."""

    kind: str = "merit"  # merit | participation | sced
    period_s: float = 300.0  # call period (1/5/15 min)
    deadline_s: float = 60.0  # result must arrive within this delay
    latency: str = "fixed"  # fixed (deterministic) | measured (wall clock)
    latency_s: float = 1.0  # fixed latency
    fallback: str = "hold"  # hold | participation
    base_profile: str = "ramp"  # step | ramp (towards the set point)
    horizon_s: float = 3600.0  # forecast look-ahead handed to the engine
    forecast_correction: str = "none"  # stub engine: none | persist
    reserve_headroom: bool = True  # stub keeps reg_up / reg_down free
    call_on_trip: bool = True  # extra (contingency) dispatch call at a unit trip
    ace_correction: bool = True  # stub: measured ACE biases the net-load target
    options: dict[str, Any] = field(default_factory=dict)  # engine-specific

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.kind in ENGINES, f"engine.kind must be one of {ENGINES}")
        _check(self.period_s > 0.0, "engine.period_s must be > 0")
        _check(self.deadline_s > 0.0, "engine.deadline_s must be > 0")
        _check(
            self.latency in LATENCY_MODES,
            f"engine.latency must be one of {LATENCY_MODES}",
        )
        _check(self.latency_s >= 0.0, "engine.latency_s must be >= 0")
        _check(
            self.fallback in FALLBACKS, f"engine.fallback must be one of {FALLBACKS}"
        )
        _check(
            self.base_profile in BASE_PROFILES,
            f"engine.base_profile must be one of {BASE_PROFILES}",
        )
        _check(self.horizon_s >= self.period_s, "engine.horizon_s < period_s")
        _check(
            self.forecast_correction in CORRECTIONS,
            f"engine.forecast_correction must be one of {CORRECTIONS}",
        )


@dataclass(slots=True)
class ErrorSpec:
    """Forecast error of a truth process: AR(1) on a 1-minute clock."""

    sigma_mw: float = 0.0  # stationary std dev [MW]
    sigma_rel: float = 0.0  # stationary std dev as a fraction of forecast
    phi_per_min: float = 0.95  # AR(1) coefficient per minute

    def __post_init__(self) -> None:
        """Validate."""
        _check(min(self.sigma_mw, self.sigma_rel) >= 0.0, "error sigma >= 0")
        _check(0.0 <= self.phi_per_min < 1.0, "error.phi_per_min in [0, 1)")


@dataclass(slots=True)
class ProfileSpec:
    """A forecast shape; the truth adds the error model and events."""

    kind: str = "constant"
    value: float = 0.0  # constant
    points: list[list[float]] = field(default_factory=list)  # [[t_s, v], ...]
    interpolation: str = "linear"
    peak: float = 0.0  # solar: peak MW; daily: amplitude
    sunrise_h: float = 6.0
    sunset_h: float = 19.0
    base: float = 0.0  # daily: mean level
    peak_h: float = 19.0  # daily: hour of the maximum
    error: dict[str, float] = field(default_factory=dict)
    #: truth-only multiplicative events [[t0_s, t1_s, factor], ...]
    #: (cloud passage: factor < 1 between t0 and t1, linear edges of 60 s)
    shocks: list[list[float]] = field(default_factory=list)

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.kind in PROFILE_KINDS, f"profile kind must be in {PROFILE_KINDS}")
        _check(
            self.interpolation in INTERPOLATIONS,
            f"profile interpolation must be in {INTERPOLATIONS}",
        )
        if self.kind == "points":
            _check(bool(self.points), "points profile needs points")
            times = [p[0] for p in self.points]
            _check(times == sorted(times), "profile points must be time-sorted")
        if self.kind == "solar":
            _check(self.sunset_h > self.sunrise_h, "solar: sunset before sunrise")
        for shock in self.shocks:
            _check(
                len(shock) == 3 and shock[1] > shock[0] and shock[2] >= 0.0,
                "profile shock must be [t0_s, t1_s > t0_s, factor >= 0]",
            )

    def error_spec(self) -> ErrorSpec:
        """The error model as a dataclass."""
        spec: ErrorSpec = _from_dict(ErrorSpec, self.error, "profile.error")
        return spec


@dataclass(slots=True)
class UnitSpec:
    """One generating unit (thermal/hydro or variable renewable)."""

    name: str
    bus: str = "b1"
    pmin: float = 0.0
    pmax: float = 100.0
    ramp_up: float = math.inf  # MW/min
    ramp_down: float = math.inf  # MW/min
    cost: list[float] = field(default_factory=lambda: [0.0, 0.0, 0.0])
    online: bool = True
    p0: float | None = None  # initial output (default: engine-free split)
    droop: float | None = 0.05  # governor droop R [pu]; None = no governor
    deadband_hz: float = 0.0
    governor_s: float = 5.0  # governor / turbine time constant [s]
    delay_s: float = 0.0  # set point transport delay [s]
    lag_s: float = 0.0  # first-order response to the set point [s]
    agc: bool = True  # takes part in AGC
    pf: float = 1.0  # participation factor
    reg_up: float = 0.0  # regulation band [MW]
    reg_down: float = 0.0
    profile: str | None = None  # variable renewable: available power profile

    def __post_init__(self) -> None:
        """Validate."""
        _check(bool(self.name), "unit name must be set")
        _check(0.0 <= self.pmin <= self.pmax, f"unit {self.name}: 0 <= pmin <= pmax")
        _check(
            self.ramp_up > 0.0 and self.ramp_down > 0.0,
            f"unit {self.name}: ramps must be > 0 MW/min",
        )
        _check(
            len(self.cost) == 3, f"unit {self.name}: cost = [a $/h, b $/MWh, c $/MW2h]"
        )
        _check(self.droop is None or self.droop > 0.0, f"unit {self.name}: droop > 0")
        _check(
            min(self.delay_s, self.lag_s, self.deadband_hz) >= 0.0,
            f"unit {self.name}: delay/lag/deadband >= 0",
        )
        _check(self.governor_s > 0.0, f"unit {self.name}: governor_s > 0")
        _check(
            min(self.pf, self.reg_up, self.reg_down) >= 0.0,
            f"unit {self.name}: pf / reg bands >= 0",
        )

    @property
    def renewable(self) -> bool:
        """Variable unit driven by an availability profile."""
        return self.profile is not None

    def marginal_cost(self, p: float) -> float:
        """dC/dp at ``p`` [$/MWh]."""
        return self.cost[1] + 2.0 * self.cost[2] * p


@dataclass(slots=True)
class DemandSpec:
    """One load."""

    name: str
    bus: str = "b1"
    profile: str = ""

    def __post_init__(self) -> None:
        """Validate."""
        _check(bool(self.name), "demand name must be set")
        _check(bool(self.profile), f"demand {self.name}: profile must be set")


@dataclass(slots=True)
class LineSpec:
    """A branch of the optional DC network check."""

    name: str
    bus_a: str
    bus_b: str
    reactance: float = 0.1
    rating: float = math.inf

    def __post_init__(self) -> None:
        """Validate."""
        _check(self.reactance > 0.0, f"line {self.name}: reactance > 0")
        _check(self.rating > 0.0, f"line {self.name}: rating > 0")
        _check(self.bus_a != self.bus_b, f"line {self.name}: bus_a == bus_b")


@dataclass(slots=True)
class NetworkSpec:
    """Buses (first = slack) and lines; ``check = dc`` computes flows."""

    check: str = "none"
    buses: list[str] = field(default_factory=list)
    lines: list[LineSpec] = field(default_factory=list)

    def __post_init__(self) -> None:
        """Validate."""
        _check(
            self.check in NETWORK_CHECKS,
            f"network.check must be one of {NETWORK_CHECKS}",
        )
        if self.check != "none":
            _check(bool(self.buses), "network check needs buses")
            for line in self.lines:
                _check(
                    line.bus_a in self.buses and line.bus_b in self.buses,
                    f"line {line.name}: unknown bus",
                )


@dataclass(slots=True)
class ReplaySpec:
    """Truth series read from a recorded file instead of the profiles."""

    path: str = ""
    interpolation: str = "linear"
    time_unit: str = "s"  # s | min (column ``time_s`` or ``minute``)

    def __post_init__(self) -> None:
        """Validate."""
        _check(bool(self.path), "replay.path must be set")
        _check(
            self.interpolation in INTERPOLATIONS,
            f"replay.interpolation must be one of {INTERPOLATIONS}",
        )
        _check(self.time_unit in ("s", "min"), "replay.time_unit must be s | min")


@dataclass(slots=True)
class Scenario:
    """A complete simulation scenario."""

    units: list[UnitSpec]
    demands: list[DemandSpec]
    profiles: dict[str, ProfileSpec] = field(default_factory=dict)
    options: SimOptions = field(default_factory=SimOptions)
    system: SystemSpec = field(default_factory=SystemSpec)
    scada: ScadaOptions = field(default_factory=ScadaOptions)
    agc: AgcOptions = field(default_factory=AgcOptions)
    engine: EngineOptions = field(default_factory=EngineOptions)
    network: NetworkSpec = field(default_factory=NetworkSpec)
    events: list[Any] = field(default_factory=list)
    replay: ReplaySpec | None = None

    def __post_init__(self) -> None:
        """Cross-section checks."""
        _check(bool(self.units), "scenario needs units")
        _check(bool(self.demands), "scenario needs demands")
        names = [u.name for u in self.units]
        _check(len(set(names)) == len(names), "duplicate unit names")
        dnames = [d.name for d in self.demands]
        _check(len(set(dnames)) == len(dnames), "duplicate demand names")
        _check(not set(names) & set(dnames), "unit and demand names overlap")
        specs: list[UnitSpec | DemandSpec] = [*self.units, *self.demands]
        if self.replay is None:
            for spec in specs:
                prof = spec.profile
                _check(
                    prof is None or prof in self.profiles,
                    f"{spec.name}: unknown profile {prof!r}",
                )
        if self.network.check != "none":
            for spec in specs:
                _check(
                    spec.bus in self.network.buses,
                    f"{spec.name}: unknown bus {spec.bus!r}",
                )
        points = self.scada.point_map()
        if points:
            signals = set(scada_signals(self))
            bad = sorted(set(points.get("measurements", {})) - signals)
            _check(not bad, f"scada point map: unknown measurement(s) {bad}")
            bad = sorted(set(points.get("setpoints", {})) - set(names))
            _check(not bad, f"scada point map: unknown set-point unit(s) {bad}")

    def unit(self, name: str) -> UnitSpec:
        """Unit by name."""
        for u in self.units:
            if u.name == name:
                return u
        raise KeyError(name)


def scada_signals(sc: Scenario) -> list[str]:
    """The SCADA keys the simulator records, sorted.

    ``demand:<d>``, ``gen_avail:<renewable>``, ``gen_mw:<unit>``,
    ``status:<unit>``, ``line:<line>`` (with a network check), ``freq``.
    """
    keys = [f"demand:{d.name}" for d in sc.demands]
    keys += [f"gen_avail:{u.name}" for u in sc.units if u.renewable]
    keys += [f"gen_mw:{u.name}" for u in sc.units]
    keys += [f"status:{u.name}" for u in sc.units]
    if sc.network.check != "none":
        keys += [f"line:{ln.name}" for ln in sc.network.lines]
    keys.append("freq")
    return sorted(keys)


def scenario_from_dict(data: dict[str, Any]) -> Scenario:
    """Validate and build a :class:`Scenario`."""
    data = copy.deepcopy(data)
    known = {f.name for f in fields(Scenario)}
    unknown = sorted(set(data) - known)
    _check(not unknown, f"scenario: unknown section(s) {unknown}")
    net = dict(data.get("network") or {})
    net["lines"] = [
        _from_dict(LineSpec, ln, f"network.lines[{i}]")
        for i, ln in enumerate(net.get("lines") or [])
    ]
    replay = data.get("replay")
    return Scenario(
        units=[
            _from_dict(UnitSpec, u, f"units[{i}]")
            for i, u in enumerate(data.get("units") or [])
        ],
        demands=[
            _from_dict(DemandSpec, d, f"demands[{i}]")
            for i, d in enumerate(data.get("demands") or [])
        ],
        profiles={
            k: _from_dict(ProfileSpec, v, f"profiles.{k}")
            for k, v in (data.get("profiles") or {}).items()
        },
        options=_from_dict(SimOptions, data.get("options"), "options"),
        system=_from_dict(SystemSpec, data.get("system"), "system"),
        scada=_from_dict(ScadaOptions, data.get("scada"), "scada"),
        agc=_from_dict(AgcOptions, data.get("agc"), "agc"),
        engine=_from_dict(EngineOptions, data.get("engine"), "engine"),
        network=_from_dict(NetworkSpec, net, "network"),
        events=list(data.get("events") or []),
        replay=_from_dict(ReplaySpec, replay, "replay") if replay else None,
    )


def apply_overrides(data: dict[str, Any], overrides: list[str]) -> dict[str, Any]:
    """Apply ``section.key=value`` overrides (value parsed as JSON if it can)."""
    data = copy.deepcopy(data)
    for item in overrides:
        path, sep, raw = item.partition("=")
        _check(bool(sep) and bool(path), f"override {item!r}: expected key=value")
        try:
            value: Any = json.loads(raw)
        except json.JSONDecodeError:
            value = raw
        node: Any = data
        keys = path.split(".")
        for key in keys[:-1]:
            if isinstance(node, list):
                node = node[int(key)]
            else:
                node = node.setdefault(key, {})
        if isinstance(node, list):
            node[int(keys[-1])] = value
        else:
            node[keys[-1]] = value
    return data


def load_scenario(path: str | Path, overrides: list[str] | None = None) -> Scenario:
    """Read a JSON scenario; relative replay paths resolve next to it."""
    path = Path(path)
    data = json.loads(path.read_text(encoding="utf-8"))
    _check(isinstance(data, dict), f"{path}: scenario must be a JSON object")
    data = apply_overrides(data, overrides or [])
    replay = data.get("replay")
    if isinstance(replay, dict) and replay.get("path"):
        rp = Path(replay["path"])
        if not rp.is_absolute():
            replay["path"] = str(path.parent / rp)
    return scenario_from_dict(data)
