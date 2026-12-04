# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Telemetry transports between the field (truth) and the control centre.

``scada.transport`` selects how the measured values reach the dispatch
side and how the set points reach the units:

* ``emulated`` (default) -- in memory, no socket (the behaviour of the
  plain simulator);
* ``iec104`` -- IEC 60870-5-104 over TCP (:mod:`.iec104`, mock
  controlled station :mod:`.iec104_station`);
* ``dnp3`` -- DNP3 (IEEE 1815) over TCP (:mod:`.dnp3`, mock outstation
  :mod:`.dnp3_outstation`).

The simulator only sees :class:`~.base.TelemetryAdapter`
(:func:`~.transports.make_telemetry`).  Pure Python, no dependency;
no authentication or encryption (IEC 62351 / DNP3 Secure
Authentication are not implemented).
"""

from gtopt_opsim.telemetry.base import (
    EmulatedTransport,
    PointMap,
    ProtocolError,
    TelemetryAdapter,
    TelemetryHealth,
)
from gtopt_opsim.telemetry.transports import (
    Dnp3Transport,
    Iec104Transport,
    make_telemetry,
)

__all__ = [
    "Dnp3Transport",
    "EmulatedTransport",
    "Iec104Transport",
    "PointMap",
    "ProtocolError",
    "TelemetryAdapter",
    "TelemetryHealth",
    "make_telemetry",
]
