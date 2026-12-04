# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Protocol transports behind :class:`~.base.TelemetryAdapter`.

Both transports share the recovery policy: an operation that fails
(timer expiry, connection loss, malformed or out-of-sequence data)
closes the connection, reconnects and retries, at most ``retries``
times.  After that:

* a read returns ``None`` (the simulator keeps the last delivered
  values: stale telemetry);
* a set point is reported not applied (``None``) and the remaining set
  points of the same call are not attempted (the link is down); the
  simulator then applies its ``engine.fallback``.

Set points are absolute values, so a retry after a lost confirmation
is idempotent.  A negative confirmation (IEC 104 P/N = 1, DNP3 control
status != 0) is a rejection, not a link failure: it is not retried.
"""

from __future__ import annotations

import functools
import math
from collections.abc import Callable, Mapping
from datetime import datetime, timedelta
from typing import TypeVar

from gtopt_opsim.config import (
    ConfigError,
    Dnp3Options,
    Iec104Options,
    Scenario,
    scada_signals,
)
from gtopt_opsim.telemetry.base import (
    EmulatedTransport,
    PointMap,
    ProtocolError,
    TelemetryAdapter,
    TelemetryHealth,
)
from gtopt_opsim.telemetry.dnp3 import Dnp3Master
from gtopt_opsim.telemetry.dnp3_outstation import Dnp3Faults, Dnp3Outstation
from gtopt_opsim.telemetry.iec104 import Iec104Client
from gtopt_opsim.telemetry.iec104_station import Iec104Faults, Iec104Station

T = TypeVar("T")


class _LinkTransport:
    """Retry / reconnect / health bookkeeping shared by the protocols."""

    name = "link"

    def __init__(self, retries: int) -> None:
        self.retries = retries
        self._health = TelemetryHealth(self.name)
        self._ever_connected = False

    def _is_connected(self) -> bool:
        raise NotImplementedError

    def _connect(self) -> None:
        raise NotImplementedError

    def _disconnect(self) -> None:
        raise NotImplementedError

    def _attempt(self, op: Callable[[], T]) -> tuple[bool, T | None]:
        """``(True, result)`` or ``(False, None)`` after the retries."""
        for _ in range(self.retries + 1):
            try:
                if not self._is_connected():
                    self._connect()
                    if self._ever_connected:
                        self._health.reconnects += 1
                    self._ever_connected = True
                return True, op()
            except (ProtocolError, OSError) as exc:
                self._health.errors += 1
                self._health.last_error = f"{type(exc).__name__}: {exc}"
                self._disconnect()
        return False, None

    def health(self) -> TelemetryHealth:
        """Counters (``connected`` refreshed)."""
        self._health.connected = self._is_connected()
        return self._health

    def _read(self, poll: Callable[[], dict[str, float]]) -> dict[str, float] | None:
        self._health.reads += 1
        ok, values = self._attempt(poll)
        if not ok or values is None:
            self._health.failed_reads += 1
            return None
        return values

    def _write(
        self,
        setpoints: Mapping[str, float],
        addresses: Mapping[str, int],
        send: Callable[[int, float], float | None],
    ) -> dict[str, float | None]:
        out: dict[str, float | None] = {}
        link_down = False
        for name, value in setpoints.items():
            addr = addresses.get(name)
            if addr is None:
                out[name] = value  # no set-point point: applied locally
                continue
            self._health.writes += 1
            if not math.isfinite(value):
                self._health.rejected_writes += 1
                out[name] = None
                continue
            if link_down:
                self._health.failed_writes += 1
                out[name] = None
                continue
            ok, got = self._attempt(functools.partial(send, addr, value))
            if not ok:
                self._health.failed_writes += 1
                link_down = True
            elif got is None:
                self._health.rejected_writes += 1
            out[name] = got
        return out


class Iec104Transport(_LinkTransport):
    """IEC 104 controlling station, optionally with the in-process station."""

    name = "iec104"

    def __init__(self, opts: Iec104Options, points: PointMap, start_s: float) -> None:
        """Nothing opened before :meth:`start`."""
        super().__init__(opts.retries)
        self.opts = opts
        self.points = points
        self.epoch: datetime = opts.epoch() + timedelta(seconds=start_s)
        self.faults = Iec104Faults()
        self.station: Iec104Station | None = None
        self.client: Iec104Client | None = None
        self._by_ioa = {ioa: key for key, ioa in points.measurements.items()}

    def start(self) -> None:
        """Serve the mock station (``serve``) and connect the client."""
        o = self.opts
        host, port = o.host, o.port
        if o.serve:
            self.station = Iec104Station(
                o,
                analog=self.points.analog(),
                binary=self.points.binary(),
                setpoints=self.points.setpoints.values(),
                faults=self.faults,
            )
            self.station.start()
            host, port = self.station.host, self.station.port
        self.client = Iec104Client(
            host,
            port,
            common_address=o.common_address,
            originator=o.originator_address,
            k=o.k,
            w=o.w,
            t0_s=o.t0_s,
            t1_s=o.t1_s,
            t3_s=o.t3_s,
            command_termination=o.command_termination,
        )
        self._attempt(lambda: None)

    def close(self) -> None:
        """STOPDT, close, stop the station."""
        if self.client is not None:
            self.client.close(graceful=True)
        if self.station is not None:
            self.station.stop()

    def _is_connected(self) -> bool:
        return self.client is not None and self.client.connected

    def _connect(self) -> None:
        if self.client is None:
            raise ProtocolError("transport not started")
        self.client.connect()

    def _disconnect(self) -> None:
        if self.client is not None:
            self.client.close()

    def publish(self, t: float, values: Mapping[str, float]) -> None:
        """Field side: update the in-process station (if serving)."""
        if self.station is None:
            return
        self.station.update(
            {
                ioa: values[key]
                for key, ioa in self.points.measurements.items()
                if key in values
            },
            self.epoch + timedelta(seconds=t),
        )

    def _poll(self) -> dict[str, float]:
        assert self.client is not None  # noqa: S101 - connected by _attempt
        values = self.client.interrogate()
        return {self._by_ioa[i]: v for i, v in values.items() if i in self._by_ioa}

    def read_snapshot(self, t: float) -> dict[str, float] | None:
        """Station interrogation."""
        del t
        return self._read(self._poll)

    def _send(self, ioa: int, value: float) -> float | None:
        assert self.client is not None  # noqa: S101 - connected by _attempt
        return self.client.set_point(ioa, value, self.opts.select_before_operate)

    def write_setpoints(
        self, t: float, setpoints: Mapping[str, float]
    ) -> dict[str, float | None]:
        """``C_SE_NC_1`` per mapped unit."""
        del t
        return self._write(setpoints, self.points.setpoints, self._send)


class Dnp3Transport(_LinkTransport):
    """DNP3 master, optionally with the in-process outstation."""

    name = "dnp3"

    def __init__(self, opts: Dnp3Options, points: PointMap) -> None:
        """Nothing opened before :meth:`start`."""
        super().__init__(opts.retries)
        self.opts = opts
        self.points = points
        self.faults = Dnp3Faults()
        self.outstation: Dnp3Outstation | None = None
        self.master: Dnp3Master | None = None
        self._analog = points.analog()
        self._binary = points.binary()

    def start(self) -> None:
        """Serve the mock outstation (``serve``) and connect the master."""
        o = self.opts
        host, port = o.host, o.port
        if o.serve:
            try:
                self.outstation = Dnp3Outstation(
                    o.host,
                    o.port,
                    address=o.outstation_address,
                    master_address=o.master_address,
                    analog=self._analog,
                    binary=self._binary,
                    outputs=self.points.setpoints.values(),
                    select_timeout_s=o.select_timeout_s,
                    faults=self.faults,
                )
            except ValueError as exc:
                raise ConfigError(f"scada.dnp3: {exc}") from exc
            self.outstation.start()
            host, port = self.outstation.host, self.outstation.port
        self.master = Dnp3Master(
            host,
            port,
            master_address=o.master_address,
            outstation_address=o.outstation_address,
            connect_timeout_s=o.connect_timeout_s,
            response_timeout_s=o.response_timeout_s,
        )
        self._attempt(lambda: None)

    def close(self) -> None:
        """Close the master, stop the outstation."""
        if self.master is not None:
            self.master.close()
        if self.outstation is not None:
            self.outstation.stop()

    def _is_connected(self) -> bool:
        return self.master is not None and self.master.connected

    def _connect(self) -> None:
        if self.master is None:
            raise ProtocolError("transport not started")
        self.master.connect()

    def _disconnect(self) -> None:
        if self.master is not None:
            self.master.close()

    def publish(self, t: float, values: Mapping[str, float]) -> None:
        """Field side: update the in-process outstation (if serving)."""
        del t
        if self.outstation is None:
            return
        self.outstation.update(
            {i: values[k] for i, k in self._analog.items() if k in values},
            {i: values[k] for i, k in self._binary.items() if k in values},
        )

    def _poll(self) -> dict[str, float]:
        assert self.master is not None  # noqa: S101 - connected by _attempt
        analog, binary = self.master.integrity_poll()
        out = {self._analog[i]: v for i, v in analog.items() if i in self._analog}
        out.update({self._binary[i]: v for i, v in binary.items() if i in self._binary})
        return out

    def read_snapshot(self, t: float) -> dict[str, float] | None:
        """Class 0 integrity poll."""
        del t
        return self._read(self._poll)

    def _send(self, index: int, value: float) -> float | None:
        assert self.master is not None  # noqa: S101 - connected by _attempt
        return self.master.operate(
            index, value, select=self.opts.control == "select_operate"
        )

    def write_setpoints(
        self, t: float, setpoints: Mapping[str, float]
    ) -> dict[str, float | None]:
        """g41v3 per mapped unit (SELECT / OPERATE or DIRECT_OPERATE)."""
        del t
        return self._write(setpoints, self.points.setpoints, self._send)


def make_telemetry(sc: Scenario) -> TelemetryAdapter:
    """The transport selected by ``scada.transport``."""
    opts = sc.scada
    if opts.transport == "emulated":
        return EmulatedTransport()
    signals = scada_signals(sc)
    units = [u.name for u in sc.units]
    try:
        if opts.transport == "iec104":
            o104 = opts.iec104_options()
            pm = PointMap.build(o104.points, signals, units, one_space=True)
            return Iec104Transport(o104, pm, sc.options.start_s)
        odnp = opts.dnp3_options()
        pm = PointMap.build(odnp.points, signals, units, one_space=False)
    except ValueError as exc:
        raise ConfigError(f"scada.{opts.transport}: {exc}") from exc
    return Dnp3Transport(odnp, pm)
