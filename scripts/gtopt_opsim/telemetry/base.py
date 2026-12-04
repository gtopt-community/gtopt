# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Transport-agnostic telemetry interface, point maps and mock plumbing.

:class:`TelemetryAdapter` is the boundary the simulator talks to:

* ``publish(t, values)`` -- the field side: the measured values of the
  RTUs at ``t`` (the in-process mock station stores them; with an
  external station it does nothing);
* ``read_snapshot(t)`` -- the control-centre side: the values that
  crossed the link (``None`` when the link failed after the retries);
* ``write_setpoints(t, setpoints)`` -- per unit, the value the field
  confirmed (float32 for both protocols) or ``None`` when the command
  was rejected or could not be delivered; units without a set-point
  point are returned unchanged (applied locally);
* ``health()`` -- counters (reads, failed reads, writes, rejected /
  failed writes, reconnects, protocol errors).

:class:`LoopbackServer` is the accept loop shared by the mock stations:
localhost only, one connection at a time, every exception of a
connection recorded (hostile input must never kill the station).
"""

from __future__ import annotations

import logging
import socket
import struct
import threading
from collections.abc import Mapping
from dataclasses import dataclass, field
from typing import Any, Protocol

from gtopt_opsim.config import BINARY_PREFIXES, LOOPBACK_HOSTS

logger = logging.getLogger(__name__)

#: Accept / receive poll period of the mock stations [s].
POLL_S = 0.02


class ProtocolError(Exception):
    """Malformed, unexpected, out-of-sequence or timed-out protocol data."""


def float32(value: float) -> float:
    """``value`` as IEEE 754 single precision (what both protocols carry).

    Raises :class:`ProtocolError` for a value outside the float32 range.
    """
    try:
        out: float = struct.unpack("<f", struct.pack("<f", value))[0]
    except (OverflowError, struct.error) as exc:
        raise ProtocolError(f"value {value!r} does not fit a float32") from exc
    return out


def is_binary(key: str) -> bool:
    """Signals carried as binary (single-point) telemetry."""
    return key.startswith(BINARY_PREFIXES)


@dataclass(slots=True)
class TelemetryHealth:
    """Counters of a telemetry link."""

    transport: str
    connected: bool = False
    reads: int = 0
    failed_reads: int = 0
    writes: int = 0
    rejected_writes: int = 0
    failed_writes: int = 0
    reconnects: int = 0
    errors: int = 0
    last_error: str = ""

    def as_dict(self) -> dict[str, Any]:
        """JSON-ready copy."""
        return {
            "transport": self.transport,
            "connected": self.connected,
            "reads": self.reads,
            "failed_reads": self.failed_reads,
            "writes": self.writes,
            "rejected_writes": self.rejected_writes,
            "failed_writes": self.failed_writes,
            "reconnects": self.reconnects,
            "errors": self.errors,
            "last_error": self.last_error,
        }


class TelemetryAdapter(Protocol):
    """What the simulator needs from a telemetry transport."""

    name: str

    def start(self) -> None:
        """Open the link (and start the mock station when serving)."""

    def close(self) -> None:
        """Close the link and stop the mock station."""

    def publish(self, t: float, values: Mapping[str, float]) -> None:
        """Field side: the RTU values at ``t``."""

    def read_snapshot(self, t: float) -> dict[str, float] | None:
        """Control-centre side: the values received (``None``: link down)."""

    def write_setpoints(
        self, t: float, setpoints: Mapping[str, float]
    ) -> dict[str, float | None]:
        """Send set points; the confirmed value per unit (``None``: not applied)."""

    def health(self) -> TelemetryHealth:
        """Link counters."""


class EmulatedTransport:
    """No link: values and set points pass through unchanged (the default)."""

    name = "emulated"

    def __init__(self) -> None:
        """Nothing published yet."""
        self._values: dict[str, float] | None = None
        self._health = TelemetryHealth("emulated", connected=True)

    def start(self) -> None:
        """Nothing to open."""

    def close(self) -> None:
        """Nothing to close."""

    def publish(self, t: float, values: Mapping[str, float]) -> None:
        """Keep the values."""
        del t
        self._values = dict(values)

    def read_snapshot(self, t: float) -> dict[str, float] | None:
        """The last published values."""
        del t
        self._health.reads += 1
        return None if self._values is None else dict(self._values)

    def write_setpoints(
        self, t: float, setpoints: Mapping[str, float]
    ) -> dict[str, float | None]:
        """Every set point applies as sent."""
        del t
        self._health.writes += len(setpoints)
        return dict(setpoints)

    def health(self) -> TelemetryHealth:
        """Counters."""
        return self._health


@dataclass(slots=True)
class PointMap:
    """Signal -> protocol address, for measurements and set points.

    IEC 104: one information-object-address space.  DNP3: analog
    inputs, binary inputs (``status:`` / ``line:`` signals) and analog
    outputs are separate index spaces.
    """

    measurements: dict[str, int] = field(default_factory=dict)
    setpoints: dict[str, int] = field(default_factory=dict)

    @classmethod
    def build(
        cls,
        spec: Mapping[str, Any],
        signals: list[str],
        units: list[str],
        *,
        one_space: bool,
    ) -> PointMap:
        """The explicit map, or an automatic one for a missing part.

        Automatic IEC 104 addresses: measurements 1, 2, ... in sorted
        signal order, set points 100001, ... in unit order.  Automatic
        DNP3 indices: 0, 1, ... per index space in the same orders.
        """
        meas = dict(spec.get("measurements") or {})
        sets = dict(spec.get("setpoints") or {})
        if "measurements" not in spec:
            if one_space:
                meas = {key: 1 + i for i, key in enumerate(signals)}
            else:
                analog = [k for k in signals if not is_binary(k)]
                binary = [k for k in signals if is_binary(k)]
                meas = {k: i for i, k in enumerate(analog)}
                meas.update({k: i for i, k in enumerate(binary)})
        if "setpoints" not in spec:
            base = 100001 if one_space else 0
            sets = {name: base + i for i, name in enumerate(units)}
        if one_space:
            clash = sorted(set(meas.values()) & set(sets.values()))
            if clash:
                raise ValueError(f"point map: addresses {clash} used twice")
        return cls(meas, sets)

    def analog(self) -> dict[int, str]:
        """Analog measurement address -> signal."""
        return {a: k for k, a in self.measurements.items() if not is_binary(k)}

    def binary(self) -> dict[int, str]:
        """Binary measurement address -> signal."""
        return {a: k for k, a in self.measurements.items() if is_binary(k)}


class LoopbackServer:
    """Accept loop of a mock station: localhost only, one connection at a time.

    Subclasses implement :meth:`serve_connection`.  Any exception raised
    while serving a connection closes that connection and is recorded in
    :attr:`errors` (``repr``); the station keeps listening.
    """

    def __init__(self, host: str, port: int, name: str) -> None:
        """Bind (ephemeral port with ``port = 0``) and listen."""
        if host not in LOOPBACK_HOSTS:
            raise ValueError(f"mock stations bind to localhost only, not {host!r}")
        family = socket.AF_INET6 if host == "::1" else socket.AF_INET
        addr = "127.0.0.1" if host == "localhost" else host
        self.name = name
        self._listen = socket.socket(family, socket.SOCK_STREAM)
        self._listen.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self._listen.bind((addr, port))
        self._listen.listen(1)
        self._listen.settimeout(POLL_S)
        self.port: int = self._listen.getsockname()[1]
        self.host = addr
        self.stopping = threading.Event()
        self.connections = 0
        self.errors: list[str] = []
        self._thread: threading.Thread | None = None

    def start(self) -> None:
        """Start the accept thread (daemon)."""
        if self._thread is None:
            self._thread = threading.Thread(
                target=self._loop, name=self.name, daemon=True
            )
            self._thread.start()

    def stop(self) -> None:
        """Stop accepting, close the current connection, join the thread."""
        self.stopping.set()
        if self._thread is not None:
            self._thread.join(timeout=5.0)
            self._thread = None
        self._listen.close()

    def _loop(self) -> None:
        while not self.stopping.is_set():
            try:
                conn, _ = self._listen.accept()
            except TimeoutError:
                continue
            except OSError:  # listening socket closed
                break
            self.connections += 1
            with conn:
                conn.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
                conn.settimeout(POLL_S)
                try:
                    self.serve_connection(conn)
                except Exception as exc:  # noqa: BLE001  # pylint: disable=broad-exception-caught
                    # Hostile input must never kill the station: record it,
                    # drop the connection, keep listening.
                    self.errors.append(repr(exc))
                    logger.debug("%s: connection closed: %r", self.name, exc)

    def serve_connection(self, conn: socket.socket) -> None:
        """Serve one connection until it closes (overridden)."""
        raise NotImplementedError

    def wait(self, seconds: float) -> bool:
        """Sleep ``seconds`` unless stopping; ``True`` when stopping."""
        return self.stopping.wait(seconds)


def recv_some(conn: socket.socket) -> bytes | None:
    """Bytes available on ``conn``: ``None`` on poll timeout, ``b""`` at EOF."""
    try:
        return conn.recv(4096)
    except TimeoutError:
        return None
    except ConnectionResetError:
        return b""
