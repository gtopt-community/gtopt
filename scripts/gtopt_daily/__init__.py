# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_daily — one consistent short-term / medium-term gtopt case per day.

From day D's published CEN programming inputs (the PLP medium-term SDDP
base and the PCP weekly PLEXOS unit-commitment base) build ONE gtopt
case with the short / medium-term phase structure of the internal
coupling analysis:

* phase 0: days D..D+6, hourly blocks, ONE stage (or one stage per day
  with ``--phase0-stages day``), chronological, deterministic, unit
  commitment (MIP);
* phases 1-2: one stochastic week each (LP, reduced chronological
  blocks);
* bridge phase: the remaining days to the end of the month;
* one phase per calendar month to the horizon end.

Sub-modules:

* :mod:`gtopt_daily.calendar` — the phase / stage / block layout;
* :mod:`gtopt_daily.names` — PLEXOS <-> PLP name mapping and report;
* :mod:`gtopt_daily.resample` — PLP schedules onto the new layout;
* :mod:`gtopt_daily.pcp_overlay` — PCP data (UC, hourly profiles,
  initial states) onto phase 0;
* :mod:`gtopt_daily.builder` — orchestration (``gtopt-daily build``);
* :mod:`gtopt_daily.fetch` — day D downloads (``gtopt-daily fetch``);
* :mod:`gtopt_daily.cuts` — cut gradients, FCF evaluation, scalar
  emulation (``gtopt-daily compare``).
"""

from __future__ import annotations

__all__ = ["__version__"]

__version__ = "0.1.0"
