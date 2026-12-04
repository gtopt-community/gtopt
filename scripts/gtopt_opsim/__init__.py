# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_opsim -- operation simulator for the 1-15 min redispatch line.

A closed-loop "SCADA emulator": a power system runs in time (truth
demand / renewables with forecast errors, units following set points
with delays and ramp limits, droop governors, aggregated frequency, AGC,
trips and topology events, noisy and late measurements) and drives a
dispatch engine through the interface a real SCADA/EMS would use:
measured snapshot in, set points / regulation bands / prices out, under
a deadline with fallbacks.  Engines: stub merit order / participation
factors (built in) or ``gtopt_sced`` (:mod:`gtopt_opsim.sced_engine`).

By default nothing here opens a network connection or listens on a
socket; ``scada.transport = iec104 | dnp3`` carries the measurements
and set points over IEC 60870-5-104 or DNP3 on TCP
(:mod:`gtopt_opsim.telemetry`; the mock stations bind to localhost).
See ``docs/scripts/gtopt_opsim.md``.
"""

from gtopt_opsim.config import Scenario, load_scenario, scenario_from_dict
from gtopt_opsim.engine import (
    DispatchEngine,
    EngineAdapter,
    EngineResult,
    EngineSnapshot,
    MeritOrderEngine,
    ParticipationEngine,
)
from gtopt_opsim.metrics import compute
from gtopt_opsim.simulator import SimResult, Simulator

__all__ = [
    "DispatchEngine",
    "EngineAdapter",
    "EngineResult",
    "EngineSnapshot",
    "MeritOrderEngine",
    "ParticipationEngine",
    "Scenario",
    "SimResult",
    "Simulator",
    "compute",
    "load_scenario",
    "scenario_from_dict",
]
