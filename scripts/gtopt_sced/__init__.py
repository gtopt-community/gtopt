# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""gtopt_sced -- sub-hourly (1 to 60 min) re-dispatch around a solved gtopt case.

Two regimes (internal sub-hourly dispatch analysis):

* ``gtopt_sced sced`` -- rolling look-ahead security-constrained economic
  dispatch (5-15 min, any divisor of 60): commitments fixed from an
  upstream hourly UC run, forecasts resampled to the interval grid, a
  binding first interval, state carried from interval to interval,
  per-interval dispatch and LMPs.
* ``gtopt_sced agc`` -- 1-min optimal AGC: moves units inside their
  regulation bands around the SCED base points to cancel the area
  imbalance, at the last SCED prices (no new offers, no LP solver).

Inputs from the field (state estimator, SCADA, AGC/ACE) enter only
through :class:`gtopt_sced.snapshot.SnapshotSource`; this package ships
the file replay adapter only -- nothing connects to a live system.
"""

from gtopt_sced.agc import AgcUnit, allocate
from gtopt_sced.timegrid import IntervalGrid, check_interval_minutes, resample

__all__ = ["AgcUnit", "IntervalGrid", "allocate", "check_interval_minutes", "resample"]
